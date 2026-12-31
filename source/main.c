#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <malloc.h>
#include <unistd.h>
#include <ppu-types.h>
#include <sysutil/video.h>
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include <io/pad.h>

#define HOST_SIZE (32*1024*1024)
#define CB_SIZE   0x100000

#define MAP_W 16
#define MAP_H 16

static const char *mapa[MAP_H] = {
    "6666666666666666",
    "6000000000000006",
    "6000000000000006",
    "6000222222220006",
    "6000255555520006",
    "6000255555520006",
    "6000255555520006",
    "6000222222220006",
    "6000000000000006",
    "6000111111110006",
    "6000100000010006",
    "6000100440010006",
    "6000111111110006",
    "6000000000000006",
    "6000000330000006",
    "6666666666666666"
};

static int cell_at(float x, float z) {
    int cx = (int)x, cz = (int)z;
    if (cx < 0 || cz < 0 || cx >= MAP_W || cz >= MAP_H) return 6;
    return mapa[cz][cx] - '0';
}

static int parede(float x, float z) {
    int c = cell_at(x, z);
    return (c >= 1 && c <= 6);
}

/* ================= VERTEX 3D ================= */
typedef struct {
    float x, y, z;
    float r, g, b, a;
} Vertex;

static gcmContextData *ctx = NULL;
static videoResolution res;
static u32 *depth_buffer = NULL;
static u32 depth_offset = 0;
static u32 color_offset[2] = {0, 0};
static int cur_buf = 0;

/* Lista de triangulos acumulada por frame (otimizada na CPU e enviada de uma vez) */
static Vertex *verts = NULL;
static int vert_count = 0;
static int vert_cap = 0;

static void vert_push(Vertex v) {
    if (vert_count >= vert_cap) return;
    verts[vert_count++] = v;
}

/* ================= MATEMATICA 3D ================= */
typedef struct { float m[16]; } Mat4;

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

