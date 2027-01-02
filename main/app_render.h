// app_render.h - CARDHOME renderer: v2 BENTO home (design-cardhome-v2
// v0.4.1, RAK-42) + MIDNIGHT card pages (SPEC CARDHOME-V0.7 rev3).
// Palette, geometry, layout and scene API. Every number mirrors the SPEC /
// DESIGN so the host tests reference the same constants the renderer draws
// with.  WIFISET-V1 card scenes (v0.5.3) are unchanged.
#ifndef APP_RENDER_H
#define APP_RENDER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---- palette MIDNIGHT (DESIGN v0.7 §2; logical RGB565) ------------------ */
#define V1_COL_BG     0x0843u   /* #080818 screen background                 */
#define V1_COL_INK    0xF77Cu   /* #F7EFE7 warm white: text on dark, icons   */
#define V1_COL_FACE   0xEF9Du   /* #EFF3EF Face card fill                    */
#define V1_COL_CLOCK  0xDD28u   /* #DEA642 Clock card fill                   */
#define V1_COL_POKE   0x1927u   /* #182439 PokeMCP card / page panel         */
#define V1_COL_ACCENT 0xEA68u   /* #EF4D42 rail pill, focus ring, status dot */
#define V1_COL_SAGE   0xA536u   /* #A5A6B5 footer hints, WiFi card fill      */
#define V1_COL_TILE   0x10A3u   /* #101418 pill fill, glyphs on light cards  */
#define V06_COL_NEW_GREY 0x8432u /* #848694 preparing cell / panel (token)   */

/* ---- palette CARDHOME v2 (design-cardhome-v2 v0.4.1 §3; logical RGB565) - */
#define V2_COL_BG      0x0000u   /* COL_BG       #000000                     */
#define V2_COL_BONE    0xEF5Cu   /* COL_BONE     #EFECE6                     */
#define V2_COL_SLATE   0xA536u   /* COL_SLATE    #A1A6B2                     */
#define V2_COL_GRAPHITE 0x1906u  /* COL_GRAPHITE #192233                     */
#define V2_COL_CORAL   0xE268u   /* COL_CORAL    #E74E42                     */

/* ---- geometry: CARDHOME v2 BENTO (DESIGN §3.1) -------------------------- */
#define V2_TILE_W        88      /* tile 88x80, gap 8/8, x 28/124, y 84/172 */
#define V2_TILE_H        80
#define V2_TILE_X0       28
#define V2_TILE_XSTEP    96      /* 88 + 8 gap                               */
#define V2_TILE_Y0       84
#define V2_TILE_YSTEP    88      /* 80 + 8 gap                               */
#define V2_TILE_R        8       /* T8 stair {5,3,2,1,1,0,0,0}               */
#define V2_RING_OUT      4       /* ring bbox = tile bbox +/- 4              */
#define V2_RING_R        12      /* outer corner stair T12                   */
#define V2_RING_CUT_R    9       /* gap inner corner stair T9                */
#define V2_ICON_SIZE     32
#define V2_ICON_DX       28      /* icon left = tile.x + 28                  */
#define V2_ICON_DY       12      /* icon top  = tile.y + 12                  */
#define V2_LABEL_DY      49      /* label cell y = tile.y + 49               */
#define V2_TITLE_X       28      /* selected card full name, pen x=28        */
#define V2_TITLE_Y       19      /* firmware cell y                          */
#define V2_TITLE_BOX_X   28      /* AC-9/AC-16 title box [28,130)x[18,38)    */
#define V2_TITLE_BOX_Y   18
#define V2_TITLE_BOX_W   102
#define V2_TITLE_BOX_H   20
#define V2_FOOTER_X      38      /* footer pen x = 120 - floor(164/2)        */
#define V2_FOOTER_Y      296     /* footer cell y                            */
#define V2_BATT_MASK_X0  152     /* diff mask M = [152,240)x[0,40)           */
#define V2_BATT_MASK_Y0  0
#define V2_BATT_MASK_W   88
#define V2_BATT_MASK_H   40
#define V2_BATT_ENV_X0   156     /* envelope B = [156,228)x[14,34)           */
#define V2_BATT_ENV_Y0   14
#define V2_BATT_ENV_W    72
#define V2_BATT_ENV_H    20
#define V2_BATT_PCT_RT_X 196     /* `NN%` right edge (design-ref x=196)      */
#define V2_BATT_PCT_Y    14      /* firmware cell y                          */
#define V2_BATT_PEN_MIN_X 157    /* `100%` pen clamp: keeps ink inside B     */
#define V2_BATT_BOX_X    202     /* battery outline [202,222)x[17,27)        */
#define V2_BATT_BOX_Y    17
#define V2_BATT_BOX_W    20
#define V2_BATT_BOX_H    10
#define V2_BATT_NUB_X    222     /* nub [222,225)x[20,24)                    */
#define V2_BATT_NUB_Y    20
#define V2_BATT_NUB_W    3
#define V2_BATT_NUB_H    4
#define V2_BATT_CHARGE_MAX 16    /* charge bar max width (interior 204..220) */
#define V2_BATT_CHARGE_H 6

