#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <unistd.h>
#include <ppu-types.h>
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include <rsx/rsx_program.h>
#include <sysutil/video.h>
#include <io/pad.h>

#define CB_SIZE   0x100000
#define HOST_SIZE (32 * 1024 * 1024)

/* Resolução nativa 720p para usar aceleração total do RSX */
static int SCR_W = 1280;
static int SCR_H = 720;

static gcmContextData *ctx = NULL;
static u32 *depth_buffer = NULL;
static u32 depth_offset = 0;
static u32 color_offset[2] = {0, 0};
static s32 flip_status = 0;
static int cur_buf = 0;

/* ================= MATEMATICA 3D ================= */
typedef struct { float x, y, z; } Vec3;
typedef struct { float x, y, z, w; } Vec4;
typedef struct { float m[16]; } Mat4; /* column-major para RSX */

static Mat4 mat_identity(void) {
    Mat4 r = {{0}};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

static Mat4 mat_perspective(float fov_deg, float aspect, float znear, float zfar) {
    Mat4 r = {{0}};
    float f = 1.0f / tanf(fov_deg * 3.14159265f / 360.0f);
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = (zfar + znear) / (znear - zfar);
    r.m[11] = -1.0f;
    r.m[14] = (2.0f * zfar * znear) / (znear - zfar);
    return r;
}

static Mat4 mat_lookat(Vec3 eye, Vec3 center, Vec3 up) {
    Vec3 f, s, u;
    f.x = center.x - eye.x; f.y = center.y - eye.y; f.z = center.z - eye.z;
    float flen = sqrtf(f.x*f.x + f.y*f.y + f.z*f.z);
    if (flen > 0.0001f) { f.x /= flen; f.y /= flen; f.z /= flen; }

    s.x = f.y * up.z - f.z * up.y;
    s.y = f.z * up.x - f.x * up.z;
    s.z = f.x * up.y - f.y * up.x;
    float slen = sqrtf(s.x*s.x + s.y*s.y + s.z*s.z);
    if (slen > 0.0001f) { s.x /= slen; s.y /= slen; s.z /= slen; }

    u.x = s.y * f.z - s.z * f.y;
    u.y = s.z * f.x - s.x * f.z;
    u.z = s.x * f.y - s.y * f.x;

    Mat4 r = mat_identity();
    r.m[0] = s.x; r.m[4] = s.y; r.m[8]  = s.z;
    r.m[1] = u.x; r.m[5] = u.y; r.m[9]  = u.z;
    r.m[2] = -f.x; r.m[6] = -f.y; r.m[10] = -f.z;
    r.m[12] = -(s.x*eye.x + s.y*eye.y + s.z*eye.z);
    r.m[13] = -(u.x*eye.x + u.y*eye.y + u.z*eye.z);
    r.m[14] =  (f.x*eye.x + f.y*eye.y + f.z*eye.z);
    return r;
}

static Mat4 mat_mul(Mat4 a, Mat4 b) {
    Mat4 r;
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            r.m[i*4 + j] =
                a.m[0*4 + j] * b.m[i*4 + 0] +
                a.m[1*4 + j] * b.m[i*4 + 1] +
                a.m[2*4 + j] * b.m[i*4 + 2] +
                a.m[3*4 + j] * b.m[i*4 + 3];
        }
    }
    return r;
}

/* ================= MAPA E GEOMETRIA ================= */
#define MAP_W 16
#define MAP_H 16

static const char *mapa[MAP_H] = {
    "2222222222222222",
    "2000000000000002",
    "2000000000000002",
    "2001111111111002",
    "2001000000001002",
    "2001022222201002",
    "2001020000201002",
    "2001020000201002",
    "2001020000201002",
    "2001020000201002",
    "2001020000201002",
    "2001022222201002",
    "2001000000001002",
    "2001111114111002",
    "2000000000000002",
    "2222222222222222"
};

static int cell_at(float x, float z) {
    int cx = (int)x, cz = (int)z;
    if (cx < 0 || cz < 0 || cx >= MAP_W || cz >= MAP_H) return 2;
    return mapa[cz][cx] - '0';
}

static int parede(float x, float z) {
    int c = cell_at(x, z);
    return (c == 1 || c == 2 || c == 3 || c == 4);
}

/* ================= VERTEX FORMATO RSX ================= */
typedef struct {
    float x, y, z;
    u32 color; /* ARGB / XRGB */
} Vertex3D;

