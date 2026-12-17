#include "layout.h"

#include <math.h>
#include <stddef.h>

bool sc_rects_overlap(ScRect a, ScRect b)
{
    if (a.w <= 0 || a.h <= 0 || b.w <= 0 || b.h <= 0) {
        return false;
    }
    if (a.x + a.w <= b.x || b.x + b.w <= a.x) {
        return false;
    }
    if (a.y + a.h <= b.y || b.y + b.h <= a.y) {
        return false;
    }
    return true;
}

void sc_compute_cid_layout(
    bool turn_list_visible,
    int32_t turn_list_bottom_y,
    bool is_rhd,
    ScCidLayout *out)
{
    int32_t col_x;
    int32_t side_banner_x;
    int32_t side_capsule_x;
    int32_t cap_primary_x;

    if (out == NULL) {
        return;
    }

    col_x = is_rhd ? (SC_CID_WIDTH - 20 - SC_CID_BANNER_W) : 20;
    cap_primary_x = is_rhd ? (SC_CID_WIDTH - 20 - SC_CID_CAPSULE_W) : 20;

    /* Adjacent inner side-column next to NavTurnList (clears NavTurnList & opposite controls) */
    side_capsule_x = is_rhd ? (col_x - 12 - SC_CID_CAPSULE_W) : (col_x + SC_CID_BANNER_W + 12);
    side_banner_x = is_rhd ? (col_x - 12 - SC_CID_BANNER_W) : (col_x + SC_CID_BANNER_W + 12);

    out->used_side_column = false;
    out->banner_rect.w = SC_CID_BANNER_W;
    out->banner_rect.h = SC_CID_BANNER_H;
    out->capsule_rect.w = SC_CID_CAPSULE_W;
    out->capsule_rect.h = SC_CID_CAPSULE_H;

    if (!turn_list_visible) {
        if (is_rhd) {
            out->banner_rect.x = 750;
            out->banner_rect.y = 168;
            out->capsule_rect.x = 1110;
            out->capsule_rect.y = 240;
        } else {
            out->banner_rect.x = 112;
            out->banner_rect.y = 76;
            out->capsule_rect.x = 112;
            out->capsule_rect.y = 148;
        }
        return;
    }

    if (is_rhd) {
        /* RHD active-nav: NavTurnList occupies top-right (x=750..1180, y=76..550+).
         * Place banner and capsule in the clear column immediately left of NavTurnList
         * (matching speedcam-v2 proven RHD clearance of both left map controls and NavTurnList). */
        out->used_side_column = true;
        out->banner_rect.x = 290;
        out->banner_rect.y = 76;
        out->capsule_rect.x = 650;
        out->capsule_rect.y = 148;
        return;
    }

    if (turn_list_bottom_y < 20) {
        turn_list_bottom_y = 20;
    } else if (turn_list_bottom_y > SC_CID_HEIGHT) {
        turn_list_bottom_y = SC_CID_HEIGHT;
    }

    {
        int32_t below_y = turn_list_bottom_y + 12;
        bool capsule_alone_fits = (below_y + SC_CID_CAPSULE_H <= SC_CID_BOTTOM_SAFE_Y);
        bool both_fit = (below_y + SC_CID_BANNER_H + 12 + SC_CID_CAPSULE_H <= SC_CID_BOTTOM_SAFE_Y);

        if (both_fit) {
            out->banner_rect.x = col_x;
            out->banner_rect.y = below_y;
            out->capsule_rect.x = cap_primary_x;
            out->capsule_rect.y = below_y + SC_CID_BANNER_H + 12;
        } else if (capsule_alone_fits) {
            /* Banner fits below turn list or moves to side-column; keep capsule below turn list */
            out->capsule_rect.x = cap_primary_x;
            out->capsule_rect.y = below_y;
            out->banner_rect.x = side_banner_x;
            out->banner_rect.y = 76;
            out->used_side_column = true;
        } else {
            /* Fallback side-column when turn_list_bottom_y + 12 + 220 > 1820 */
            out->used_side_column = true;
            if (below_y + SC_CID_BANNER_H <= SC_CID_BOTTOM_SAFE_Y) {
                out->banner_rect.x = col_x;
                out->banner_rect.y = below_y;
                out->capsule_rect.x = side_capsule_x;
                out->capsule_rect.y = 76;
            } else {
                out->banner_rect.x = side_banner_x;
                out->banner_rect.y = 76;
                out->capsule_rect.x = side_capsule_x;
                out->capsule_rect.y = 76 + SC_CID_BANNER_H + 12;
            }
        }
    }
}

void sc_compute_ic_layout(
    int32_t screen_w,
    int32_t screen_h,
    bool is_rhd,
    ScIcLayout *out)
{
    float scale;
    int32_t cap_w, cap_h;
    int32_t da_x, da_w;

    if (out == NULL) {
        return;
    }

    scale = (screen_h > 0) ? ((float)screen_h / 480.0f) : 1.0f;
    if (scale < 1.0f) {
        scale = 1.0f;
    }

    cap_w = (int32_t)lroundf(76.0f * scale);
    cap_h = (int32_t)lroundf(156.0f * scale);
    da_w = (int32_t)lroundf(340.0f * scale);
    da_x = (screen_w - da_w) / 2;

    out->layout_scale = scale;
    out->capsule_rect.w = cap_w;
    out->capsule_rect.h = cap_h;
    /* Anchor fallback capsule directly beneath stock ClusterSpeedSign (centered at
     * da_x + da_w == 810 @ 1.0x -> x=772, y=122, 8 px below ClusterSpeedSign bottom 114),
     * clearing TelltalesRightGroup (x=880), StatusBar (y=422), and the right bezel. */
    (void)is_rhd;
    out->capsule_rect.x = da_x + da_w - (cap_w / 2);
    out->capsule_rect.y = (int32_t)lroundf(122.0f * scale);
}

void sc_compute_ic_nested_capsule_layout(
    bool apply_scale,
    float layout_scale,
    ScIcLayout *out)
{
    float s;

    if (out == NULL) {
        return;
    }

    s = (apply_scale && isfinite(layout_scale) && layout_scale >= 1.0f) ? layout_scale : 1.0f;
    out->layout_scale = s;
    out->capsule_rect.x = (int32_t)lroundf((float)SC_IC_CAPSULE_REL_X * s);
    out->capsule_rect.y = (int32_t)lroundf((float)SC_IC_CAPSULE_REL_Y * s);
    out->capsule_rect.w = (int32_t)lroundf((float)SC_IC_CAPSULE_W * s);
    out->capsule_rect.h = (int32_t)lroundf((float)SC_IC_CAPSULE_H * s);
}
