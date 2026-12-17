#ifndef SPEEDCAM_CID_RENDER_SHADOW_H
#define SPEEDCAM_CID_RENDER_SHADOW_H

#include "embedded_assets.h"
#include "../core/layout.h"
#include "../core/speedcam_engine.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_CID_PIN_POOL_SIZE 32u
#define SC_CID_PIN_ICON_SIZE 40
#define SC_CID_PIN_HALF_SIZE 20
#define SC_CID_PIN_MIN_DIST_PX 35.0f

typedef struct {
    bool visible;
    bool pixmap_set;
    ScAssetTheme theme;
    ScAssetIcon icon;
    int32_t x;
    int32_t y;
} ScCidPinState;

typedef struct {
    bool visible;
    bool theme_set;
    bool icon_set;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
    bool night_mode;
    ScAssetTheme theme;
    ScAssetTheme icon_theme;
    ScAssetIcon icon;
    char text[48];
} ScCidBannerState;

typedef struct {
    bool visible;
    bool bg_set;
    bool avg_set;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
    ScAssetTheme theme;
    bool overspeed;
    char limit_text[12];
    char avg_text[12];
    char rem_val[16];
    char rem_title[24];
} ScCidCapsuleState;

typedef struct {
    ScCidPinState pins[SC_CID_PIN_POOL_SIZE];
    ScCidBannerState banner;
    ScCidCapsuleState capsule;
} ScCidRenderDesired;

typedef struct {
    void (*set_pin_visible)(void *ctx, size_t idx, bool visible);
    void (*set_pin_pixmap)(void *ctx, size_t idx, ScAssetTheme theme, ScAssetIcon icon);
    void (*set_pin_pos)(void *ctx, size_t idx, int32_t x, int32_t y);

    void (*set_banner_visible)(void *ctx, bool visible);
    void (*set_banner_geom)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h);
    void (*set_banner_theme)(void *ctx, ScAssetTheme theme);
    void (*set_banner_icon)(void *ctx, ScAssetTheme theme, ScAssetIcon icon);
    void (*set_banner_text)(void *ctx, const char *text);

    void (*set_capsule_visible)(void *ctx, bool visible);
    void (*set_capsule_geom)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h);
    void (*set_capsule_bg)(void *ctx, ScAssetTheme theme);
    void (*set_capsule_limit)(void *ctx, const char *limit_text);
    void (*set_capsule_avg)(void *ctx, const char *avg_text, bool overspeed);
    void (*set_capsule_rem)(void *ctx, const char *rem_val, const char *rem_title);
} ScCidUiOps;

typedef struct {
    bool initialized;
    ScCidPinState pins[SC_CID_PIN_POOL_SIZE];
    ScCidBannerState banner;
    ScCidCapsuleState capsule;
    uint64_t ticks_total;
    uint64_t setter_calls_total;
} ScCidRenderShadow;

typedef struct {
    float screen_x;
    float screen_y;
    bool valid;
} ScCidProjectedPin;

/* Initializes shadow state (all views hidden, zero counters). */
void sc_cid_shadow_init(ScCidRenderShadow *shadow);

/* Builds desired CID UI state from engine output, telemetry, layout, projected pin coords,
 * and runtime configuration. Enforces post-cull pin cap (10 nav / 16 free / 32 parked),
 * 35 px Manhattan de-overlap, and cid_capsule_fallback gating. */
void sc_cid_build_desired_cfg(
    const ScEngineOutput *eng_out,
    const ScTelemetryInput *tel_in,
    const ScCidLayout *layout,
    const ScCidProjectedPin *projected_pins,
    size_t projected_count,
    const ScConfig *cfg,
    ScCidRenderDesired *out_desired);

/* Legacy wrapper using sc_config_default(). */
void sc_cid_build_desired(
    const ScEngineOutput *eng_out,
    const ScTelemetryInput *tel_in,
    const ScCidLayout *layout,
    const ScCidProjectedPin *projected_pins,
    size_t projected_count,
    ScCidRenderDesired *out_desired);

/* Applies `desired` to `ops` only for fields that differ from `shadow`.
 * Returns number of UI setter calls invoked during this apply pass. */
uint32_t sc_cid_shadow_apply(
    ScCidRenderShadow *shadow,
    const ScCidRenderDesired *desired,
    const ScCidUiOps *ops,
    void *ctx);

/* Parses NAVGUI_mapTrackingMode ("NorthUp"=0, "HeadingUp"=1, "Overview"=2,
 * "TripOverview"=3, "Guidance"=4, or numeric string). */
uint8_t sc_cid_parse_tracking_mode(const char *val, uint8_t fallback);

/* Parses NAVGUI_mapZoom (integer or decimal string e.g. "14.5"). */
uint8_t sc_cid_parse_zoom_level(const char *val, uint8_t fallback);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_CID_RENDER_SHADOW_H */