/* Fila de comandos do RSX: precisamos usar rsxSetVertexAttribute com o atributo posicao e cor */
static void set_rsx_3d_state(float aspect) {
    /* Viewport ocupa tela toda */
    rsxSetViewport(ctx, 0, 0, SCR_W, SCR_H, 0.0f, 1.0f, 1.0f, 1.0f);
    rsxSetScissor(ctx, 0, 0, SCR_W, SCR_H);

    /* Z-buffer ligado para profundidade 3D real */
    rsxSetDepthTestEnable(ctx, GCM_TRUE);
    rsxSetDepthFunc(ctx, GCM_LESS);
    rsxSetDepthWriteEnable(ctx, GCM_TRUE);

    /* Cull face opcional */
    rsxSetCullFace(ctx, GCM_CULL_BACK);
    rsxSetFrontFace(ctx, GCM_FRONTFACE_CCW);

    /* Blend desligado para mundo opaco */
    rsxSetBlendEnable(ctx, GCM_FALSE);
    rsxSetShadeModel(ctx, GCM_SHADE_MODEL_SMOOTH);
}

/* Desenha um triangulo 3D (CPU transforma e manda pro RSX) */
static void draw_tri_color(Mat4 mvp, Vertex3D a, Vertex3D b, Vertex3D c) {
    Vec4 va = {a.x, a.y, a.z, 1.0f};
    Vec4 vb = {b.x, b.y, b.z, 1.0f};
    Vec4 vc = {c.x, c.y, c.z, 1.0f};

    Vec4 oa, ob, oc;
    for (int i = 0; i < 4; i++) {
        oa = (Vec4){
            mvp.m[0]*va.x + mvp.m[4]*va.y + mvp.m[8]*va.z + mvp.m[12],
            mvp.m[1]*va.x + mvp.m[5]*va.y + mvp.m[9]*va.z + mvp.m[13],
            mvp.m[2]*va.x + mvp.m[6]*va.y + mvp.m[10]*va.z + mvp.m[14],
            mvp.m[3]*va.x + mvp.m[7]*va.y + mvp.m[11]*va.z + mvp.m[15]
        };
        break;
    }
    /* Transforma b e c tambem */
    ob = (Vec4){
        mvp.m[0]*vb.x + mvp.m[4]*vb.y + mvp.m[8]*vb.z + mvp.m[12],
        mvp.m[1]*vb.x + mvp.m[5]*vb.y + mvp.m[9]*vb.z + mvp.m[13],
        mvp.m[2]*vb.x + mvp.m[6]*vb.y + mvp.m[10]*vb.z + mvp.m[14],
        mvp.m[3]*vb.x + mvp.m[7]*vb.y + mvp.m[11]*vb.z + mvp.m[15]
    };
    oc = (Vec4){
        mvp.m[0]*vc.x + mvp.m[4]*vc.y + mvp.m[8]*vc.z + mvp.m[12],
        mvp.m[1]*vc.x + mvp.m[5]*vc.y + mvp.m[9]*vc.z + mvp.m[13],
        mvp.m[2]*vc.x + mvp.m[6]*vc.y + mvp.m[10]*vc.z + mvp.m[14],
        mvp.m[3]*vc.x + mvp.m[7]*vc.y + mvp.m[11]*vc.z + mvp.m[15]
    };

    if (oa.w <= 0.001f || ob.w <= 0.001f || oc.w <= 0.001f) return;

    /* NDC -> Screen e RSX draw */
    float inv_a = 1.0f / oa.w, inv_b = 1.0f / ob.w, inv_c = 1.0f / oc.w;
    float ax = (oa.x * inv_a * 0.5f + 0.5f) * SCR_W;
    float ay = (oa.y * inv_a * 0.5f + 0.5f) * SCR_H;
    float bx = (ob.x * inv_b * 0.5f + 0.5f) * SCR_W;
    float by = (ob.y * inv_b * 0.5f + 0.5f) * SCR_H;
    float cx = (oc.x * inv_c * 0.5f + 0.5f) * SCR_W;
    float cy = (oc.y * inv_c * 0.5f + 0.5f) * SCR_H;

    /* Desenha via rsxSetDrawArrays (na GPU) */
    Vertex3D tri[3] = {
        {ax, ay, oa.z, a.color},
        {bx, by, ob.z, b.color},
        {cx, cy, oc.z, c.color}
    };

    rsxSetVertexAttribute(ctx, 0, 3, GCM_FLOAT, 0, 16);
    rsxSetVertexAttribute(ctx, 3, 4, GCM_UNSIGNED_BYTE, 0, 16);

    rsxDrawVertexArray(ctx, GCM_TRIANGLES, 0, tri, sizeof(Vertex3D), 3);
}

