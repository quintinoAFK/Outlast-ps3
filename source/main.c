#include <malloc.h>
#include <math.h>
#include <unistd.h>
#include <ppu-types.h>
#include <sysutil/video.h>
#include <rsx/rsx.h>
#include <io/pad.h>

#define HOST_SIZE (32*1024*1024)
#define CB_SIZE   0x100000

#define RW 640
#define RH 360

#define MAP_W 18
#define MAP_H 18

/* Mapa do Capítulo 1:
   '2' = muro alto / fachada externa
   '1' = parede interna (azulejo do asilo)
   '3' = portão trancado / cerca que da pra escalar (parkour)
   '4' = porta de entrada do asilo (abre ao chegar perto)
   '0' = chão livre */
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

static u32 framebuf[RW * RH];

static void rect_buf(int x, int y, int w, int h, u32 cor) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > RW) w = RW - x;
    if (y + h > RH) h = RH - y;
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            framebuf[j * RW + i] = cor;
}

typedef struct { float x, y; } P2;

static void tri_buf(P2 a, u32 ca, P2 b, u32 cb, P2 c, u32 cc) {
    int minx = (int)fminf(fminf(a.x, b.x), c.x);
    int maxx = (int)fmaxf(fmaxf(a.x, b.x), c.x);
    int miny = (int)fminf(fminf(a.y, b.y), c.y);
    int maxy = (int)fmaxf(fmaxf(a.y, b.y), c.y);
    if (minx < 0) minx = 0; if (miny < 0) miny = 0;
    if (maxx >= RW) maxx = RW - 1; if (maxy >= RH) maxy = RH - 1;
    float denom = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
    if (fabsf(denom) < 1e-5f) return;
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((b.y - c.y) * (px - c.x) + (c.x - b.x) * (py - c.y)) / denom;
            float w1 = ((c.y - a.y) * (px - c.x) + (a.x - c.x) * (py - c.y)) / denom;
            float w2 = 1.0f - w0 - w1;
            if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
                int r = (int)(((ca >> 16 & 0xFF) * w0) + ((cb >> 16 & 0xFF) * w1) + ((cc >> 16 & 0xFF) * w2));
                int g = (int)(((ca >>  8 & 0xFF) * w0) + ((cb >>  8 & 0xFF) * w1) + ((cc >>  8 & 0xFF) * w2));
                int bl= (int)(((ca       & 0xFF) * w0) + ((cb       & 0xFF) * w1) + ((cc       & 0xFF) * w2));
                framebuf[y * RW + x] = 0xFF000000 | (r << 16) | (g << 8) | bl;
            }
        }
    }
}

static void upscale_tela(u32 *tela, int W, int H) {
    for (int y = 0; y < H; y++) {
        int sy = (y * RH) / H;
        u32 *src = &framebuf[sy * RW];
        u32 *dst = tela + y * W;
        for (int x = 0; x < W; x++) {
            int sx = (x * RW) / W;
            dst[x] = src[sx];
        }
    }
}

static inline u32 hash2(int x, int y) {
    u32 h = (u32)(x * 374761393 + y * 668265263);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static inline float ruido(int x, int y) {
    return (float)(hash2(x, y) & 0xFFFF) / 65535.0f;
}

/* ================= CÉU DO OUTLAST (POR DO SOL + MONTANHAS) ================= */
static void desenha_ceu_outlast(int horizonte) {
    for (int y = 0; y < horizonte && y < RH; y++) {
        float t = (float)y / (float)(horizonte > 0 ? horizonte : 1);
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
            float n = ruido(x / 8, y / 2) * 0.35f + ruido(x / 3, y) * 0.15f;
            int rr = r - (int)(n * 90);
            int gg = g - (int)(n * 70);
            int bb = b - (int)(n * 40);
            if (rr < 0) rr = 0; if (gg < 0) gg = 0; if (bb < 0) bb = 0;
            framebuf[y * RW + x] = 0xFF000000 | (rr << 16) | (gg << 8) | bb;
        }
    }

    for (int x = 0; x < RW; x++) {
        float m1 = 0.22f + 0.08f * sinf(x * 0.015f) + 0.05f * sinf(x * 0.04f + 1.0f);
        float m2 = 0.30f + 0.06f * sinf(x * 0.025f + 2.0f);
        int y_m1 = horizonte - (int)(m1 * RH);
        int y_m2 = horizonte - (int)(m2 * RH);

        for (int y = y_m1; y < horizonte; y++) {
            if (y < 0 || y >= RH) continue;
            float n = ruido(x / 2, y / 2);
            int v = (int)(35 + n * 30);
            if (y < y_m1 + 12 && n > 0.45f) {
                framebuf[y * RW + x] = 0xFF606870;
            } else {
                framebuf[y * RW + x] = 0xFF000000 | (v << 16) | ((v + 4) << 8) | (v + 8);
            }
        }
        for (int y = y_m2; y < horizonte; y++) {
            if (y < 0 || y >= RH) continue;
            float n = ruido(x / 2 + 50, y / 2);
            int v = (int)(20 + n * 20);
            framebuf[y * RW + x] = 0xFF000000 | (v << 16) | (v << 8) | (v + 5);
        }
    }
}

