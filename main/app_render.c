// app_render.c - CARDHOME renderer: v2 BENTO home (design-cardhome-v2
// v0.4.1, RAK-42) + MIDNIGHT card pages (SPEC CARDHOME-V0.7 rev3):
// CARD_CLOCK page (clock band y 110..166 + battery row), Face / PokeMCP
// card pages and the WIFISET-V1 scenes (v0.5.3, unchanged).
//
// Everything is painted through an injectable render_port (render_port.h):
// the device port wraps esp_lcd_panel_draw_bitmap, host tests drive the
// same code against a canvas port (no drawing logic is stubbed).
//
// Drawing rules kept from the DEF-20261222-LCD-01 fix: 8-row band buffer
// s_band (3.75 KB, no framebuffer), RGB565 byte swap per pixel, exclusive
// end coordinates, contiguous w*rows spans, flush_wait before buffer reuse,
// draw errors counted (never swallowed).
//
// Text goes through font_ui_compose(): each text line clears only its own
// horizontal window over its 18-row ink span [y, y+18) with the flat colour
// behind it and composes the glyphs of one 8-row band.  18 = FONT_UI_LINE_H:
// 18 glyphs ( ) , / ; @ Q [ \ ] g j p q y { | } descend to y+17, so a
// 16-row clip would cut their tails (RAK-38 golden HOLD 2026-12-31).
//
// v2 partial redraw (AC-9): render_home_grid_partial() recomposes the old
// ring bbox, the new ring bbox (96x88 each, 11 strips), the title box
// [28,130)x[18,38) (3 strips) and (battery change) the envelope B (3
// strips) through x-clipped 8-row strips (band_begin/band_end), 25 draws /
// 37,872 B per select, and equals a full frame of the new state pixel for
// pixel.  The 8-row band buffer s_band stays the only frame-sized scratch
// (3.75 KB).
#include "app_render.h"

#include "font_ui.h"
#include "font_clock_56.h"
#include "render_port.h"
#include "wifi_qr.h"

#include "esp_log.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "render";

#define BAND_ROWS    8
#define TEXT_CELL_H  16     /* glyph cell rows y..y+15 (design grid)      */
#define TEXT_INK_H   FONT_UI_LINE_H  /* 18: glyph ink span y..y+17 — 18 glyphs
                                        * ( ) , / ; @ Q [ \ ] g j p q y { | }
                                        * descend to y+17 (was clipped at y+16) */
#define SCREEN_W     240
#define SCREEN_H     320

static uint16_t s_band[SCREEN_W * BAND_ROWS];   /* 240*8*2 = 3.75 KB */
static const render_port_t *s_port;             /* mock-injectable surface */
static uint32_t s_draw_err;                     /* failed draw / flush timeouts */

/* ---- band-compose partial redraw state (SPEC v0.6 §7.1; AC-13) --------- */
/* Strip-compose target: band_begin(x0, y0, w, rows) makes every primitive
 * write into s_band (w*rows pixels) instead of drawing; rows == 0 means
 * direct draw.  Partial repaints compose one x-clipped strip per 8-row band
 * (panel 184 wide, a cell ring bbox 74 wide, the rail pill 48 wide), so a
 * select frame costs 35 draws / 59,152 B instead of the v0.5 span-by-span
 * path (396 draws / 73,632 B). */
static int16_t s_strip_x0;
static int16_t s_strip_w;
static int16_t s_strip_y0;
static int16_t s_strip_rows;

static void band_begin(int16_t x0, int16_t y0, int16_t w, int16_t rows)
{
    s_strip_x0 = x0;
    s_strip_y0 = y0;
    s_strip_w = w;
    s_strip_rows = rows;
}

static void band_end(void)
{
    s_strip_rows = 0;
}

static struct {
    uint8_t sel;                /* selected card of the painted HOME_GRID   */
    uint8_t avail;              /* available[4] bit mask of that frame      */
    uint8_t battery;            /* battery pct of that frame                */
    uint8_t valid;              /* 1: a HOME_GRID frame is on the panel     */
} s_prev;

void render_attach_port(const render_port_t *port)
{
    s_port = port;
}

uint32_t render_draw_error_count(void)
{
    return s_draw_err;
}

/* ST7789 reads big-endian RGB565 off the wire; the colour constants are
 * logical RGB565. fill_rows() swaps on the way out and font_ui_compose()
 * gets the already-swapped colour. */
static uint16_t wire_of(uint16_t col)
{
    return (uint16_t)((col << 8) | (col >> 8));
}

/* --------------------------- primitive fills ----------------------------- */

static void fill_rows(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t col)
{
    if (s_port == NULL || w <= 0 || h <= 0 || x < 0 || y < 0 ||
        x + w > SCREEN_W || y + h > SCREEN_H) {
        return;
    }
    uint16_t wire = wire_of(col);
    if (s_strip_rows > 0) {
        /* strip-compose: clip to the strip, write rows, no draw yet */
        int16_t y0 = (y > s_strip_y0) ? y : s_strip_y0;
        int16_t y1 = (int16_t)(y + h);
        if (y1 > s_strip_y0 + s_strip_rows) {
            y1 = (int16_t)(s_strip_y0 + s_strip_rows);
        }
        int16_t xa = (x > s_strip_x0) ? x : s_strip_x0;
        int16_t xb = (int16_t)(x + w);
        if (xb > s_strip_x0 + s_strip_w) {
            xb = (int16_t)(s_strip_x0 + s_strip_w);
        }
        if (xb <= xa || y1 <= y0) {
            return;
        }
        for (int16_t r = y0; r < y1; r++) {
            uint16_t *dst = &s_band[(r - s_strip_y0) * s_strip_w +
                                    (xa - s_strip_x0)];
            for (int16_t i = 0; i < (int16_t)(xb - xa); i++) {
                dst[i] = wire;
            }
        }
        return;
    }
    for (int16_t yy = 0; yy < h; yy += BAND_ROWS) {
        int16_t rows = (h - yy < BAND_ROWS) ? (int16_t)(h - yy) : BAND_ROWS;
        /* draw_bitmap wants w*rows CONTIGUOUS pixels (w*rows <= 240*8). */
        for (int16_t r = 0; r < rows; r++) {
            for (int16_t i = 0; i < w; i++) {
                s_band[r * w + i] = wire;
            }
        }
        /* End coordinates are EXCLUSIVE (esp_lcd convention). */
        if (!s_port->draw(s_port->ctx, x, (int16_t)(y + yy), (int16_t)(x + w),
                          (int16_t)(y + yy + rows), s_band)) {
            s_draw_err++;
            ESP_LOGE(TAG, "fill_rows(%d,%d %dx%d) draw failed (%lu total)",
                     (int)x, (int)(y + yy), (int)w, (int)rows,
                     (unsigned long)s_draw_err);
            continue;
        }
        if (!s_port->flush_wait(s_port->ctx, 100)) {
            s_draw_err++;   /* timed out: counted, not silently ignored */
        }
    }
}

static void fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t col)
{
    fill_rows(x, y, w, h, col);
}

/* exact integer sqrt for the corner spans (TC-RENDER-005). */
int16_t render_isqrt32(uint32_t v)
{
    uint32_t r = 0;
    while ((r + 1) * (r + 1) <= v) {
        r++;
    }
    return (int16_t)r;
}

static int16_t isqrt32(uint32_t v)
{
    return render_isqrt32(v);
}

/* rounded rect: straight middle + merged per-row corner spans */
static void fill_rr(int16_t x, int16_t y, int16_t w, int16_t h,
                    int16_t r, uint16_t col)
{
    if (r <= 0 || r > 48 || w < 2 * r || h < 2 * r) {
        fill_rect(x, y, w, h, col);
        return;
    }
    fill_rect(x, (int16_t)(y + r), w, (int16_t)(h - 2 * r), col);

    /* corner offset for row j measured from the round edge (0..r-1) */
    int16_t span[48];
    for (int16_t j = 0; j < r; j++) {
        uint32_t dy = (uint32_t)(r - j) - 1u;          /* inner-most offset */
        uint32_t v = (uint32_t)r * (uint32_t)r - dy * dy;
        int16_t dx = (v == 0u) ? r : (int16_t)((uint32_t)r - (uint32_t)isqrt32(v));
        if (dx > r) dx = r;
        if (dx < 0) dx = 0;
        span[j] = dx;
    }

    int16_t run_start = 0;
    for (int16_t j = 1; j <= r; j++) {
        if (j != r && span[j] == span[run_start]) {
            continue;
        }
        int16_t dxv = span[run_start];
        int16_t len = (int16_t)(j - run_start);
        int16_t spanw = (int16_t)(w - 2 * dxv);
        if (spanw > 0) {
            fill_rect((int16_t)(x + dxv), (int16_t)(y + run_start), spanw, len, col);
            fill_rect((int16_t)(x + dxv), (int16_t)(y + h - j), spanw, len, col);
        }
        run_start = j;
    }
}

