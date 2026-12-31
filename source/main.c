#include <malloc.h>
#include <math.h>
#include <unistd.h>
#include <string.h>
#include <ppu-types.h>
#include <sysutil/video.h>
#include <rsx/rsx.h>
#include <io/pad.h>

#define HOST_SIZE (32*1024*1024)
#define CB_SIZE   0x100000

/* Resolucao interna leve (4x menor que 640x360) */
#define RW 320
#define RH 180

#define MAP_W 18
#define MAP_H 18

static const char *mapa[MAP_H] = {
    "222222222222222222",
    "200000000000000002",
    "200000000000000002",
    "200001111111100002",
    "200001000000100002",
    "200001022220100002",
    "200001020020100002",
    "200001020020100002",
    "200001020020100002",
    "200001020020100002",
    "200001020020100002",
    "200001022220100002",
    "200001000000100002",
    "200001111411100002",
    "200000000000000002",
    "200000030000000002",
    "200000000000000002",
    "222222222222222222"
};

static int cell_at(float x, float y) {
    int cx = (int)x, cy = (int)y;
    if (cx < 0 || cy < 0 || cx >= MAP_W || cy >= MAP_H) return 2;
    return mapa[cy][cx] - '0';
}

static int parede(float x, float y) {
    int c = cell_at(x, y);
    return (c == 1 || c == 2 || c == 3 || c == 4);
}

/* Buffers internos pre-alocados */
static u32 framebuf[RW * RH];
static u32 ceu_buf[RW * RH];   /* ceu + montanhas pre-calculado */
static u8  vinheta_lut[RW * RH]; /* mascara de vinheta para visao noturna */

static int topo[RW];
static float dist_col[RW];
static int hit_tipo[RW];

