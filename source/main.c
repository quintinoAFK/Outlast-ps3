#include <malloc.h>
#include <math.h>
#include <unistd.h>
#include <ppu-types.h>
#include <sysutil/video.h>
#include <rsx/rsx.h>
#include <io/pad.h>

#define HOST_SIZE (32*1024*1024)
#define CB_SIZE   0x100000

/* Resolucao interna (mais leve para o PS3) */
#define RW 640
#define RH 360

/* Mapa do "asilo" 12x12 */
static const char *mapa[12] = {
    "111111111111",
    "100000100001",
    "101110101101",
    "101000000101",
    "101011110101",
    "100010000001",
    "111010111101",
    "100000100001",
    "101110101011",
    "101000001001",
    "100011100001",
    "111111111111"
};

static int parede(float x, float y) { return mapa[(int)y][(int)x] == '1'; }

static u32 cor_parede(float luz, int noturna) {
    int v = (int)(255 * luz);
    if (noturna) return ((v / 5) << 16) | (v << 8) | (v / 5);
    v /= 3;
    return (v << 16) | (v << 8) | v;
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

static void hud_bateria(float bateria) {
    int bw = 120, bh = 10, x = 12, y = 12;
    rect_buf(x - 2, y - 2, bw + 4, bh + 4, 0xFF202020);
    int p = (int)(bw * (bateria / 100.0f));
    rect_buf(x, y, p, bh, bateria > 25 ? 0xFFFFFFFF : 0xFF2020FF);
}

static void hud_camera(float balanco, int noturna) {
    int bx = RW - 200;
    int by = RH - 160 + (int)(balanco * 6);

    u32 corpo   = noturna ? 0xFF1A331A : 0xFF1C1C1E;
    u32 lcd     = noturna ? 0xFF88FF88 : 0xFFE0E0E0;
    u32 borda   = noturna ? 0xFF336633 : 0xFF2E2E34;
    u32 pele    = noturna ? 0xFF99EE99 : 0xFFB88E6E;
    u32 pele_es = noturna ? 0xFF66BB66 : 0xFF7A5A40;
    u32 manga   = noturna ? 0xFF224422 : 0xFF202028;

    rect_buf(bx + 50, by + 100, 100, RH - (by + 100), manga);
    rect_buf(bx, by + 30, 150, 100, corpo);
    rect_buf(bx, by + 30, 150, 8, borda);
    rect_buf(bx + 45, by + 5, 60, 30, borda);
    rect_buf(bx + 55, by + 10, 40, 20, 0xFF0A0A0C);
    rect_buf(bx + 15, by + 45, 80, 60, lcd);
    rect_buf(bx + 110, by + 55, 30, 30, borda);
    rect_buf(bx + 130, by + 40, 50, 110, pele);
    rect_buf(bx + 160, by + 60, 25, 90, pele_es);
    rect_buf(bx + 115, by + 55, 30, 40, pele);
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

    padInfo info;
    padData dados;
    ioPadInit(7);

    float px = 1.5f, py = 1.5f, ang = 0.0f;
    int cima = 0, baixo = 0, esq = 0, dir = 0, correr = 0;
    int noturna = 0, triAntes = 0, atual = 0;
    static int topo[RW];
    static u32 tom[RW];

    float bateria = 100.0f;
    float walkTime = 0.0f;
    float balanco = 0.0f;

    gcmResetFlipStatus();

    while (1) {
        ioPadGetInfo(&info);
        if (info.status[0]) {
            ioPadGetData(0, &dados);
            if (dados.len > 0) {
                if (dados.BTN_START) break;
                cima = dados.BTN_UP;    baixo = dados.BTN_DOWN;
                esq = dados.BTN_LEFT;   dir = dados.BTN_RIGHT;
                correr = dados.BTN_R1;
                if (dados.BTN_TRIANGLE && !triAntes) noturna = !noturna;
                triAntes = dados.BTN_TRIANGLE;
            }
        }

        if (noturna) {
            bateria -= 0.05f;
            if (bateria <= 0) { bateria = 0; noturna = 0; }
        } else {
            if (bateria < 100.0f) bateria += 0.01f;
        }

        if (esq) ang -= 0.04f;
        if (dir) ang += 0.04f;

        float passo = (cima - baixo) * (correr ? 0.08f : 0.04f);
        if (passo != 0.0f) walkTime += 0.25f;
        balanco = sinf(walkTime);

        float nx = px + cosf(ang) * passo;
        float ny = py + sinf(ang) * passo;
        if (!parede(nx, py)) px = nx;
        if (!parede(px, ny)) py = ny;

        for (int x = 0; x < RW; x++) {
            float a = ang + ((float)x / RW - 0.5f) * 1.05f;
            float cx = cosf(a), cy = sinf(a), d = 0.02f;
            while (d < 16.0f && !parede(px + cx * d, py + cy * d)) d += 0.02f;
            d *= cosf(a - ang);
            int alt = (int)(RH / (d + 0.01f));
            if (alt > RH) alt = RH;
            topo[x] = (RH - alt) / 2;
            float luz = 1.0f - d / (noturna ? 14.0f : 7.0f);
            tom[x] = cor_parede(luz > 0 ? luz : 0, noturna);
        }

        u32 teto = cor_parede(0.05f, noturna);
        u32 chao = cor_parede(0.15f, noturna);
        for (int y = 0; y < RH; y++) {
            u32 *linha = &framebuf[y * RW];
            for (int x = 0; x < RW; x++) {
                linha[x] = y < topo[x] ? teto : (y < RH - topo[x] ? tom[x] : chao);
            }
        }

        hud_camera(balanco, noturna);
        hud_bateria(bateria);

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
