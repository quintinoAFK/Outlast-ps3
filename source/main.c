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

/* Resolucao interna 320x180 com upscale 4x = 1280x720 (60 FPS no PS3) */
#define RW 320
#define RH 180

#define MAP_W 20
#define MAP_H 20

/* Mapa do Capítulo 1 (Mount Massive):
   '0' = patio externo (terra/grama)
   '1' = azulejo interno do asilo
   '2' = fachada do hospital (pedra com janelas)
   '3' = cerca/portao (parkour com X)
   '4' = porta de entrada
   '5' = torres altas do castelo/hospital
   '6' = muro lateral do patio */
static const char *mapa[MAP_H] = {
    "66666666666666666666",
    "60000000000000000006",
    "60000000000000000006",
    "60000000000000000006",
    "60000002222222220006",
    "60000002555555250006",
    "60000002555555250006",
    "60000002555555250006",
    "60000002222222220006",
    "60000000000000000006",
    "60000000000000000006",
    "60000001111111100006",
    "60000001000000100006",
    "60000001000000100006",
    "60000001004400100006",
    "60000001111111100006",
    "60000000000000000006",
    "60000000003300000006",
    "60000000000000000006",
    "66666666666666666666"
};

static int cell_at(float x, float y) {
    int cx = (int)x, cy = (int)y;
    if (cx < 0 || cy < 0 || cx >= MAP_W || cy >= MAP_H) return 6;
    return mapa[cy][cx] - '0';
}

static int parede(float x, float y) {
    int c = cell_at(x, y);
    return (c >= 1 && c <= 6);
}

/* Buffers */
static u32 framebuf[RW * RH];
static u32 ceu_buf[RW * RH];
static u8  vinheta_lut[RW * RH];

static int topo[RW];
static float dist_col[RW];
static float tex_u[RW];
static int hit_tipo[RW];
static int hit_side[RW];