static inline u32 hash2(int x, int y) {
    u32 h = (u32)(x * 374761393 + y * 668265263);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static inline float ruido(int x, int y) {
    return (float)(hash2(x, y) & 0xFFFF) / 65535.0f;
}

/* ================= PRECALCULO DO CEU ================= */
static void init_ceu(void) {
    int horizonte = RH / 2;
    for (int y = 0; y < RH; y++) {
        if (y >= horizonte) {
            /* abaixo do horizonte sera sobrescrito pelo chao/paredes */
            for (int x = 0; x < RW; x++) ceu_buf[y * RW + x] = 0;
            continue;
        }
        float t = (float)y / (float)horizonte;
        int r, g, b;
        if (t < 0.45f) {
            float k = t / 0.45f;
            r = (int)(50 + k * 110);
            g = (int)(55 + k * 65);
            b = (int)(75 - k * 40);
        } else {
            float k = (t - 0.45f) / 0.55f;
            r = (int)(160 + k * 75);
            g = (int)(120 + k * 45);
            b = (int)(35 + k * 15);
        }
        for (int x = 0; x < RW; x++) {
            float n = ruido(x / 4, y) * 0.35f + ruido(x, y / 2) * 0.15f;
            int rr = r - (int)(n * 90);
            int gg = g - (int)(n * 70);
            int bb = b - (int)(n * 40);
            if (rr < 0) rr = 0; if (gg < 0) gg = 0; if (bb < 0) bb = 0;
            ceu_buf[y * RW + x] = 0xFF000000 | (rr << 16) | (gg << 8) | bb;
        }
    }

    /* Montanhas no horizonte */
    for (int x = 0; x < RW; x++) {
        float m1 = 0.18f + 0.06f * sinf(x * 0.03f) + 0.04f * sinf(x * 0.08f + 1.0f);
        float m2 = 0.26f + 0.05f * sinf(x * 0.05f + 2.0f);
        int y_m1 = horizonte - (int)(m1 * RH);
        int y_m2 = horizonte - (int)(m2 * RH);

        for (int y = y_m1; y < horizonte; y++) {
            if (y < 0) continue;
            float n = ruido(x / 2, y / 2);
            int v = (int)(35 + n * 30);
            if (y < y_m1 + 6 && n > 0.45f)
                ceu_buf[y * RW + x] = 0xFF606870;
            else
                ceu_buf[y * RW + x] = 0xFF000000 | (v << 16) | ((v + 4) << 8) | (v + 8);
        }
        for (int y = y_m2; y < horizonte; y++) {
            if (y < 0) continue;
            float n = ruido(x / 2 + 50, y / 2);
            int v = (int)(20 + n * 20);
            ceu_buf[y * RW + x] = 0xFF000000 | (v << 16) | (v << 8) | (v + 5);
        }
    }
}

/* ================= PRECALCULO DA VINHETA ================= */
static void init_vinheta(void) {
    float cx = RW * 0.5f, cy = RH * 0.5f;
    float raio = RH * 0.48f;
    for (int y = 0; y < RH; y++) {
        for (int x = 0; x < RW; x++) {
            float dx = x - cx, dy = y - cy;
            float d = sqrtf(dx * dx + (dy * dy) / 0.92f);
            if (d > raio) vinheta_lut[y * RW + x] = 0;
            else if (d > raio * 0.86f) {
                float t = (d - raio * 0.86f) / (raio * 0.14f);
                vinheta_lut[y * RW + x] = (u8)((1.0f - t) * 255.0f);
            } else {
                vinheta_lut[y * RW + x] = 255;
            }
        }
    }
}

/* ================= TEXTURA PAREDE ================= */
static u32 cor_textura_parede(float luz, float dist, int noturna, int col_x, int linha_y, int tipo) {
    float base;
    if (tipo == 2) base = 0.52f;
    else if (tipo == 3) base = 0.38f;
    else if (tipo == 4) base = 0.65f;
    else base = 0.60f;

    float sujeira = (ruido(col_x * 2, linha_y * 2) - 0.5f) * 0.16f;
    float junta = ((col_x % 4 == 0) || (linha_y % 6 == 0)) ? -0.08f : 0.03f;

    /* Janelas amareladas na fachada externa */
    if (tipo == 2 && !noturna) {
        int jx = (col_x / 8) % 3;
        int jy = (linha_y - RH / 4) / 14;
        if (jx == 1 && jy >= 1 && jy <= 2 && col_x % 8 < 5) {
            float fl = 0.85f + 0.15f * sinf(col_x * 1.3f);
            return 0xFF000000 | ((int)(255 * fl) << 16) | ((int)(190 * fl) << 8) | (int)(90 * fl);
        }
    }

    if (tipo == 4) {
        int v = (int)(255 * base * luz);
        return 0xFF000000 | ((v * 60 / 100) << 16) | ((v * 42 / 100) << 8) | (v * 25 / 100);
    }

    if (tipo == 3) {
        float barra = ((col_x % 4) < 2) ? 0.7f : 0.25f;
        int v = (int)(255 * base * barra * luz);
        return 0xFF000000 | (v << 16) | (v << 8) | v;
    }

    float vert = 1.0f - (linha_y / (float)RH) * 0.28f;
    float val = (base + sujeira + junta) * vert * luz;

    float fog = dist / 16.0f;
    if (fog > 0.8f) fog = 0.8f;
    val = val * (1.0f - fog) + 0.06f * fog;
    if (val < 0) val = 0; if (val > 1) val = 1;

    int v = (int)(255 * val);
    if (noturna)
        return 0xFF000000 | ((v / 6) << 16) | (v << 8) | (v / 5);
    if (tipo == 2)
        return 0xFF000000 | ((v * 95 / 100) << 16) | ((v * 88 / 100) << 8) | (v * 78 / 100);
    return 0xFF000000 | ((v * 85 / 100) << 16) | ((v * 92 / 100) << 8) | (v * 98 / 100);
}

/* ================= UPSCALE RAPIDO ================= */
static void upscale_tela(u32 *tela, int W, int H) {
    /* 1280/320 = 4, 720/180 = 4 (usar shift quando multiplo de 4) */
    int dx_step = W / RW;
    int dy_step = H / RH;
    for (int y = 0; y < RH; y++) {
        u32 *src = &framebuf[y * RW];
        for (int dy = 0; dy < dy_step; dy++) {
            u32 *dst = tela + (y * dy_step + dy) * W;
            for (int x = 0; x < RW; x++) {
                u32 c = src[x];
                for (int dx = 0; dx < dx_step; dx++) dst[x * dx_step + dx] = c;
            }
        }
    }
}

/* ================= HUD ================= */
static void rect_buf(int x, int y, int w, int h, u32 cor) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > RW) w = RW - x;
    if (y + h > RH) h = RH - y;
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            framebuf[j * RW + i] = cor;
}

static void hud_bateria(float bateria) {
    int bw = 70, bh = 6, x = 6, y = 6;
    rect_buf(x - 1, y - 1, bw + 2, bh + 2, 0xFF202020);
    int p = (int)(bw * (bateria / 100.0f));
    rect_buf(x, y, p, bh, bateria > 25 ? 0xFFFFFFFF : 0xFF2020FF);
}

