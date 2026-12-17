#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "embedded_ic_assets.h"
#include "ic_state.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int visible_calls;
    int geom_calls;
    int theme_calls;
    int icon_calls;
    int avg_title_calls;
    int avg_text_calls;
    int avg_color_calls;
    int limit_text_calls;
    int dist_text_calls;
    int dist_title_calls;

    bool last_visible;
    ScRect last_rect;
    IcThemeMode last_theme;
    IcIconKind last_icon;
    char last_avg_title[16];
    char last_avg_text[16];
    uint32_t last_avg_color;
    char last_limit_text[16];
    char last_dist_text[16];
    char last_dist_title[32];
} MockUiCtx;

static void mock_set_visible(void *ctx, bool v) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->visible_calls++;
    m->last_visible = v;
}
static void mock_set_geom(void *ctx, ScRect r) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->geom_calls++;
    m->last_rect = r;
}
static void mock_set_theme(void *ctx, IcThemeMode t) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->theme_calls++;
    m->last_theme = t;
}
static void mock_set_icon(void *ctx, IcIconKind icon, IcThemeMode t) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->icon_calls++;
    m->last_icon = icon;
    (void)t;
}
static void mock_set_avg_title(void *ctx, const char *s) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->avg_title_calls++;
    snprintf(m->last_avg_title, sizeof(m->last_avg_title), "%s", s);
}
static void mock_set_avg_text(void *ctx, const char *s) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->avg_text_calls++;
    snprintf(m->last_avg_text, sizeof(m->last_avg_text), "%s", s);
}
static void mock_set_avg_color(void *ctx, uint32_t argb) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->avg_color_calls++;
    m->last_avg_color = argb;
}
static void mock_set_limit_text(void *ctx, const char *s) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->limit_text_calls++;
    snprintf(m->last_limit_text, sizeof(m->last_limit_text), "%s", s);
}
static void mock_set_dist_text(void *ctx, const char *s) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->dist_text_calls++;
    snprintf(m->last_dist_text, sizeof(m->last_dist_text), "%s", s);
}
static void mock_set_dist_title(void *ctx, const char *s) {
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->dist_title_calls++;
    snprintf(m->last_dist_title, sizeof(m->last_dist_title), "%s", s);
}

static const IcRenderOps kMockOps = {
    mock_set_visible,
    mock_set_geom,
    mock_set_theme,
    mock_set_icon,
    mock_set_avg_title,
    mock_set_avg_text,
    mock_set_avg_color,
    mock_set_limit_text,
    mock_set_dist_text,
    mock_set_dist_title
};

static TsicPacket make_pkt(uint32_t seq, uint16_t flags, uint16_t avg_x10,
                           uint16_t limit, uint32_t rem_m) {
    TsicPacket p;
    memset(&p, 0, sizeof(p));
    p.magic[0] = TSIC_MAGIC_0;
    p.magic[1] = TSIC_MAGIC_1;
    p.magic[2] = TSIC_MAGIC_2;
    p.magic[3] = TSIC_MAGIC_3;
    p.version = TSIC_VERSION;
    p.flags = flags;
    p.seq = seq;
    p.ttl_ms = TSIC_DEFAULT_TTL_MS;
    p.avg_speed_x10_mph = avg_x10;
    p.limit_mph = limit;
    p.remaining_m = rem_m;
    return p;
}

static void test_tsic_validation_and_dedup(void) {
    IcRxState rx;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt;

    ic_rx_init(&rx);
    pkt = make_pkt(10u, TSIC_FLAG_ZONE_ACTIVE, 486u, 50u, 1609u);
    assert(tsic_encode(&pkt, buf) == 0);

    /* Wrong length dropped */
    assert(!ic_rx_ingest(&rx, buf, TSIC_PACKET_SIZE - 1u, 1000ULL));
    assert(!ic_rx_ingest(&rx, buf, TSIC_PACKET_SIZE + 1u, 1000ULL));
    assert(rx.packets_dropped == 2u);

    /* Bad CRC dropped */
    buf[10] ^= 0xFFu;
    assert(!ic_rx_ingest(&rx, buf, sizeof(buf), 1000ULL));
    assert(rx.packets_dropped == 3u);

    /* Wrong version dropped */
    assert(tsic_encode(&pkt, buf) == 0);
    buf[4] = 2u;
    assert(!ic_rx_ingest(&rx, buf, sizeof(buf), 1000ULL));
    assert(rx.packets_dropped == 4u);

    /* Valid packet accepted */
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 1000ULL));
    assert(rx.has_packet);
    assert(rx.packets_accepted == 1u);

    /* Duplicate seq & out-of-order seq dropped */
    assert(!ic_rx_ingest(&rx, buf, sizeof(buf), 1100ULL));
    pkt.seq = 9u;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(!ic_rx_ingest(&rx, buf, sizeof(buf), 1100ULL));
    assert(rx.packets_dropped == 6u);

    /* Newer seq accepted */
    pkt.seq = 11u;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 1200ULL));
    assert(rx.packets_accepted == 2u);
}

