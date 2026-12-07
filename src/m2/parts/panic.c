/*
 * PANIC (PANICEND.EXE / SHUTDOWN.C)
 *
 * 原作 reference/SecondReality/PANIC/SHUTDOWN.C:57-137 (C++ 版
 * Parts/PANIC/SHUTDOWN.cpp:55-140 も同じ処理) を、70Hz のフレーム番号 F
 * ごとの画面として再現する。F は 1 VBL あたり 70/50 = 1.4 進める
 * (vblank_frames の差分 x 7 / 5)。画面は F だけで決まるので、描画が
 * 遅れて F が飛んでも結果は原作のそのフレームと同じ。
 *
 * 原作のフレーム (waitb ごと。CRTC 開始位置は waitb で取り込み、
 * パレットと VRAM は waitb の直後に書くのでそのフレーム全体に効く):
 *   F 0     :63-82  ダブルスキャン、開始 100*160 (waitb#1 の前に設定)。
 *                   表示行 r = 160 バイト行 100+r。行 150..249 に縦 1/4 の
 *                   写し (y*4 行目) → r 50..149 に元の行 (r-50)*4。
 *                   パレット fadepals[3]、色 0 = 白 (63,63,63): 背景が白。
 *   F 1,2   :83-90  開始 0、行の幅 320 バイト (0xA0)、fadepals[20] (色 0
 *                   は黒に戻る)。表示行 r = 160 バイト行 2r → r 75..124 に
 *                   元の行 (r-75)*8 (縦 1/8)。
 *   F 3..13 :91-102 a = 32,26,..,3 (a*5/6)。fadepals[63-a]。行
 *                   100-a/2 .. 100-a/2+a-1 に元の行 400*b/a (b=0..a-1)、
 *                   その外の 100±(a/2..a) を黒。前のフレームの絵は
 *                   この範囲の中に収まるので、外は黒。
 *                   a=3 の後すぐ :104-105 で行 99 と 101 を黒にするので、
 *                   F 13 は行 100 (元の行 133) だけ。
 *   F 14..60 :116-127 x = 20,23,..,158: 行 100 の x..x+3 と 317-x..320-x
 *                   を色 0 に。x 0..19 と 301..319 は残る。
 *   F 60    :129    最後の消しの直後に (160,100) を色 1。
 *   F 61..120 :130-135 色 1 = cos(a/120*6π)*31+32 (a = F-61)。
 *   F 121..190 :136 sleep(1) (70 フレーム)、画面はそのまま。
 *
 * 原作の画面は 400 ライン (表示行 200 x 2)。Amiga の 256 行へは
 * 表示行 r = y*200/256 で写す (r 100 = y 128..129)。絵 (前のパートの
 * 最後の画面、320x256 = 元の 400 行) の元の行 L は kuva の行 L*256/400。
 */
#include "scenes.h"
#include "../framework/video.h"
#include "../framework/vblank.h"
#include "../framework/c2p.h"
#include <string.h>

#define TW 320
#define TH 256

#define F_LINE   13            /* 行 100 だけになる (a=3 の後) */
#define F_ERASE  14            /* x=20 の消し */
#define F_DOT    60            /* x=158 の消し + 点 */
#define F_PULSE  61            /* 点の明滅 a=0 */
#define F_END    191           /* sleep(1) の終わり (121 + 70) */

extern const u8 *g_prev_frame;
extern const u8 *g_prev_pal;

static u8 kuva[TW * TH];
static u8 base[768];
static u8 fadepals[64][768];
static u8 ppal[768];

static int frame70;            /* 原作の 70Hz フレーム番号 F */
static int acc70;
static u32 last_vbl;
static int started;

/* 画面転送 (c2p) は絵のある行の変化だけ (2026-11-15 ユーザー指示)。
 * chunky のうち 0 でない可能性がある行を pc_y0..pc_y1-1 で持つ。 */
static c2p_track pn_trk;
static int pc_y0, pc_y1;

static void pn_rows(u8 *chunky, int y0, int y1) {
    for (int y = pc_y0; y < pc_y1; y++)
        if (y < y0 || y >= y1)
            memset(chunky + (u32)y * TW, 0, TW);
    c2p_track_add(&pn_trk, pc_y0, pc_y1, 0, TW);
    c2p_track_add(&pn_trk, y0, y1, 0, TW);
    pc_y0 = y0;
    pc_y1 = y1;
}

/* 潰しの段 (SHUTDOWN.C:91  a=32; a>2; a=a*5/6) */
static const u8 squash_a[11] = { 32, 26, 21, 17, 14, 11, 9, 7, 5, 4, 3 };

/* 点の明滅 (SHUTDOWN.C:133  b = (int)(cos(a/120.0*3*2*π)*31.0+32)、
 * 6bit。int への変換は切り捨て。Python で同じ式から計算した値) */