/* ================= VISÃO NOTURNA ULTRA-RAPIDA (LUT) ================= */
static void aplicar_visor_noturno(float tempo, float bateria) {
    int pisca = ((int)(tempo * 2.0f)) % 2;

    for (int y = 0; y < RH; y++) {
        u32 *linha = &framebuf[y * RW];
        for (int x = 0; x < RW; x++) {
            u8 mask = vinheta_lut[y * RW + x];
            u32 c = linha[x];
            int r = (c >> 16 & 0xFF);
            int g = (c >>  8 & 0xFF);
            int b = (c       & 0xFF);

            /* scanline a cada 2 linhas */
            if (y & 1) { r = r * 8 / 10; g = g * 9 / 10; b = b * 8 / 10; }

            /* mascara de vinheta */
            r = r * mask / 255;
            g = g * mask / 255;
            b = b * mask / 255;

            linha[x] = 0xFF000000 | (r << 16) | (g << 8) | b;
        }
    }

    /* HUD da camera em blocos pequenos */
    if (pisca == 0) rect_buf(8, 6, 5, 5, 0xFF2020FF);
    rect_buf(16, 7, 16, 3, 0xFF2020FF);
    rect_buf(38, 7, 22, 3, 0xFF2020FF);

    int bx = RW - 50, by = 6;
    rect_buf(bx - 1, by - 1, 33, 8, 0xFF505050);
    int pct = (int)(bateria / 100.0f * 30.0f);
    rect_buf(bx, by, pct, 6, 0xFFE0E0E0);

    rect_buf(bx + 4, by + 12, 12, 5, 0xFF909090);
    rect_buf(bx + 7, by + 14, 4, 2, 0xFF000000);

    /* marcador de foco central */
    int fx = RW / 2, fy = RH / 2;
    for (int i = 0; i < 10; i++) {
        rect_buf(fx - 12 + i, fy - 12, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 12 - i, fy - 12, 1, 1, 0xFFE0FFE0);
        rect_buf(fx - 12 + i, fy + 12, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 12 - i, fy + 12, 1, 1, 0xFFE0FFE0);
        rect_buf(fx - 12, fy - 12 + i, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 12, fy - 12 + i, 1, 1, 0xFFE0FFE0);
        rect_buf(fx - 12, fy + 12 - i, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 12, fy + 12 - i, 1, 1, 0xFFE0FFE0);
    }

    rect_buf(6, RH - 30, 15, 5, 0xFFB0B0B0);
    rect_buf(6, RH - 22, 22, 5, 0xFFB0B0B0);
    rect_buf(6, RH - 14, 15, 5, 0xFFB0B0B0);
}

/* ================= MAO + CAMERA (blocos 3D sombreados) ================= */
static void hud_camera_outlast(float balanco, int noturna, float cam_subida) {
    if (cam_subida <= 0.01f) return;

    int bx = RW - 115;
    int by = (int)(RH - 20 - cam_subida * 75) + (int)(balanco * 3);
    if (by > RH) return;

    u32 corpo   = noturna ? 0xFF1A331A : 0xFF1A1A1D;
    u32 corpo_l = noturna ? 0xFF2A4A2A : 0xFF2C2C30;
    u32 lcd     = noturna ? 0xFF88FF88 : 0xFFE6E6E6;
    u32 borda   = noturna ? 0xFF336633 : 0xFF101012;
    u32 pele    = noturna ? 0xFF99EE99 : 0xFFB88E6E;
    u32 pele_es = noturna ? 0xFF66BB66 : 0xFF7A5A40;
    u32 manga   = noturna ? 0xFF224422 : 0xFF1E1E24;

    /* braco/manga */
    rect_buf(bx + 35, by + 50, 50, RH, manga);
    rect_buf(bx + 25, by + 55, 15, RH, 0xFF101014);
    /* corpo camera */
    rect_buf(bx, by + 15, 80, 48, corpo);
    rect_buf(bx, by + 15, 80, 5, corpo_l);
    rect_buf(bx, by + 60, 80, 3, borda);
    /* visor */
    rect_buf(bx + 22, by + 1, 35, 16, corpo_l);
    rect_buf(bx + 28, by + 5, 23, 9, 0xFF08080A);
    rect_buf(bx + 31, by + 7, 8, 5, 0xFF8899AA);
    /* LCD */
    rect_buf(bx + 7, by + 23, 43, 29, borda);
    rect_buf(bx + 8, by + 24, 41, 27, lcd);
    rect_buf(bx + 10, by + 27, 15, 2, noturna ? 0xFF44AA44 : 0xFF999999);
    rect_buf(bx + 10, by + 31, 25, 2, noturna ? 0xFF44AA44 : 0xFF999999);
    /* d-pad */
    rect_buf(bx + 57, by + 29, 16, 16, corpo_l);
    rect_buf(bx + 61, by + 33, 8, 8, borda);
    /* mao direita + polegar */
    rect_buf(bx + 70, by + 22, 25, 55, pele);
    rect_buf(bx + 85, by + 30, 12, 45, pele_es);
    rect_buf(bx + 59, by + 34, 15, 20, pele);
    rect_buf(bx + 65, by + 36, 6, 4, noturna ? 0xFFCCFFCC : 0xFFEED0B0);
}