/* ------------------------------- text ----------------------------------- */

typedef enum { ANCHOR_LT, ANCHOR_RT, ANCHOR_MT } text_anchor_t;

/* Draw one line through the band composer. `bg` is the flat colour behind
 * the text (card fill / panel / screen); only the horizontal text window
 * [pen-4, pen+total+4) is rewritten, so neighbouring elements in the same
 * rows survive. Anchors mirror the design reference: lt = x, rt = x-total,
 * mt = x-(total+1)/2. */
static void text_draw(int16_t x, int16_t y, const char *s, uint16_t col,
                      text_anchor_t anchor, uint16_t bg)
{
    if (s_port == NULL) {
        return;
    }
    int16_t total = font_ui_text_width(s);
    int16_t pen = x;
    if (anchor == ANCHOR_RT) {
        pen = (int16_t)(x - total);
    } else if (anchor == ANCHOR_MT) {
        pen = (int16_t)(x - (total + 1) / 2);
    }
    int16_t bx = (int16_t)(pen - 4);
    int16_t bx1 = (int16_t)(pen + total + 4);
    if (bx < 0) bx = 0;
    if (bx1 > SCREEN_W) bx1 = SCREEN_W;
    if (bx1 <= bx) {
        return;
    }
    int16_t bw = (int16_t)(bx1 - bx);
    uint16_t wbg = wire_of(bg);
    uint16_t wcol = wire_of(col);
    if (s_strip_rows > 0) {
        /* strip-compose: clear the text ink rows and compose inside strip,
         * clipped to the 18-row ink span [y, y+18) like the direct path:
         * glyph descenders ((),/;@Q[\]gjpqy{|}) reach y+17. */
        if (y + TEXT_INK_H <= s_strip_y0 || y >= s_strip_y0 + s_strip_rows) {
            return;
        }
        int16_t xa = (bx > s_strip_x0) ? bx : s_strip_x0;
        int16_t xb = bx1;
        if (xb > s_strip_x0 + s_strip_w) {
            xb = (int16_t)(s_strip_x0 + s_strip_w);
        }
        if (xb <= xa) {
            return;
        }
        for (int16_t r = 0; r < s_strip_rows; r++) {
            int16_t yy = (int16_t)(s_strip_y0 + r);
            if (yy < y || yy >= y + TEXT_INK_H) {
                continue;
            }
            for (int16_t i = 0; i < (int16_t)(xb - xa); i++) {
                s_band[r * s_strip_w + (xa - s_strip_x0) + i] = wbg;
            }
        }
        int16_t by0 = (s_strip_y0 > y) ? s_strip_y0 : y;
        int16_t by1 = (s_strip_y0 + s_strip_rows < y + TEXT_INK_H)
                          ? (int16_t)(s_strip_y0 + s_strip_rows)
                          : (int16_t)(y + TEXT_INK_H);
        if (by1 > by0) {
            (void)font_ui_compose(pen, y, s, wcol,
                                  &s_band[(by0 - s_strip_y0) * s_strip_w],
                                  s_strip_x0, by0, s_strip_w,
                                  (int16_t)(by1 - by0));
        }
        return;
    }
    for (int16_t by = (int16_t)(y & ~7); by < y + TEXT_INK_H;
         by = (int16_t)(by + BAND_ROWS)) {
        if (by < 0 || by + BAND_ROWS > SCREEN_H) {
            continue;
        }
        /* v0.6: flush only the rows of the text ink span [y, y+18) that
         * fall in this 8-row band, so a text line never repaints pixels
         * above or below its glyphs (the strip-compose path does the same;
         * partial == full by construction).  18 rows = FONT_UI_LINE_H so
         * descenders (y+16, y+17) are not cut (RAK-38 HOLD 2026-12-31). */
        int16_t lo = (by < y) ? y : by;
        int16_t hi = (by + BAND_ROWS > y + TEXT_INK_H)
                         ? (int16_t)(y + TEXT_INK_H)
                         : (int16_t)(by + BAND_ROWS);
        if (hi <= lo) {
            continue;
        }
        for (int16_t i = 0; i < (int16_t)(bw * BAND_ROWS); i++) {
            s_band[i] = wbg;
        }
        if (font_ui_compose(pen, y, s, wcol, s_band, bx, by, bw, BAND_ROWS) == 0) {
            continue;
        }
        if (!s_port->draw(s_port->ctx, bx, lo, (int16_t)(bx + bw), hi,
                          &s_band[(lo - by) * bw])) {
            s_draw_err++;
            ESP_LOGE(TAG, "text band (%d,%d %dx%d) draw failed (%lu total)",
                     (int)bx, (int)by, (int)bw, (int)BAND_ROWS,
                     (unsigned long)s_draw_err);
            continue;
        }
        if (!s_port->flush_wait(s_port->ctx, 100)) {
            s_draw_err++;
        }
    }
}

/* ------------------------------ scene paints ----------------------------- */

void render_init(void)
{
    if (s_port == NULL) {
        /* device default wiring; host tests attach a mock port first */
        render_attach_port(render_port_esp_lcd());
    }
    if (s_port == NULL) {
        ESP_LOGE(TAG, "render_init: no draw surface attached");
        return;
    }
    s_draw_err = 0;
    s_prev.valid = 0;                            /* panel no longer shows HOME */
    fill_rect(0, 0, SCREEN_W, SCREEN_H, V1_COL_BG);
}

/* Five-band self-test page (visual loop L1/L2): pure RGB565 primaries in
 * 64-row bands. Panel-side faults (INVERT_COLOR, MADCTL/BGR, backlight)
 * are invisible pre-SPI and stay with the L2 photo check. */
void render_colorpage(void)
{
    s_prev.valid = 0;
    fill_rect(0,   0, SCREEN_W, 64, 0xF800u);   /* red   */
    fill_rect(0,  64, SCREEN_W, 64, 0x07E0u);   /* green */
    fill_rect(0, 128, SCREEN_W, 64, 0x001Fu);   /* blue  */
    fill_rect(0, 192, SCREEN_W, 64, 0xFFFFu);   /* white */
    fill_rect(0, 256, SCREEN_W, 64, 0x0000u);   /* black */
}

/* --------------------------- shape primitives ---------------------------- */

/* pixel (x,y) centre inside the ellipse inscribed in the pixel box
 * [x0, x0+w) x [y0, y0+h): exact integer test, no floats. */
static int inside_ellipse(int16_t x, int16_t y, int16_t x0, int16_t y0,
                          int16_t w, int16_t h)
{
    if (w <= 0 || h <= 0) {
        return 0;
    }
    int32_t X = 2 * (int32_t)(x - x0) + 1 - w;
    int32_t Y = 2 * (int32_t)(y - y0) + 1 - h;
    int64_t lhs = (int64_t)X * X * h * h + (int64_t)Y * Y * w * w;
    int64_t rhs = (int64_t)w * h * w * h;
    return lhs <= rhs;
}

/* filled ellipse: one fill per vertical run of equal row spans */
static void fill_ellipse(int16_t x0, int16_t y0, int16_t w, int16_t h,
                         uint16_t col)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    int16_t run_y = 0, run_x = 0, run_w = 0;
    for (int16_t row = 0; row <= h; row++) {
        int16_t sx = -1, sw = 0;
        if (row < h) {
            for (int16_t cx = 0; cx < w; cx++) {
                if (inside_ellipse((int16_t)(x0 + cx), (int16_t)(y0 + row),
                                   x0, y0, w, h)) {
                    if (sx < 0) {
                        sx = cx;
                    }
                    sw = (int16_t)(cx - sx + 1);
                }
            }
        }
        if (row < h && sw == run_w && sx == run_x && run_w > 0) {
            continue;                       /* same span: extend the run */
        }
        if (run_w > 0) {
            fill_rect((int16_t)(x0 + run_x), (int16_t)(y0 + run_y), run_w,
                      (int16_t)(row - run_y), col);
        }
        run_y = row;
        run_x = sx;
        run_w = sw;
    }
}