static Mat4 mat_lookat(float ex, float ey, float ez,
                       float tx, float ty, float tz) {
    float fx = tx - ex, fy = ty - ey, fz = tz - ez;
    float fl = sqrtf(fx*fx + fy*fy + fz*fz);
    if (fl > 0.0001f) { fx /= fl; fy /= fl; fz /= fl; }

    float sx = fy * 1.0f - fz * 0.0f;
    float sy = fz * 0.0f - fx * 1.0f;
    float sz = fx * 0.0f - fy * 0.0f;
    float sl = sqrtf(sx*sx + sy*sy + sz*sz);
    if (sl > 0.0001f) { sx /= sl; sy /= sl; sz /= sl; }

    float ux = sy * fz - sz * fy;
    float uy = sz * fx - sx * fz;
    float uz = sx * fy - sy * fx;

    Mat4 r = mat_identity();
    r.m[0] = sx;  r.m[4] = sy;  r.m[8]  = sz;
    r.m[1] = ux;  r.m[5] = uy;  r.m[9]  = uz;
    r.m[2] = -fx; r.m[6] = -fy; r.m[10] = -fz;
    r.m[12] = -(sx*ex + sy*ey + sz*ez);
    r.m[13] = -(ux*ex + uy*ey + uz*ez);
    r.m[14] =  (fx*ex + fy*ey + fz*ez);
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

/* ================= CONSTRUCAO DE QUADS 3D ================= */
static void add_quad(Mat4 mvp,
                     float x0, float y0, float z0,
                     float x1, float y1, float z1,
                     float x2, float y2, float z2,
                     float x3, float y3, float z3,
                     float r, float g, float b, float a) {
    float xs[4] = {x0, x1, x2, x3};
    float ys[4] = {y0, y1, y2, y3};
    float zs[4] = {z0, z1, z2, z3};
    Vertex v[4];

    for (int i = 0; i < 4; i++) {
        float x = xs[i], y = ys[i], z = zs[i];
        float ox = mvp.m[0]*x + mvp.m[4]*y + mvp.m[8]*z + mvp.m[12];
        float oy = mvp.m[1]*x + mvp.m[5]*y + mvp.m[9]*z + mvp.m[13];
        float oz = mvp.m[2]*x + mvp.m[6]*y + mvp.m[10]*z + mvp.m[14];
        float ow = mvp.m[3]*x + mvp.m[7]*y + mvp.m[11]*z + mvp.m[15];
        if (ow < 0.05f) return;
        float invw = 1.0f / ow;

        v[i].x = (ox * invw * 0.5f + 0.5f) * res.width;
        v[i].y = (oy * invw * 0.5f + 0.5f) * res.height;
        v[i].z = oz * invw;
        v[i].r = r; v[i].g = g; v[i].b = b; v[i].a = a;
    }

    vert_push(v[0]); vert_push(v[1]); vert_push(v[2]);
    vert_push(v[0]); vert_push(v[2]); vert_push(v[3]);
}

/* ================= MUNDO 3D ================= */
static void build_world_3d(Mat4 mvp, int noturna) {
    vert_count = 0;

    float cr = noturna ? 0.02f : 0.14f;
    float cg = noturna ? 0.12f : 0.12f;
    float cb = noturna ? 0.03f : 0.10f;

    /* Chao 3D */
    add_quad(mvp,
             0, 0, 0,
             MAP_W, 0, 0,
             MAP_W, 0, MAP_H,
             0, 0, MAP_H,
             cr, cg, cb, 1.0f);

    /* Teto 3D */
    float tr = noturna ? 0.01f : 0.10f;
    float tg = noturna ? 0.05f : 0.10f;
    float tb = noturna ? 0.02f : 0.14f;
    add_quad(mvp,
             0, 3.2f, 0,
             MAP_W, 3.2f, 0,
             MAP_W, 3.2f, MAP_H,
             0, 3.2f, MAP_H,
             tr, tg, tb, 1.0f);

    /* Paredes 3D com alturas diferentes (torres mais altas!) */
    for (int z = 0; z < MAP_H; z++) {
        for (int x = 0; x < MAP_W; x++) {
            int c = mapa[z][x] - '0';
            if (c == 0) continue;

            float h = 3.2f;
            float r = 0.40f, g = 0.36f, b = 0.32f;
            if (c == 1) { r = 0.45f; g = 0.48f; b = 0.52f; }         /* azulejo */
            else if (c == 2) { r = 0.42f; g = 0.34f; b = 0.26f; h = 4.2f; } /* fachada */
            else if (c == 3) { r = 0.20f; g = 0.20f; b = 0.20f; h = 1.8f; } /* cerca */
            else if (c == 4) { r = 0.30f; g = 0.18f; b = 0.08f; }         /* porta */
            else if (c == 5) { r = 0.38f; g = 0.32f; b = 0.26f; h = 6.5f; } /* torres */
            else if (c == 6) { r = 0.32f; g = 0.30f; b = 0.28f; h = 3.4f; } /* muro */

            if (noturna) {
                r *= 0.25f; g *= 1.1f; b *= 0.3f;
            }

            float x0 = (float)x, x1 = x + 1.0f;
            float z0 = (float)z, z1 = z + 1.0f;

            if (z > 0 && mapa[z-1][x] == '0')
                add_quad(mvp, x0,0,z0, x1,0,z0, x1,h,z0, x0,h,z0, r*0.9f, g*0.9f, b*0.9f, 1.0f);
            if (z < MAP_H-1 && mapa[z+1][x] == '0')
                add_quad(mvp, x1,0,z1, x0,0,z1, x0,h,z1, x1,h,z1, r*0.8f, g*0.8f, b*0.8f, 1.0f);
            if (x > 0 && mapa[z][x-1] == '0')
                add_quad(mvp, x0,0,z1, x0,0,z0, x0,h,z0, x0,h,z1, r*0.95f, g*0.95f, b*0.95f, 1.0f);
            if (x < MAP_W-1 && mapa[z][x+1] == '0')
                add_quad(mvp, x1,0,z0, x1,0,z1, x1,h,z1, x1,h,z0, r*0.85f, g*0.85f, b*0.85f, 1.0f);
        }
    }
}

/* ================= ENVIO PARA GPU (DRAW) ================= */
static void draw_vertex_list(void) {
    /* Envia a lista de vertices transformados em NDC para o RSX desenhar */
    rsxSetViewport(ctx, 0, 0, res.width, res.height, 0.0f, 1.0f, 1.0f, 1.0f);
    rsxSetScissor(ctx, 0, 0, res.width, res.height);
    rsxSetDepthTestEnable(ctx, GCM_TRUE);
    rsxSetDepthFunc(ctx, GCM_LESS);
    rsxSetDepthWriteEnable(ctx, GCM_TRUE);
    rsxSetCullFace(ctx, GCM_CULL_NONE);
    rsxSetShadeModel(ctx, GCM_SHADE_MODEL_FLAT);

    /* Aloca os vertices na memoria RSX e desenha */
    u32 vtx_size = vert_count * sizeof(Vertex);
    if (vtx_size == 0) return;

    void *rsxVerts = rsxMemalign(64, vtx_size);
    memcpy(rsxVerts, verts, vtx_size);

    u32 offset = 0;
    rsxAddressToOffset(rsxVerts, &offset);

    rsxBindVertexArrayAttrib(ctx, 0, GCM_VERTEX_DATA_TYPE_F32, 3, 0, offset);
    rsxBindVertexArrayAttrib(ctx, 3, GCM_VERTEX_DATA_TYPE_F32, 4, 12, offset);
    rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, vert_count);

    rsxFree(rsxVerts);
}