static void test_ttl_expiry_autoclear(void) {
    IcRxState rx;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt = make_pkt(5u, TSIC_FLAG_ZONE_ACTIVE, 490u, 50u, 805u);
    IcUiTarget target;

    ic_rx_init(&rx);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 5000ULL));

    /* At 7000 ms (2000 ms elapsed, <= ttl): still active */
    assert(!ic_rx_check_expiry(&rx, 7000ULL));
    assert(rx.has_packet);
    ic_build_ui_target(&rx, 1.0f, false, &target);
    assert(target.visible);

    /* At 7001 ms (> 2000 ms TTL): expired and cleared */
    assert(ic_rx_check_expiry(&rx, 7001ULL));
    assert(!rx.has_packet);
    assert(rx.expired);
    assert(rx.ttl_expiries == 1u);
    ic_build_ui_target(&rx, 1.0f, false, &target);
    assert(!target.visible);

    /* After expiry, CID restart with seq=1 is accepted cleanly */
    pkt.seq = 1u;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 7500ULL));
    assert(rx.has_packet);
}

static void test_shadow_delta_gating(void) {
    IcRxState rx;
    IcRenderShadow shadow;
    IcUiTarget target;
    MockUiCtx ui;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt;
    uint32_t calls;

    ic_rx_init(&rx);
    ic_shadow_init(&shadow);
    memset(&ui, 0, sizeof(ui));

    pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE, 480u, 50u, 1609u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 1000ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);

    calls = ic_render_apply_delta(&shadow, &target, &kMockOps, &ui);
    assert(calls == 10u);
    assert(ui.last_visible);
    assert(strcmp(ui.last_avg_title, "Average") == 0);
    assert(strcmp(ui.last_avg_text, "48") == 0);
    assert(strcmp(ui.last_limit_text, "50") == 0);
    assert(strcmp(ui.last_dist_text, "1.0") == 0);
    assert(strcmp(ui.last_dist_title, "Miles Left") == 0);
    assert(ui.last_avg_color == IC_COLOR_DAY_PRIMARY);

    /* Unchanged heartbeat -> ZERO setter calls */
    pkt.seq = 2u;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 2000ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);
    calls = ic_render_apply_delta(&shadow, &target, &kMockOps, &ui);
    assert(calls == 0u);

    /* Change ONLY remaining_m -> ONLY set_dist_text fires */
    pkt.seq = 3u;
    pkt.remaining_m = 805u; /* 0.5 mi */
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 2500ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);
    calls = ic_render_apply_delta(&shadow, &target, &kMockOps, &ui);
    assert(calls == 1u);
    assert(strcmp(ui.last_dist_text, "0.5") == 0);

    /* Overspeed delta -> set_avg_color(0xFFFF3A3A) fires */
    pkt.seq = 4u;
    pkt.flags |= TSIC_FLAG_OVERSPEED;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 3000ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);
    calls = ic_render_apply_delta(&shadow, &target, &kMockOps, &ui);
    assert(calls == 1u);
    assert(ui.last_avg_color == 0xFFFF3A3Au);

    /* Expiry hides with single set_visible(false) call (> 2000 ms after last_rx_ms=3000) */
    assert(ic_rx_check_expiry(&rx, 5001ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);
    calls = ic_render_apply_delta(&shadow, &target, &kMockOps, &ui);
    assert(calls == 1u);
    assert(!ui.last_visible);

    /* Repeated hidden tick -> ZERO setter calls */
    calls = ic_render_apply_delta(&shadow, &target, &kMockOps, &ui);
    assert(calls == 0u);

    /* Initial hidden tick followed by first visible IC_THEME_DAY tick must apply theme/icon/colors */
    {
        IcRxState rx2;
        IcRenderShadow shadow2;
        MockUiCtx ui2;
        IcUiTarget hidden_t;

        ic_rx_init(&rx2);
        ic_shadow_init(&shadow2);
        memset(&ui2, 0, sizeof(ui2));

        ic_build_ui_target(&rx2, 1.0f, false, &hidden_t);
        assert(!hidden_t.visible);
        assert(ic_render_apply_delta(&shadow2, &hidden_t, &kMockOps, &ui2) == 1u);
        assert(!ui2.last_visible);
        assert(ui2.theme_calls == 0 && ui2.icon_calls == 0 && ui2.avg_color_calls == 0);

        /* Settled hidden repeat -> ZERO setter calls */
        assert(ic_render_apply_delta(&shadow2, &hidden_t, &kMockOps, &ui2) == 0u);

        pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE, 480u, 50u, 1609u);
        assert(tsic_encode(&pkt, buf) == 0);
        assert(ic_rx_ingest(&rx2, buf, sizeof(buf), 1000ULL));
        ic_build_ui_target(&rx2, 1.0f, false, &target);
        assert(target.theme == IC_THEME_DAY);

        calls = ic_render_apply_delta(&shadow2, &target, &kMockOps, &ui2);
        assert(calls == 10u);
        assert(ui2.theme_calls == 1 && ui2.last_theme == IC_THEME_DAY);
        assert(ui2.icon_calls == 1);
        assert(ui2.avg_color_calls == 1 && ui2.last_avg_color == IC_COLOR_DAY_PRIMARY);
        assert(ui2.last_visible);

        /* Identical repeat visible tick -> ZERO setter calls */
        assert(ic_render_apply_delta(&shadow2, &target, &kMockOps, &ui2) == 0u);
        assert(ui2.theme_calls == 1 && ui2.icon_calls == 1 && ui2.avg_color_calls == 1);
    }
}