/* ================= QUAD 3D ================= */
static void draw_quad(Mat4 mvp, Vertex3D a, Vertex3D b, Vertex3D c, Vertex3D d) {
    draw_tri_color(mvp, a, b, c);
    draw_tri_color(mvp, a, c, d);
}

/* ================= GEOMETRIA DO MUNDO ================= */
static void build_and_draw_world(Mat4 mvp, int noturna) {
    /* Chao e teto (grande quad em 3D) */
    u32 chao_col = noturna ? 0xFF042004 : 0xFF201810;
    u32 teto_col = noturna ? 0xFF061806 : 0xFF181818;

    Vertex3D f1 = {0, 0, 0, chao_col};
    Vertex3D f2 = {MAP_W, 0, 0, chao_col};
    Vertex3D f3 = {MAP_W, 0, MAP_H, chao_col};
    Vertex3D f4 = {0, 0, MAP_H, chao_col};
    draw_quad(mvp, f1, f2, f3, f4);

    Vertex3D t1 = {0, 3.2f, 0, teto_col};
    Vertex3D t2 = {MAP_W, 3.2f, 0, teto_col};
    Vertex3D t3 = {MAP_W, 3.2f, MAP_H, teto_col};
    Vertex3D t4 = {0, 3.2f, MAP_H, teto_col};
    draw_quad(mvp, t1, t2, t3, t4);

    /* Paredes do mapa (cada celula vira um cubo 3D) */
    float h = 3.2f;
    for (int z = 0; z < MAP_H; z++) {
        for (int x = 0; x < MAP_W; x++) {
            int c = mapa[z][x] - '0';
            if (c == 0) continue;

            u32 cor = 0;
            if (c == 1) cor = noturna ? 0xFF0A300A : 0xFF50555C; /* azulejo interno */
            else if (c == 2) cor = noturna ? 0xFF062406 : 0xFF4A3828; /* pedra externa */
            else if (c == 3) cor = noturna ? 0xFF0A300A : 0xFF303030; /* cerca */
            else if (c == 4) cor = noturna ? 0xFF0A300A : 0xFF3A2410; /* porta */

            float x0 = (float)x, x1 = x + 1.0f;
            float z0 = (float)z, z1 = z + 1.0f;

            /* Face norte (z0) */
            if (z > 0 && mapa[z-1][x] == '0') {
                Vertex3D a = {x0, 0, z0, cor}, b = {x1, 0, z0, cor},
                         cc = {x1, h, z0, cor}, d = {x0, h, z0, cor};
                draw_quad(mvp, a, b, cc, d);
            }
            /* Face sul (z1) */
            if (z < MAP_H-1 && mapa[z+1][x] == '0') {
                Vertex3D a = {x1, 0, z1, cor}, b = {x0, 0, z1, cor},
                         cc = {x0, h, z1, cor}, d = {x1, h, z1, cor};
                draw_quad(mvp, a, b, cc, d);
            }
            /* Face oeste (x0) */
            if (x > 0 && mapa[z][x-1] == '0') {
                Vertex3D a = {x0, 0, z1, cor}, b = {x0, 0, z0, cor},
                         cc = {x0, h, z0, cor}, d = {x0, h, z1, cor};
                draw_quad(mvp, a, b, cc, d);
            }
            /* Face leste (x1) */
            if (x < MAP_W-1 && mapa[z][x+1] == '0') {
                Vertex3D a = {x1, 0, z0, cor}, b = {x1, 0, z1, cor},
                         cc = {x1, h, z1, cor}, d = {x1, h, z0, cor};
                draw_quad(mvp, a, b, cc, d);
            }
        }
    }
}

/* ================= HUD EM TEXTO/VERTICE (GPU) ================= */
static void draw_hud_quad(Mat4 ortho, float x, float y, float w, float h, u32 cor) {
    Vertex3D a = {x, y, 0, cor}, b = {x+w, y, 0, cor},
             c = {x+w, y+h, 0, cor}, d = {x, y+h, 0, cor};
    draw_quad(ortho, a, b, c, d);
}