/* Stroke of an ellipse arc symmetric around the downward axis (90 deg):
 * angles [90-a, 90+a]; cos_a/sin_a are cos/sin of `a` scaled by 1e5, so the
 * cone test |dx|*cos_a <= dy*sin_a stays integer. Stroke width w goes
 * inward from the outer ellipse. */
static int in_arc(int16_t x, int16_t y, int16_t x0, int16_t y0, int16_t w,
                  int16_t h, int16_t width, int32_t cos_a, int32_t sin_a)
{
    if (!inside_ellipse(x, y, x0, y0, w, h)) {
        return 0;
    }
    if (inside_ellipse(x, y, (int16_t)(x0 + width), (int16_t)(y0 + width),
                       (int16_t)(w - 2 * width), (int16_t)(h - 2 * width))) {
        return 0;
    }
    int32_t px = 2 * (int32_t)(x - x0) + 1 - w;
    int32_t py = 2 * (int32_t)(y - y0) + 1 - h;
    if (py < 0) {
        return 0;
    }
    int32_t ax = (px < 0) ? -px : px;
    return (int64_t)ax * cos_a <= (int64_t)py * sin_a;
}

static void fill_arc_sym(int16_t x0, int16_t y0, int16_t w, int16_t h,
                         int16_t width, int32_t cos_a, int32_t sin_a,
                         uint16_t col)
{
    for (int16_t row = 0; row < h; row++) {
        int16_t sx = -1, last = -1;
        for (int16_t cx = 0; cx < w; cx++) {
            if (in_arc((int16_t)(x0 + cx), (int16_t)(y0 + row), x0, y0, w, h,
                       width, cos_a, sin_a)) {
                if (sx < 0) {
                    sx = cx;
                }
                last = cx;
            } else if (sx >= 0) {
                fill_rect((int16_t)(x0 + sx), (int16_t)(y0 + row),
                          (int16_t)(last - sx + 1), 1, col);
                sx = -1;
            }
        }
        if (sx >= 0) {
            fill_rect((int16_t)(x0 + sx), (int16_t)(y0 + row),
                      (int16_t)(last - sx + 1), 1, col);
        }
    }
}

/* horizontal inset of a rounded-rect row (same span rule as fill_rr) */
static int16_t rr_inset(int16_t row, int16_t h, int16_t r)
{
    if (r <= 0 || row < 0 || row >= h) {
        return 0;
    }
    int16_t rr = (r > 48) ? 48 : r;
    if (rr > h / 2) {
        rr = (int16_t)(h / 2);
    }
    int16_t j;
    if (row < rr) {
        j = row;
    } else if (row >= h - rr) {
        j = (int16_t)(h - 1 - row);
    } else {
        return 0;
    }
    uint32_t dy = (uint32_t)(rr - j) - 1u;
    uint32_t v = (uint32_t)rr * (uint32_t)rr - dy * dy;
    int16_t dx = (v == 0u) ? rr : (int16_t)((uint32_t)rr - (uint32_t)isqrt32(v));
    if (dx > rr) dx = rr;
    if (dx < 0) dx = 0;
    return dx;
}

/* rounded-rect outline: outer rounded rect minus the inner one inset by
 * `width` (inner radius r-width), drawn as per-row left/right spans. */
static void rr_outline(int16_t x, int16_t y, int16_t w, int16_t h,
                       int16_t r, int16_t width, uint16_t col)
{
    if (width <= 0 || w <= 2 * width || h <= 2 * width) {
        fill_rr(x, y, w, h, r, col);
        return;
    }
    int16_t ih = (int16_t)(h - 2 * width);
    int16_t ir = (int16_t)(r - width);
    if (ir < 0) ir = 0;
    for (int16_t row = 0; row < h; row++) {
        int16_t o = rr_inset(row, h, r);
        int16_t ax0 = (int16_t)(x + o), ax1 = (int16_t)(x + w - o);
        int16_t row_in = (int16_t)(row - width);
        if (row_in < 0 || row_in >= ih) {
            fill_rect(ax0, (int16_t)(y + row), (int16_t)(ax1 - ax0), 1, col);
            continue;
        }
        int16_t i = rr_inset(row_in, ih, ir);
        int16_t bx0 = (int16_t)(x + width + i), bx1 = (int16_t)(x + w - width - i);
        if (bx0 > ax0) {
            fill_rect(ax0, (int16_t)(y + row), (int16_t)(bx0 - ax0), 1, col);
        }
        if (bx1 < ax1) {
            fill_rect(bx1, (int16_t)(y + row), (int16_t)(ax1 - bx1), 1, col);
        }
    }
}

/* -------------------------- original icons ------------------------------- */

/* Generic handheld console glyph (not a Pokeball). size 24 = Home tile
 * (design ref s=0.6), size 44 = PokeMCP page tile (s=1.1). */
static void icon_handheld(int16_t cx, int16_t cy, int size, uint16_t col)
{
    if (size == 24) {
        int16_t x0 = (int16_t)(cx - 8), y0 = (int16_t)(cy - 5);
        rr_outline(x0, y0, 16, 11, 2, 2, col);
        fill_rect((int16_t)(cx - 3), (int16_t)(y0 + 2), 7, 4, col);
        fill_ellipse((int16_t)(x0 + 2), (int16_t)(y0 + 7), 3, 3, col);
        fill_ellipse((int16_t)(x0 + 11), (int16_t)(y0 + 7), 3, 3, col);
    } else {
        int16_t x0 = (int16_t)(cx - 14), y0 = (int16_t)(cy - 10);
        rr_outline(x0, y0, 29, 20, 4, 2, col);
        fill_rect((int16_t)(cx - 6), (int16_t)(y0 + 4), 13, 8, col);
        fill_ellipse((int16_t)(x0 + 4), (int16_t)(y0 + 12), 5, 5, col);
        fill_ellipse((int16_t)(x0 + 20), (int16_t)(y0 + 12), 5, 5, col);
    }
}

/* ----------------------------- layout (AC-06/08) ------------------------- */

/* --------------------------- CARDHOME v2 BENTO --------------------------- */
/* DESIGN design-cardhome-v2 v0.4.1 §3/§4 (RAK-42): five-colour Bento home.
 * Status bar: selected card full name (pen x=28, firmware cell y=19, BONE)
 * left; battery inside the diff mask M=[152,240)x[0,40) right, envelope
 * B=[156,228)x[14,34); no rail.  Body: four 88x80 r8 tiles (T8 stair
 * [5,3,2,1,1,0,0,0]) at x 28/124, y 84/172; 32x32 1bpp icons from
 * icons.json at tile.y+12 (bit-exact, no procedural redraw); 16 px label at
 * tile.y+49 centred (pen x = tile.x+44 - floor(w/2)); the selected tile adds
 * the ring bbox [x0-4,x1+4)x[y0-4,y1+4) minus the gap shape
 * [x0-1,x1+1)x[y0-1,y1+1) (outer stair T12 / cut stair T9: 984 px BONE
 * outside the tile rect + 24 px inside the corner stairs = 1008 px).
 * Footer `OK 進入 長按 OK 返回` at pen x=38, cell y=296, SLATE.
 * render_home_grid() paints the whole frame; render_home_grid_partial()
 * recomposes only the old ring bbox, the new ring bbox, the title box
 * [28,130)x[18,38) and (battery change) the envelope B through 8-row
 * x-clipped strips; pixel-identical to the full frame (host test). */

/* DESIGN §3.1 stair tables: inset(dy) = round(r - sqrt(r^2 - (r-dy-0.5)^2)) */
static const int8_t s_v2_t8[8] = { 5, 3, 2, 1, 1, 0, 0, 0 };
static const int8_t s_v2_t12[12] = { 9, 6, 5, 4, 3, 2, 1, 1, 1, 0, 0, 0 };
static const int8_t s_v2_t9[9] = { 6, 4, 3, 2, 1, 1, 0, 0, 0 };

