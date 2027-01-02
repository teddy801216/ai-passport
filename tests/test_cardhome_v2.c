/* test_cardhome_v2.c - L0/L1 host test for the CARDHOME v2 BENTO home
 * renderer (design-cardhome-v2 v0.4.1 §3/§4/§8, RAK-42).
 *
 * Drives the real app_render.c through a canvas render_port (no stubs of
 * drawing logic) and checks:
 *   - the v2 geometry table (home_v2_layout): four 88x80 tiles at
 *     (28,84)/(124,84)/(28,172)/(124,172) with an 8/8 gap, ring bbox +4
 *     (96x88), icon box (tile.x+28, tile.y+12) 32x32, title box
 *     [28,130)x[18,38), battery mask M [152,240)x[0,40) and envelope
 *     B [156,228)x[14,34); the 5 palette tokens (AC-1)
 *   - the four selection states AC-1..AC-8: 5-colour palette gate over the
 *     whole frame (mask included, HW ORANGE 0 px), title ink inside the
 *     title box with the DESIGN §3.2 fw ink counts, battery ink non-empty
 *     inside B with M\B all BG and the v0.7 rail remnants BG, tile fills +
 *     T8 stair (rows from the DESIGN formula) + 8 px gaps, ring ink 984 px
 *     outside the tile rect + 24 px inside the corner stairs = 1008 px
 *     BONE, the 32x32 icons bit-exact against icons.json packed128
 *     (+sha256 pin), labels inside the §3.2 fw envelopes with the fw ink
 *     counts, icon/label clearance rows 44..49 and the footer ink envelope
 *   - AC-9: partial repaint equals the full frame (0 px diff) for all 12
 *     sel transitions, a battery change and the no-base-frame path;
 *     consecutive full states differ only inside old ring bbox, new ring
 *     bbox, the title box and the mask M (2<->3 includes the g descender
 *     rows 34..36 inside the box)
 *   - AC-15: string widths (35/43/71/35/97/164) and the ink counts above
 *     prove every glyph is in the font subset (a tofu cell would change
 *     the ink)
 * With an output directory argument it writes the 4 CARDHOME v2 host-golden
 * `.raw` files (chv2_home_sel_face|clock|poke|wifi.raw, 240x320 RGB565_BE).
 *
 * Usage: test_cardhome_v2 [outdir]
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "app_render.h"
#include "font_ui.h"
#include "render_port.h"
#include "wifi_sm.h"
#include "wifiset_golden.h"

/* device wiring must not be pulled in on host */
const render_port_t *render_port_esp_lcd(void) { return NULL; }

#define W 240
#define H 320
#define V2_GOLDEN_BATT 70   /* design-ref BATT=70 (battery area is masked) */

static uint16_t s_canvas[H][W];      /* wire (byte-swapped) values as drawn */
static uint32_t s_draws;
static uint32_t s_draw_px;
static bool s_in_flight;
static int s_fails;
static uint16_t s_snap[H][W];
static uint16_t s_states[4][H][W];

static void expect(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s\n", what);
        s_fails++;
    }
}

static bool canvas_draw(void *ctx, int16_t x0, int16_t y0, int16_t x1,
                        int16_t y1, const uint16_t *pixels)
{
    (void)ctx;
    if (!(x0 >= 0 && y0 >= 0 && x1 > x0 && y1 > y0 && x1 <= W && y1 <= H)) {
        return false;
    }
    if (s_in_flight) {
        return false;                /* buffer reused before flush_wait */
    }
    int16_t w = (int16_t)(x1 - x0), h = (int16_t)(y1 - y0);
    if ((int32_t)w * h > W * 8) {
        return false;                /* no draw bigger than one 8-row band */
    }
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            s_canvas[y][x] = pixels[(y - y0) * w + (x - x0)];
        }
    }
    s_in_flight = true;
    s_draws++;
    s_draw_px += (uint32_t)w * (uint32_t)h;
    return true;
}

static bool canvas_flush_wait(void *ctx, uint32_t timeout_ms)
{
    (void)ctx;
    (void)timeout_ms;
    s_in_flight = false;
    return true;
}

static const render_port_t s_canvas_port = {
    .draw = canvas_draw,
    .flush_wait = canvas_flush_wait,
    .ctx = NULL,
};

static uint16_t wire_of(uint16_t col)
{
    return (uint16_t)((col << 8) | (col >> 8));
}

static uint16_t px(int x, int y)
{
    assert(x >= 0 && x < W && y >= 0 && y < H);
    return wire_of(s_canvas[y][x]);
}

static void clear_canvas(void)
{
    memset(s_canvas, 0, sizeof(s_canvas));
    s_draws = 0;
    s_draw_px = 0;
}