/* ================= MAIN ================= */
int main(void) {
    videoState estado;
    videoResolution res;
    videoConfiguration cfg = {0};
    void *host = memalign(1024*1024, HOST_SIZE);

    ctx = rsxInit(CB_SIZE, HOST_SIZE, host);
    if (!ctx) return 1;

    videoGetState(0, 0, &estado);
    videoGetResolution(estado.displayMode.resolution, &res);
    SCR_W = res.width;
    SCR_H = res.height;

    cfg.resolution = estado.displayMode.resolution;
    cfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    cfg.aspect = estado.displayMode.aspect;
    cfg.pitch = SCR_W * 4;
    videoConfigure(0, &cfg, NULL, 0);
    gcmSetFlipMode(GCM_FLIP_VSYNC);

    /* Buffers de cor (RSX) */
    for (int i = 0; i < 2; i++) {
        u32 *buf = (u32*)rsxMemalign(64, SCR_W * SCR_H * 4);
        rsxAddressToOffset(buf, &color_offset[i]);
        gcmSetDisplayBuffer(i, color_offset[i], SCR_W * 4, SCR_W, SCR_H);
    }

    /* Depth buffer (Z-buffer) em memória RSX */
    depth_buffer = (u32*)rsxMemalign(64, SCR_W * SCR_H * 4);
    rsxAddressToOffset(depth_buffer, &depth_offset);

    padInfo info;
    padData dados;
    ioPadInit(7);

    /* Jogador 3D com camera FPS */
    Vec3 pos = {8.5f, 1.6f, 14.5f};
    float yaw = 0.0f, pitch = 0.0f;
    int noturna = 0, triAntes = 0;
    int correr = 0;

    int cam_ativa = 0;
    float cam_subida = 0.0f;
    float bateria = 100.0f;

    int perto_cerca = 0;
    int parkour_estado = 0;
    float parkour_t = 0.0f;
    float altura_parkour = 0.0f;
    int xAntes = 0;

    float tempo = 0.0f;

    while (1) {
        ioPadGetInfo(&info);
        if (info.status[0]) {
            ioPadGetData(0, &dados);
            if (dados.len > 0) {
                if (dados.BTN_START) break;
                correr = dados.BTN_R1;
                cam_ativa = (dados.BTN_L1 || dados.BTN_SQUARE) ? 1 : 0;

                if (dados.BTN_TRIANGLE && !triAntes && cam_ativa)
                    noturna = !noturna;
                triAntes = dados.BTN_TRIANGLE;

                if (dados.BTN_CROSS && !xAntes && perto_cerca && parkour_estado == 0) {
                    parkour_estado = 1;
                    parkour_t = 0.0f;
                }
                xAntes = dados.BTN_CROSS;
            }
        }

        /* Analógicos */
        float lx = (dados.ANA_L_H - 128) / 128.0f;
        float ly = (dados.ANA_L_V - 128) / 128.0f;
        if (fabsf(lx) < 0.15f) lx = 0;
        if (fabsf(ly) < 0.15f) ly = 0;
        float andar_frente = -ly;
        float andar_lado = lx;
        if (dados.BTN_UP)    andar_frente =  1.0f;
        if (dados.BTN_DOWN)  andar_frente = -1.0f;

        float rx = (dados.ANA_R_H - 128) / 128.0f;
        float ry = (dados.ANA_R_V - 128) / 128.0f;
        if (fabsf(rx) < 0.15f) rx = 0;
        if (fabsf(ry) < 0.15f) ry = 0;

        yaw -= rx * 0.06f;
        pitch -= ry * 0.04f;
        if (pitch > 1.2f) pitch = 1.2f;
        if (pitch < -1.2f) pitch = -1.2f;

        if (dados.BTN_LEFT)  yaw -= 0.04f;
        if (dados.BTN_RIGHT) yaw += 0.04f;

        /* Colisao e movimento 3D no plano XZ */
        {
            float fx = pos.x + sinf(yaw) * 0.7f;
            float fz = pos.z + cosf(yaw) * 0.7f;
            perto_cerca = (cell_at(fx, fz) == 3);
        }

        if (parkour_estado == 0) {
            if (andar_frente > 1) andar_frente = 1;
            if (andar_frente < -1) andar_frente = -1;
            if (andar_lado > 1) andar_lado = 1;
            if (andar_lado < -1) andar_lado = -1;

            float vel = correr ? 3.8f : 2.0f;
            float dt = 1.0f / 60.0f;
            float nx = pos.x + (sinf(yaw) * andar_frente + cosf(yaw) * andar_lado) * vel * dt;
            float nz = pos.z + (cosf(yaw) * andar_frente - sinf(yaw) * andar_lado) * vel * dt;
            if (!parede(nx, pos.z)) pos.x = nx;
            if (!parede(pos.x, nz)) pos.z = nz;
        }

        /* Parkour */
        if (parkour_estado == 1) {
            parkour_t += 0.025f;
            altura_parkour = sinf(parkour_t * 3.14159f) * 1.6f;
            if (parkour_t > 0.5f && parkour_t < 0.55f) {
                float alvo_z = pos.z - 1.4f;
                if (!parede(pos.x, alvo_z)) pos.z = alvo_z;
            }
            if (parkour_t >= 1.0f) {
                parkour_estado = 0;
                parkour_t = 0.0f;
                altura_parkour = 0.0f;
            }
        }

        if (cam_ativa) cam_subida += 0.08f; else cam_subida -= 0.08f;
        if (cam_subida > 1) cam_subida = 1;
        if (cam_subida < 0) cam_subida = 0;

        if (noturna && cam_ativa) {
            bateria -= 0.05f;
            if (bateria <= 0) { bateria = 0; noturna = 0; }
        } else {
            if (bateria < 100) bateria += 0.01f;
        }
        if (!cam_ativa) noturna = 0;

        tempo += 1.0f / 60.0f;

        /* ===== RENDERIZACAO RSX 3D ===== */
        /* Viewport e clear da tela */
        rsxSetViewport(ctx, 0, 0, SCR_W, SCR_H, 0.0f, 1.0f, 1.0f, 1.0f);
        rsxSetScissor(ctx, 0, 0, SCR_W, SCR_H);
        gcmSetClearColor(ctx, noturna ? 0xFF002000 : 0xFF182028);
        gcmSetClearDepthStencil(ctx, 0x00FFFFFF);
        rsxClearSurface(ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B |
                              GCM_CLEAR_A | GCM_CLEAR_S | GCM_CLEAR_Z);

        /* Matrizes da camera 3D */
        float aspect = (float)SCR_W / (float)SCR_H;
        Mat4 proj = mat_perspective(75.0f, aspect, 0.1f, 64.0f);

        Vec3 eye = {pos.x, pos.y + altura_parkour, pos.z};
        Vec3 target = {
            eye.x + sinf(yaw) * cosf(pitch),
            eye.y + sinf(pitch),
            eye.z + cosf(yaw) * cosf(pitch)
        };
        Vec3 up = {0, 1, 0};
        Mat4 view = mat_lookat(eye, target, up);
        Mat4 mvp = mat_mul(proj, view);

        /* Desenha mundo 3D */
        build_and_draw_world(mvp, noturna);

        /* HUD ortografico 3D em cima */
        Mat4 ortho = mat_identity();
        ortho.m[0] = 2.0f / SCR_W;
        ortho.m[5] = -2.0f / SCR_H;
        ortho.m[10] = -1.0f;
        ortho.m[12] = -1.0f;
        ortho.m[13] = 1.0f;

        /* barra de bateria no topo esquerdo */
        float bw = (float)(SCR_W * 0.18f);
        float bh = (float)(SCR_H * 0.025f);
        float bx = (float)(SCR_W * 0.03f);
        float by = (float)(SCR_H * 0.04f);

        draw_hud_quad(ortho, bx - 2, by - 2, bw + 4, bh + 4, 0xFF202020);
        draw_hud_quad(ortho, bx, by, bw * (bateria / 100.0f), bh,
                      bateria > 25 ? 0xFFFFFFFF : 0xFF2020FF);

        /* Aviso de parkour */
        if (perto_cerca && parkour_estado == 0) {
            int pisca = ((int)(tempo * 3.0f)) % 2;
            if (pisca) {
                draw_hud_quad(ortho, SCR_W*0.42f, SCR_H*0.88f, SCR_W*0.16f, SCR_H*0.04f, 0xFF101010);
                draw_hud_quad(ortho, SCR_W*0.43f, SCR_H*0.89f, SCR_W*0.14f, SCR_H*0.02f, 0xFF30FFFF);
            }
        }

        /* Visao noturna simples em GPU (vinheta via 4 quads escuros nas bordas) */
        if (noturna && cam_ativa) {
            u32 black = 0xFF000000;
            draw_hud_quad(ortho, -1, -1, 2, 0.22f, black);      /* topo */
            draw_hud_quad(ortho, -1, 0.78f, 2, 0.22f, black);   /* base */
            draw_hud_quad(ortho, -1, -1, 0.22f, 2, black);      /* esq */
            draw_hud_quad(ortho, 0.78f, -1, 0.22f, 2, black);   /* dir */
        }

        /* Flip */
        rsxSetWaitFlip(ctx);
        gcmSetFlip(ctx, cur_buf);
        rsxFlushBuffer(ctx);
        cur_buf ^= 1;
    }

    ioPadEnd();
    return 0;
}