/* icons.json packed128 (32 rows x 4 bytes big-endian, x=0 at bit 7 of byte
 * 4r) - DESIGN §4.1 frozen tables, byte-for-byte (512 B in flash). */
static const uint8_t s_v2_icon_face[128] = {
    0x01, 0xff, 0xff, 0x80, 0x07, 0xff, 0xff, 0xe0, 0x1f, 0xff, 0xff, 0xf8, 0x3f, 0xff, 0xff, 0xfc,
    0x3f, 0xff, 0xff, 0xfc, 0x7f, 0xff, 0xff, 0xfe, 0x7f, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0x1f, 0xf8, 0xff, 0xfe, 0x0f, 0xf0, 0x7f, 0xfe, 0x0f, 0xf0, 0x7f,
    0xfe, 0x0f, 0xf0, 0x7f, 0xfe, 0x0f, 0xf0, 0x7f, 0xfe, 0x0f, 0xf0, 0x7f, 0xfe, 0x0f, 0xf0, 0x7f,
    0xfe, 0x0f, 0xf0, 0x7f, 0xfe, 0x0f, 0xf0, 0x7f, 0xff, 0x1f, 0xf8, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x9f, 0xf9, 0xff, 0xff, 0x8f, 0xf1, 0xff,
    0xff, 0x83, 0xc1, 0xff, 0x7f, 0xc0, 0x03, 0xfe, 0x7f, 0xe0, 0x07, 0xfe, 0x3f, 0xf8, 0x1f, 0xfc,
    0x3f, 0xff, 0xff, 0xfc, 0x1f, 0xff, 0xff, 0xf8, 0x07, 0xff, 0xff, 0xe0, 0x01, 0xff, 0xff, 0x80,
};
static const uint8_t s_v2_icon_clock[128] = {
    0x00, 0x0f, 0xf0, 0x00, 0x00, 0x7f, 0xfe, 0x00, 0x01, 0xff, 0xff, 0x80, 0x03, 0xf0, 0x0f, 0xc0,
    0x07, 0xc0, 0x03, 0xe0, 0x0f, 0x00, 0x00, 0xf0, 0x1e, 0x01, 0xc0, 0x78, 0x3c, 0x01, 0xc0, 0x3c,
    0x38, 0x01, 0xc0, 0x1c, 0x78, 0x01, 0xc0, 0x1e, 0x70, 0x01, 0xc0, 0x0e, 0x70, 0x01, 0xc0, 0x0e,
    0xe0, 0x01, 0xc0, 0x07, 0xe0, 0x01, 0xc0, 0x07, 0xe0, 0x03, 0xe0, 0x07, 0xe0, 0x03, 0xff, 0x87,
    0xe0, 0x03, 0xff, 0x87, 0xe0, 0x03, 0xff, 0x87, 0xe0, 0x03, 0xe0, 0x07, 0xe0, 0x00, 0x00, 0x07,
    0x70, 0x00, 0x00, 0x0e, 0x70, 0x00, 0x00, 0x0e, 0x78, 0x00, 0x00, 0x1e, 0x38, 0x00, 0x00, 0x1c,
    0x3c, 0x00, 0x00, 0x3c, 0x1e, 0x00, 0x00, 0x78, 0x0f, 0x00, 0x00, 0xf0, 0x07, 0xc0, 0x03, 0xe0,
    0x03, 0xf0, 0x0f, 0xc0, 0x01, 0xff, 0xff, 0x80, 0x00, 0x7f, 0xfe, 0x00, 0x00, 0x0f, 0xf0, 0x00,
};
static const uint8_t s_v2_icon_console[128] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x07, 0xff, 0xff, 0xe0, 0x1f, 0xff, 0xff, 0xf8, 0x3f, 0xff, 0xff, 0xfc,
    0x7c, 0x00, 0x00, 0x3e, 0x70, 0x00, 0x00, 0x0e, 0xf0, 0x00, 0x01, 0xff, 0xe1, 0xc0, 0x01, 0xf7,
    0xe1, 0xc0, 0x01, 0xf7, 0xe1, 0xc0, 0x01, 0xf7, 0xef, 0xf0, 0x01, 0xf7, 0xef, 0xf0, 0x00, 0x07,
    0xef, 0xf0, 0x00, 0x07, 0xe1, 0xc0, 0x01, 0xf7, 0xe1, 0xc0, 0x01, 0xf7, 0xe1, 0xc0, 0x01, 0xf7,
    0xe1, 0xc0, 0x01, 0xf7, 0xf0, 0x00, 0x01, 0xff, 0x70, 0x00, 0x00, 0x0e, 0x7c, 0x00, 0x00, 0x3e,
    0x3f, 0xff, 0xff, 0xfc, 0x1f, 0xff, 0xff, 0xf8, 0x07, 0xff, 0xff, 0xe0, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t s_v2_icon_wifi_arcs[128] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0xf0, 0x00,
    0x00, 0x7f, 0xfe, 0x00, 0x01, 0xff, 0xff, 0x80, 0x07, 0xf0, 0x0f, 0xe0, 0x0f, 0x80, 0x01, 0xf0,
    0x1e, 0x00, 0x00, 0x78, 0x1c, 0x1f, 0xf8, 0x38, 0x08, 0x7f, 0xfe, 0x10, 0x00, 0xff, 0xff, 0x00,
    0x03, 0xf0, 0x0f, 0xc0, 0x01, 0xc0, 0x03, 0x80, 0x00, 0x87, 0xe1, 0x00, 0x00, 0x1f, 0xf8, 0x00,
    0x00, 0x3f, 0xfc, 0x00, 0x00, 0x1c, 0x38, 0x00, 0x00, 0x03, 0xc0, 0x00, 0x00, 0x07, 0xe0, 0x00,
    0x00, 0x07, 0xe0, 0x00, 0x00, 0x07, 0xe0, 0x00, 0x00, 0x07, 0xe0, 0x00, 0x00, 0x03, 0xc0, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* DESIGN §4 table: tile fill / glyph colour per card index */
static const uint16_t s_v2_fill[V1_CARD_N] = { V2_COL_BONE, V2_COL_CORAL,
                                               V2_COL_GRAPHITE, V2_COL_SLATE };
static const uint16_t s_v2_glyph[V1_CARD_N] = { V2_COL_BG, V2_COL_BG,
                                                V2_COL_BONE, V2_COL_BG };
static const char *const s_v2_title[V1_CARD_N] = { "Face", "Clock", "PokeMCP",
                                                   "WiFi Setting" };
static const char *const s_v2_label[V1_CARD_N] = { "Face", "Clock", "PokeMCP",
                                                   "WiFi" };
static const uint8_t *const s_v2_icon_bits[V1_CARD_N] = {
    s_v2_icon_face, s_v2_icon_clock, s_v2_icon_console, s_v2_icon_wifi_arcs
};

void home_v2_layout(home_v2_layout_t *out)
{
    for (int i = 0; i < V1_CARD_N; i++) {
        int16_t x = (int16_t)(V2_TILE_X0 + (i % 2) * V2_TILE_XSTEP);
        int16_t y = (int16_t)(V2_TILE_Y0 + (i / 2) * V2_TILE_YSTEP);
        out->tile[i] = (home_rect_t){ x, y, V2_TILE_W, V2_TILE_H };
        out->ring[i] = (home_rect_t){
            (int16_t)(x - V2_RING_OUT), (int16_t)(y - V2_RING_OUT),
            (int16_t)(V2_TILE_W + 2 * V2_RING_OUT),
            (int16_t)(V2_TILE_H + 2 * V2_RING_OUT)
        };
        out->icon[i] = (home_rect_t){ (int16_t)(x + V2_ICON_DX),
                                      (int16_t)(y + V2_ICON_DY),
                                      V2_ICON_SIZE, V2_ICON_SIZE };
    }
    out->title_box = (home_rect_t){ V2_TITLE_BOX_X, V2_TITLE_BOX_Y,
                                    V2_TITLE_BOX_W, V2_TITLE_BOX_H };
    out->batt_mask = (home_rect_t){ V2_BATT_MASK_X0, V2_BATT_MASK_Y0,
                                    V2_BATT_MASK_W, V2_BATT_MASK_H };
    out->batt_env = (home_rect_t){ V2_BATT_ENV_X0, V2_BATT_ENV_Y0,
                                   V2_BATT_ENV_W, V2_BATT_ENV_H };
}