static void test_formatting_variants(void) {
    IcRxState rx;
    IcUiTarget target;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt;

    ic_rx_init(&rx);
    pkt = make_pkt(
        1u,
        TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_NO_ENTRY_AVG | TSIC_FLAG_LIMIT_VARIABLE |
        TSIC_FLAG_METRIC_DIST | TSIC_FLAG_OVERSPEED | TSIC_FLAG_NIGHT_MODE,
        0u,
        0u,
        1500u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 100ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);

    assert(target.visible);
    assert(strcmp(target.avg_text, "--") == 0);
    assert(strcmp(target.limit_text, "VAR") == 0);
    assert(target.avg_color_argb == 0xFFFF3A3Au);
    assert(strcmp(target.dist_text, "1.5") == 0);
    assert(strcmp(target.dist_title, "km Left") == 0);
    assert(target.theme == IC_THEME_NIGHT);

    /* EN-GB metric title toggle */
    pkt.seq = 2u;
    pkt.flags |= TSIC_FLAG_EN_GB;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 150ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);
    assert(strcmp(target.dist_title, "km Left") == 0);

    /* Approach-only (red light speed camera): hidden by default, shown when allowed */
    pkt = make_pkt(3u, TSIC_FLAG_APPROACH_ACTIVE, 0u, 0u, 0u);
    pkt.approach_state = TSIC_STATE_RED_LIGHT_SPEED_CAM;
    pkt.approach_limit_mph = 40u;
    pkt.approach_dist_m = 322u; /* 0.2 mi */
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 200ULL));
    ic_build_ui_target(&rx, 1.0f, false, &target);
    assert(!target.visible);
    ic_build_ui_target_ex(&rx, 1.0f, false, false, true, true, &target);
    assert(target.visible);
    assert(target.icon == IC_ICON_RED_LIGHT_CAMERA);
    assert(strcmp(target.avg_text, "") == 0);
    assert(strcmp(target.avg_title, "Red Light") == 0);
    assert(strcmp(target.limit_text, "40") == 0);
    assert(strcmp(target.dist_text, "0.2") == 0);
    assert(strcmp(target.dist_title, "mi Ahead") == 0);

    /* Metric + Fixed camera approach-only */
    pkt.seq = 4u;
    pkt.flags = TSIC_FLAG_APPROACH_ACTIVE | TSIC_FLAG_METRIC_DIST;
    pkt.approach_state = TSIC_STATE_FIXED_SPEED_CAM;
    pkt.approach_dist_m = 500u;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 250ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, true, false, &target);
    assert(target.visible);
    assert(target.icon == IC_ICON_SPEED_CAMERA);
    assert(strcmp(target.avg_text, "") == 0);
    assert(strcmp(target.avg_title, "Camera") == 0);
    assert(strcmp(target.dist_title, "km Ahead") == 0);

    /* Mobile + Danger Zone labels */
    pkt.seq = 5u;
    pkt.approach_state = TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 300ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, true, false, &target);
    assert(strcmp(target.avg_title, "Mobile") == 0);

    pkt.seq = 6u;
    pkt.approach_state = TSIC_STATE_DANGEROUS_ZONE_BEGIN;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 350ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, true, false, &target);
    assert(strcmp(target.avg_title, "Danger") == 0);
}