static void dirty_canvas(void)
{
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            s_canvas[y][x] = wire_of(0x1234u);
        }
    }
    s_draws = 0;
    s_draw_px = 0;
}

static void snapshot(uint16_t dst[H][W])
{
    memcpy(dst, s_canvas, sizeof(s_canvas));
}

static int diff_canvas(const uint16_t ref[H][W])
{
    int n = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            if (s_canvas[y][x] != ref[y][x]) {
                n++;
            }
        }
    }
    return n;
}

static char s_outdir[400];

static void write_raw(const char *scene_id)
{
    if (s_outdir[0] == '\0') {
        return;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.raw", s_outdir, scene_id);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint16_t v = px(x, y);   /* logical RGB565 */
            uint8_t be[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xFF) };
            assert(fwrite(be, 1, 2, f) == 2);
        }
    }
    fclose(f);
}

/* -------------------------- icons.json pins (AC-5) ----------------------- */

static const char *const s_icon_hex[4] = {
    "01ffff8007ffffe01ffffff83ffffffc3ffffffc7ffffffe7ffffffeffffffffffffffffff1ff8fffe0ff07ffe0ff07ffe0ff07ffe0ff07ffe0ff07ffe0ff07ffe0ff07ffe0ff07fff1ff8ffffffffffffffffffffffffffff9ff9ffff8ff1ffff83c1ff7fc003fe7fe007fe3ff81ffc3ffffffc1ffffff807ffffe001ffff80",
    "000ff000007ffe0001ffff8003f00fc007c003e00f0000f01e01c0783c01c03c3801c01c7801c01e7001c00e7001c00ee001c007e001c007e003e007e003ff87e003ff87e003ff87e003e007e00000077000000e7000000e7800001e3800001c3c00003c1e0000780f0000f007c003e003f00fc001ffff80007ffe00000ff000",
    "000000000000000000000000000000000000000007ffffe01ffffff83ffffffc7c00003e7000000ef00001ffe1c001f7e1c001f7e1c001f7eff001f7eff00007eff00007e1c001f7e1c001f7e1c001f7e1c001f7f00001ff7000000e7c00003e3ffffffc1ffffff807ffffe00000000000000000000000000000000000000000",
    "00000000000000000000000000000000000000000000000000000000000ff000007ffe0001ffff8007f00fe00f8001f01e0000781c1ff838087ffe1000ffff0003f00fc001c003800087e100001ff800003ffc00001c38000003c0000007e0000007e0000007e0000007e0000003c00000000000000000000000000000000000",
};
static const char *const s_icon_sha[4] = {
    "fcba5f405b16bfa515e4ac488719eba36cd05960c77683d11dfb31c8df5c381a",
    "0161957388da9ded628067bfc8446c39643c50ecf87367fe35ffb09cdf2d5fd5",
    "9e6e106a44b46fc2b0e7a91d46215e9e59f98cda896d363267736b2c14b79afa",
    "5130bb8ab644991d53224dcc36842202f8fe796f035ea4152872d9167b79215f",
};
static const int s_icon_ink[4] = { 800, 339, 355, 206 };
static uint8_t s_icons[4][128];

static void decode_icons(void)
{
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 128; j++) {
            char b[3] = { s_icon_hex[i][2 * j], s_icon_hex[i][2 * j + 1], 0 };
            unsigned v = 0;
            assert(sscanf(b, "%2x", &v) == 1);
            s_icons[i][j] = (uint8_t)v;
        }
        char hex[65];
        wf_sha256_hex(s_icons[i], 128, hex);
        char msg[80];
        snprintf(msg, sizeof(msg), "icons.json pm_icon[%d] packed128_sha256", i);
        expect(strcmp(hex, s_icon_sha[i]) == 0, msg);
        int ink = 0;
        for (int j = 0; j < 128; j++) {
            for (int b = 0; b < 8; b++) {
                ink += (s_icons[i][j] >> b) & 1;
            }
        }
        snprintf(msg, sizeof(msg), "icons.json pm_icon[%d] ink == %d", i,
                 s_icon_ink[i]);
        expect(ink == s_icon_ink[i], msg);
    }
}

/* ------------------------ DESIGN §3.1 stair formula ---------------------- */
/* inset(dy) = round(r - sqrt(r^2 - (r-dy-0.5)^2)) in pure integer maths:
 * 4*r^2 - (2r-2dy-1)^2 = N; floor((2r+1-sqrt(N))/2) with the exact-square
 * and even-numerator cases.  Independent of the renderer's frozen tables. */
static int isqrt_i(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v) {
        r++;
    }
    return r;
}

static int stair_formula(int r, int dy)
{
    int n = 4 * r * r - (2 * r - 2 * dy - 1) * (2 * r - 2 * dy - 1);
    int k = isqrt_i(n);
    int u = 2 * r + 1 - k;
    if (k * k == n) {
        return u / 2;
    }
    return (u % 2 == 0) ? u / 2 - 1 : u / 2;
}