/* horizontal inset of a stair row (both ends of the rect), DESIGN §3.1 */
static int16_t stair_inset(int16_t row, int16_t h, const int8_t *t, int16_t r)
{
    int16_t in = 0;
    if (row < r) {
        in = t[row];
    }
    if (h - 1 - row < r) {
        int16_t b = t[(int16_t)(h - 1 - row)];
        if (b > in) {
            in = b;
        }
    }
    return in;
}

/* stair-rounded rect: one fill per run of equal row spans (T8 tile body) */
static void stair_fill_rect(int16_t x, int16_t y, int16_t w, int16_t h,
                            const int8_t *t, int16_t r, uint16_t col)
{
    int16_t row = 0;
    while (row < h) {
        int16_t in = stair_inset(row, h, t, r);
        int16_t run = 1;
        while ((int16_t)(row + run) < h &&
               stair_inset((int16_t)(row + run), h, t, r) == in) {
            run++;
        }
        int16_t spanw = (int16_t)(w - 2 * in);
        if (spanw > 0) {
            fill_rect((int16_t)(x + in), (int16_t)(y + row), spanw, run, col);
        }
        row = (int16_t)(row + run);
    }
}

/* 32x32 1bpp icon: x=0 is bit 7 of byte 4r (icons.json packed128 layout) */
static void v2_icon_paint(int16_t x, int16_t y, const uint8_t *bits,
                          uint16_t col)
{
    for (int16_t r = 0; r < V2_ICON_SIZE; r++) {
        const uint8_t *b = bits + r * (V2_ICON_SIZE / 8);
        int16_t run = -1;
        for (int16_t c = 0; c < V2_ICON_SIZE; c++) {
            int on = (b[c >> 3] >> (7 - (c & 7))) & 1;
            if (on) {
                if (run < 0) {
                    run = c;
                }
            } else if (run >= 0) {
                fill_rect((int16_t)(x + run), (int16_t)(y + r),
                          (int16_t)(c - run), 1, col);
                run = -1;
            }
        }
        if (run >= 0) {
            fill_rect((int16_t)(x + run), (int16_t)(y + r),
                      (int16_t)(V2_ICON_SIZE - run), 1, col);
        }
    }
}

/* selection ring: outer T12 shape [x0-4,x1+4) minus the cut T9 shape
 * [x0-1,x1+1) (the 1 px BG gap next to the tile); drawn after the tile so
 * the 24 corner-stair px inside the tile rect land on top. */
static void v2_ring_paint(int16_t tx0, int16_t ty0, int16_t tx1, int16_t ty1)
{
    int16_t ox0 = (int16_t)(tx0 - V2_RING_OUT);
    int16_t oy0 = (int16_t)(ty0 - V2_RING_OUT);
    int16_t ox1 = (int16_t)(tx1 + V2_RING_OUT);
    int16_t oy1 = (int16_t)(ty1 + V2_RING_OUT);
    int16_t cx0 = (int16_t)(tx0 - 1), cy0 = (int16_t)(ty0 - 1);
    int16_t cx1 = (int16_t)(tx1 + 1), cy1 = (int16_t)(ty1 + 1);
    int16_t oh = (int16_t)(oy1 - oy0), ch = (int16_t)(cy1 - cy0);
    for (int16_t y = oy0; y < oy1; y++) {
        int16_t oi = stair_inset((int16_t)(y - oy0), oh, s_v2_t12, V2_RING_R);
        int16_t a = (int16_t)(ox0 + oi), b = (int16_t)(ox1 - oi);
        if (b <= a) {
            continue;
        }
        if (y < cy0 || y >= cy1) {
            fill_rect(a, y, (int16_t)(b - a), 1, V2_COL_BONE);
            continue;
        }
        int16_t ci = stair_inset((int16_t)(y - cy0), ch, s_v2_t9,
                                 V2_RING_CUT_R);
        int16_t ca = (int16_t)(cx0 + ci), cb = (int16_t)(cx1 - ci);
        if (ca > a) {
            fill_rect(a, y, (int16_t)(ca - a), 1, V2_COL_BONE);
        }
        if (cb < b) {
            fill_rect(cb, y, (int16_t)(b - cb), 1, V2_COL_BONE);
        }
    }
}

/* status bar left: selected card full name (pen x=28, cell y=19, BONE) */
static void v2_title_paint(uint8_t sel)
{
    text_draw(V2_TITLE_X, V2_TITLE_Y, s_v2_title[sel], V2_COL_BONE,
              ANCHOR_LT, V2_COL_BG);
}

/* status bar right (inside the diff mask M): `NN%` with the right edge at
 * x=196 plus the 20x10 battery outline [202,222)x[17,27), nub
 * [222,225)x[20,24) and charge bar from x=204.  Every ink pixel stays
 * inside the envelope B=[156,228)x[14,34): `100%` is 42 px wide, so its pen
 * is clamped to x>=157 instead of 196-42=154. */