static void test_layout_bounds_and_non_occlusion(void) {
    const float scales[2] = { 1.0f, 1.5f };
    const int widths[2] = { 1280, 1920 };
    const int heights[2] = { 480, 720 };

    for (int si = 0; si < 2; ++si) {
        float s = scales[si];
        int sw = widths[si];
        int sh = heights[si];
        ScRect speed_digits = {
            (int32_t)lroundf(550.0f * s), (int32_t)lroundf(44.0f * s),
            (int32_t)lroundf(180.0f * s), (int32_t)lroundf(76.0f * s)
        };
        ScRect speed_sign = {
            (int32_t)lroundf(777.0f * s), (int32_t)lroundf(48.0f * s),
            (int32_t)lroundf(66.0f * s), (int32_t)lroundf(66.0f * s)
        };
        ScRect telltales_right = {
            (int32_t)lroundf(880.0f * s), (int32_t)lroundf(22.0f * s),
            (int32_t)lroundf(312.0f * s), (int32_t)lroundf(50.0f * s)
        };
        ScRect status_bar = {
            0,
            (int32_t)lroundf((float)IC_STATUS_BAR_Y_1X * s),
            sw,
            (int32_t)lroundf((float)IC_STATUS_BAR_H_1X * s)
        };
        for (int rhd = 0; rhd <= 1; ++rhd) {
            IcUiTarget t;
            IcRxState rx;
            uint8_t buf[TSIC_PACKET_SIZE];
            TsicPacket pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE, 500u, 50u, 1000u);
            ic_rx_init(&rx);
            assert(tsic_encode(&pkt, buf) == 0);
            assert(ic_rx_ingest(&rx, buf, sizeof(buf), 100ULL));
            ic_build_ui_target(&rx, s, rhd != 0, &t);

            assert(t.rect.x == (int32_t)lroundf(772.0f * s));
            assert(t.rect.y == (int32_t)lroundf(122.0f * s));
            assert(t.rect.w == (int32_t)lroundf(76.0f * s));
            assert(t.rect.h == (int32_t)lroundf(156.0f * s));
            assert(t.rect.x >= 0 && t.rect.x + t.rect.w <= (int32_t)lroundf(1100.0f * s));
            assert(t.rect.y >= 0 && t.rect.y + t.rect.h <= sh);
            assert(!sc_rects_overlap(t.rect, speed_digits));
            assert(!sc_rects_overlap(t.rect, speed_sign));
            assert(!sc_rects_overlap(t.rect, telltales_right));
            assert(!sc_rects_overlap(t.rect, status_bar));
        }
    }
}

static void test_healthy_path_validation(void) {
    char tmp_path[128];
    assert(!ic_validate_healthy_path(NULL));
    assert(!ic_validate_healthy_path(""));
    assert(!ic_validate_healthy_path("/var"));
    assert(!ic_validate_healthy_path("/var/tmp/healthy"));
    assert(!ic_validate_healthy_path("/tmp/var/healthy"));
    assert(ic_write_healthy_atomic("/var/tmp/healthy", "bad") == -1);
    assert(ic_validate_healthy_path("/tmp/tesla-custom-ic/healthy"));

    snprintf(tmp_path, sizeof(tmp_path), "/tmp/test_ic_healthy_%ld", (long)getpid());
    assert(ic_write_healthy_atomic(tmp_path, "ok mode=dryrun") == 0);
    assert(access(tmp_path, R_OK) == 0);
    unlink(tmp_path);
}

static void test_ic_hides_point_approach_by_default(void) {
    IcRxState rx;
    IcUiTarget out;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt = make_pkt(1u, TSIC_FLAG_APPROACH_ACTIVE, 0u, 0u, 0u);
    pkt.approach_state = TSIC_STATE_FIXED_SPEED_CAM;
    pkt.approach_limit_mph = 50u;
    pkt.approach_dist_m = 400u;

    ic_rx_init(&rx);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 100ULL));

    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(!out.visible);

    ic_build_ui_target(&rx, 1.0f, false, &out);
    assert(!out.visible);

    ic_build_ui_target_ex(&rx, 1.0f, false, true, true, false, &out);
    assert(out.visible);
    assert(out.icon == IC_ICON_SPEED_CAMERA);

    /* When zone_active + approach_active are both set with allow_approach_alert=false,
     * zone shows with average speed camera icon rather than leaking approach icon override. */
    pkt = make_pkt(2u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_APPROACH_ACTIVE, 450u, 50u, 800u);
    pkt.approach_state = TSIC_STATE_RED_LIGHT_SPEED_CAM;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 200ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, false, false, false, &out);
    assert(out.visible);
    assert(out.icon == IC_ICON_AVERAGE_SPEED_CAMERA);

    /* Authentic 5-icon differentiation when allow_approach_alert=true. */
    pkt = make_pkt(3u, TSIC_FLAG_APPROACH_ACTIVE, 0u, 50u, 500u);
    pkt.approach_state = TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 300ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, true, false, &out);
    assert(out.visible);
    assert(out.icon == IC_ICON_AVERAGE_SPEED_CAMERA);

    pkt = make_pkt(4u, TSIC_FLAG_APPROACH_ACTIVE, 0u, 40u, 400u);
    pkt.approach_state = TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN;
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 400ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, true, false, &out);
    assert(out.visible);
    assert(out.icon == IC_ICON_MOBILE_SPEED_CAMERA);
}