/* ================= TEXTURA DAS PAREDES ================= */
static u32 cor_textura_parede(float luz, int noturna, int col_x, int linha_y, int tipo) {
    float base;
    if (tipo == 2) base = 0.52f;       /* pedra externa */
    else if (tipo == 3) base = 0.38f;  /* cerca/portao */
    else if (tipo == 4) base = 0.65f;  /* porta do asilo */
    else base = 0.60f;                 /* azulejo interno */

    float sujeira = (ruido(col_x * 3, linha_y * 3) - 0.5f) * 0.16f;

    int bloco_x = (col_x / 6) % 4;
    int bloco_y = (linha_y / 10) % 4;
    float junta = (bloco_x == 0 || bloco_y == 0) ? -0.08f : 0.03f;

    /* janelas amareladas na fachada externa (tipo 2) */
    if (tipo == 2 && !noturna) {
        int jx = (col_x / 12) % 4;
        int jy = (linha_y - RH / 4) / 28;
        if (jx == 1 && jy >= 1 && jy <= 2 && col_x % 12 < 8) {
            float flicker = 0.85f + 0.15f * sinf(col_x * 1.3f);
            int r = (int)(255 * flicker);
            int g = (int)(190 * flicker);
            int b = (int)(90 * flicker);
            return 0xFF000000 | (r << 16) | (g << 8) | b;
        }
    }

    /* porta 4: madeira escura com macaneta clara */
    if (tipo == 4) {
        float val = base * luz;
        int v = (int)(255 * val);
        return 0xFF000000 | ((v * 60 / 100) << 16) | ((v * 42 / 100) << 8) | (v * 25 / 100);
    }

    /* cerca/portao 3: barras verticais escuras */
    if (tipo == 3) {
        float barra = ((col_x % 8) < 3) ? 0.7f : 0.25f;
        float val = base * barra * luz;
        int v = (int)(255 * val);
        return 0xFF000000 | (v << 16) | (v << 8) | v;
    }

    float vert = 1.0f - (linha_y / (float)RH) * 0.28f;
    float val = (base + sujeira + junta) * vert * luz;
    if (val < 0) val = 0;
    if (val > 1) val = 1;

    int v = (int)(255 * val);
    if (noturna) {
        return 0xFF000000 | ((v / 6) << 16) | (v << 8) | (v / 5);
    } else if (tipo == 2) {
        return 0xFF000000 | ((v * 95 / 100) << 16) | ((v * 88 / 100) << 8) | (v * 78 / 100);
    } else {
        return 0xFF000000 | ((v * 85 / 100) << 16) | ((v * 92 / 100) << 8) | (v * 98 / 100);
    }
}

static u32 cor_chao(float luz, int noturna, int x, int y) {
    float n = ruido(x / 3, y / 3);
    float base = 0.14f + n * 0.08f;
    float val = base * luz;
    if (val > 1) val = 1;
    int v = (int)(255 * val);
    if (noturna) return 0xFF000000 | ((v/6) << 16) | (v << 8) | (v/5);
    return 0xFF000000 | ((v * 90 / 100) << 16) | ((v * 85 / 100) << 8) | (v * 75 / 100);
}