static void v2_batt_paint(uint8_t pct)
{
    if (pct > 100u) {
        pct = 100u;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%u%%", (unsigned)pct);
    int16_t pen = (int16_t)(V2_BATT_PCT_RT_X - font_ui_text_width(buf));
    if (pen < V2_BATT_PEN_MIN_X) {
        pen = V2_BATT_PEN_MIN_X;
    }
    text_draw(pen, V2_BATT_PCT_Y, buf, V2_COL_BONE, ANCHOR_LT, V2_COL_BG);
    fill_rect(V2_BATT_BOX_X, V2_BATT_BOX_Y, V2_BATT_BOX_W, 1, V2_COL_SLATE);
    fill_rect(V2_BATT_BOX_X, (int16_t)(V2_BATT_BOX_Y + V2_BATT_BOX_H - 1),
              V2_BATT_BOX_W, 1, V2_COL_SLATE);
    fill_rect(V2_BATT_BOX_X, V2_BATT_BOX_Y, 1, V2_BATT_BOX_H, V2_COL_SLATE);
    fill_rect((int16_t)(V2_BATT_BOX_X + V2_BATT_BOX_W - 1), V2_BATT_BOX_Y,
              1, V2_BATT_BOX_H, V2_COL_SLATE);
    fill_rect(V2_BATT_NUB_X, V2_BATT_NUB_Y, V2_BATT_NUB_W, V2_BATT_NUB_H,
              V2_COL_SLATE);
    int iw = (int)((18 * (int)pct + 50) / 100);
    if (iw > V2_BATT_CHARGE_MAX) {
        iw = V2_BATT_CHARGE_MAX;
    }
    if (iw > 0) {
        fill_rect((int16_t)(V2_BATT_BOX_X + 2), (int16_t)(V2_BATT_BOX_Y + 2),
                  (int16_t)iw, V2_BATT_CHARGE_H, V2_COL_BONE);
    }
}

/* one tile: T8 stair fill, 32x32 icon at (x+28,y+12), 16 px label at y+49
 * centred (pen x = x+44 - floor(w/2)); the selected tile adds the ring. */
static void v2_tile_paint(int idx, uint8_t sel)
{
    int16_t x = (int16_t)(V2_TILE_X0 + (idx % 2) * V2_TILE_XSTEP);
    int16_t y = (int16_t)(V2_TILE_Y0 + (idx / 2) * V2_TILE_YSTEP);
    uint16_t fill = s_v2_fill[idx];
    uint16_t glyph = s_v2_glyph[idx];
    stair_fill_rect(x, y, V2_TILE_W, V2_TILE_H, s_v2_t8, V2_TILE_R, fill);
    v2_icon_paint((int16_t)(x + V2_ICON_DX), (int16_t)(y + V2_ICON_DY),
                  s_v2_icon_bits[idx], glyph);
    int16_t lw = font_ui_text_width(s_v2_label[idx]);
    text_draw((int16_t)(x + V2_TILE_W / 2 - lw / 2),
              (int16_t)(y + V2_LABEL_DY), s_v2_label[idx], glyph,
              ANCHOR_LT, fill);
    if (idx == (int)sel) {
        v2_ring_paint(x, y, (int16_t)(x + V2_TILE_W),
                      (int16_t)(y + V2_TILE_H));
    }
}

void render_home_grid(uint8_t sel, uint8_t avail, uint8_t battery_pct)
{
    if (s_port == NULL) {
        return;
    }
    if (sel > V1_CARD_WIFI) {
        sel = 0;
    }
    avail = (uint8_t)(avail & V06_AVAIL_ALL);
    band_end();
    fill_rect(0, 0, SCREEN_W, SCREEN_H, V2_COL_BG);
    v2_title_paint(sel);
    v2_batt_paint(battery_pct);
    for (int i = 0; i < V1_CARD_N; i++) {
        v2_tile_paint(i, sel);
    }
    text_draw(V2_FOOTER_X, V2_FOOTER_Y, "OK 進入 長按 OK 返回",
              V2_COL_SLATE, ANCHOR_LT, V2_COL_BG);
    s_prev.sel = sel;
    s_prev.avail = avail;
    s_prev.battery = battery_pct;
    s_prev.valid = 1;
}

/* Partial repaint through x-clipped 8-row strips: one draw per band. */
typedef struct {
    int kind;            /* 0 tile, 1 title box, 2 battery envelope   */
    int idx;
    uint8_t sel;
    uint8_t batt;
} v2_strip_job_t;

static void v2_strip_paint(void *p)
{
    v2_strip_job_t *j = (v2_strip_job_t *)p;
    if (j->kind == 0) {
        v2_tile_paint(j->idx, j->sel);
    } else if (j->kind == 1) {
        v2_title_paint(j->sel);
    } else {
        v2_batt_paint(j->batt);
    }
}

static void strip_region(int16_t x0, int16_t y0, int16_t w, int16_t h,
                         void (*paint)(void *), void *ctx)
{
    for (int16_t by = y0; by < (int16_t)(y0 + h); by = (int16_t)(by + BAND_ROWS)) {
        int16_t rows = (int16_t)(y0 + h - by);
        if (rows > BAND_ROWS) {
            rows = BAND_ROWS;
        }
        band_begin(x0, by, w, rows);
        fill_rect(x0, by, w, rows, V2_COL_BG);
        paint(ctx);
        band_end();
        if (!s_port->draw(s_port->ctx, x0, by, (int16_t)(x0 + w),
                          (int16_t)(by + rows), s_band)) {
            s_draw_err++;
            ESP_LOGE(TAG, "strip (%d,%d %dx%d) draw failed (%lu total)",
                     (int)x0, (int)by, (int)w, (int)rows,
                     (unsigned long)s_draw_err);
        } else if (!s_port->flush_wait(s_port->ctx, 100)) {
            s_draw_err++;
        }
    }
}

static void repaint_tile(int idx, uint8_t sel)
{
    int16_t x = (int16_t)(V2_TILE_X0 + (idx % 2) * V2_TILE_XSTEP);
    int16_t y = (int16_t)(V2_TILE_Y0 + (idx / 2) * V2_TILE_YSTEP);
    v2_strip_job_t j = { 0, idx, sel, 0 };
    strip_region((int16_t)(x - V2_RING_OUT), (int16_t)(y - V2_RING_OUT),
                 (int16_t)(V2_TILE_W + 2 * V2_RING_OUT),
                 (int16_t)(V2_TILE_H + 2 * V2_RING_OUT), v2_strip_paint, &j);
}

void render_home_grid_partial(uint8_t sel, uint8_t avail, uint8_t battery_pct)
{
    if (s_port == NULL) {
        return;
    }
    if (sel > V1_CARD_WIFI) {
        sel = 0;
    }
    avail = (uint8_t)(avail & V06_AVAIL_ALL);
    if (!s_prev.valid) {
        render_home_grid(sel, avail, battery_pct);   /* no base frame: full */
        return;
    }
    band_end();
    uint8_t old_sel = s_prev.sel;
    if (old_sel != sel) {
        /* old ring bbox first (ring off), then the new one (ring on); the
         * ring bboxes of neighbouring tiles are adjacent, never overlapping */
        repaint_tile((int)old_sel, sel);
        repaint_tile((int)sel, sel);
        v2_strip_job_t j = { 1, 0, sel, 0 };
        strip_region(V2_TITLE_BOX_X, V2_TITLE_BOX_Y, V2_TITLE_BOX_W,
                     V2_TITLE_BOX_H, v2_strip_paint, &j);
    }
    if (battery_pct != s_prev.battery) {
        v2_strip_job_t j = { 2, 0, sel, battery_pct };
        strip_region(V2_BATT_ENV_X0, V2_BATT_ENV_Y0, V2_BATT_ENV_W,
                     V2_BATT_ENV_H, v2_strip_paint, &j);
    }
    s_prev.sel = sel;
    s_prev.avail = avail;
    s_prev.battery = battery_pct;
    s_prev.valid = 1;
}

static void draw_footer(const char *s)
{
    text_draw(SCREEN_W / 2, V1_FOOTER_Y, s, V1_COL_SAGE, ANCHOR_MT, V1_COL_BG);
}

void render_face_card(void)
{
    if (s_port == NULL) {
        return;
    }
    s_prev.valid = 0;
    fill_rect(0, 0, SCREEN_W, SCREEN_H, V1_COL_BG);
    fill_ellipse(73, 119, 26, 42, V1_COL_INK);
    fill_ellipse(141, 119, 26, 42, V1_COL_INK);
    fill_arc_sym(98, 166, 45, 45, 5, 42262, 90631, V1_COL_INK);  /* 25..155 deg */
    fill_ellipse(218, 14, 8, 8, V1_COL_ACCENT);                  /* status_dot  */
    draw_footer("長按 OK 返回");
}

void render_pokemcp_card(void)
{
    if (s_port == NULL) {
        return;
    }
    s_prev.valid = 0;
    fill_rect(0, 0, SCREEN_W, SCREEN_H, V1_COL_BG);
    fill_rr(40, 64, 160, 168, 24, V1_COL_POKE);
    fill_rr(84, 84, 72, 72, 18, V1_COL_TILE);
    icon_handheld(120, 120, 44, V1_COL_INK);
    text_draw(SCREEN_W / 2, 170, "PokeMCP", V1_COL_INK, ANCHOR_MT, V1_COL_POKE);
    text_draw(SCREEN_W / 2, 198, "準備中", V1_COL_INK, ANCHOR_MT, V1_COL_POKE);
    draw_footer("長按 OK 返回");
}

/* ====================== CARD_CLOCK page (v0.6 AC-16) ===================== */

/* Battery row (DESIGN §1.3): text "%u%%" / "--%%" ANCHOR_RT at x=118, cell
 * rows [14,30); icon box 26x12 at (124,15) + nub 3x6 at (150,18); charge
 * fill round(20*pct) wide from x=127 (0 % = empty), none for unknown. */
static void clock_batt_paint(int batt_pct)
{
    char buf[16];   /* gcc -Wformat-truncation: "%u%%" may need 12 bytes */
    int disp = face_batt_disp(batt_pct);
    if (disp < 0) {
        snprintf(buf, sizeof(buf), "--%%");
    } else {
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)disp);
    }
    text_draw(118, 14, buf, V1_COL_INK, ANCHOR_RT, V1_COL_BG);
    rr_outline(124, 15, 26, 12, 3, 2, V1_COL_INK);
    fill_rect(150, 18, 3, 6, V1_COL_INK);
    if (disp >= 0) {
        int iw = (20 * disp + 50) / 100;
        if (iw > 0) {
            fill_rect(127, 18, (int16_t)iw, 6, V1_COL_INK);
        }
    }
}

/* Blit one 56 px clock glyph at cell origin (cx, cy) into the active strip.
 * The 12 glyphs come from font_clock_56 (Noto Sans TC Medium 500, 1-bpp). */
