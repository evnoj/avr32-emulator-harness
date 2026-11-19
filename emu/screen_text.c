// Recovers text from the framebuffer by matching the libavr32 proportional font.
// The screen is treated as 8 bands of 8 pixel rows (one per teletype line).
// font_glyph() paints a glyph's non-inset columns with one level for set bits
// and another for clear bits, then text advances by one more (untouched) gap
// column. A band is decoded with a shortest-path search over column positions.

#include <string.h>

#include "emu.h"
#include "font.h"

#define COST_SKIP 10
#define COST_SKIP_INK 100
#define COST_SPACE 3
#define COST_GLYPH 1
#define COST_GLYPH_LOWER 2

static const uint8_t* px(int band, int x, int j) {
    return &emu_screen[band * FONT_CHARH + j][x];
}

static bool column_uniform(int band, int x) {
    for (int j = 1; j < FONT_CHARH; j++)
        if (*px(band, x, j) != *px(band, x, 0)) return false;
    return true;
}

static bool glyph_matches(int band, int x, const glyph_t* gl, int w) {
    int fg = -1, bg = -1;
    for (int c = 0; c < w; c++) {
        uint8_t col = gl->data[gl->first + c];
        for (int j = 0; j < FONT_CHARH; j++) {
            int v = *px(band, x + c, j);
            int* want = (col & (1 << j)) ? &fg : &bg;
            if (*want < 0) *want = v;
            else if (*want != v) return false;
        }
    }
    return fg >= 0 && bg >= 0 && fg != bg;
}

static void decode_band(int band, char* out, int out_size) {
    const int W = EMU_SCREEN_W;
    bool uniform[EMU_SCREEN_W];
    for (int x = 0; x < W; x++) uniform[x] = column_uniform(band, x);

    int cost[EMU_SCREEN_W + 1];
    int prev[EMU_SCREEN_W + 1];
    char emit[EMU_SCREEN_W + 1];
    for (int x = 0; x <= W; x++) cost[x] = 1 << 30;
    cost[0] = 0;

    for (int x = 0; x < W; x++) {
        if (cost[x] == 1 << 30) continue;
        // non-text pixels (cursor, icons) can be skipped, at a high cost
        int skip = uniform[x] ? COST_SKIP : COST_SKIP_INK;
        if (cost[x] + skip < cost[x + 1]) {
            cost[x + 1] = cost[x] + skip;
            prev[x + 1] = x;
            emit[x + 1] = 0;
        }
        for (uint32_t g = 0; g <= font_nglyphs; g++) {
            const glyph_t* gl = &font_data[g];
            int w = FONT_CHARW - gl->first - gl->last;
            if (w <= 0 || x + w > W) continue;
            char ch = (char)(g + FONT_ASCII_OFFSET);
            int next = x + w;
            int c;
            if (ch == ' ') {
                bool ok = true;
                for (int i = x; i < next && ok; i++) ok = uniform[i];
                if (!ok) continue;
                c = COST_SPACE;
            }
            else {
                if (!glyph_matches(band, x, gl, w)) continue;
                c = (ch >= 'a' && ch <= 'z') ? COST_GLYPH_LOWER : COST_GLYPH;
            }
            if (next < W) {
                if (!uniform[next]) continue;
                next++;
            }
            if (cost[x] + c < cost[next]) {
                cost[next] = cost[x] + c;
                prev[next] = x;
                emit[next] = ch;
            }
        }
    }

    char rev[EMU_SCREEN_W + 1];
    int n = 0;
    for (int x = W; x > 0; x = prev[x])
        if (emit[x]) rev[n++] = emit[x];

    int len = 0;
    while (n > 0 && len < out_size - 1) out[len++] = rev[--n];
    while (len > 0 && out[len - 1] == ' ') len--;
    out[len] = 0;
}

void emu_screen_text(char lines[8][64]) {
    for (int band = 0; band < 8; band++) decode_band(band, lines[band], 64);
}