static void hud_bateria(float bateria) {
    int bw = 120, bh = 10, x = 12, y = 12;
    rect_buf(x - 2, y - 2, bw + 4, bh + 4, 0xFF202020);
    int p = (int)(bw * (bateria / 100.0f));
    rect_buf(x, y, p, bh, bateria > 25 ? 0xFFFFFFFF : 0xFF2020FF);
}

static void hud_aviso_parkour(int pisca) {
    /* barra inferior de aviso piscando quando perto da cerca */
    if (pisca) {
        rect_buf(RW/2 - 60, RH - 34, 120, 16, 0xFF101010);
        rect_buf(RW/2 - 56, RH - 30, 112, 8, 0xFF30FFFF); /* ciano indicando X */
    }
}

/* ================= VISÃO NOTURNA OUTLAST ================= */
static void efeito_visor_noturno(float tempo, float bateria) {
    float cx = RW * 0.5f;
    float cy = RH * 0.5f;
    float raio_visor = RH * 0.48f;

    for (int y = 0; y < RH; y++) {
        for (int x = 0; x < RW; x++) {
            float dx = x - cx;
            float dy = y - cy;
            float d = sqrtf(dx * dx + (dy * dy) / 0.92f);
            if (d > raio_visor) {
                framebuf[y * RW + x] = 0xFF000000;
            } else if (d > raio_visor * 0.86f) {
                float t = (d - raio_visor * 0.86f) / (raio_visor * 0.14f);
                u32 c = framebuf[y * RW + x];
                int r = (c >> 16 & 0xFF) * (1 - t);
                int g = (c >>  8 & 0xFF) * (1 - t);
                int b = (c       & 0xFF) * (1 - t);
                framebuf[y * RW + x] = 0xFF000000 | (r << 16) | (g << 8) | b;
            }
        }
    }

    int frame_shift = (int)(tempo * 60.0f);
    for (int y = 0; y < RH; y += 2) {
        for (int x = 0; x < RW; x++) {
            u32 c = framebuf[y * RW + x];
            int r = (c >> 16 & 0xFF) * 8 / 10;
            int g = (c >>  8 & 0xFF) * 9 / 10;
            int b = (c       & 0xFF) * 8 / 10;
            int g_noise = ((int)(ruido(x + frame_shift, y + frame_shift * 3) * 40.0f)) - 20;
            g += g_noise;
            if (g < 0) g = 0; if (g > 255) g = 255;
            framebuf[y * RW + x] = 0xFF000000 | (r << 16) | (g << 8) | b;
        }
    }

    for (int ang_i = 0; ang_i < 360; ang_i += 2) {
        float a = ang_i * 3.14159f / 180.0f;
        for (int e = 0; e < 8; e++) {
            float rr = raio_visor - 2 + e;
            int px = (int)(cx + cosf(a) * rr);
            int py = (int)(cy + sinf(a) * rr * 0.96f);
            if (px >= 0 && py >= 0 && px < RW && py < RH)
                framebuf[py * RW + px] = 0xFF080808;
        }
    }

    int pisca = ((int)(tempo * 2.0f)) % 2;
    if (pisca == 0) rect_buf(18, 14, 10, 10, 0xFF2020FF);
    rect_buf(32, 16, 32, 6, 0xFF2020FF);
    rect_buf(76, 16, 44, 6, 0xFF2020FF);

    int bx = RW - 100, by = 14;
    rect_buf(bx - 2, by - 2, 66, 16, 0xFF505050);
    int pct = (int)(bateria / 100.0f * 60.0f);
    rect_buf(bx, by, pct, 12, 0xFFE0E0E0);
    rect_buf(bx - 40, by + 3, 14, 6, 0xFF909090);
    rect_buf(bx - 24, by + 3, 6, 6, 0xFF909090);

    rect_buf(bx + 8, by + 22, 22, 10, 0xFF909090);
    rect_buf(bx + 14, by + 25, 8, 4, 0xFF000000);

    int fx = RW / 2, fy = RH / 2;
    for (int i = 0; i < 18; i++) {
        rect_buf(fx - 22 + i, fy - 22, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 22 - i, fy - 22, 1, 1, 0xFFE0FFE0);
        rect_buf(fx - 22 + i, fy + 22, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 22 - i, fy + 22, 1, 1, 0xFFE0FFE0);
        rect_buf(fx - 22, fy - 22 + i, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 22, fy - 22 + i, 1, 1, 0xFFE0FFE0);
        rect_buf(fx - 22, fy + 22 - i, 1, 1, 0xFFE0FFE0);
        rect_buf(fx + 22, fy + 22 - i, 1, 1, 0xFFE0FFE0);
    }

    rect_buf(14, RH - 60, 30, 10, 0xFFB0B0B0);
    rect_buf(14, RH - 44, 44, 10, 0xFFB0B0B0);
    rect_buf(14, RH - 28, 30, 10, 0xFFB0B0B0);
}