static int t_inset(int row, int h, int r)
{
    int in = 0;
    if (row < r) {
        in = stair_formula(r, row);
    }
    if (h - 1 - row < r) {
        int b = stair_formula(r, h - 1 - row);
        if (b > in) {
            in = b;
        }
    }
    return in;
}

static const int16_t s_tile_x[4] = { 28, 124, 28, 124 };
static const int16_t s_tile_y[4] = { 84, 84, 172, 172 };

/* expected selection ring pixel of tile `sel` (DESIGN §3.1: outer T12 shape
 * [x0-4,x1+4) minus the cut T9 shape [x0-1,x1+1)) */
static bool ring_pixel(int sel, int x, int y)
{
    int tx0 = s_tile_x[sel], ty0 = s_tile_y[sel];
    int tx1 = tx0 + 88, ty1 = ty0 + 80;
    int ox0 = tx0 - 4, oy0 = ty0 - 4, ox1 = tx1 + 4, oy1 = ty1 + 4;
    if (x < ox0 || x >= ox1 || y < oy0 || y >= oy1) {
        return false;
    }
    int oi = t_inset(y - oy0, oy1 - oy0, 12);
    if (x < ox0 + oi || x >= ox1 - oi) {
        return false;
    }
    int cx0 = tx0 - 1, cy0 = ty0 - 1, cx1 = tx1 + 1, cy1 = ty1 + 1;
    if (y >= cy0 && y < cy1) {
        int ci = t_inset(y - cy0, cy1 - cy0, 9);
        if (x >= cx0 + ci && x < cx1 - ci) {
            return false;
        }
    }
    return true;
}

/* ---------------------------- geometry (DESIGN §3) ---------------------- */

static void check_layout(void)
{
    home_v2_layout_t L;
    home_v2_layout(&L);
    expect(V2_TILE_W == 88 && V2_TILE_H == 80, "tile 88x80");
    expect(V2_RING_OUT == 4 && V2_RING_R == 12 && V2_RING_CUT_R == 9,
           "ring bbox +4 T12/T9");
    expect(V2_ICON_SIZE == 32 && V2_ICON_DX == 28 && V2_ICON_DY == 12,
           "icon 32x32 at tile+28/+12");
    expect(V2_LABEL_DY == 49, "label cell y = tile.y+49");
    expect(V2_TITLE_X == 28 && V2_TITLE_Y == 19, "title pen 28 cell y 19");
    expect(V2_FOOTER_X == 38 && V2_FOOTER_Y == 296, "footer pen 38 cell y 296");
    for (int i = 0; i < 4; i++) {
        char msg[96];
        snprintf(msg, sizeof(msg), "tile[%d] = [%d,%d) 88x80", i,
                 s_tile_x[i], s_tile_y[i]);
        expect(L.tile[i].x == s_tile_x[i] && L.tile[i].y == s_tile_y[i] &&
               L.tile[i].w == 88 && L.tile[i].h == 80, msg);
        snprintf(msg, sizeof(msg), "ring[%d] bbox = tile +/- 4", i);
        expect(L.ring[i].x == s_tile_x[i] - 4 &&
               L.ring[i].y == s_tile_y[i] - 4 &&
               L.ring[i].w == 96 && L.ring[i].h == 88, msg);
        snprintf(msg, sizeof(msg), "icon[%d] box 32x32 at tile+28/+12", i);
        expect(L.icon[i].x == s_tile_x[i] + 28 &&
               L.icon[i].y == s_tile_y[i] + 12 &&
               L.icon[i].w == 32 && L.icon[i].h == 32, msg);
    }
    expect(L.tile[0].x + 88 + 8 == L.tile[1].x, "horizontal gap 8");
    expect(L.tile[0].y + 80 + 8 == L.tile[2].y, "vertical gap 8");
    expect(L.title_box.x == 28 && L.title_box.y == 18 &&
           L.title_box.w == 102 && L.title_box.h == 20,
           "title box [28,130)x[18,38)");
    expect(L.batt_mask.x == 152 && L.batt_mask.y == 0 &&
           L.batt_mask.w == 88 && L.batt_mask.h == 40,
           "battery mask M [152,240)x[0,40)");
    expect(L.batt_env.x == 156 && L.batt_env.y == 14 &&
           L.batt_env.w == 72 && L.batt_env.h == 20,
           "battery envelope B [156,228)x[14,34)");
    /* DESIGN §3 palette: five tokens, round-half-up RGB565 */
    expect(V2_COL_BG == 0x0000u, "COL_BG 0x0000");
    expect(V2_COL_BONE == 0xEF5Cu, "COL_BONE 0xEF5C");
    expect(V2_COL_SLATE == 0xA536u, "COL_SLATE 0xA536");
    expect(V2_COL_GRAPHITE == 0x1906u, "COL_GRAPHITE 0x1906");
    expect(V2_COL_CORAL == 0xE268u, "COL_CORAL 0xE268");
    expect(V06_AVAIL_FACE == 1 && V06_AVAIL_CLOCK == 2 &&
           V06_AVAIL_POKEMCP == 4 && V06_AVAIL_WIFI == 8 &&
           V06_AVAIL_ALL == 15, "available mask bits");
    /* the DESIGN stair tables (formula, not the renderer tables) */
    const int t8[8] = { 5, 3, 2, 1, 1, 0, 0, 0 };
    const int t12[12] = { 9, 6, 5, 4, 3, 2, 1, 1, 1, 0, 0, 0 };
    const int t9[9] = { 6, 4, 3, 2, 1, 1, 0, 0, 0 };
    for (int i = 0; i < 8; i++) {
        expect(stair_formula(8, i) == t8[i], "T8 from DESIGN formula");
    }
    for (int i = 0; i < 12; i++) {
        expect(stair_formula(12, i) == t12[i], "T12 from DESIGN formula");
    }
    for (int i = 0; i < 9; i++) {
        expect(stair_formula(9, i) == t9[i], "T9 from DESIGN formula");
    }
}