static const u8 dot_pulse[60] = {
    63, 62, 61, 59, 57, 53, 50, 46, 41, 36, 32, 27,
    22, 17, 13, 10,  6,  4,  2,  1,  1,  1,  2,  4,
     6, 10, 13, 17, 22, 27, 31, 36, 41, 46, 50, 53,
    57, 59, 61, 62, 63, 62, 61, 59, 57, 53, 50, 46,
    41, 36, 32, 27, 22, 17, 13, 10,  6,  4,  2,  1,
};

/* 表示行 r (0..199) に、元の 400 行の絵の何行目を出すか。-1 は黒。 */
static int src_line(int f, int r) {
    if (f == 0)
        return (r >= 50 && r < 150) ? (r - 50) * 4 : -1;
    if (f <= 2)
        return (r >= 75 && r < 125) ? (r - 75) * 8 : -1;
    if (f < F_LINE) {
        int a = squash_a[f - 3];
        int b = r - 100 + a / 2;
        return (b >= 0 && b < a) ? 400 * b / a : -1;
    }
    return r == 100 ? 400 * 1 / 3 : -1;   /* a=3, b=1 */
}

static void set_pal(int f) {
    if (f == 0) {
        memcpy(ppal, fadepals[3], 768);
        ppal[0] = ppal[1] = ppal[2] = 255;   /* :81 色 0 = (63,63,63) */
    } else if (f <= 2) {
        memcpy(ppal, fadepals[20], 768);
    } else if (f < F_LINE) {
        memcpy(ppal, fadepals[63 - squash_a[f - 3]], 768);
    } else {
        memcpy(ppal, fadepals[60], 768);     /* a=3 のまま */
        if (f >= F_PULSE) {
            int a = f - F_PULSE;
            if (a > 59)
                a = 59;                      /* sleep(1) は最後の値のまま */
            u8 v = (u8)(dot_pulse[a] * 255 / 63);
            ppal[3] = ppal[4] = ppal[5] = v;
        }
    }
    video_set_palette(ppal);
}

void panic_init(void) {
    if (g_prev_frame)
        memcpy(kuva, g_prev_frame, TW * TH);
    else
        memset(kuva, 0, sizeof(kuva));
    if (g_prev_pal)
        memcpy(base, g_prev_pal, 768);
    else
        memset(base, 0, sizeof(base));

    /* SHUTDOWN.C:62  fadepals[a][b]=(a*63+kuvapal[b]*(64-a))/64 (b>=3)。
     * 8bit では白 = 255。色 0 (b 0..2) は 0。 */
    memset(fadepals, 0, sizeof(fadepals));
    for (int a = 0; a < 64; a++)
        for (int b = 3; b < 768; b++)
            fadepals[a][b] = (u8)((a * 255 + base[b] * (64 - a)) / 64);

    frame70 = 0;
    acc70 = 0;
    started = 0;
    last_vbl = vblank_frames();

    c2p_track_reset(&pn_trk);
    pc_y0 = 0;                     /* main が chunky を消すが、最初は全体扱い */
    pc_y1 = TH;
}

int panic_finished(void) {
    return frame70 >= F_END;
}

int panic_render(u8 *chunky, u8 *planes, int width, int height) {
    (void)width;
    (void)height;

    /* 70Hz のフレームを 1 VBL あたり 7/5 進める。最初の呼び出しは F 0
     * (白い 1 フレーム) を必ず見せる。 */
    u32 now = vblank_frames();
    if (started) {
        acc70 += (int)(now - last_vbl) * 7;
        int steps = acc70 / 5;
        acc70 -= steps * 5;
        frame70 += steps;
        if (frame70 > F_END)
            frame70 = F_END;
    }
    started = 1;
    last_vbl = now;

    int f = frame70;
    set_pal(f);

    /* 絵のある行の範囲 (表示行 → Amiga の行) */
    int y0 = TH, y1 = 0;
    for (int y = 0; y < TH; y++)
        if (src_line(f, y * 200 / TH) >= 0) {
            if (y < y0) y0 = y;
            y1 = y + 1;
        }
    if (y1 <= y0)
        y0 = y1 = 0;
    pn_rows(chunky, y0, y1);

    for (int y = y0; y < y1; y++) {
        u8 *dst = chunky + (u32)y * TW;
        int l = src_line(f, y * 200 / TH);
        if (l < 0) {
            memset(dst, 0, TW);
            continue;
        }
        memcpy(dst, kuva + (u32)(l * TH / 400) * TW, TW);
        if (f >= F_ERASE) {
            /* :116-127 x = 20..(20+3k) の消し (k = 済んだ回数 - 1) */
            int xl = 20 + 3 * ((f > F_DOT ? F_DOT : f) - F_ERASE);
            memset(dst + 20, 0, (u32)(xl + 3 - 20 + 1));
            memset(dst + (317 - xl), 0, (u32)(300 - (317 - xl) + 1));
        }
        if (f >= F_DOT)
            dst[160] = 1;          /* :129 */
    }

    c2p_track_flush(&pn_trk, chunky, planes);
    return 1;
}