static void test_ic_truncates_avg_speed_mph_and_kmh(void) {
    IcRxState rx;
    IcUiTarget out;
    IcRenderShadow shadow;
    MockUiCtx ui;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt;
    uint32_t calls;

    ic_rx_init(&rx);
    ic_shadow_init(&shadow);
    memset(&ui, 0, sizeof(ui));

    /* 499 x10 mph (49.9 mph) -> "49" with exact Day/Night/DarkDay colors */
    pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_NIGHT_MODE, 499u, 50u, 1609u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 100ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(out.visible);
    assert(strcmp(out.avg_text, "49") == 0);
    assert(strcmp(out.avg_title, "Average") == 0);
    assert(out.primary_color_argb == IC_COLOR_NIGHT_PRIMARY);
    assert(out.secondary_color_argb == IC_COLOR_NIGHT_SECONDARY);
    assert(out.avg_color_argb == 0xE6FFFFFFu);
    calls = ic_render_apply_delta(&shadow, &out, &kMockOps, &ui);
    assert(calls == 10u);
    assert(ui.avg_color_calls == 1);
    assert(ui.last_avg_color == 0xE6FFFFFFu);

    /* Transition Night -> Day: set_avg_color automatically re-invoked */
    pkt = make_pkt(2u, TSIC_FLAG_ZONE_ACTIVE, 499u, 50u, 1609u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 200ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(strcmp(out.avg_text, "49") == 0);
    assert(out.primary_color_argb == IC_COLOR_DAY_PRIMARY);
    assert(out.secondary_color_argb == IC_COLOR_DAY_SECONDARY);
    assert(out.secondary_color_argb == 0x99000000u);
    assert(SC_IC_ANIM_DURATION_MS == 350u);
    assert(out.avg_color_argb == 0xB3000000u);
    calls = ic_render_apply_delta(&shadow, &out, &kMockOps, &ui);
    assert(calls == 3u); /* set_theme + set_icon + set_avg_color */
    assert(ui.avg_color_calls == 2);
    assert(ui.last_avg_color == 0xB3000000u);

    /* Transition Day -> DarkDay: set_avg_color automatically re-invoked */
    pkt = make_pkt(3u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_DARK_DAY, 499u, 50u, 1609u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 300ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(strcmp(out.avg_text, "49") == 0);
    assert(out.primary_color_argb == IC_COLOR_DARKDAY_PRIMARY);
    assert(out.secondary_color_argb == IC_COLOR_DARKDAY_SECONDARY);
    assert(out.avg_color_argb == 0xFFFFFFFFu);
    calls = ic_render_apply_delta(&shadow, &out, &kMockOps, &ui);
    assert(calls == 3u);
    assert(ui.avg_color_calls == 3);
    assert(ui.last_avg_color == 0xFFFFFFFFu);

    /* 500 x10 mph + OVERSPEED -> "50" and #FFFF3A3A */
    pkt = make_pkt(4u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_NIGHT_MODE | TSIC_FLAG_OVERSPEED, 500u, 50u, 1000u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 400ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(strcmp(out.avg_text, "50") == 0);
    assert(out.avg_color_argb == 0xFFFF3A3Au);

    /* Metric km/h floor truncation: 311 x10 mph (50.05 km/h -> "50"), 310 x10 mph (49.88 km/h -> "49") */
    pkt = make_pkt(5u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_METRIC_DIST, 311u, 31u, 2500u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 500ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(strcmp(out.avg_text, "50") == 0);
    assert(strcmp(out.dist_title, "km Left") == 0);

    pkt = make_pkt(6u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_METRIC_DIST | TSIC_FLAG_EN_GB, 310u, 31u, 2500u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 600ULL));
    ic_build_ui_target_ex(&rx, 1.0f, false, true, false, false, &out);
    assert(strcmp(out.avg_text, "49") == 0);
    assert(strcmp(out.dist_title, "km Left") == 0);
}

static void test_ic_nested_layout_unscaled_and_scaled(void) {
    ScIcLayout lay;
    IcRxState rx;
    IcUiTarget target;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE, 450u, 50u, 1000u);

    sc_compute_ic_nested_capsule_layout(false, 1.5f, &lay);
    assert(lay.capsule_rect.x == 19);
    assert(lay.capsule_rect.y == 18);
    assert(lay.capsule_rect.w == 70);
    assert(lay.capsule_rect.h == 220);

    sc_compute_ic_nested_capsule_layout(true, 1.5f, &lay);
    assert(lay.capsule_rect.x == 29);
    assert(lay.capsule_rect.y == 27);
    assert(lay.capsule_rect.w == 105);
    assert(lay.capsule_rect.h == 330);

    ic_rx_init(&rx);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 100ULL));

    ic_build_ui_target_ex(&rx, 1.5f, false, true, false, false, &target);
    assert(target.nested_mode);
    assert(target.rect.x == 19 && target.rect.y == 18 && target.rect.w == 70 && target.rect.h == 220);
    assert(target.collapsed_h == 66);
    assert(target.icon == IC_ICON_NONE);

    /* Fallback without apply_scale remains exact 1x logical (772, 122, 76, 156) even when layout_scale=1.5 */
    ic_build_ui_target_ex(&rx, 1.5f, false, false, false, false, &target);
    assert(!target.nested_mode);
    assert(target.rect.x == 772 && target.rect.y == 122 && target.rect.w == 76 && target.rect.h == 156);
    assert(target.icon == IC_ICON_AVERAGE_SPEED_CAMERA);

    ic_build_ui_target_ex(&rx, 1.5f, false, true, false, true, &target);
    assert(target.nested_mode);
    assert(target.rect.x == 29 && target.rect.y == 27 && target.rect.w == 105 && target.rect.h == 330);
    assert(target.collapsed_h == 99);
}