/* ================= MAIN ================= */
int main(void) {
    gcmContextData *ctx;
    videoState estado;
    videoResolution res;
    videoConfiguration cfg = {0};
    u32 *tela[2], offset;

    void *host = memalign(1024*1024, HOST_SIZE);
    ctx = rsxInit(CB_SIZE, HOST_SIZE, host);

    videoGetState(0, 0, &estado);
    videoGetResolution(estado.displayMode.resolution, &res);
    int W = res.width, H = res.height;

    cfg.resolution = estado.displayMode.resolution;
    cfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    cfg.aspect = estado.displayMode.aspect;
    cfg.pitch = W * 4;
    videoConfigure(0, &cfg, NULL, 0);
    gcmSetFlipMode(GCM_FLIP_VSYNC);

    for (int i = 0; i < 2; i++) {
        tela[i] = (u32*)rsxMemalign(64, W * H * 4);
        rsxAddressToOffset(tela[i], &offset);
        gcmSetDisplayBuffer(i, offset, W * 4, W, H);
    }

    /* Pre-calculos pesados uma unica vez */
    init_ceu();
    init_vinheta();

    padInfo info;
    padData dados;
    ioPadInit(7);

    float px = 8.5f, py = 16.2f, ang = -1.57f;
    float pitch = 0.0f;
    int correr = 0;
    int noturna = 0, triAntes = 0, atual = 0;
    int xAntes = 0;

    float bateria = 100.0f;
    float walkTime = 0.0f;
    float balanco = 0.0f;
    float tempo = 0.0f;

    int cam_ativa = 0;
    float cam_subida = 0.0f;

    int parkour_estado = 0;
    float parkour_t = 0.0f;
    int perto_cerca = 0;

    gcmResetFlipStatus();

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

        ang -= rx * 0.06f;
        pitch += ry * 0.04f;
        if (pitch > 0.6f) pitch = 0.6f;
        if (pitch < -0.6f) pitch = -0.6f;

        if (dados.BTN_LEFT)  ang -= 0.04f;
        if (dados.BTN_RIGHT) ang += 0.04f;

        {
            float fx = px + cosf(ang) * 0.7f;
            float fy = py + sinf(ang) * 0.7f;
            perto_cerca = (cell_at(fx, fy) == 3);
        }

        float altura_parkour = 0.0f;
        if (parkour_estado == 1) {
            parkour_t += 0.025f;
            altura_parkour = sinf(parkour_t * 1.57f) * 1.2f;
            if (parkour_t > 0.5f && parkour_t < 0.55f) {
                float alvo_y = py - 1.4f;
                if (!parede(px, alvo_y)) py = alvo_y;
            }
            if (parkour_t >= 1.0f) {
                parkour_estado = 0;
                parkour_t = 0.0f;
            }
        }

        if (parkour_estado == 0) {
            if (andar_frente > 1) andar_frente = 1;
            if (andar_frente < -1) andar_frente = -1;
            if (andar_lado > 1) andar_lado = 1;
            if (andar_lado < -1) andar_lado = -1;

            float vel = correr ? 0.085f : 0.045f;
            float passof = andar_frente * vel;
            float passol = andar_lado * vel;

            float dirX = cosf(ang), dirY = sinf(ang);
            float perpX = -dirY, perpY = dirX;

            float nx = px + dirX * passof + perpX * passol;
            float ny = py + dirY * passof + perpY * passol;
            if (!parede(nx, py)) px = nx;
            if (!parede(px, ny)) py = ny;

            if ((passof != 0 || passol != 0) && cam_ativa) walkTime += 0.25f;
        }
        balanco = sinf(walkTime);

        if (cam_ativa) {
            cam_subida += 0.08f;
            if (cam_subida > 1.0f) cam_subida = 1.0f;
        } else {
            cam_subida -= 0.08f;
            if (cam_subida < 0.0f) cam_subida = 0.0f;
        }

        if (noturna && cam_ativa) {
            bateria -= 0.05f;
            if (bateria <= 0) { bateria = 0; noturna = 0; }
        } else {
            if (bateria < 100.0f) bateria += 0.01f;
        }
        if (!cam_ativa) noturna = 0;

        tempo += 1.0f / 60.0f;

        int horizonte = (int)(RH / 2 + pitch * RH * 0.5f + altura_parkour * 20.0f);
        if (horizonte < 0) horizonte = 0;
        if (horizonte > RH) horizonte = RH;

        /* 1) Copia o ceu pre-calculado usando memcpy por linha (rapido) */
        int linhas_ceu = horizonte;
        if (linhas_ceu > RH) linhas_ceu = RH;
        memcpy(framebuf, ceu_buf, linhas_ceu * RW * sizeof(u32));

        /* 2) Raycaster com passo adaptativo (0.04 = metade das iteracoes) */
        for (int x = 0; x < RW; x++) {
            float a = ang + ((float)x / RW - 0.5f) * 1.05f;
            float cx = cosf(a), cy = sinf(a), d = 0.04f;
            int tipo = 1;
            while (d < 16.0f) {
                float wx = px + cx * d;
                float wy = py + cy * d;
                if (parede(wx, wy)) { tipo = cell_at(wx, wy); break; }
                d += 0.04f;
            }
            d *= cosf(a - ang);
            int alt = (int)(RH / (d + 0.01f));
            if (alt > RH * 2) alt = RH * 2;
            if (parkour_estado != 0 && tipo == 3) alt /= 2;
            topo[x] = horizonte - alt / 2;
            dist_col[x] = d;
            hit_tipo[x] = tipo;
        }

        /* 3) Desenha paredes e chao (loop unico por pixel) */
        for (int y = linhas_ceu; y < RH; y++) {
            u32 *linha = &framebuf[y * RW];
            for (int x = 0; x < RW; x++) {
                int t = topo[x];
                int b = horizonte + (horizonte - t);
                if (y < t) {
                    /* mantem ceu se o horizonte estava mais baixo */
                    linha[x] = ceu_buf[y * RW + x];
                } else if (y < b) {
                    float dist_luz = 1.0f - (float)(y - t) / (float)(b - t + 1) * 0.35f;
                    linha[x] = cor_textura_parede(dist_luz, dist_col[x], noturna, x, y, hit_tipo[x]);
                } else {
                    float prof = (float)(y - horizonte) / (float)(RH - horizonte + 1);
                    float luz_chao = 1.0f - prof * 0.65f;
                    int v = (int)(180 * luz_chao);
                    if (noturna)
                        linha[x] = 0xFF000000 | ((v / 6) << 16) | (v << 8) | (v / 5);
                    else
                        linha[x] = 0xFF000000 | ((v * 90 / 100) << 16) | ((v * 85 / 100) << 8) | (v * 75 / 100);
                }
            }
        }

        if (noturna && cam_ativa) {
            aplicar_visor_noturno(tempo, bateria);
        }

        if (cam_ativa || cam_subida > 0.0f)
            hud_camera_outlast(balanco, noturna, cam_subida);

        if (!noturna) hud_bateria(bateria);

        if (perto_cerca && parkour_estado == 0) {
            int pisca = ((int)(tempo * 3.0f)) % 2;
            if (pisca) {
                rect_buf(RW/2 - 30, RH - 17, 60, 8, 0xFF101010);
                rect_buf(RW/2 - 28, RH - 15, 56, 4, 0xFF30FFFF);
            }
        }

        upscale_tela(tela[atual], W, H);

        gcmSetFlip(ctx, atual);
        rsxFlushBuffer(ctx);
        gcmSetWaitFlip(ctx);
        while (gcmGetFlipStatus() != 0) usleep(200);
        gcmResetFlipStatus();
        atual = !atual;
    }

    ioPadEnd();
    return 0;
}