/* ================= MAIN ================= */
int main(void) {
    videoState estado;
    videoConfiguration cfg = {0};
    void *host = memalign(1024*1024, HOST_SIZE);

    ctx = rsxInit(CB_SIZE, HOST_SIZE, host);
    if (!ctx) return 1;

    videoGetState(0, 0, &estado);
    videoGetResolution(estado.displayMode.resolution, &res);

    cfg.resolution = estado.displayMode.resolution;
    cfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    cfg.aspect = estado.displayMode.aspect;
    cfg.pitch = res.width * 4;
    videoConfigure(0, &cfg, NULL, 0);
    gcmSetFlipMode(GCM_FLIP_VSYNC);

    for (int i = 0; i < 2; i++) {
        u32 *buf = (u32*)rsxMemalign(64, res.width * res.height * 4);
        rsxAddressToOffset(buf, &color_offset[i]);
        gcmSetDisplayBuffer(i, color_offset[i], res.width * 4, res.width, res.height);
    }

    depth_buffer = (u32*)rsxMemalign(64, res.width * res.height * 4);
    rsxAddressToOffset(depth_buffer, &depth_offset);

    vert_cap = 16384;
    verts = (Vertex*)malloc(vert_cap * sizeof(Vertex));

    padInfo info;
    padData dados;
    ioPadInit(7);

    float px = 8.5f, pz = 14.0f;
    float yaw = 0.0f, pitch = 0.0f;
    int noturna = 0, triAntes = 0, correr = 0;

    while (1) {
        ioPadGetInfo(&info);
        if (info.status[0]) {
            ioPadGetData(0, &dados);
            if (dados.len > 0) {
                if (dados.BTN_START) break;
                correr = dados.BTN_R1;
                if (dados.BTN_TRIANGLE && !triAntes) noturna = !noturna;
                triAntes = dados.BTN_TRIANGLE;
            }
        }

        float lx = (dados.ANA_L_H - 128) / 128.0f;
        float ly = (dados.ANA_L_V - 128) / 128.0f;
        if (fabsf(lx) < 0.15f) lx = 0;
        if (fabsf(ly) < 0.15f) ly = 0;

        float rx = (dados.ANA_R_H - 128) / 128.0f;
        float ry = (dados.ANA_R_V - 128) / 128.0f;
        if (fabsf(rx) < 0.15f) rx = 0;
        if (fabsf(ry) < 0.15f) ry = 0;

        yaw -= rx * 0.06f;
        pitch -= ry * 0.04f;
        if (pitch > 1.2f) pitch = 1.2f;
        if (pitch < -1.2f) pitch = -1.2f;

        float dt = 1.0f / 60.0f;
        float vel = correr ? 4.0f : 2.0f;

        float nx = px + sinf(yaw) * (-ly) * vel * dt + cosf(yaw) * lx * vel * dt;
        float nz = pz + cosf(yaw) * (-ly) * vel * dt - sinf(yaw) * lx * vel * dt;

        if (!parede(nx, pz)) px = nx;
        if (!parede(px, nz)) pz = nz;

        /* Matrizes 3D */
        float aspect = (float)res.width / (float)res.height;
        Mat4 proj = mat_perspective(75.0f, aspect, 0.1f, 64.0f);
        Mat4 view = mat_lookat(
            px, 1.6f, pz,
            px + sinf(yaw) * cosf(pitch),
            1.6f + sinf(pitch),
            pz + cosf(yaw) * cosf(pitch)
        );
        Mat4 mvp = mat_mul(proj, view);

        /* GPU render */
        gcmSetClearColor(ctx, noturna ? 0xFF002000 : 0xFF182028);
        rsxSetViewport(ctx, 0, 0, res.width, res.height, 0.0f, 1.0f, 1.0f, 1.0f);
        rsxSetScissor(ctx, 0, 0, res.width, res.height);
        rsxClearSurface(ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B |
                              GCM_CLEAR_A | GCM_CLEAR_S | GCM_CLEAR_Z);

        build_world_3d(mvp, noturna);
        draw_vertex_list();

        gcmSetFlip(ctx, cur_buf);
        rsxFlushBuffer(ctx);
        rsxSetWaitFlip(ctx);
        gcmSetWaitFlip(ctx);
        cur_buf ^= 1;
    }

    ioPadEnd();
    return 0;
}