/* Hash e ruido */
static inline u32 hash2(int x, int y) {
    u32 h = (u32)(x * 374761393 + y * 668265263);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static inline float ruido(int x, int y) {
    return (float)(hash2(x, y) & 0xFFFF) / 65535.0f;
}

/* ================= TEXTURAS 64x64 ================= */
#define TS 64
static u32 tex_azulejo[TS * TS];
static u32 tex_pedra[TS * TS];
static u32 tex_cerca[TS * TS];
static u32 tex_porta[TS * TS];
static u32 tex_chao[TS * TS];
static u32 tex_torre[TS * TS];
static u32 tex_muro[TS * TS];

static void init_texturas(void) {
    for (int y = 0; y < TS; y++) {
        for (int x = 0; x < TS; x++) {
            float n = ruido(x, y);

            /* 1: Azulejo fosco do asilo */
            {
                int rej = (x % 16 == 0 || y % 16 == 0);
                int v = rej ? 32 : (int)(90 + n * 30);
                tex_azulejo[y * TS + x] = 0xFF000000 | ((v * 82 / 100) << 16) | ((v * 92 / 100) << 8) | v;
            }

            /* 2: Fachada de pedra do hospital com janelas iluminadas */
            {
                int rej = (x % 8 == 0 || y % 8 == 0);
                int v = rej ? 25 : (int)(62 + n * 22);
                u32 cor = 0xFF000000 | ((v * 102 / 100) << 16) | ((v * 88 / 100) << 8) | (v * 70 / 100);

                /* Janela amarela quente */
                if (x >= 18 && x <= 46 && y >= 10 && y <= 38) {
                    float fl = 0.85f + 0.15f * sinf(x * 1.5f + y);
                    int wr = (int)(255 * fl);
                    int wg = (int)(185 * fl);
                    int wb = (int)(75 * fl);
                    if (x == 32 || y == 24) { wr /= 3; wg /= 3; wb /= 3; }
                    cor = 0xFF000000 | (wr << 16) | (wg << 8) | wb;
                }
                tex_pedra[y * TS + x] = cor;
            }

            /* 3: Cerca de ferro preta */
            {
                int barra = (x % 8) < 3;
                int v = barra ? (int)(68 + n * 25) : 10;
                tex_cerca[y * TS + x] = 0xFF000000 | (v << 16) | (v << 8) | v;
            }

            /* 4: Porta de madeira escura com macaneta */
            {
                int v = (int)(50 + n * 18);
                u32 cor = 0xFF000000 | ((v * 65 / 100) << 16) | ((v * 42 / 100) << 8) | (v * 22 / 100);
                if (x % 14 < 2) cor = 0xFF181008;
                if (x >= 48 && x <= 54 && y >= 28 && y <= 34) cor = 0xFFC0B080;
                tex_porta[y * TS + x] = cor;
            }

            /* 5: Torres de pedra do castelo (com janelas no topo) */
            {
                int rej = (x % 10 == 0 || y % 10 == 0);
                int v = rej ? 22 : (int)(50 + n * 20);
                u32 cor = 0xFF000000 | ((v * 90 / 100) << 16) | ((v * 82 / 100) << 8) | (v * 70 / 100);
                if (x >= 22 && x <= 42 && y >= 14 && y <= 30) {
                    cor = 0xFFFFC060;
                }
                tex_torre[y * TS + x] = cor;
            }

            /* 6: Muro do pátio (pedra escura) */
            {
                int rej = (x % 8 == 0 || y % 8 == 0);
                int v = rej ? 20 : (int)(48 + n * 20);
                tex_muro[y * TS + x] = 0xFF000000 | ((v * 95 / 100) << 16) | ((v * 90 / 100) << 8) | (v * 82 / 100);
            }

            /* Chao: terra/grama escura com pedras */
            {
                int v = (int)(24 + n * 18);
                u32 cor = 0xFF000000 | ((v * 78 / 100) << 16) | ((v * 90 / 100) << 8) | (v * 62 / 100);
                if (ruido(x / 2, y / 2) > 0.80f) cor = 0xFF1C140C;
                tex_chao[y * TS + x] = cor;
            }
        }
    }
}

/* ================= CEU + MONTANHAS ================= */
static void init_ceu(void) {
    int horizonte = RH / 2;
    for (int y = 0; y < horizonte; y++) {
        float t = (float)y / (float)horizonte;
        int r, g, b;
        if (t < 0.45f) {
            float k = t / 0.45f;
            r = (int)(45 + k * 100);
            g = (int)(50 + k * 60);
            b = (int)(72 - k * 35);
        } else {
            float k = (t - 0.45f) / 0.55f;
            r = (int)(155 + k * 70);
            g = (int)(115 + k * 40);
            b = (int)(35 + k * 15);
        }
        for (int x = 0; x < RW; x++) {
            float n = ruido(x / 4, y) * 0.35f + ruido(x, y / 2) * 0.15f;
            int rr = r - (int)(n * 80);
            int gg = g - (int)(n * 60);
            int bb = b - (int)(n * 35);
            if (rr < 0) rr = 0; if (gg < 0) gg = 0; if (bb < 0) bb = 0;
            ceu_buf[y * RW + x] = 0xFF000000 | (rr << 16) | (gg << 8) | bb;
        }
    }

    for (int x = 0; x < RW; x++) {
        float m1 = 0.16f + 0.06f * sinf(x * 0.03f) + 0.04f * sinf(x * 0.08f + 1.0f);
        float m2 = 0.24f + 0.05f * sinf(x * 0.05f + 2.0f);
        int y_m1 = horizonte - (int)(m1 * RH);
        int y_m2 = horizonte - (int)(m2 * RH);

        for (int y = y_m1; y < horizonte; y++) {
            if (y < 0) continue;
            float n = ruido(x / 2, y / 2);
            int v = (int)(30 + n * 25);
            if (y < y_m1 + 6 && n > 0.45f) ceu_buf[y * RW + x] = 0xFF606870;
            else ceu_buf[y * RW + x] = 0xFF000000 | (v << 16) | ((v + 4) << 8) | (v + 8);
        }
        for (int y = y_m2; y < horizonte; y++) {
            if (y < 0) continue;
            float n = ruido(x / 2 + 50, y / 2);
            int v = (int)(18 + n * 18);
            ceu_buf[y * RW + x] = 0xFF000000 | (v << 16) | (v << 8) | (v + 5);
        }
    }
}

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

static void upscale_tela(u32 *tela, int W, int H) {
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
            if (y & 1) { r = r * 8 / 10; g = g * 9 / 10; b = b * 8 / 10; }
            r = r * mask / 255;
            g = g * mask / 255;
            b = b * mask / 255;
            linha[x] = 0xFF000000 | (r << 16) | (g << 8) | b;
        }
    }
    if (pisca == 0) rect_buf(8, 6, 5, 5, 0xFF2020FF);
    rect_buf(16, 7, 16, 3, 0xFF2020FF);
    rect_buf(38, 7, 22, 3, 0xFF2020FF);
    int bx = RW - 50, by = 6;
    rect_buf(bx - 1, by - 1, 33, 8, 0xFF505050);
    int pct = (int)(bateria / 100.0f * 30.0f);
    rect_buf(bx, by, pct, 6, 0xFFE0E0E0);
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
    u32 pele_l  = noturna ? 0xFFB8FFB8 : 0xFFD4B090;
    u32 pele_es = noturna ? 0xFF66BB66 : 0xFF7A5A40;
    u32 manga   = noturna ? 0xFF224422 : 0xFF1E1E24;

    tri_buf((P2){bx+35, by+50}, manga, (P2){bx+85, by+50}, manga, (P2){bx+105, RH}, 0xFF101014);
    tri_buf((P2){bx+35, by+50}, manga, (P2){bx+105, RH}, 0xFF101014, (P2){bx+15, RH}, manga);

    tri_buf((P2){bx, by+15}, corpo_l, (P2){bx+80, by+15}, corpo, (P2){bx+80, by+60}, borda);
    tri_buf((P2){bx, by+15}, corpo_l, (P2){bx+80, by+60}, borda, (P2){bx, by+60}, corpo);

    rect_buf(bx + 22, by + 1, 35, 16, corpo_l);
    rect_buf(bx + 28, by + 5, 23, 9, 0xFF08080A);
    rect_buf(bx + 31, by + 7, 8, 5, 0xFF8899AA);

    rect_buf(bx + 7, by + 23, 43, 29, borda);
    rect_buf(bx + 8, by + 24, 41, 27, lcd);
    rect_buf(bx + 10, by + 27, 15, 2, noturna ? 0xFF44AA44 : 0xFF999999);
    rect_buf(bx + 10, by + 31, 25, 2, noturna ? 0xFF44AA44 : 0xFF999999);

    rect_buf(bx + 57, by + 29, 16, 16, corpo_l);
    rect_buf(bx + 61, by + 33, 8, 8, borda);

    tri_buf((P2){bx+70, by+22}, pele, (P2){bx+95, by+18}, pele_l, (P2){bx+100, by+70}, pele_es);
    tri_buf((P2){bx+70, by+22}, pele, (P2){bx+100, by+70}, pele_es, (P2){bx+70, by+70}, pele_es);

    tri_buf((P2){bx+59, by+34}, pele_l, (P2){bx+74, by+32}, pele, (P2){bx+76, by+54}, pele_es);
    tri_buf((P2){bx+59, by+34}, pele_l, (P2){bx+76, by+54}, pele_es, (P2){bx+59, by+54}, pele);
    rect_buf(bx + 65, by + 36, 6, 4, noturna ? 0xFFCCFFCC : 0xFFEED0B0);
}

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

    init_texturas();
    init_ceu();
    init_vinheta();

    padInfo info;
    padData dados;
    ioPadInit(7);

    /* Comeca no patio externo olhando para o castelo/hospital */
    float px = 9.5f, py = 15.0f, ang = -1.57f;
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
        if (horizonte < 1) horizonte = 1;
        if (horizonte > RH - 1) horizonte = RH - 1;

        int linhas_ceu = horizonte;
        if (linhas_ceu > RH) linhas_ceu = RH;
        memcpy(framebuf, ceu_buf, linhas_ceu * RW * sizeof(u32));

        /* Raycaster com textura e perspectiva 3D */
        for (int x = 0; x < RW; x++) {
            float a = ang + ((float)x / RW - 0.5f) * 1.05f;
            float cx = cosf(a), cy = sinf(a), d = 0.04f;
            int tipo = 1;
            float lado = 0.0f;
            while (d < 20.0f) {
                float wx = px + cx * d;
                float wy = py + cy * d;
                if (parede(wx, wy)) {
                    tipo = cell_at(wx, wy);
                    lado = fabsf(wx - floorf(wx)) < fabsf(wy - floorf(wy)) ? wx : wy;
                    break;
                }
                d += 0.04f;
            }
            float perp = d * cosf(a - ang);
            if (perp < 0.05f) perp = 0.05f;

            int alt = (int)(RH / (perp + 0.01f));
            if (alt > RH) alt = RH;
            if (parkour_estado != 0 && tipo == 3) alt /= 2;

            topo[x] = horizonte - alt / 2;
            dist_col[x] = perp;
            hit_tipo[x] = tipo;
            tex_u[x] = (lado - floorf(lado));
        }

        /* Desenha paredes e chão */
        for (int y = 0; y < RH; y++) {
            u32 *linha = &framebuf[y * RW];
            for (int x = 0; x < RW; x++) {
                int t = topo[x];
                int b = horizonte + (horizonte - t);

                if (y < t) {
                    /* céu já copiado */
                    if (y >= linhas_ceu) linha[x] = ceu_buf[y * RW + x];
                } else if (y < b) {
                    int tipo = hit_tipo[x];
                    const u32 *tex = tex_azulejo;
                    if (tipo == 2) tex = tex_pedra;
                    else if (tipo == 3) tex = tex_cerca;
                    else if (tipo == 4) tex = tex_porta;
                    else if (tipo == 5) tex = tex_torre;
                    else if (tipo == 6) tex = tex_muro;

                    int ty = (int)(((float)(y - t) / (float)(b - t + 1)) * TS);
                    int tx = (int)(tex_u[x] * TS);
                    u32 c = tex[(ty & (TS - 1)) * TS + (tx & (TS - 1))];

                    float luz = 1.0f / (1.0f + dist_col[x] * dist_col[x] * 0.06f);
                    if (noturna) luz = 1.15f;

                    int r = (int)((c >> 16 & 0xFF) * luz);
                    int g = (int)((c >>  8 & 0xFF) * luz);
                    int bl= (int)((c       & 0xFF) * luz);
                    if (r > 255) r = 255; if (g > 255) g = 255; if (bl > 255) bl = 255;

                    if (noturna)
                        linha[x] = 0xFF000000 | ((g / 5) << 16) | (g << 8) | (g / 5);
                    else
                        linha[x] = 0xFF000000 | (r << 16) | (g << 8) | bl;
                } else {
                    /* Chão 3D em perspectiva real (floorcasting) */
                    float dy = (float)(y - horizonte) + 1.0f;
                    float dist_chao = ((float)RH * 0.5f) / dy;
                    if (dist_chao > 20.0f) dist_chao = 20.0f;

                    /* Direção do raio central desta coluna */
                    float ra = ang + ((float)x / RW - 0.5f) * 1.05f;
                    float fx = px + cosf(ra) * dist_chao;
                    float fy = py + sinf(ra) * dist_chao;

                    int tx = (int)(fx * 16.0f) & (TS - 1);
                    int ty = (int)(fy * 16.0f) & (TS - 1);
                    u32 c = tex_chao[ty * TS + tx];

                    float luz = 1.0f / (1.0f + dist_chao * dist_chao * 0.04f);
                    if (noturna) luz = 1.0f;

                    int r = (int)((c >> 16 & 0xFF) * luz);
                    int g = (int)((c >>  8 & 0xFF) * luz);
                    int bl= (int)((c       & 0xFF) * luz);
                    if (r < 4) r = 4; if (g < 4) g = 4; if (bl < 4) bl = 4;
                    if (r > 255) r = 255; if (g > 255) g = 255; if (bl > 255) bl = 255;

                    if (noturna)
                        linha[x] = 0xFF000000 | ((g / 5) << 16) | (g << 8) | (g / 5);
                    else
                        linha[x] = 0xFF000000 | (r << 16) | (g << 8) | bl;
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