/* available[4] bit mask (SPEC v0.6 §7.1 / §11 R2) */
#define V06_AVAIL_FACE     0x01u
#define V06_AVAIL_CLOCK    0x02u
#define V06_AVAIL_POKEMCP  0x04u
#define V06_AVAIL_WIFI     0x08u
#define V06_AVAIL_ALL      0x0Fu

/* card indices (grid order: Face 0, Clock 1, PokeMCP 2, WiFi Setting 3) */
#define V1_CARD_FACE       0
#define V1_CARD_CLOCK      1
#define V1_CARD_POKEMCP    2
#define V1_CARD_WIFI       3
#define V1_CARD_N          4

/* ---- card page footer (unchanged) --------------------------------------- */
#define V1_FOOTER_Y        291

typedef struct { int16_t x, y, w, h; } home_rect_t;

typedef struct {
    home_rect_t tile[V1_CARD_N]; /* tile bbox 88x80 (x 28/124, y 84/172)      */
    home_rect_t ring[V1_CARD_N]; /* ring bbox = tile +/- 4 (96x88)            */
    home_rect_t icon[V1_CARD_N]; /* 32x32 icon box (tile.x+28, tile.y+12)     */
    home_rect_t title_box;       /* AC-9/AC-16 title box [28,130)x[18,38)     */
    home_rect_t batt_mask;       /* diff mask M [152,240)x[0,40)              */
    home_rect_t batt_env;        /* battery envelope B [156,228)x[14,34)      */
} home_v2_layout_t;

/* DESIGN §3.1 geometry table (host tests use the same numbers). */
void home_v2_layout(home_v2_layout_t *out);

void render_init(void);
/* CARDHOME v2 BENTO frame (design-cardhome-v2 v0.4.1 §3/§4, RAK-42):
 * status bar (selected card full name + battery in mask M) + 2x2 88x80
 * tiles (32x32 1bpp icon + 16 px label) + selection ring + footer.
 * `sel` = 0 Face / 1 Clock / 2 PokeMCP / 3 WiFi Setting; `avail_mask` =
 * V06_AVAIL_* bits (v2 draws no preparing appearance; blocked is L1 only). */
void render_home_grid(uint8_t sel, uint8_t avail_mask, uint8_t battery_pct);
/* Selection repaint (AC-9): recomposes only the old ring bbox, the new ring
 * bbox, the title box [28,130)x[18,38) and (battery change) the envelope B
 * through 8-row x-clipped strips.  Pixel-identical to render_home_grid() of
 * the new state (host test asserts 0 px diff). */
void render_home_grid_partial(uint8_t sel, uint8_t avail_mask,
                              uint8_t battery_pct);
void render_face_card(void);      /* Face page (pure expression, AC-15)  */
void render_pokemcp_card(void);   /* PokeMCP page (unchanged)            */
void render_colorpage(void);      /* 5-band RGB565 self-test page        */

/* ---- CARD_CLOCK page (SPEC v0.6 AC-16; DESIGN §1.3) -------------------- */
/* Big clock band y in [110,166) (5 glyph cells h1 30, h2 30, colon 14,
 * m1 30, m2 30, gap 4), x in [45,195); battery row (text RT x=118,
 * icon x 124..152) and the crop mask [72,161) x [12,34). */
