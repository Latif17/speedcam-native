#ifndef SPEEDCAM_ENGINE_H
#define SPEEDCAM_ENGINE_H

#include "route_corridor.h"
#include "tcdb_reader.h"
#include "tsic.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_GPS_MSG_ESTIMATED 0x19cfa9a1u
#define SC_GPS_MSG_GEO       0x7146fffcu

#define SC_GPS_DEBOUNCE_MS       1500u
#define SC_MIN_MOVING_SPEED_MPS  2.0
#define SC_PIN_HIDE_DIST_M       25.0
#define SC_PIN_CAP_ACTIVE_NAV    10u
#define SC_PIN_CAP_FREE_DRIVE    8u
#define SC_PIN_CAP_PARKED        32u
#define SC_CANDIDATE_PIN_CAP     32u
#define SC_MAX_VISIBLE_PINS      64u
#define SC_CHIME_CAM_COOLDOWN_MS 60000u
#define SC_CHIME_GLOBAL_GAP_MS   2000u
#define SC_CHIME_PASS_CLEAR_M    150.0
#define SC_COOLDOWN_SLOTS        32u
#define SC_PASSED_PIN_RETAIN_MS  120000u
#define SC_PASSED_PIN_SLOTS      16u
#define SC_PASSED_PIN_DETECT_M   150.0

/* Verified against ShiftStateNameMap in 2025.20.6
 * (libQtCarVAPI.so.1.0.0 VA 0x005dca48 / file offset 0x5cca48)
 * and 2025.38.7 (VA 0x005ddae8 / file offset 0x5cdae8). */
typedef enum {
    SC_SHIFT_INVALID = 0, /* "Invalid" */
    SC_SHIFT_PARK    = 1, /* "P" */
    SC_SHIFT_REVERSE = 2, /* "R" */
    SC_SHIFT_NEUTRAL = 3, /* "N" */
    SC_SHIFT_DRIVE   = 4, /* "D" */
    SC_SHIFT_SNA     = 5  /* "SNA" */
} ScShiftState;

typedef struct {
    double lat_deg;
    double lon_deg;
    double heading_deg;
    double speed_mps;
    bool pos_valid;
    bool estimated_gps_valid;
    bool hdg_flipped;
    uint64_t timestamp_ms;
} ScGpsStreamSample;

typedef struct {
    bool initialized;
    bool est_seen_valid;
    uint64_t first_invalid_ms;
    uint64_t last_est_valid_ms;
    uint32_t active_msg_id;
} ScGpsMuxState;

typedef enum {
    SC_CHIME_OFF = 0,
    SC_CHIME_NAV = 1,
    SC_CHIME_SPEED_ASSIST = 2
} ScChimeMode;

typedef struct {
    bool free_drive_enabled;      /* default true */
    bool offline_route_fallback;  /* default true */
    bool red_light_banner;        /* default false (stock MCU2 2024.8.9) */
    bool cid_capsule_fallback;    /* default false (IC-only on Legacy S/X) */
    bool ic_approach_alert;       /* default false (zone-only on stock IC) */
    bool active_route_zoom_gate;  /* default false (no zoom gate on active route) */
    ScChimeMode chime_mode;       /* default SC_CHIME_SPEED_ASSIST */
    bool chime_overspeed_only;    /* default true */
    double chime_overspeed_margin_mph; /* default 1.0 mph above limit */
    bool speed_scaled_approach;   /* default true */
    bool cid_banner_embed;        /* default false: dock flush beneath NavTurnList::AnchoredView in DisplayDeviceOverlays */
    uint64_t passed_pin_retain_ms; /* default 120000 ms (2 min); 0 disables and restores < 25m hide */
} ScConfig;

typedef struct {
    uint64_t now_ms;
    double lat_deg;
    double lon_deg;
    double heading_deg;
    double speed_mps;
    double vapi_vehicle_speed_mph;
    double vapi_display_speed_mph;  /* <= 0.0 when unavailable; user speedometer units converted to mph */
    uint8_t vapi_speed_limit_mph;   /* 0 when unavailable */
    bool pos_valid;
    bool estimated_gps_valid;
    bool hdg_flipped;
    uint32_t gps_msg_id;              /* 0 = raw/auto-debounce, SC_GPS_MSG_ESTIMATED, or SC_GPS_MSG_GEO */
    uint8_t shift_state;              /* ScShiftState */
    uint8_t nav_active_route_status;  /* 2 = active nav, != 2 = free drive */
    uint8_t nav_rerouting_status;     /* 0 = inactive, != 0 = rerouting */
    uint8_t map_tracking_mode;        /* 2 or 3 = overview */
    uint8_t map_zoom_level;           /* < 11 hides free-drive pins */
    bool enable_speed_cam_alerts;
    bool mute_nav_vol;
    double nav_audio_vol;
    bool gui_chime_guidance;
    bool chime_in_voice_mode;         /* default true (no client TTS) */
    bool metric_dist;
    bool night_mode;
    bool dark_day;
    bool use_en_gb;
    const ScRoutePolyline *route;
} ScTelemetryInput;

typedef struct {
    uint32_t cam_idx;
    int32_t lat_e6;
    int32_t lon_e6;
    uint8_t cam_type;
    uint8_t speed_limit_mph;
    uint16_t flags;
    double dist_m;
} ScMapPin;

typedef struct {
    float x;
    float y;
    uint8_t priority;
} ScScreenPinIn;

