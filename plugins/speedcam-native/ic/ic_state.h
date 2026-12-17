#ifndef SPEEDCAM_IC_STATE_H
#define SPEEDCAM_IC_STATE_H

#include "../core/layout.h"
#include "../core/tsic.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IC_COLOR_OVERSPEED_RGB     0xFFFF3A3Au
#define IC_COLOR_NIGHT_PRIMARY     0xE6FFFFFFu
#define IC_COLOR_NIGHT_SECONDARY   0x99FFFFFFu
#define IC_COLOR_DAY_PRIMARY       0xB3000000u
#define IC_COLOR_DAY_SECONDARY     0x99000000u
#define IC_COLOR_DARKDAY_PRIMARY   0xFFFFFFFFu
#define IC_COLOR_DARKDAY_SECONDARY 0x99FFFFFFu
#define IC_COLOR_NORMAL_RGB        0xFFFFFFFFu
#define IC_COLOR_DAY_TEXT_RGB      0xFF141414u

#define SC_IC_PIN_MIN_DIST_PX      30.0f
#define SC_IC_PIN_RENDER_CAP       10u
#define SC_IC_ANIM_DURATION_MS     350u

#define IC_STATUS_BAR_Y_1X      422
#define IC_STATUS_BAR_H_1X      50
#define IC_DA_READOUT_W_1X      340
#define IC_DA_READOUT_H_1X      170

typedef enum {
    IC_THEME_DAY = 0,
    IC_THEME_NIGHT = 1,
    IC_THEME_DARK_DAY = 2
} IcThemeMode;

typedef enum {
    IC_ICON_NONE = 0,
    IC_ICON_SPEED_CAMERA = 1,
    IC_ICON_RED_LIGHT_CAMERA = 2,
    IC_ICON_DANGER_ZONE = 3,
    IC_ICON_AVERAGE_SPEED_CAMERA = 4,
    IC_ICON_MOBILE_SPEED_CAMERA = 5
} IcIconKind;

typedef struct {
    bool visible;
    bool nested_mode;
    ScRect rect;
    int32_t collapsed_h;
    IcThemeMode theme;
    IcIconKind icon;
    uint32_t primary_color_argb;
    uint32_t secondary_color_argb;
    char avg_title[16];
    char avg_text[16];
    uint32_t avg_color_argb;
    char limit_text[16];
    char dist_text[16];
    char dist_title[32];
} IcUiTarget;

typedef enum {
    IC_ANIM_HIDDEN = 0,
    IC_ANIM_EXPANDED = 1,
    IC_ANIM_COLLAPSING = 2
} IcAnimPhase;

typedef enum {
    IC_ANIM_ACT_NONE = 0,
    IC_ANIM_ACT_EXPAND = 1,
    IC_ANIM_ACT_COLLAPSE = 2,
    IC_ANIM_ACT_HIDE_NOW = 3
} IcAnimAction;

typedef struct {
    IcAnimPhase phase;
} IcAnimState;

IcAnimAction ic_anim_set_want_visible(IcAnimState *anim, bool want_visible);
IcAnimAction ic_anim_on_collapse_timer(IcAnimState *anim);

typedef struct {
    bool initialized;
    bool attrs_initialized;
    IcUiTarget last;
    uint64_t setter_calls_total;
} IcRenderShadow;

typedef struct {
    void (*set_visible)(void *ctx, bool visible);
    void (*set_geometry)(void *ctx, ScRect rect);
    void (*set_theme)(void *ctx, IcThemeMode theme);
    void (*set_icon)(void *ctx, IcIconKind icon, IcThemeMode theme);
    void (*set_avg_title)(void *ctx, const char *title);
    void (*set_avg_text)(void *ctx, const char *text);
    void (*set_avg_color)(void *ctx, uint32_t argb);
    void (*set_limit_text)(void *ctx, const char *text);
    void (*set_dist_text)(void *ctx, const char *text);
    void (*set_dist_title)(void *ctx, const char *title);
} IcRenderOps;

typedef struct {
    bool has_packet;
    bool expired;
    uint32_t last_seq;
    uint64_t last_rx_ms;
    TsicPacket pkt;

    uint64_t packets_accepted;
    uint64_t packets_dropped;
    uint64_t ttl_expiries;
} IcRxState;

typedef struct {
    bool has_packet;
    bool expired;
    uint32_t last_seq;
    uint64_t last_rx_ms;
    TsipPacket pkt;
    uint64_t packets_accepted;
    uint64_t packets_dropped;
    uint64_t ttl_expiries;
} IcPinsRxState;

void ic_rx_init(IcRxState *st);

/* Parses raw UDP payload via tsic_decode, enforces version/length/CRC-32
 * and sequence deduplication. Returns true if accepted, false if dropped. */
bool ic_rx_ingest(IcRxState *st, const uint8_t *buf, size_t len, uint64_t now_ms);

/* Checks 2000 ms (or pkt.ttl_ms) TTL expiry. Clears active packet on expiry.
 * Returns true if state transitioned from active to expired. */
bool ic_rx_check_expiry(IcRxState *st, uint64_t now_ms);

void ic_pins_rx_init(IcPinsRxState *st);
bool ic_pins_rx_ingest(IcPinsRxState *st, const uint8_t *buf, size_t len, uint64_t now_ms);
bool ic_pins_rx_check_expiry(IcPinsRxState *st, uint64_t now_ms);

/* Resolves IC map pin marker theme from TSIP flags (bright DAY unless true night). */
IcThemeMode ic_pin_theme_from_flags(uint8_t tsip_flags);

/* Computes target UI state from current RxState + nesting/alert/scale options. */
void ic_build_ui_target_ex(
    const IcRxState *st,
    float layout_scale,
    bool is_rhd,
    bool nested_in_sign_view,
    bool allow_approach_alert,
    bool apply_scale,
    IcUiTarget *out);

/* Computes target UI state from current RxState + layout_scale + is_rhd. */
void ic_build_ui_target(const IcRxState *st, float layout_scale, bool is_rhd, IcUiTarget *out);

void ic_shadow_init(IcRenderShadow *shadow);

/* Applies only fields that changed vs shadow->last; returns number of setter calls invoked. */
uint32_t ic_render_apply_delta(
    IcRenderShadow *shadow,
    const IcUiTarget *target,
    const IcRenderOps *ops,
    void *ctx);

/* Validates healthy/runtime file path: rejects NULL, empty, or any /var path. */
bool ic_validate_healthy_path(const char *path);

/* Atomically writes healthy status file (tmp + rename). Refuses /var paths.
 * Returns 0 on success, -1 on error. */
int ic_write_healthy_atomic(const char *path, const char *status_line);

/* Materializes all embedded donor PNG assets under `asset_dir` (refuses /var paths
 * and symlinks, writes atomically via <path>.tmp.<pid> + chmod 0644 + rename).
 * Returns 0 on success, -1 on error (populating err_buf if non-NULL). */
int ic_materialize_assets(const char *asset_dir, char *err_buf, size_t err_sz);

/* Maps TCDB cam_type and theme to embedded 40x40 marker asset index (9..17). */
int ic_marker_asset_index(uint8_t cam_type, IcThemeMode theme);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_IC_STATE_H */