/* ================= MAO + CAMERA ================= */
static void hud_camera_outlast(float balanco, int noturna, float cam_subida) {
    if (cam_subida <= 0.01f) return;

    int bx = RW - 230;
    int by = (int)(RH - 40 - cam_subida * 150) + (int)(balanco * 6);
    if (by > RH) return;

    u32 corpo   = noturna ? 0xFF1A331A : 0xFF1A1A1D;
    u32 corpo_l = noturna ? 0xFF2A4A2A : 0xFF2C2C30;
    u32 lcd     = noturna ? 0xFF88FF88 : 0xFFE6E6E6;
    u32 borda   = noturna ? 0xFF336633 : 0xFF101012;
    u32 pele    = noturna ? 0xFF99EE99 : 0xFFB88E6E;
    u32 pele_l  = noturna ? 0xFFB8FFB8 : 0xFFD4B090;
    u32 pele_es = noturna ? 0xFF66BB66 : 0xFF7A5A40;
    u32 manga   = noturna ? 0xFF224422 : 0xFF1E1E24;

    P2 a1 = { (float)(bx + 70),  (float)(by + 100) };
    P2 a2 = { (float)(bx + 165), (float)(by + 100) };
    P2 a3 = { (float)(bx + 210), (float)RH };
    P2 a4 = { (float)(bx + 25),  (float)RH };
    tri_buf(a1, manga, a2, manga, a3, 0xFF101014);
    tri_buf(a1, manga, a3, 0xFF101014, a4, manga);

    rect_buf(bx, by + 30, 160, 95, corpo);
    rect_buf(bx, by + 30, 160, 10, corpo_l);
    rect_buf(bx, by + 120, 160, 5, borda);

    rect_buf(bx + 45, by + 2, 70, 32, corpo_l);
    rect_buf(bx + 57, by + 10, 46, 18, 0xFF08080A);
    rect_buf(bx + 63, by + 13, 16, 10, 0xFF8899AA);

    rect_buf(bx + 14, by + 46, 86, 58, borda);
    rect_buf(bx + 16, by + 48, 82, 54, lcd);
    rect_buf(bx + 20, by + 54, 30, 4, noturna ? 0xFF44AA44 : 0xFF999999);
    rect_buf(bx + 20, by + 62, 50, 4, noturna ? 0xFF44AA44 : 0xFF999999);

    rect_buf(bx + 115, by + 58, 32, 32, corpo_l);
    rect_buf(bx + 123, by + 66, 16, 16, borda);

    tri_buf((P2){bx+140, by+45}, pele, (P2){bx+185, by+35}, pele_l, (P2){bx+195, by+120}, pele_es);
    tri_buf((P2){bx+140, by+45}, pele, (P2){bx+195, by+120}, pele_es, (P2){bx+140, by+120}, pele_es);

    tri_buf((P2){bx+118, by+68}, pele_l, (P2){bx+146, by+64}, pele, (P2){bx+150, by+108}, pele_es);
    tri_buf((P2){bx+118, by+68}, pele_l, (P2){bx+150, by+108}, pele_es, (P2){bx+118, by+108}, pele);
    rect_buf(bx + 130, by + 72, 12, 8, noturna ? 0xFFCCFFCC : 0xFFEED0B0);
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

    padInfo info;
    padData dados;
    ioPadInit(7);

    /* Começa no pátio externo, olhando para o portão/cerca (mapa y=15) */
    float px = 8.5f, py = 16.2f, ang = -1.57f;
    float pitch = 0.0f;
    int correr = 0;
    int noturna = 0, triAntes = 0, atual = 0;
    int xAntes = 0, quadAntes = 0;
    static int topo[RW];
    static int hit_cell[RW];
    static int hit_tipo[RW];

    float bateria = 100.0f;
    float walkTime = 0.0f;
    float balanco = 0.0f;
    float tempo = 0.0f;

    int cam_ativa = 0;
    float cam_subida = 0.0f;

    /* Estado do parkour (salto/escalada da cerca) */
    int parkour_estado = 0; /* 0=normal, 1=subindo, 2=no alto, 3=descendo */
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

                /* X ou Cruz: inicia parkour se estiver perto da cerca (tipo 3) */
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

        if (andar_frente > 1) andar_frente = 1;
        if (andar_frente < -1) andar_frente = -1;
        if (andar_lado > 1) andar_lado = 1;
        if (andar_lado < -1) andar_lado = -1;

        /* Verifica se está perto da cerca/parkour */
        {
            float fx = px + cosf(ang) * 0.7f;
            float fy = py + sinf(ang) * 0.7f;
            perto_cerca = (cell_at(fx, fy) == 3);
        }

        /* Atualiza parkour (sem fisica pesada) */
        float altura_parkour = 0.0f;
        if (parkour_estado == 1) {
            parkour_t += 0.025f;
            altura_parkour = sinf(parkour_t * 1.57f) * 1.2f;
            /* avança para dentro ao chegar no meio do salto */
            if (parkour_t > 0.5f && parkour_t < 0.55f) {
                /* move para depois da cerca (eixo Y diminui) */
                float alvo_y = py - 1.4f;
                if (!parede(px, alvo_y)) py = alvo_y;
            }
            if (parkour_t >= 1.0f) {
                parkour_estado = 0;
                parkour_t = 0.0f;
            }
        }

        /* Movimento normal (bloqueado durante parkour) */
        if (parkour_estado == 0) {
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

        int horizonte = (int)(RH / 2 + pitch * RH * 0.5f + altura_parkour * 40.0f);
        if (horizonte < 0) horizonte = 0;
        if (horizonte > RH) horizonte = RH;

        desenha_ceu_outlast(horizonte);

        for (int x = 0; x < RW; x++) {
            float a = ang + ((float)x / RW - 0.5f) * 1.05f;
            float cx = cosf(a), cy = sinf(a), d = 0.02f;
            int cell_id = 0, tipo = 1;
            while (d < 16.0f) {
                float wx = px + cx * d;
                float wy = py + cy * d;
                if (parede(wx, wy)) {
                    cell_id = ((int)wx * 7 + (int)wy * 13) & 0xFF;
                    tipo = cell_at(wx, wy);
                    break;
                }
                d += 0.02f;
            }
            d *= cosf(a - ang);
            int alt = (int)(RH / (d + 0.01f));
            if (alt > RH * 2) alt = RH * 2;
            /* durante o parkour a parede da cerca fica mais baixa para dar sensacao de pulo */
            if (parkour_estado != 0 && tipo == 3) alt /= 2;
            topo[x] = horizonte - alt / 2;
            hit_cell[x] = cell_id;
            hit_tipo[x] = tipo;
        }

        for (int y = 0; y < RH; y++) {
            u32 *linha = &framebuf[y * RW];
            for (int x = 0; x < RW; x++) {
                int t = topo[x];
                int b = horizonte + (horizonte - t);
                if (y < t) {
                    /* ceu */
                } else if (y < b) {
                    float dist_luz = 1.0f - (float)(y - t) / (float)(b - t + 1) * 0.35f;
                    float luz_col = 1.0f - (fabsf((float)(b - t)) / (float)RH) * 0.2f;
                    linha[x] = cor_textura_parede(dist_luz * luz_col, noturna, x, y, hit_tipo[x]);
                } else {
                    float prof = (float)(y - horizonte) / (float)(RH - horizonte + 1);
                    float luz_chao = 1.0f - prof * 0.65f;
                    linha[x] = cor_chao(luz_chao, noturna, x, y);
                }
            }
        }

        if (noturna && cam_ativa) {
            efeito_visor_noturno(tempo, bateria);
        }

        if (cam_ativa || cam_subida > 0.0f)
            hud_camera_outlast(balanco, noturna, cam_subida);

        if (!noturna) hud_bateria(bateria);

        /* Aviso de parkour quando perto da cerca */
        if (perto_cerca && parkour_estado == 0) {
            int pisca = ((int)(tempo * 3.0f)) % 2;
            hud_aviso_parkour(pisca);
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