static void clock_glyph_blit(int16_t cx, int16_t cy, char ch)
{
    const clock_glyph_t *g = font_clock_56_glyph((uint32_t)(unsigned char)ch);
    if (g == NULL || s_strip_rows <= 0) {
        return;
    }
    const uint8_t *bits = font_clock_56_bits();
    uint16_t wire = wire_of(V1_COL_INK);
    int16_t gx = (int16_t)(cx + g->x0);
    int16_t gy = (int16_t)(cy + g->y0);
    for (int16_t r = 0; r < (int16_t)g->h; r++) {
        int16_t y = (int16_t)(gy + r);
        if (y < s_strip_y0 || y >= s_strip_y0 + s_strip_rows) {
            continue;
        }
        uint16_t *dst = &s_band[(y - s_strip_y0) * s_strip_w];
        for (int16_t c = 0; c < (int16_t)g->w; c++) {
            uint32_t bit = (uint32_t)g->off + (uint32_t)r * (uint32_t)g->w +
                           (uint32_t)c;
            if (((bits[bit >> 3] >> (7 - (bit & 7))) & 1u) == 0u) {
                continue;
            }
            int16_t x = (int16_t)(gx + c);
            if (x < s_strip_x0 || x >= s_strip_x0 + s_strip_w) {
                continue;
            }
            dst[x - s_strip_x0] = wire;
        }
    }
}

/* Compose one 8-row strip (y0..y0+7) of the clock band into s_band:
 * background clear + the five cells h1 h2 : m1 m2. The caller flushes. */
static void clock_clock_strip(int16_t y0, int hh, int mm, bool valid)
{
    char d[5];
    if (valid) {
        d[0] = (char)('0' + (hh / 10) % 10);
        d[1] = (char)('0' + hh % 10);
        d[2] = ':';
        d[3] = (char)('0' + (mm / 10) % 10);
        d[4] = (char)('0' + mm % 10);
    } else {
        d[0] = '-';
        d[1] = '-';
        d[2] = ':';
        d[3] = '-';
        d[4] = '-';
    }
    band_begin(V06_CLK_CLOCK_X, y0, V06_CLK_CLOCK_W, BAND_ROWS);
    fill_rect(V06_CLK_CLOCK_X, y0, V06_CLK_CLOCK_W, BAND_ROWS, V1_COL_BG);
    clock_glyph_blit(V06_CLK_CELL_X_H1, V06_CLK_CLOCK_Y, d[0]);
    clock_glyph_blit(V06_CLK_CELL_X_H2, V06_CLK_CLOCK_Y, d[1]);
    clock_glyph_blit(V06_CLK_CELL_X_COLON, V06_CLK_CLOCK_Y, d[2]);
    clock_glyph_blit(V06_CLK_CELL_X_M1, V06_CLK_CLOCK_Y, d[3]);
    clock_glyph_blit(V06_CLK_CELL_X_M2, V06_CLK_CLOCK_Y, d[4]);
    band_end();
    if (!s_port->draw(s_port->ctx, V06_CLK_CLOCK_X, y0,
                      (int16_t)(V06_CLK_CLOCK_X + V06_CLK_CLOCK_W),
                      (int16_t)(y0 + BAND_ROWS), s_band)) {
        s_draw_err++;
        ESP_LOGE(TAG, "clock band y=%d draw failed (%lu total)", (int)y0,
                 (unsigned long)s_draw_err);
    } else if (!s_port->flush_wait(s_port->ctx, 100)) {
        s_draw_err++;
    }
}

/* 7 strips: y = 110,118,...,158 (ends exactly at 166). */
static void clock_band_draw(int hh, int mm, bool valid)
{
    for (int i = 0; i < V06_CLK_CLOCK_H / BAND_ROWS; i++) {
        clock_clock_strip((int16_t)(V06_CLK_CLOCK_Y + i * BAND_ROWS), hh, mm,
                          valid);
    }
}

void render_clock_band(int hh, int mm, bool valid)
{
    if (s_port == NULL) {
        return;
    }
    s_prev.valid = 0;
    clock_band_draw(hh, mm, valid);
}

void render_clock_batt(int batt_pct)
{
    static const int16_t ys[3] = { 12, 20, 28 };
    static const int16_t hs[3] = { 8, 8, 6 };
    if (s_port == NULL) {
        return;
    }
    s_prev.valid = 0;
    for (int i = 0; i < 3; i++) {
        band_begin(V06_CLK_BATT_MASK_X, ys[i], V06_CLK_BATT_MASK_W, hs[i]);
        fill_rect(V06_CLK_BATT_MASK_X, ys[i], V06_CLK_BATT_MASK_W, hs[i],
                  V1_COL_BG);
        clock_batt_paint(batt_pct);
        band_end();
        if (!s_port->draw(s_port->ctx, V06_CLK_BATT_MASK_X, ys[i],
                          (int16_t)(V06_CLK_BATT_MASK_X + V06_CLK_BATT_MASK_W),
                          (int16_t)(ys[i] + hs[i]), s_band)) {
            s_draw_err++;
            ESP_LOGE(TAG, "batt strip y=%d draw failed (%lu total)",
                     (int)ys[i], (unsigned long)s_draw_err);
        } else if (!s_port->flush_wait(s_port->ctx, 100)) {
            s_draw_err++;
        }
    }
}

/* Full CARD_CLOCK frame: bg, battery row, status dot, footer and the clock
 * band; no title, no separator, no face (AC-16(a)(c)(d)). */
void render_clock_card(int hh, int mm, bool valid, int batt_pct)
{
    if (s_port == NULL) {
        return;
    }
    s_prev.valid = 0;
    band_end();
    fill_rect(0, 0, SCREEN_W, SCREEN_H, V1_COL_BG);
    clock_batt_paint(batt_pct);
    fill_ellipse(218, 14, 8, 8, V1_COL_ACCENT);                  /* status_dot */
    draw_footer("長按 OK 返回");
    clock_band_draw(hh, mm, valid);
}

/* ====================== WIFISET-V1 scenes (v0.5.3) ======================= */

/* DESIGN §3.2-3.6 rows (16 px text cells) */
#define WS_TITLE_Y       10   /* band 8..30   */
#define WS_HINT_Y       232   /* band 232..248 */
#define WS_PASS_Y       254   /* band 254..270 */
#define WS_SSID_Y       272   /* band 272..288 */
#define WS_JOIN_TITLE_Y 132   /* centred block */
#define WS_JOIN_SSID_Y  160
#define WS_JOIN_DOT_Y   202
#define WS_OK_TITLE_Y    48   /* band 48..64   */
#define WS_OK_SSID_Y     96   /* band 96..112  */
#define WS_OK_IP_Y      128   /* band 128..144 */
#define WS_OK_HINT_Y    180   /* band 180..196 */

int16_t render_text_width(const char *s)
{
    return font_ui_text_width(s);
}

static size_t utf8_step(const char *p)
{
    unsigned char b = (unsigned char)*p;
    if (b < 0x80u) {
        return 1;
    }
    if ((b >> 5) == 0x6u) {
        return 2;
    }
    if ((b >> 4) == 0xEu) {
        return 3;
    }
    if ((b >> 3) == 0x1Eu) {
        return 4;
    }
    return 1;
}

size_t wifi_fit_text(const char *in, char *out, size_t cap, int16_t max_px)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    if (in == NULL) {
        out[0] = '\0';
        return 0;
    }
    size_t n = strlen(in);
    if (font_ui_text_width(in) <= max_px) {
        size_t cp = (n < cap) ? n : cap - 1;
        memcpy(out, in, cp);
        out[cp] = '\0';
        return cp;
    }
    static const char ELL[] = "\xE2\x80\xA6";   /* U+2026 */
    const size_t ell = sizeof(ELL) - 1;          /* 3 bytes */
    if (cap <= ell) {
        out[0] = '\0';
        return 0;
    }
    char tmp[96];
    size_t best = 0;
    size_t cut = 0;
    while (in[cut] != '\0') {
        cut += utf8_step(in + cut);
        if (cut + ell + 1 > sizeof tmp || cut + ell + 1 > cap) {
            break;
        }
        memcpy(tmp, in, cut);
        memcpy(tmp + cut, ELL, ell + 1);
        if ((int16_t)font_ui_text_width(tmp) <= max_px) {
            best = cut;
        } else {
            break;
        }
    }
    if (best == 0) {
        out[0] = '\0';
        return 0;
    }
    memcpy(out, in, best);
    memcpy(out + best, ELL, ell + 1);
    return best + ell;
}

/* centred text line on the black WiFi-setting background */
static void wifi_text(int16_t y, const char *s, uint16_t col)
{
    text_draw(SCREEN_W / 2, y, s, col, ANCHOR_MT, V1_COL_BG);
}

/* QR symbol: white box [28,213)x[40,225) (185x185) + 29x29 modules at
 * s = 5 px from (48,60).  Band-composed in 24 draws of 8 rows (rows 40..224);
 * never materialised as a 185x185 RGB565 block (68,450 B) - SPEC §5. */