static void test_ic_anim_mid_collapse_reentry_cancels_hide(void) {
    IcAnimState anim = { IC_ANIM_HIDDEN };

    assert(ic_anim_set_want_visible(&anim, true) == IC_ANIM_ACT_EXPAND);
    assert(anim.phase == IC_ANIM_EXPANDED);
    assert(ic_anim_set_want_visible(&anim, true) == IC_ANIM_ACT_NONE);

    assert(ic_anim_set_want_visible(&anim, false) == IC_ANIM_ACT_COLLAPSE);
    assert(anim.phase == IC_ANIM_COLLAPSING);
    assert(ic_anim_set_want_visible(&anim, false) == IC_ANIM_ACT_NONE);

    /* Re-entry mid-collapse cancels pending hide and re-expands */
    assert(ic_anim_set_want_visible(&anim, true) == IC_ANIM_ACT_EXPAND);
    assert(anim.phase == IC_ANIM_EXPANDED);

    /* Stale collapse timer must NOT hide the newly active capsule */
    assert(ic_anim_on_collapse_timer(&anim) == IC_ANIM_ACT_NONE);
    assert(anim.phase == IC_ANIM_EXPANDED);

    /* Separate run: normal collapse -> timer completes hide */
    anim.phase = IC_ANIM_HIDDEN;
    assert(ic_anim_set_want_visible(&anim, true) == IC_ANIM_ACT_EXPAND);
    assert(ic_anim_set_want_visible(&anim, false) == IC_ANIM_ACT_COLLAPSE);
    assert(anim.phase == IC_ANIM_COLLAPSING);
    assert(ic_anim_on_collapse_timer(&anim) == IC_ANIM_ACT_HIDE_NOW);
    assert(anim.phase == IC_ANIM_HIDDEN);
}

