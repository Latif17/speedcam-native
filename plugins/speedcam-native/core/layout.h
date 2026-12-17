#ifndef SPEEDCAM_LAYOUT_H
#define SPEEDCAM_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_CID_WIDTH  1200
#define SC_CID_HEIGHT 1920
#define SC_CID_BOTTOM_BAR_Y 1840
#define SC_CID_BOTTOM_SAFE_Y 1820
#define SC_CID_BANNER_W 430
#define SC_CID_BANNER_H 60
#define SC_CID_CAPSULE_W 70
#define SC_CID_CAPSULE_H 220

#define SC_IC_CAPSULE_W           70
#define SC_IC_CAPSULE_H           220
#define SC_IC_CAPSULE_COLLAPSED_H 66
#define SC_IC_CAPSULE_REL_X       19
#define SC_IC_CAPSULE_REL_Y       18

typedef struct {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} ScRect;

typedef struct {
    ScRect banner_rect;
    ScRect capsule_rect;
    bool used_side_column;
} ScCidLayout;

typedef struct {
    ScRect capsule_rect;
    float layout_scale;
} ScIcLayout;

/* Pure deterministic LHD & RHD 1200x1920 CID docking calculator.
 * Clears NavTurnList, NavigationWindowControls, logos, and BottomBar (Y=1840..1920).
 * Falls back to adjacent side-column when turn_list_bottom_y + 12 + 220 > 1820. */
void sc_compute_cid_layout(
    bool turn_list_visible,
    int32_t turn_list_bottom_y,
    bool is_rhd,
    ScCidLayout *out);

/* Pure deterministic IC ClusterUI fallback capsule geometry (76x156 logical px @ 1.0x
 * at (772, 122), centered beneath stock ClusterSpeedSign x=777..843, y=48..114).
 * Clears SpeedTop, ClusterSpeedSign, TelltalesRightGroup (x=880), StatusBar (Y=422),
 * and the curved right bezel for both 1280x480 and 1920x720. */
void sc_compute_ic_layout(
    int32_t screen_w,
    int32_t screen_h,
    bool is_rhd,
    ScIcLayout *out);

/* Pure deterministic nested SpeedRadarZoneView geometry relative to ClusterSpeedSign
 * inside ClusterSignView (70x220 expanded, 66 px collapsed head at (19, 18) @ 1.0x). */
void sc_compute_ic_nested_capsule_layout(
    bool apply_scale,
    float layout_scale,
    ScIcLayout *out);

bool sc_rects_overlap(ScRect a, ScRect b);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_LAYOUT_H */