static void wifi_qr_paint(const wifi_qr_t *qr)
{
    const uint16_t wbg = wire_of(V1_COL_BG);
    const uint16_t wwhite = wire_of(V1_COL_FACE);   /* 0xEF9D white */
    const uint16_t wblack = wire_of(V1_COL_BG);     /* 0x0000 black */
    for (int16_t by = WIFI_QR_BOX_Y; by < WIFI_QR_BOX_Y + WIFI_QR_BOX_PX;
         by = (int16_t)(by + BAND_ROWS)) {
        for (int16_t r = 0; r < BAND_ROWS; r++) {
            int16_t row = (int16_t)(by + r);
            uint16_t *line = &s_band[r * SCREEN_W];
            for (int16_t x = 0; x < SCREEN_W; x++) {
                line[x] = wbg;
            }
            if (row < WIFI_QR_BOX_Y || row >= WIFI_QR_BOX_Y + WIFI_QR_BOX_PX) {
                continue;
            }
            for (int16_t x = WIFI_QR_BOX_X; x < WIFI_QR_BOX_X + WIFI_QR_BOX_PX; x++) {
                line[x] = wwhite;
            }
            if (row < WIFI_QR_SYM_Y || row >= WIFI_QR_SYM_Y + WIFI_QR_SYMBOL_PX) {
                continue;
            }
            int my = (row - WIFI_QR_SYM_Y) / WIFI_QR_MODULE_PX;
            for (int mx = 0; mx < WIFI_QR_SIZE; mx++) {
                if (!wifi_qr_module(qr, mx, my)) {
                    continue;
                }
                int16_t x0 = (int16_t)(WIFI_QR_SYM_X + mx * WIFI_QR_MODULE_PX);
                for (int16_t dx = 0; dx < WIFI_QR_MODULE_PX; dx++) {
                    line[x0 + dx] = wblack;
                }
            }
        }
        if (!s_port->draw(s_port->ctx, 0, by, SCREEN_W,
                          (int16_t)(by + BAND_ROWS), s_band)) {
            s_draw_err++;
            ESP_LOGE(TAG, "wifi qr band y=%d draw failed (%lu total)",
                     (int)by, (unsigned long)s_draw_err);
            continue;
        }
        if (!s_port->flush_wait(s_port->ctx, 100)) {
            s_draw_err++;
        }
    }
}

/* Paints the WiFi Setting scene WITHOUT the QR symbol (bg + all text). */
void render_wifi_text(const wifi_view_t *v)
{
    if (s_port == NULL || v == NULL) {
        return;
    }
    s_prev.valid = 0;                  /* the panel no longer shows HOME */
    fill_rect(0, 0, SCREEN_W, SCREEN_H, V1_COL_BG);

    char buf[96];
    char fit[64];
    const char *ssid = (v->ssid != NULL) ? v->ssid : "";

    switch (v->scene) {
    case WIFI_SCENE_QR:
    case WIFI_SCENE_WAIT: {
        const char *ap_ssid = (v->ap_ssid != NULL) ? v->ap_ssid : "";
        const char *ap_pass = (v->ap_pass != NULL) ? v->ap_pass : "";
        wifi_text(WS_TITLE_Y, "WiFi Setting", V1_COL_INK);
        wifi_text(WS_HINT_Y, (v->scene == WIFI_SCENE_QR)
                                 ? "掃描 QR 加入 Wi-Fi"
                                 : "已連線，請在手機完成設定",
                  V1_COL_INK);
        snprintf(buf, sizeof buf, "密碼 %s", ap_pass);
        wifi_text(WS_PASS_Y, buf, V1_COL_ACCENT);
        /* SSID line `Wi-Fi <ap-ssid>`; when the full line would exceed the
         * 240 px screen the bare SSID is printed instead (SPEC §3.2). */
        snprintf(buf, sizeof buf, "Wi-Fi %s", ap_ssid);
        if (font_ui_text_width(buf) > SCREEN_W) {
            snprintf(buf, sizeof buf, "%s", ap_ssid);
        }
        wifi_text(WS_SSID_Y, buf, V1_COL_INK);
        draw_footer("長按 OK 返回");
        break;
    }
    case WIFI_SCENE_JOIN:
        wifi_text(WS_JOIN_TITLE_Y, "連線中…", V1_COL_INK);
        wifi_fit_text(ssid, fit, sizeof fit, SCREEN_W - 16);
        wifi_text(WS_JOIN_SSID_Y, fit, V1_COL_INK);
        fill_rr((int16_t)(SCREEN_W / 2 - 20), WS_JOIN_DOT_Y, 8, 8, 4,
                V1_COL_ACCENT);
        fill_rr((int16_t)(SCREEN_W / 2 - 4), WS_JOIN_DOT_Y, 8, 8, 4,
                V1_COL_SAGE);
        fill_rr((int16_t)(SCREEN_W / 2 + 12), WS_JOIN_DOT_Y, 8, 8, 4,
                V1_COL_SAGE);
        draw_footer("長按 OK 返回");
        break;
    case WIFI_SCENE_OK:
    case WIFI_SCENE_DONE:
        wifi_text(WS_OK_TITLE_Y, "已連線", V1_COL_SAGE);
        wifi_fit_text(ssid, fit, sizeof fit, SCREEN_W - 16);
        wifi_text(WS_OK_SSID_Y, fit, V1_COL_INK);
        snprintf(buf, sizeof buf, "IP %s",
                 (v->ip != NULL && v->ip[0] != '\0') ? v->ip : "--");
        wifi_text(WS_OK_IP_Y, buf, V1_COL_ACCENT);
        if (v->scene == WIFI_SCENE_DONE) {
            wifi_text(WS_OK_HINT_Y, "OK 重新設定", V1_COL_INK);
        }
        draw_footer("長按 OK 返回");
        break;
    case WIFI_SCENE_FAIL_PASS:
    case WIFI_SCENE_FAIL_NOTFOUND:
    case WIFI_SCENE_FAIL_OTHER:
    case WIFI_SCENE_TIMEOUT: {
        const char *big = "連線失敗";
        const char *small = NULL;
        if (v->scene == WIFI_SCENE_FAIL_PASS) {
            big = "無法連線";
            small = "密碼錯誤？";
        } else if (v->scene == WIFI_SCENE_FAIL_NOTFOUND) {
            big = "找不到此 Wi-Fi";
            small = "請用 2.4 GHz";
        } else if (v->scene == WIFI_SCENE_TIMEOUT) {
            big = "逾時";
            small = "按 OK 重試";
        }
        wifi_text(WS_OK_TITLE_Y, big, V1_COL_INK);
        if (small != NULL) {
            wifi_text(WS_OK_SSID_Y, small, V1_COL_INK);
        }
        wifi_text(WS_OK_HINT_Y, "OK 重試", V1_COL_ACCENT);
        draw_footer("長按 OK 返回");
        break;
    }
    case WIFI_SCENE_NONE:
    default:
        break;
    }
}

/* Paints ONLY the QR symbol box: white 185x185 patch [28,213)x[40,225) and
 * the 29x29 modules (s=5) from (48,60) in 24 band-compose draws of 8 rows.
 * The device times exactly this call for `wf: qr draw ms=` (SPEC §4.5:
 * "QR 繪完（24 band compose 完成）"). */
void render_wifi_qr(const char *ap_ssid, const char *ap_pass)
{
    if (s_port == NULL) {
        return;
    }
    char payload[64];
    wifi_qr_t qr;
    if (ap_ssid == NULL || ap_pass == NULL) {
        return;
    }
    if (wifi_qr_payload(ap_ssid, ap_pass, payload, sizeof payload) <= 0) {
        return;
    }
    if (!wifi_qr_encode(payload, &qr)) {
        return;
    }
    wifi_qr_paint(&qr);
}

/* Full scene = text part then (for ws_qr / ws_wait) the QR last. */
void render_wifi(const wifi_view_t *v)
{
    render_wifi_text(v);
    if (v != NULL && (v->scene == WIFI_SCENE_QR ||
                      v->scene == WIFI_SCENE_WAIT)) {
        render_wifi_qr(v->ap_ssid, v->ap_pass);
    }
}