/* -------------------------- palette gate (AC-1) ------------------------- */

static const uint16_t s_palette[5] = {
    V2_COL_BG, V2_COL_BONE, V2_COL_SLATE, V2_COL_GRAPHITE, V2_COL_CORAL
};

static int palette_violations(void)
{
    int bad = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint16_t v = px(x, y);
            bool ok = false;
            for (int i = 0; i < 5; i++) {
                if (v == s_palette[i]) {
                    ok = true;
                    break;
                }
            }
            if (!ok) {
                bad++;
            }
        }
    }
    return bad;
}

static int count_col(uint16_t col, int x0, int y0, int x1, int y1)
{
    int n = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            if (px(x, y) == col) {
                n++;
            }
        }
    }
    return n;
}

static int count_nonbg(int x0, int y0, int x1, int y1)
{
    int n = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            if (px(x, y) != V2_COL_BG) {
                n++;
            }
        }
    }
    return n;
}

static void ink_bbox(uint16_t col, int x0, int y0, int x1, int y1,
                     int *bx0, int *by0, int *bx1, int *by1)
{
    int a = 1000, b = 1000, c = -1, d = -1;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            if (px(x, y) == col) {
                if (x < a) a = x;
                if (x > c) c = x;
                if (y < b) b = y;
                if (y > d) d = y;
            }
        }
    }
    *bx0 = a;
    *by0 = b;
    *bx1 = c;
    *by1 = d;
}

/* ------------------------- state checks (AC-1..AC-8) -------------------- */

static const uint16_t s_fill[4] = { V2_COL_BONE, V2_COL_CORAL,
                                    V2_COL_GRAPHITE, V2_COL_SLATE };
static const uint16_t s_glyph[4] = { V2_COL_BG, V2_COL_BG,
                                     V2_COL_BONE, V2_COL_BG };
static const int s_title_ink[4] = { 119, 152, 238, 349 };
static const int s_title_x0[4] = { 30, 29, 30, 28 };
static const int s_title_x1[4] = { 61, 70, 97, 124 };
static const int s_title_y0[4] = { 21, 20, 20, 21 };
static const int s_title_y1[4] = { 32, 32, 32, 36 };
static const int s_label_ink[4] = { 119, 152, 238, 135 };
static const int s_label_x0[4] = { 29, 24, 11, 27 };
static const int s_label_x1[4] = { 60, 65, 78, 58 };
static const int s_label_y0[4] = { 51, 50, 50, 51 };
static const int s_label_y1[4] = { 62, 62, 62, 62 };