typedef struct {
    bool zone_active;
    uint16_t active_zone_idx;
    uint32_t active_zone_id;
    bool no_entry_avg;
    bool overspeed;
    double avg_speed_mph;
    double effective_limit_mph;
    uint8_t current_limit_mph;
    uint32_t remaining_m;
    double s_now_m;
    double lateral_m;
    uint16_t path_cursor;

    bool approach_active;
    uint8_t approach_state; /* TsicRoadObjectState */
    uint32_t approach_cam_idx;
    uint8_t approach_limit_mph;
    uint16_t approach_dist_m;
    bool approach_is_variable;
    bool banner_visible;
    char banner_text[48];

    bool play_chime;
    uint32_t chime_cam_idx;

    size_t pin_count;
    ScMapPin pins[SC_MAX_VISIBLE_PINS];
    bool route_matched;
    uint32_t route_zone_cutoff_m;
} ScEngineOutput;

typedef struct {
    uint32_t cam_idx;
    uint64_t last_chime_ms;
    bool active;
} ScCooldownSlot;

typedef struct {
    uint32_t cam_idx;
    uint64_t passed_ms;
    bool active;
} ScPassedPinSlot;

typedef struct {
    const TcdbDb *db;
    ScConfig cfg;

    /* GPS smoothing & heading freeze */
    bool has_prev_pos;
    double prev_lat_deg;
    double prev_lon_deg;
    bool has_valid_heading;
    double last_valid_heading_deg;
    bool gps_lost;
    uint64_t gps_lost_ms;
    bool est_invalid_active;
    uint64_t est_invalid_since_ms;
    double dr_dist_m;
    uint64_t last_tick_ms;
    bool has_ticked;

    /* Average speed zone tracking */
    bool zone_active;
    uint16_t active_zone_idx;
    uint64_t entry_ts_ms;
    double s_entry_m;
    double s_now_m;
    double last_proj_s_m;
    double max_harmonic_s_m;
    uint16_t path_cursor;
    bool no_entry_avg;
    uint8_t current_limit_mph;
    double harmonic_dist_sum_m;
    double harmonic_inv_sum;

    /* Exit hysteresis timers */
    bool turnoff_active;
    uint64_t turnoff_since_ms;
    bool lateral_only_active;
    uint64_t lateral_only_since_ms;
    bool reversal_active;
    uint64_t reversal_since_ms;

    /* Approach banner dismissal */
    bool banner_dismissed;
    uint32_t dismissed_cam_idx;
    uint8_t dismissed_state;

    /* Audio cooldowns */
    uint64_t last_global_chime_ms;
    bool has_global_chime;
    ScCooldownSlot cam_cooldowns[SC_COOLDOWN_SLOTS];
    uint32_t cooldown_rr;

    /* Recently passed pins retained for passed_pin_retain_ms (default 2 min) */
    ScPassedPinSlot passed_pins[SC_PASSED_PIN_SLOTS];
    uint32_t passed_pin_rr;
    uint32_t prev_forward_cams[SC_MAX_VISIBLE_PINS];
    double prev_forward_dists[SC_MAX_VISIBLE_PINS];
    size_t prev_forward_count;

    /* TSIC & TSIP sequence counters */
    uint32_t tsic_seq;
    uint32_t tsip_seq;

    /* Branch 2B route corridor tracking */
    uint32_t last_route_gen;
    size_t route_cursor;
} ScEngine;

void sc_config_default(ScConfig *cfg);
void sc_config_from_env(ScConfig *cfg);
void sc_engine_set_config(ScEngine *eng, const ScConfig *cfg);

void sc_engine_init(ScEngine *eng, const TcdbDb *db);
void sc_engine_reset(ScEngine *eng);

/* Dual-stream GPS protection helper:
 * Exclusively selects ESTIMATED (0x19cfa9a1) while valid; debounces 1.5 s
 * before falling back to GEO (0x7146fffc). Returns selected msg ID or 0. */
uint32_t sc_gps_select_source(
    ScGpsMuxState *mux,
    uint64_t now_ms,
    const ScGpsStreamSample *est,
    const ScGpsStreamSample *geo,
    ScGpsStreamSample *out_selected);

/* Main per-tick evaluation. Zero heap allocations. */
void sc_engine_tick(ScEngine *eng, const ScTelemetryInput *in, ScEngineOutput *out);

/* Tap-to-dismiss current approach banner until approach_state or target changes. */
void sc_engine_dismiss_banner(ScEngine *eng, const ScEngineOutput *last_out);

/* Builds a TsicPacket from engine output and telemetry flags. */
void sc_engine_build_tsic(
    ScEngine *eng,
    const ScTelemetryInput *in,
    const ScEngineOutput *out,
    TsicPacket *out_pkt);

/* Builds a TsipPacket (up to TSIP_MAX_PINS) from engine output and telemetry flags. */
void sc_engine_build_tsip(
    ScEngine *eng,
    const ScTelemetryInput *in,
    const ScEngineOutput *out,
    TsipPacket *out_pkt);

/* Screen-space de-overlap helper (35.0f px CID / 30.0f px IC). */
size_t sc_deoverlap_screen_pins(
    const ScScreenPinIn *in_pins,
    size_t count,
    float min_px_dist,
    bool *out_keep);

/* Formatting helpers */
void sc_format_avg_speed(
    double avg_mph,
    bool metric_dist,
    bool no_entry_avg,
    char *out_buf,
    size_t buf_sz);

void sc_format_remaining_loc(
    uint32_t remaining_m,
    bool metric_dist,
    bool use_en_gb,
    char *out_val,
    size_t val_sz,
    char *out_title,
    size_t title_sz);

void sc_format_remaining(
    uint32_t remaining_m,
    bool metric_dist,
    char *out_val,
    size_t val_sz,
    char *out_title,
    size_t title_sz);

void sc_format_limit(
    uint8_t limit_mph,
    bool is_variable,
    char *out_buf,
    size_t buf_sz);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_ENGINE_H */