static void test_ic_pins_rx_ingest_dedup_and_ttl_expiry(void) {
    IcPinsRxState pins_rx;
    TsipPacket pkt;
    uint8_t tsip_buf[TSIP_PACKET_SIZE];
    uint8_t tsic_buf[TSIC_PACKET_SIZE];
    TsicPacket tsic_pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE, 400u, 50u, 500u);

    ic_pins_rx_init(&pins_rx);
    memset(&pkt, 0, sizeof(pkt));
    pkt.magic[0] = TSIP_MAGIC_0;
    pkt.magic[1] = TSIP_MAGIC_1;
    pkt.magic[2] = TSIP_MAGIC_2;
    pkt.magic[3] = TSIP_MAGIC_3;
    pkt.version = TSIP_VERSION;
    pkt.flags = TSIP_FLAG_NIGHT_MODE | TSIP_FLAG_ROUTE_ACTIVE;
    pkt.seq = 10u;
    pkt.ttl_ms = TSIC_DEFAULT_TTL_MS;
    pkt.pin_count = 2u;
    pkt.pins[0].lat_e6 = 51500000;
    pkt.pins[0].lon_e6 = -120000;
    pkt.pins[0].cam_type = 1u;
    pkt.pins[1].lat_e6 = 51510000;
    pkt.pins[1].lon_e6 = -110000;
    pkt.pins[1].cam_type = 2u;

    assert(tsip_encode(&pkt, tsip_buf) == 0);
    assert(ic_pins_rx_ingest(&pins_rx, tsip_buf, sizeof(tsip_buf), 1000ULL));
    assert(pins_rx.has_packet);
    assert(!pins_rx.expired);
    assert(pins_rx.pkt.pin_count == 2u);
    assert(pins_rx.packets_accepted == 1u);

    /* Duplicate and out-of-order seq dropped */
    assert(!ic_pins_rx_ingest(&pins_rx, tsip_buf, sizeof(tsip_buf), 1100ULL));
    pkt.seq = 9u;
    assert(tsip_encode(&pkt, tsip_buf) == 0);
    assert(!ic_pins_rx_ingest(&pins_rx, tsip_buf, sizeof(tsip_buf), 1100ULL));
    assert(pins_rx.packets_dropped == 2u);

    /* Corrupt CRC dropped */
    pkt.seq = 11u;
    assert(tsip_encode(&pkt, tsip_buf) == 0);
    tsip_buf[24] ^= 0xFFu;
    assert(!ic_pins_rx_ingest(&pins_rx, tsip_buf, sizeof(tsip_buf), 1200ULL));
    assert(pins_rx.packets_dropped == 3u);

    /* 48 B TSIC rejected cleanly */
    assert(tsic_encode(&tsic_pkt, tsic_buf) == 0);
    assert(!ic_pins_rx_ingest(&pins_rx, tsic_buf, sizeof(tsic_buf), 1200ULL));
    assert(pins_rx.packets_dropped == 4u);

    /* Still valid at rx_ms + 2000; expired at rx_ms + 2001 */
    assert(!ic_pins_rx_check_expiry(&pins_rx, 3000ULL));
    assert(pins_rx.has_packet);
    assert(pins_rx.pkt.pin_count == 2u);

    assert(ic_pins_rx_check_expiry(&pins_rx, 3001ULL));
    assert(!pins_rx.has_packet);
    assert(pins_rx.expired);
    assert(pins_rx.pkt.pin_count == 0u);
    assert(pins_rx.ttl_expiries == 1u);
}

static void cleanup_test_assets_dir(const char *base_dir) {
    char p[512];
    for (size_t i = 0; i < SC_IC_ASSET_COUNT; ++i) {
        snprintf(p, sizeof(p), "%s/%s", base_dir, sc_ic_embedded_assets[i].rel_path);
        unlink(p);
    }
    const char *subdirs[] = {
        "day/maps/v2/markers", "day/maps/v2/turn_list", "day/maps/v2", "day/maps", "day",
        "night/maps/v2/markers", "night/maps/v2/turn_list", "night/maps/v2", "night/maps", "night",
        "darkDay/maps/v2/markers", "darkDay/maps/v2", "darkDay/maps", "darkDay"
    };
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); ++i) {
        snprintf(p, sizeof(p), "%s/%s", base_dir, subdirs[i]);
        rmdir(p);
    }
    rmdir(base_dir);
}