static void check_state(uint8_t sel)
{
    char msg[160];
    home_v2_layout_t L;
    home_v2_layout(&L);
    clear_canvas();
    render_home_grid(sel, V06_AVAIL_ALL, V2_GOLDEN_BATT);
    snprintf(msg, sizeof(msg), "sel=%u: draw errors", sel);
    expect(render_draw_error_count() == 0, msg);

    /* AC-1: 5-colour palette over the whole frame (mask included) */
    snprintf(msg, sizeof(msg), "sel=%u: AC-1 5-colour palette gate", sel);
    expect(palette_violations() == 0, msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-1 HW ORANGE #CC4D22 0 px", sel);
    expect(count_col(0xCA64u, 0, 0, W, H) == 0, msg);

    /* AC-2: status bar left = selected card full name (BONE) */
    int tx0, ty0, tx1, ty1;
    ink_bbox(V2_COL_BONE, 28, 18, 130, 38, &tx0, &ty0, &tx1, &ty1);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 title ink bbox", sel);
    expect(tx0 == s_title_x0[sel] && tx1 == s_title_x1[sel] &&
           ty0 == s_title_y0[sel] && ty1 == s_title_y1[sel], msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 title ink count %d", sel,
             s_title_ink[sel]);
    expect(count_col(V2_COL_BONE, 28, 18, 130, 38) == s_title_ink[sel], msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 no stray ink left of mask", sel);
    expect(count_nonbg(0, 0, 152, 40) == s_title_ink[sel], msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 rows 40..80 BG", sel);
    expect(count_nonbg(0, 40, W, 80) == 0, msg);

    /* AC-2: battery ink inside B, M\B all BG, no v0.7 rail remnants */
    int env_ink = 0, m_out = 0;
    for (int y = 0; y < 40; y++) {
        for (int x = 152; x < W; x++) {
            bool inb = (x >= 156 && x < 228 && y >= 14 && y < 34);
            if (inb) {
                if (px(x, y) != V2_COL_BG) {
                    env_ink++;
                }
            } else if (px(x, y) != V2_COL_BG) {
                m_out++;
            }
        }
    }
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 battery ink non-empty", sel);
    expect(env_ink > 0, msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 M\\B all BG (%d)", sel, m_out);
    expect(m_out == 0, msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 no rail remnant rows 12..14",
             sel);
    expect(count_nonbg(184, 12, 232, 14) == 0, msg);
    snprintf(msg, sizeof(msg), "sel=%u: AC-2 no rail remnant x 228..232", sel);
    expect(count_nonbg(228, 12, 232, 32) == 0, msg);

    /* AC-3: tile fill + T8 stair rows (top 8 / bottom 8) + 8 px gaps */
    for (int i = 0; i < 4; i++) {
        int x0 = s_tile_x[i], y0 = s_tile_y[i];
        uint16_t fill = s_fill[i];
        snprintf(msg, sizeof(msg), "sel=%u: AC-3 tile %d fill", sel, i);
        expect(px(x0 + 8, y0 + 40) == fill && px(x0 + 80, y0 + 40) == fill &&
               px(x0 + 44, y0 + 6) == fill, msg);
        for (int dy = 0; dy < 8; dy++) {
            int yy[2] = { y0 + dy, y0 + 79 - dy };
            for (int k = 0; k < 2; k++) {
                int ins = t_inset(dy, 80, 8);
                for (int xx = x0; xx < x0 + 88; xx++) {
                    uint16_t want;
                    bool rp = (i == sel) && ring_pixel(sel, xx, yy[k]);
                    if (rp) {
                        want = V2_COL_BONE;
                    } else if (xx >= x0 + ins && xx < x0 + 88 - ins) {
                        want = fill;
                    } else {
                        want = V2_COL_BG;
                    }
                    if (px(xx, yy[k]) != want) {
                        snprintf(msg, sizeof(msg),
                                 "sel=%u: AC-3 tile %d stair row %d x=%d",
                                 sel, i, dy, xx);
                        expect(0, msg);
                        dy = 8;      /* one report per tile is enough */
                        break;
                    }
                }
            }
        }
    }
    for (int y = 84; y < 252; y++) {
        for (int x = 116; x < 124; x++) {
            uint16_t want = ring_pixel(sel, x, y) ? V2_COL_BONE : V2_COL_BG;
            if (px(x, y) != want) {
                snprintf(msg, sizeof(msg), "sel=%u: AC-3 h-gap at %d,%d",
                         sel, x, y);
                expect(0, msg);
                y = 252;
                break;
            }
        }
    }
    for (int y = 164; y < 172; y++) {
        for (int x = 28; x < 212; x++) {
            uint16_t want = ring_pixel(sel, x, y) ? V2_COL_BONE : V2_COL_BG;
            if (px(x, y) != want) {
                snprintf(msg, sizeof(msg), "sel=%u: AC-3 v-gap at %d,%d",
                         sel, x, y);
                expect(0, msg);
                y = 172;
                break;
            }
        }
    }

    /* AC-4: ring pixel exact against the DESIGN T12/T9 geometry */
    {
        const home_rect_t *b = &L.ring[sel];
        int ring_out = 0, ring_in = 0, bad = 0;
        for (int y = b->y; y < b->y + b->h; y++) {
            for (int x = b->x; x < b->x + b->w; x++) {
                bool rp = ring_pixel(sel, x, y);
                bool in_tile = (x >= s_tile_x[sel] && x < s_tile_x[sel] + 88 &&
                                y >= s_tile_y[sel] && y < s_tile_y[sel] + 80);
                if (rp) {
                    if (in_tile) {
                        ring_in++;
                    } else {
                        ring_out++;
                    }
                    if (px(x, y) != V2_COL_BONE) {
                        bad++;
                    }
                } else if (!in_tile && px(x, y) != V2_COL_BG) {
                    bad++;
                }
            }
        }
        snprintf(msg, sizeof(msg), "sel=%u: AC-4 ring pixels (%d bad)", sel,
                 bad);
        expect(bad == 0, msg);
        snprintf(msg, sizeof(msg), "sel=%u: AC-4 ring 984 + 24 = 1008 px",
                 sel);
        expect(ring_out == 984 && ring_in == 24 && ring_out + ring_in == 1008,
               msg);
        for (int i = 0; i < 4; i++) {
            if (i == sel) {
                continue;
            }
            const home_rect_t *rb = &L.ring[i];
            int stray = 0;
            for (int y = rb->y; y < rb->y + rb->h; y++) {
                for (int x = rb->x; x < rb->x + rb->w; x++) {
                    bool in_tile = (x >= s_tile_x[i] && x < s_tile_x[i] + 88 &&
                                    y >= s_tile_y[i] && y < s_tile_y[i] + 80);
                    if (!in_tile && px(x, y) != V2_COL_BG) {
                        stray++;
                    }
                }
            }
            snprintf(msg, sizeof(msg), "sel=%u: AC-4 tile %d has no ring",
                     sel, i);
            expect(stray == 0, msg);
        }
    }

    /* AC-5: icons bit-exact against icons.json packed128 */
    for (int i = 0; i < 4; i++) {
        int bad = 0;
        for (int r = 0; r < 32; r++) {
            for (int c = 0; c < 32; c++) {
                int bit = (s_icons[i][r * 4 + (c >> 3)] >> (7 - (c & 7))) & 1;
                uint16_t want = bit ? s_glyph[i] : s_fill[i];
                if (px(L.icon[i].x + c, L.icon[i].y + r) != want) {
                    bad++;
                }
            }
        }
        snprintf(msg, sizeof(msg), "sel=%u: AC-5 icon %d bit-exact (%d bad)",
                 sel, i, bad);
        expect(bad == 0, msg);
    }

    /* AC-6: labels in the §3.2 fw envelopes + ink counts */
    for (int i = 0; i < 4; i++) {
        int x0 = s_tile_x[i], y0 = s_tile_y[i];
        int a, b, c, d;
        ink_bbox(s_glyph[i], x0, y0 + 49, x0 + 88, y0 + 66, &a, &b, &c, &d);
        snprintf(msg, sizeof(msg),
                 "sel=%u: AC-6 label %d bbox x %d..%d y %d..%d", sel, i,
                 a - x0, c - x0, b - y0, d - y0);
        expect(a - x0 >= s_label_x0[i] - 1 && a - x0 <= s_label_x0[i] + 1 &&
               c - x0 >= s_label_x1[i] - 1 && c - x0 <= s_label_x1[i] + 1 &&
               b - y0 >= s_label_y0[i] - 1 && b - y0 <= s_label_y0[i] + 1 &&
               d - y0 >= s_label_y1[i] - 1 && d - y0 <= s_label_y1[i] + 1, msg);
        snprintf(msg, sizeof(msg), "sel=%u: AC-6 label %d ink %d", sel, i,
                 s_label_ink[i]);
        expect(count_col(s_glyph[i], x0, y0 + 49, x0 + 88, y0 + 66) ==
               s_label_ink[i], msg);
        snprintf(msg, sizeof(msg), "sel=%u: AC-6 label %d inside tile", sel, i);
        expect(a >= x0 && c < x0 + 88 && d < y0 + 72, msg);

        /* AC-7: icon/label clearance rows tile-local [44,50) all fill, label
         * ink lowest row <= tile.y + 62 */
        int nonfill = 0;
        for (int y = y0 + 44; y < y0 + 50; y++) {
            for (int x = x0; x < x0 + 88; x++) {
                if (px(x, y) != s_fill[i]) {
                    nonfill++;
                }
            }
        }
        snprintf(msg, sizeof(msg), "sel=%u: AC-7 tile %d rows 44..49 clean",
                 sel, i);
        expect(nonfill == 0, msg);
        snprintf(msg, sizeof(msg), "sel=%u: AC-7 tile %d label max y", sel, i);
        expect(d <= y0 + 62, msg);
    }

    /* AC-8: footer ink envelope + colour */
    {
        int a, b, c, d;
        ink_bbox(V2_COL_SLATE, 0, 290, W, H, &a, &b, &c, &d);
        snprintf(msg, sizeof(msg), "sel=%u: AC-8 footer bbox x %d..%d y %d..%d",
                 sel, a, c, b, d);
        expect(a == 39 && c == 200 && b == 296 && d == 310, msg);
        snprintf(msg, sizeof(msg), "sel=%u: AC-8 footer ink 630 px", sel);
        expect(count_col(V2_COL_SLATE, 0, 290, W, H) == 630, msg);
        snprintf(msg, sizeof(msg), "sel=%u: AC-8 rows 314..320 BG", sel);
        expect(count_nonbg(0, 314, W, H) == 0, msg);
        snprintf(msg, sizeof(msg), "sel=%u: rows 256..296 BG", sel);
        expect(count_nonbg(0, 256, W, 296) == 0, msg);
    }
}

/* ---------------------- battery rule (AC-2) other levels ----------------- */

static void check_batt_levels(void)
{
    static const uint8_t levels[] = { 0, 5, 37, 99, 100, 255 };
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
        uint8_t pct = levels[i];
        clear_canvas();
        render_home_grid(0, V06_AVAIL_ALL, pct);
        int env_ink = 0, m_out = 0;
        for (int y = 0; y < 40; y++) {
            for (int x = 152; x < W; x++) {
                bool inb = (x >= 156 && x < 228 && y >= 14 && y < 34);
                if (inb) {
                    if (px(x, y) != V2_COL_BG) {
                        env_ink++;
                    }
                } else if (px(x, y) != V2_COL_BG) {
                    m_out++;
                }
            }
        }
        char msg[96];
        snprintf(msg, sizeof(msg), "AC-2 pct=%u: ink non-empty, M\\B BG", pct);
        expect(env_ink > 0 && m_out == 0, msg);
        snprintf(msg, sizeof(msg), "AC-1 pct=%u: palette gate", pct);
        expect(palette_violations() == 0, msg);
    }
}

/* ------------------------------ AC-9 partial --------------------------- */

static void render_full_to(uint8_t sel, uint8_t pct, uint16_t dst[H][W])
{
    clear_canvas();
    render_home_grid(sel, V06_AVAIL_ALL, pct);
    memcpy(dst, s_canvas, sizeof(s_canvas));
}

static void check_partial(void)
{
    home_v2_layout_t L;
    home_v2_layout(&L);
    char msg[128];

    for (int s = 0; s < 4; s++) {
        render_full_to((uint8_t)s, V2_GOLDEN_BATT, s_states[s]);
    }
    /* all twelve sel transitions: partial == full (0 px diff) + the host
     * draw account of the select frame (AC-12 pre-flash estimate) */
    uint32_t ac_draws[2] = { 0, 0 }, ac_bytes[2] = { 0, 0 };
    for (int a = 0; a < 4; a++) {
        for (int b = 0; b < 4; b++) {
            if (a == b) {
                continue;
            }
            clear_canvas();
            render_home_grid((uint8_t)a, V06_AVAIL_ALL, V2_GOLDEN_BATT);
            s_draws = 0;
            s_draw_px = 0;
            render_home_grid_partial((uint8_t)b, V06_AVAIL_ALL,
                                     V2_GOLDEN_BATT);
            uint32_t draws = s_draws;
            uint32_t bytes = s_draw_px * 2u;
            printf("INFO select %d->%d draws=%lu bytes=%lu xfer_ms=%.1f\n",
                   a, b, (unsigned long)draws, (unsigned long)bytes,
                   (double)bytes * 0.00049);
            if (a == 0 && b == 1) {
                ac_draws[0] = draws;
                ac_bytes[0] = bytes;
            }
            if (a == 1 && b == 2) {
                ac_draws[1] = draws;
                ac_bytes[1] = bytes;
            }
            snprintf(msg, sizeof(msg), "AC-9 partial %d->%d == full (%d px)",
                     a, b, diff_canvas(s_states[b]));
            expect(diff_canvas(s_states[b]) == 0, msg);
        }
    }
    printf("INFO AC-12 host draw account: 0->1 %lu draws / %lu B (%.1f ms), "
           "1->2 %lu draws / %lu B (%.1f ms)\n",
           (unsigned long)ac_draws[0], (unsigned long)ac_bytes[0],
           (double)ac_bytes[0] * 0.00049, (unsigned long)ac_draws[1],
           (unsigned long)ac_bytes[1], (double)ac_bytes[1] * 0.00049);
    expect(ac_draws[0] == ac_draws[1] && ac_bytes[0] == ac_bytes[1],
           "select frame draw account is transition independent");
    /* battery change through the partial path */
    {
        clear_canvas();
        render_home_grid(1, V06_AVAIL_ALL, 70);
        render_home_grid_partial(1, V06_AVAIL_ALL, 100);
        snapshot(s_snap);
        clear_canvas();
        render_home_grid(1, V06_AVAIL_ALL, 100);
        expect(diff_canvas(s_snap) == 0, "AC-9 partial battery 70->100 == full");
    }
    /* no base frame (after render_init) falls back to the full frame */
    {
        render_init();
        clear_canvas();
        render_home_grid_partial(2, V06_AVAIL_ALL, V2_GOLDEN_BATT);
        expect(diff_canvas(s_states[2]) == 0,
               "AC-9 partial without a base frame == full");
    }
    /* consecutive full states differ only in old ring bbox, new ring bbox,
     * title box and the battery mask M (AC-9) */
    for (int a = 0; a < 4; a++) {
        for (int b = a + 1; b < 4; b++) {
            int bad = 0;
            int title_rows_hi = 0;
            int desc_rows = 0;
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x++) {
                    if (s_states[a][y][x] == s_states[b][y][x]) {
                        continue;
                    }
                    bool in_ring_a = (x >= L.ring[a].x &&
                                      x < L.ring[a].x + L.ring[a].w &&
                                      y >= L.ring[a].y &&
                                      y < L.ring[a].y + L.ring[a].h);
                    bool in_ring_b = (x >= L.ring[b].x &&
                                      x < L.ring[b].x + L.ring[b].w &&
                                      y >= L.ring[b].y &&
                                      y < L.ring[b].y + L.ring[b].h);
                    bool in_title = (x >= L.title_box.x &&
                                     x < L.title_box.x + L.title_box.w &&
                                     y >= L.title_box.y &&
                                     y < L.title_box.y + L.title_box.h);
                    bool in_mask = (x >= L.batt_mask.x &&
                                    x < L.batt_mask.x + L.batt_mask.w &&
                                    y >= L.batt_mask.y &&
                                    y < L.batt_mask.y + L.batt_mask.h);
                    if (!(in_ring_a || in_ring_b || in_title || in_mask)) {
                        bad++;
                    }
                    if (in_title && y >= 34) {
                        title_rows_hi++;
                    }
                    if (in_title && y >= 34 && y <= 36) {
                        desc_rows++;
                    }
                }
            }
            snprintf(msg, sizeof(msg), "AC-9 %d<->%d diff outside allowed "
                     "boxes (%d px)", a, b, bad);
            expect(bad == 0, msg);
            if ((a == 0 && b == 1) || (a == 1 && b == 2) ||
                (a == 0 && b == 2)) {
                snprintf(msg, sizeof(msg),
                         "AC-9 %d<->%d: no title change below row 34", a, b);
                expect(title_rows_hi == 0, msg);
            }
            if (a == 2 && b == 3) {
                snprintf(msg, sizeof(msg),
                         "AC-9 2<->3: g descender rows 34..36 inside box");
                expect(desc_rows > 0, msg);
            }
        }
    }
}

/* ------------------------- text metrics (AC-15) ------------------------- */

static void check_text(void)
{
    static const struct { const char *s; int w; } t[] = {
        { "Face", 35 }, { "Clock", 43 }, { "PokeMCP", 71 }, { "WiFi", 35 },
        { "WiFi Setting", 97 }, { "OK 進入 長按 OK 返回", 164 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char msg[96];
        snprintf(msg, sizeof(msg), "text '%s' width %d (got %d)", t[i].s,
                 t[i].w, (int)font_ui_text_width(t[i].s));
        expect(font_ui_text_width(t[i].s) == t[i].w, msg);
    }
}

/* -------------------------- golden scenes (AC-16) ----------------------- */

static const char *const s_scene_id[4] = {
    "chv2_home_sel_face", "chv2_home_sel_clock",
    "chv2_home_sel_poke", "chv2_home_sel_wifi"
};

static void check_scenes(void)
{
    for (int s = 0; s < 4; s++) {
        char msg[128];
        dirty_canvas();
        render_home_grid((uint8_t)s, V06_AVAIL_ALL, V2_GOLDEN_BATT);
        snprintf(msg, sizeof(msg), "scene %s draw errors", s_scene_id[s]);
        expect(render_draw_error_count() == 0, msg);
        snprintf(msg, sizeof(msg), "scene %s: dirty canvas == full frame",
                 s_scene_id[s]);
        expect(diff_canvas(s_states[s]) == 0, msg);
        write_raw(s_scene_id[s]);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        snprintf(s_outdir, sizeof(s_outdir), "%s", argv[1]);
        mkdir(s_outdir, 0755);
    }

    decode_icons();
    check_text();

    render_attach_port(&s_canvas_port);
    render_init();
    expect(render_draw_error_count() == 0, "render_init draw errors");

    check_layout();
    for (int s = 0; s < 4; s++) {
        check_state((uint8_t)s);
    }
    check_batt_levels();
    check_partial();
    check_scenes();

    if (s_fails != 0) {
        printf("FAILED %d\n", s_fails);
        return 1;
    }
    printf("PASS test_cardhome_v2 (BENTO home, AC-1..AC-9/AC-15 L0/L1 checks, "
           "4 golden scenes)\n");
    return 0;
}