#define V06_CLK_CLOCK_X     45
#define V06_CLK_CLOCK_Y     110
#define V06_CLK_CLOCK_W     150
#define V06_CLK_CLOCK_H     56
#define V06_CLK_CELL_X_H1   45
#define V06_CLK_CELL_X_H2   79
#define V06_CLK_CELL_X_COLON 113
#define V06_CLK_CELL_X_M1   131
#define V06_CLK_CELL_X_M2   165
#define V06_CLK_BATT_MASK_X 72   /* crop golden bar: [72,161) x [12,34)     */
#define V06_CLK_BATT_MASK_Y 12
#define V06_CLK_BATT_MASK_W 89
#define V06_CLK_BATT_MASK_H 22

/* Display mapping (AC-16(b)): <0 -> none (-1), 0..100 -> value (0 is legal),
 * >100 -> 100. The caller passes the raw bsp_battery_soc() value. */
static inline int face_batt_disp(int soc)
{
    if (soc < 0) {
        return -1;
    }
    if (soc > 100) {
        return 100;
    }
    return soc;
}

/* Full CARD_CLOCK frame: bg, battery row, status dot (218,14), footer
 * `長按 OK 返回` centred x=120 y=291 and the clock band.  valid=0 -> "--:--";
 * batt_pct < 0 -> "--%" + empty box. */
void render_clock_card(int hh, int mm, bool valid, int batt_pct);
/* Minute flip / sync (AC-16(e) AC-4): redraw ONLY the clock band, 7 strips
 * of 150x8 clipped to x in [45,195) y in [110,166). */
void render_clock_band(int hh, int mm, bool valid);
/* Battery row only: 3 x-clipped strips inside [72,161) x [12,34). */
void render_clock_batt(int batt_pct);

/* ---- WIFISET-V1 scenes (DESIGN §2 / §3.2-3.6, unchanged) ---------------- */
typedef enum {
    WIFI_SCENE_NONE = -1,     /* no repaint                                     */
    WIFI_SCENE_QR = 0,        /* ws_qr: WF_AP                                   */
    WIFI_SCENE_WAIT,          /* ws_wait: WF_WAIT                               */
    WIFI_SCENE_JOIN,          /* ws_join: WF_JOIN                               */
    WIFI_SCENE_OK,            /* ws_ok: WF_OK (no OK hint)                      */
    WIFI_SCENE_DONE,          /* ws_ok + `OK 重新設定`: WF_DONE                 */
    WIFI_SCENE_FAIL_PASS,     /* ws_fail_pass                                   */
    WIFI_SCENE_FAIL_NOTFOUND, /* ws_fail_notfound (+ `請用 2.4 GHz`)            */
    WIFI_SCENE_FAIL_OTHER,    /* ws_fail_other                                  */
    WIFI_SCENE_TIMEOUT        /* ws_timeout                                     */
} wifi_scene_t;

typedef struct {
    wifi_scene_t scene;
    const char *ap_ssid;   /* ws_qr / ws_wait: AIPassport-XXXX (<=16 chars)   */
    const char *ap_pass;   /* ws_qr / ws_wait: 8 chars                        */
    const char *ssid;      /* ws_join / ws_ok: home SSID (fitted, <=32 chars) */
    const char *ip;        /* ws_ok: "a.b.c.d" or "--" when unknown           */
} wifi_view_t;

/* Paint one WiFi Setting scene (full frame = text part + QR for ws_qr /
 * ws_wait).  Split entry points: render_wifi_text() paints bg + every text
 * line (no QR), render_wifi_qr() paints ONLY the QR symbol box (white
 * 185x185 patch [28,213)x[40,225) + 29x29 modules at s=5 from (48,60), 24
 * band-compose draws) - the device times exactly that call for the
 * `wf: qr draw ms=` measurement. */
void render_wifi(const wifi_view_t *v);
void render_wifi_text(const wifi_view_t *v);
void render_wifi_qr(const char *ap_ssid, const char *ap_pass);

/* Fit `in` into at most `max_px` (font_ui_text_width): copy as is when it
 * fits, otherwise truncate on a UTF-8 boundary and append U+2026. */
size_t wifi_fit_text(const char *in, char *out, size_t cap, int16_t max_px);

/* ---- host-test hooks --------------------------------------------------- */
struct render_port;
void render_attach_port(const struct render_port *port);
uint32_t render_draw_error_count(void);
int16_t render_isqrt32(uint32_t v);
int16_t render_text_width(const char *s);

#endif