static void test_ic_marker_asset_index_and_materialize_rejects_var(void) {
    const IcThemeMode themes[3] = { IC_THEME_DAY, IC_THEME_NIGHT, IC_THEME_DARK_DAY };
    char err[128];
    char tmp_dir[128];

    for (int ti = 0; ti < 3; ++ti) {
        int base = 13 + ti * 5;
        assert(ic_marker_asset_index(2u, themes[ti]) == base + 1);
        assert(ic_marker_asset_index(3u, themes[ti]) == base + 1);
        assert(ic_marker_asset_index(11u, themes[ti]) == base + 2);
        assert(ic_marker_asset_index(12u, themes[ti]) == base + 2);
        assert(ic_marker_asset_index(13u, themes[ti]) == base + 2);
        assert(ic_marker_asset_index(4u, themes[ti]) == base + 3);
        assert(ic_marker_asset_index(5u, themes[ti]) == base + 3);
        assert(ic_marker_asset_index(6u, themes[ti]) == base + 3);
        assert(ic_marker_asset_index(14u, themes[ti]) == base + 3);
        assert(ic_marker_asset_index(8u, themes[ti]) == base + 4);
        assert(ic_marker_asset_index(9u, themes[ti]) == base + 4);
        assert(ic_marker_asset_index(10u, themes[ti]) == base + 4);
        assert(ic_marker_asset_index(0u, themes[ti]) == base + 0);
        assert(ic_marker_asset_index(1u, themes[ti]) == base + 0);
    }

    err[0] = '\0';
    assert(ic_materialize_assets("/var/tmp/x", err, sizeof(err)) == -1);
    assert(err[0] != '\0');
    assert(ic_materialize_assets("/tmp/var/x", err, sizeof(err)) == -1);
    assert(ic_materialize_assets("", err, sizeof(err)) == -1);
    assert(ic_materialize_assets(NULL, err, sizeof(err)) == -1);
    {
        struct stat st_rel;
        err[0] = '\0';
        assert(ic_materialize_assets("var/assets", err, sizeof(err)) == -1);
        assert(err[0] != '\0');
        assert(lstat("var", &st_rel) != 0);
        assert(ic_materialize_assets("./assets", err, sizeof(err)) == -1);
    }

    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/test_ic_assets_%ld", (long)getpid());
    cleanup_test_assets_dir(tmp_dir);
    assert(ic_materialize_assets(tmp_dir, err, sizeof(err)) == 0);
    assert(SC_IC_ASSET_COUNT == 28u);
    for (size_t i = 0; i < SC_IC_ASSET_COUNT; ++i) {
        char fpath[512];
        struct stat st;
        unsigned char buf[4096];
        FILE *fp;
        size_t nread;

        snprintf(fpath, sizeof(fpath), "%s/%s", tmp_dir, sc_ic_embedded_assets[i].rel_path);
        assert(stat(fpath, &st) == 0);
        assert(S_ISREG(st.st_mode));
        assert((st.st_mode & 0777) == 0644);
        assert((size_t)st.st_size == sc_ic_embedded_assets[i].size);
        assert(sc_ic_embedded_assets[i].size <= sizeof(buf));

        fp = fopen(fpath, "rb");
        assert(fp != NULL);
        nread = fread(buf, 1u, sizeof(buf), fp);
        fclose(fp);
        assert(nread == sc_ic_embedded_assets[i].size);
        assert(memcmp(buf, sc_ic_embedded_assets[i].data, sc_ic_embedded_assets[i].size) == 0);
    }
    cleanup_test_assets_dir(tmp_dir);

    /* Symlink directory under /tmp must be rejected via lstat/O_NOFOLLOW */
    {
        char sym_sub[256];
        assert(mkdir(tmp_dir, 0755) == 0);
        snprintf(sym_sub, sizeof(sym_sub), "%s/day", tmp_dir);
        assert(symlink("/tmp", sym_sub) == 0);
        assert(ic_materialize_assets(tmp_dir, err, sizeof(err)) == -1);
        unlink(sym_sub);
        rmdir(tmp_dir);
    }
}

static void test_ic_dark_day_and_pin_theme_precedence(void) {
    IcRxState rx;
    uint8_t buf[TSIC_PACKET_SIZE];
    TsicPacket pkt;
    IcUiTarget out;

    /* Capsule: NIGHT_MODE | DARK_DAY resolves DARK_DAY (dark_day takes precedence) */
    ic_rx_init(&rx);
    pkt = make_pkt(1u, TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_NIGHT_MODE | TSIC_FLAG_DARK_DAY, 450u, 50u, 1000u);
    assert(tsic_encode(&pkt, buf) == 0);
    assert(ic_rx_ingest(&rx, buf, sizeof(buf), 100ULL));
    ic_build_ui_target(&rx, 1.0f, false, &out);
    assert(out.theme == IC_THEME_DARK_DAY);

    /* Pins: stay bright DAY whenever dark_day or daytime; only pure night switches to NIGHT */
    assert(ic_pin_theme_from_flags(0u) == IC_THEME_DAY);
    assert(ic_pin_theme_from_flags(TSIP_FLAG_DARK_DAY) == IC_THEME_DAY);
    assert(ic_pin_theme_from_flags(TSIP_FLAG_NIGHT_MODE | TSIP_FLAG_DARK_DAY) == IC_THEME_DAY);
    assert(ic_pin_theme_from_flags(TSIP_FLAG_NIGHT_MODE) == IC_THEME_NIGHT);
}

int main(void) {
    test_tsic_validation_and_dedup();
    test_ttl_expiry_autoclear();
    test_shadow_delta_gating();
    test_formatting_variants();
    test_layout_bounds_and_non_occlusion();
    test_healthy_path_validation();
    test_ic_hides_point_approach_by_default();
    test_ic_truncates_avg_speed_mph_and_kmh();
    test_ic_nested_layout_unscaled_and_scaled();
    test_ic_anim_mid_collapse_reentry_cancels_hide();
    test_ic_pins_rx_ingest_dedup_and_ttl_expiry();
    test_ic_marker_asset_index_and_materialize_rejects_var();
    test_ic_dark_day_and_pin_theme_precedence();
    printf("ALL 13 IC HOST TESTS PASSED\n");
    return 0;
}
