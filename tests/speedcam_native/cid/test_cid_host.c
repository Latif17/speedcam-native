#include "cid_udp.h"
#include "embedded_assets.h"
#include "nav_audio_chime.h"
#include "qtcar_abi.h"
#include "qtcar_syms.h"
#include "render_shadow.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint32_t pin_vis_calls;
    uint32_t pin_pix_calls;
    uint32_t pin_pos_calls;
    uint32_t banner_vis_calls;
    uint32_t banner_geom_calls;
    uint32_t banner_theme_calls;
    uint32_t banner_icon_calls;
    uint32_t banner_text_calls;
    uint32_t cap_vis_calls;
    uint32_t cap_geom_calls;
    uint32_t cap_bg_calls;
    uint32_t cap_limit_calls;
    uint32_t cap_avg_calls;
    uint32_t cap_rem_calls;

    bool last_pin_vis[SC_CID_PIN_POOL_SIZE];
    int32_t last_pin_x[SC_CID_PIN_POOL_SIZE];
    int32_t last_pin_y[SC_CID_PIN_POOL_SIZE];
    bool last_banner_vis;
    ScAssetTheme last_banner_theme;
    ScAssetTheme last_banner_icon_theme;
    char last_banner_text[48];
    bool last_cap_vis;
    char last_cap_avg[12];
    bool last_cap_overspeed;
    char last_cap_limit[12];
    char last_cap_rem_val[16];
    char last_cap_rem_title[24];
} MockUiCtx;

static void mock_pin_vis(void *ctx, size_t idx, bool visible)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->pin_vis_calls++;
    m->last_pin_vis[idx] = visible;
}

static void mock_pin_pix(void *ctx, size_t idx, ScAssetTheme theme, ScAssetIcon icon)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    (void)idx;
    (void)theme;
    (void)icon;
    m->pin_pix_calls++;
}

static void mock_pin_pos(void *ctx, size_t idx, int32_t x, int32_t y)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->pin_pos_calls++;
    m->last_pin_x[idx] = x;
    m->last_pin_y[idx] = y;
}

static void mock_banner_vis(void *ctx, bool visible)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->banner_vis_calls++;
    m->last_banner_vis = visible;
}

static void mock_banner_geom(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    m->banner_geom_calls++;
}

static void mock_banner_theme(void *ctx, ScAssetTheme theme)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->banner_theme_calls++;
    m->last_banner_theme = theme;
}

static void mock_banner_icon(void *ctx, ScAssetTheme theme, ScAssetIcon icon)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    (void)icon;
    m->banner_icon_calls++;
    m->last_banner_icon_theme = theme;
}

static void mock_banner_text(void *ctx, const char *text)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->banner_text_calls++;
    snprintf(m->last_banner_text, sizeof(m->last_banner_text), "%s", text);
}

static void mock_cap_vis(void *ctx, bool visible)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->cap_vis_calls++;
    m->last_cap_vis = visible;
}

static void mock_cap_geom(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    m->cap_geom_calls++;
}

static void mock_cap_bg(void *ctx, ScAssetTheme theme)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    (void)theme;
    m->cap_bg_calls++;
}

static void mock_cap_limit(void *ctx, const char *limit_text)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->cap_limit_calls++;
    snprintf(m->last_cap_limit, sizeof(m->last_cap_limit), "%s", limit_text);
}

static void mock_cap_avg(void *ctx, const char *avg_text, bool overspeed)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->cap_avg_calls++;
    m->last_cap_overspeed = overspeed;
    snprintf(m->last_cap_avg, sizeof(m->last_cap_avg), "%s", avg_text);
}

static void mock_cap_rem(void *ctx, const char *rem_val, const char *rem_title)
{
    MockUiCtx *m = (MockUiCtx *)ctx;
    m->cap_rem_calls++;
    snprintf(m->last_cap_rem_val, sizeof(m->last_cap_rem_val), "%s", rem_val);
    snprintf(m->last_cap_rem_title, sizeof(m->last_cap_rem_title), "%s", rem_title);
}

static const ScCidUiOps k_mock_ops = {
    mock_pin_vis,
    mock_pin_pix,
    mock_pin_pos,
    mock_banner_vis,
    mock_banner_geom,
    mock_banner_theme,
    mock_banner_icon,
    mock_banner_text,
    mock_cap_vis,
    mock_cap_geom,
    mock_cap_bg,
    mock_cap_limit,
    mock_cap_avg,
    mock_cap_rem
};

static void test_shadow_delta_gating_and_pin_caps(void)
{
    ScCidRenderShadow shadow;
    MockUiCtx ctx;
    ScEngineOutput eng_out;
    ScTelemetryInput tel_in;
    ScCidLayout layout;
    ScCidProjectedPin proj[SC_CID_PIN_POOL_SIZE];
    ScCidRenderDesired desired;
    ScConfig cfg;
    uint32_t calls;
    size_t i;

    sc_cid_shadow_init(&shadow);
    sc_config_default(&cfg);
    cfg.cid_capsule_fallback = true;
    memset(&ctx, 0, sizeof(ctx));
    memset(&eng_out, 0, sizeof(eng_out));
    memset(&tel_in, 0, sizeof(tel_in));
    memset(proj, 0, sizeof(proj));

    sc_compute_cid_layout(false, 0, false, &layout);

    /* 1. Idle parked ticks: 0 UI setter calls across 10 ticks */
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 0u, &cfg, &desired);
    for (i = 0; i < 10u; ++i) {
        calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
        assert(calls == 0u);
    }
    assert(shadow.ticks_total == 10u);
    assert(shadow.setter_calls_total == 0u);

    /* 2. Free-drive: caps 16 separated pins at SC_PIN_CAP_FREE_DRIVE (8) + banner + active SPECS capsule */
    tel_in.nav_active_route_status = 0u;
    tel_in.metric_dist = false;
    eng_out.pin_count = 16u;
    for (i = 0; i < 16u; ++i) {
        eng_out.pins[i].cam_type = (i == 0u) ? TCDB_CAM_RED_LIGHT_SPEED : TCDB_CAM_FIXED;
        proj[i].screen_x = 100.0f + (float)(i % 4u) * 150.0f;
        proj[i].screen_y = 200.0f + (float)(i / 4u) * 150.0f;
        proj[i].valid = true;
    }
    eng_out.approach_active = true;
    eng_out.approach_state = TSIC_STATE_FIXED_SPEED_CAM;
    eng_out.banner_visible = true;
    snprintf(eng_out.banner_text, sizeof(eng_out.banner_text), "Speed Camera 500 yds");

    eng_out.zone_active = true;
    eng_out.current_limit_mph = 50u;
    eng_out.avg_speed_mph = 48.2;
    eng_out.overspeed = false;
    eng_out.remaining_m = 1609u;

    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 16u, &cfg, &desired);
    for (i = 0; i < SC_PIN_CAP_FREE_DRIVE; ++i) {
        assert(desired.pins[i].visible);
    }
    for (i = SC_PIN_CAP_FREE_DRIVE; i < 16u; ++i) {
        assert(!desired.pins[i].visible);
    }
    assert(desired.banner.visible);
    assert(desired.capsule.visible);
    assert(strcmp(desired.capsule.limit_text, "50") == 0);
    assert(strcmp(desired.capsule.avg_text, "48") == 0);

    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls > 0u);
    assert(ctx.pin_vis_calls == SC_PIN_CAP_FREE_DRIVE);
    assert(ctx.pin_pix_calls == SC_PIN_CAP_FREE_DRIVE);
    assert(ctx.pin_pos_calls == SC_PIN_CAP_FREE_DRIVE);
    assert(ctx.banner_vis_calls == 1u);
    assert(ctx.cap_vis_calls == 1u);

    /* Repeat tick with zero changes => 0 setter calls */
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 0u);

    /* 3. Delta-only update: overspeed turns red & avg changes to 55 */
    eng_out.avg_speed_mph = 55.4;
    eng_out.overspeed = true;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 16u, &cfg, &desired);
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 1u);
    assert(ctx.cap_avg_calls == 2u);
    assert(ctx.last_cap_overspeed == true);
    assert(strcmp(ctx.last_cap_avg, "55") == 0);

    /* 4. Active nav expands pin cap from 8 to 10 (showing slots 8..9, hiding 10..15) */
    tel_in.nav_active_route_status = 2u;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 16u, &cfg, &desired);
    for (i = 0; i < 10u; ++i) {
        assert(desired.pins[i].visible);
    }
    for (i = 10u; i < 16u; ++i) {
        assert(!desired.pins[i].visible);
    }
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 6u); /* pins 8 & 9: visible + pixmap + pos each */
    assert(ctx.pin_vis_calls == 10u);

    /* 5. No-entry average & variable limit formatting + en/en-GB remaining title (spec §7.3) */
    eng_out.no_entry_avg = true;
    eng_out.current_limit_mph = 0u;
    eng_out.overspeed = false;
    tel_in.metric_dist = true;
    tel_in.use_en_gb = false;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 16u, &cfg, &desired);
    assert(strcmp(desired.capsule.avg_text, "--") == 0);
    assert(strcmp(desired.capsule.limit_text, "VAR") == 0);
    assert(strcmp(desired.capsule.rem_title, "Remaining Kilometers") == 0);

    tel_in.use_en_gb = true;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 16u, &cfg, &desired);
    assert(strcmp(desired.capsule.rem_title, "Remaining Kilometres") == 0);

    /* 6. Hide everything -> transitions true->false once, then 0 calls on repeat */
    memset(&eng_out, 0, sizeof(eng_out));
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 0u, &cfg, &desired);
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 12u); /* 10 visible pins + 1 banner + 1 capsule */
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 0u);

    /* 7. Screen-space 35px de-overlap drops colliding pin */
    eng_out.pin_count = 2u;
    eng_out.pins[0].cam_type = TCDB_CAM_FIXED;
    eng_out.pins[1].cam_type = TCDB_CAM_FIXED;
    proj[0].screen_x = 300.0f;
    proj[0].screen_y = 400.0f;
    proj[0].valid = true;
    proj[1].screen_x = 310.0f;
    proj[1].screen_y = 410.0f;
    proj[1].valid = true;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, proj, 2u, &cfg, &desired);
    assert(desired.pins[0].visible);
    assert(!desired.pins[1].visible);

    printf("[PASS] test_shadow_delta_gating_and_pin_caps\n");
}

static void test_tsic_udp_loopback(void)
{
    int sv[2];
    ScCidIcUdpSender sender;
    TsicPacket pkt;
    uint8_t wire[TSIC_PACKET_SIZE];
    TsicPacket decoded;
    ssize_t n;

    /* Verify real AF_INET sender init succeeds for disabled & enabled paths */
    assert(sc_cid_ic_udp_init(&sender, false, "127.0.0.1", 49180u) == 0);
    memset(&pkt, 0, sizeof(pkt));
    pkt.version = TSIC_VERSION;
    pkt.flags = TSIC_FLAG_ZONE_ACTIVE;
    assert(sc_cid_ic_udp_maybe_send(&sender, 1000u, &pkt) == 0);
    assert(sender.packets_sent == 0u);
    sc_cid_ic_udp_close(&sender);

    assert(sc_cid_ic_udp_init(&sender, true, "127.0.0.1", 49180u) == 0);
    assert(sender.enabled && sender.sock_fd >= 0);
    sc_cid_ic_udp_close(&sender);

    /* Sandbox-safe AF_UNIX SOCK_DGRAM socketpair for wire send+decode+CRC verify */
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    assert(sc_cid_ic_udp_attach_fd(&sender, sv[0]) == 0);

    memset(&pkt, 0, sizeof(pkt));
    pkt.magic[0] = TSIC_MAGIC_0;
    pkt.magic[1] = TSIC_MAGIC_1;
    pkt.magic[2] = TSIC_MAGIC_2;
    pkt.magic[3] = TSIC_MAGIC_3;
    pkt.version = TSIC_VERSION;
    pkt.ttl_ms = TSIC_DEFAULT_TTL_MS;
    /* Idle initial packet skipped */
    assert(sc_cid_ic_udp_maybe_send(&sender, 100u, &pkt) == 0);

    /* Active zone sends immediately */
    pkt.seq = 1u;
    pkt.flags = TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_OVERSPEED;
    pkt.avg_speed_x10_mph = 562u;
    pkt.limit_mph = 50u;
    pkt.remaining_m = 1200u;
    assert(sc_cid_ic_udp_maybe_send(&sender, 200u, &pkt) == 1);

    n = recvfrom(sv[1], wire, sizeof(wire), 0, NULL, NULL);
    assert(n == (ssize_t)TSIC_PACKET_SIZE);
    assert(tsic_decode(wire, (size_t)n, &decoded) == 0);
    assert(decoded.avg_speed_x10_mph == 562u);
    assert(decoded.limit_mph == 50u);
    assert((decoded.flags & TSIC_FLAG_OVERSPEED) != 0u);

    /* Same state < 1000 ms skipped */
    assert(sc_cid_ic_udp_maybe_send(&sender, 700u, &pkt) == 0);
    /* Same state >= 1000 ms heartbeat sent */
    pkt.seq = 2u;
    assert(sc_cid_ic_udp_maybe_send(&sender, 1200u, &pkt) == 1);
    n = recvfrom(sv[1], wire, sizeof(wire), 0, NULL, NULL);
    assert(n == (ssize_t)TSIC_PACKET_SIZE);
    assert(tsic_decode(wire, (size_t)n, &decoded) == 0);
    assert(decoded.seq == 2u);

    /* Transition active -> inactive sends final clear packet */
    pkt.seq = 3u;
    pkt.flags = 0u;
    assert(sc_cid_ic_udp_maybe_send(&sender, 1300u, &pkt) == 1);
    n = recvfrom(sv[1], wire, sizeof(wire), 0, NULL, NULL);
    assert(n == (ssize_t)TSIC_PACKET_SIZE);
    assert(tsic_decode(wire, (size_t)n, &decoded) == 0);
    assert(decoded.flags == 0u);

    sc_cid_ic_udp_close(&sender);
    close(sv[1]);
    printf("[PASS] test_tsic_udp_loopback\n");
}

static void test_ipc_and_var_path_rejection(void)
{
    ScCidTestIpc ipc;
    int sv[2];
    const char *msg = "lat=51.507400 lon=-0.127800 hdg=90.0 speed_mps=25.0 shift=4 nav=2 rhd=1 night=1 dismiss=1 ttl_ms=3000";
    ScTelemetryInput tel_in;
    bool is_rhd = false;
    bool dismiss_req = false;
    ScCidStatusSnapshot snap;
    char tmp_template[] = "/tmp/sc_cid_status_XXXXXX";
    int tmp_fd;
    char var_buf[64];

    /* Verify AF_INET loopback bind succeeds cleanly */
    assert(sc_cid_test_ipc_init(&ipc, true, 0u) == 0);
    assert(ipc.bound_port > 0u);
    sc_cid_test_ipc_close(&ipc);

    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    assert(sc_cid_test_ipc_attach_fd(&ipc, sv[0]) == 0);

    assert(send(sv[1], msg, strlen(msg), 0) == (ssize_t)strlen(msg));
    assert(sc_cid_test_ipc_poll(&ipc, 1000u) == 1);

    memset(&tel_in, 0, sizeof(tel_in));
    sc_cid_apply_test_override(&ipc, 1200u, &tel_in, &is_rhd, &dismiss_req);
    assert(fabs(tel_in.lat_deg - 51.507400) < 1e-6);
    assert(fabs(tel_in.lon_deg - (-0.127800)) < 1e-6);
    assert(tel_in.shift_state == SC_SHIFT_DRIVE);
    assert(tel_in.nav_active_route_status == 2u);
    assert(is_rhd == true);
    assert(tel_in.night_mode == true);
    assert(dismiss_req == true);

    /* TTL expiry clears override */
    memset(&tel_in, 0, sizeof(tel_in));
    is_rhd = false;
    sc_cid_apply_test_override(&ipc, 5000u, &tel_in, &is_rhd, &dismiss_req);
    assert(!tel_in.pos_valid);
    assert(is_rhd == false);

    /* Explicit sticky ttl_ms=0 + clear=1 */
    {
        const char *sticky = "lat=52.000000 lon=-1.000000 ttl_ms=0";
        const char *clr = "clear=1";
        assert(send(sv[1], sticky, strlen(sticky), 0) == (ssize_t)strlen(sticky));
        assert(sc_cid_test_ipc_poll(&ipc, 6000u) == 1);
        memset(&tel_in, 0, sizeof(tel_in));
        sc_cid_apply_test_override(&ipc, 999999u, &tel_in, &is_rhd, &dismiss_req);
        assert(tel_in.pos_valid && fabs(tel_in.lat_deg - 52.0) < 1e-6);

        assert(send(sv[1], clr, strlen(clr), 0) == (ssize_t)strlen(clr));
        assert(sc_cid_test_ipc_poll(&ipc, 1000000u) == 1);
        memset(&tel_in, 0, sizeof(tel_in));
        sc_cid_apply_test_override(&ipc, 1000001u, &tel_in, &is_rhd, &dismiss_req);
        assert(!tel_in.pos_valid);
    }

    /* /var rejection & path traversal normalization (constructed dynamically) */
    snprintf(var_buf, sizeof(var_buf), "/%s/tmp/status.json", "var");
    assert(!sc_cid_path_is_non_var(var_buf));
    snprintf(var_buf, sizeof(var_buf), "///%s/tmp/status.json", "var");
    assert(!sc_cid_path_is_non_var(var_buf));
    snprintf(var_buf, sizeof(var_buf), "/tmp/../%s/status.json", "var");
    assert(!sc_cid_path_is_non_var(var_buf));
    assert(!sc_cid_path_is_non_var("../status.json"));
    assert(sc_cid_path_is_non_var("/run/tesla-custom/plugins/speedcam-native/status.json"));

    /* Malformed / NaN / Inf / out-of-range test-IPC frames must fail closed */
    {
        ScCidTestOverride ov_keep;
        memset(&ov_keep, 0, sizeof(ov_keep));
        ov_keep.active = true;
        ov_keep.has_lat_lon = true;
        ov_keep.lat_deg = 51.5;
        ov_keep.lon_deg = -0.1;

        const char *bad_frames[] = {
            "lat=NaN lon=-0.1",
            "lat=inf",
            "lat=95.0",
            "lon=-181.0",
            "speed_mps=-1.0",
            "lat=51.5abc",
            "zoom=99",
            "shift=9",
            "nav=notanint",
            "rhd=maybe",
            "badkey=",
            "noequals"
        };
        size_t k;
        for (k = 0; k < sizeof(bad_frames) / sizeof(bad_frames[0]); ++k) {
            assert(sc_cid_parse_test_frame(
                       (const uint8_t *)bad_frames[k], strlen(bad_frames[k]), 2000u, &ov_keep) == -1);
            assert(fabs(ov_keep.lat_deg - 51.5) < 1e-6);
            assert(fabs(ov_keep.lon_deg - (-0.1)) < 1e-6);
        }
    }

    /* Tracking mode & decimal zoom parsers */
    assert(sc_cid_parse_tracking_mode("NorthUp", 9u) == 0u);
    assert(sc_cid_parse_tracking_mode("HeadingUp", 9u) == 1u);
    assert(sc_cid_parse_tracking_mode("Overview", 9u) == 2u);
    assert(sc_cid_parse_tracking_mode("TripOverview", 9u) == 3u);
    assert(sc_cid_parse_tracking_mode("Guidance", 9u) == 4u);
    assert(sc_cid_parse_tracking_mode("2", 9u) == 2u);
    assert(sc_cid_parse_tracking_mode("unknown", 9u) == 9u);

    assert(sc_cid_parse_zoom_level("14.5", 15u) == 14u);
    assert(sc_cid_parse_zoom_level("16", 15u) == 16u);
    assert(sc_cid_parse_zoom_level("nan", 15u) == 15u);
    assert(sc_cid_parse_zoom_level("-2.0", 15u) == 15u);

    memset(&snap, 0, sizeof(snap));
    snap.ticks_total = 42u;
    snap.avg_speed_mph = NAN;
    snap.syms_ok = true;
    snap.has_map_transform = true;
    snap.overlays_ok = true;
    snap.nav_win_ok = true;
    snap.pins_ok = true;
    snap.banner_ok = true;
    snap.banner_vis = true;
    snap.banner_have_vis = false;
    snap.capsule_ok = false;
    snap.pins_vis = 0u;
    snap.pin0_x = -9999;
    snap.pin0_y = -9999;
    snap.pixmap_fails = 3u;
    assert(sc_cid_write_status_file(var_buf, true, &snap) == -1);

    tmp_fd = mkstemp(tmp_template);
    assert(tmp_fd >= 0);
    close(tmp_fd);
    assert(sc_cid_write_status_file(tmp_template, false, &snap) == -1);
    assert(sc_cid_write_status_file(tmp_template, true, &snap) == 0);
    {
        FILE *rfp = fopen(tmp_template, "r");
        char jbuf[768];
        size_t rlen;
        assert(rfp != NULL);
        rlen = fread(jbuf, 1u, sizeof(jbuf) - 1u, rfp);
        jbuf[rlen] = '\0';
        fclose(rfp);
        assert(strstr(jbuf, "\"avg_speed_mph\":0.00") != NULL);
        assert(strstr(jbuf, "\"has_map_transform\":true") != NULL);
        assert(strstr(jbuf, "\"overlays_ok\":true") != NULL);
        assert(strstr(jbuf, "\"nav_win_ok\":true") != NULL);
        assert(strstr(jbuf, "\"pins_ok\":true") != NULL);
        assert(strstr(jbuf, "\"banner_ok\":true") != NULL);
        assert(strstr(jbuf, "\"banner_vis\":true") != NULL);
        assert(strstr(jbuf, "\"banner_have_vis\":false") != NULL);
        assert(strstr(jbuf, "\"capsule_ok\":false") != NULL);
        assert(strstr(jbuf, "\"pins_vis\":0") != NULL);
        assert(strstr(jbuf, "\"pin0_x\":-9999") != NULL);
        assert(strstr(jbuf, "\"pin0_y\":-9999") != NULL);
        assert(strstr(jbuf, "\"pixmap_fails\":3") != NULL);
    }
    snap.banner_have_vis = true;
    snap.pins_vis = 4u;
    snap.pin0_x = 580;
    snap.pin0_y = 940;
    snap.route_pts = 128u;
    snap.route_matched = true;
    snap.route_gen = 7u;
    assert(sc_cid_write_status_file(tmp_template, true, &snap) == 0);
    {
        FILE *rfp = fopen(tmp_template, "r");
        char jbuf[768];
        size_t rlen;
        assert(rfp != NULL);
        rlen = fread(jbuf, 1u, sizeof(jbuf) - 1u, rfp);
        jbuf[rlen] = '\0';
        fclose(rfp);
        assert(strstr(jbuf, "\"banner_have_vis\":true") != NULL);
        assert(strstr(jbuf, "\"pins_vis\":4") != NULL);
        assert(strstr(jbuf, "\"pin0_x\":580") != NULL);
        assert(strstr(jbuf, "\"pin0_y\":940") != NULL);
        assert(strstr(jbuf, "\"route_pts\":128") != NULL);
        assert(strstr(jbuf, "\"route_matched\":true") != NULL);
        assert(strstr(jbuf, "\"route_gen\":7") != NULL);
    }
    unlink(tmp_template);

    close(sv[1]);
    sc_cid_test_ipc_close(&ipc);
    printf("[PASS] test_ipc_and_var_path_rejection\n");
}

static void dummy_fn(void) {}

static void *mock_lookup_all_ok(const char *mangled, bool use_next)
{
    (void)mangled;
    (void)use_next;
    return (void *)&dummy_fn;
}

static void *mock_lookup_missing_one(const char *mangled, bool use_next)
{
    (void)use_next;
    if (strcmp(mangled, "_ZN5Audio5proxyEv") == 0) {
        return NULL;
    }
    return (void *)&dummy_fn;
}

static void test_fail_closed_missing_symbol(void)
{
    ScQtSyms syms;
    size_t req_count = 0u;
    const char *const *names = qtcar_syms_required_names(&req_count);
    assert(names != NULL && req_count == 85u);

    assert(qtcar_syms_resolve_with(&syms, mock_lookup_all_ok) == true);
    assert(syms.syms_ok == true);
    assert(syms.resolved_count == req_count);
    assert(syms.first_missing_sym == NULL);
    assert(syms.QColor_ctor_rgb != NULL);
    assert(syms.QColor_setRgba != NULL);
    assert(syms.SkinColor_ctor_qcolor != NULL);
    assert(syms.Audio_proxy != NULL);
    assert(syms.Audio_asyncPlaySpeedAssistWarningChime != NULL);
    assert(syms.DisplayView_enable != NULL);
    assert(syms.DisplayView_setUseLayer != NULL);
    assert(syms.MapMarkerManager_draw != NULL);
    assert(syms.NativeMapView_screenLocation_thunk != NULL);
    assert(syms.QPainter_drawImage_pointf != NULL);
    assert(syms.RouteLineModel_setRouteLine != NULL);

    assert(qtcar_syms_resolve_with(&syms, mock_lookup_missing_one) == false);
    assert(syms.syms_ok == false);
    assert(syms.first_missing_sym != NULL);
    assert(strcmp(syms.first_missing_sym, "_ZN5Audio5proxyEv") == 0);
    /* Fail-closed: all dispatch pointers cleared */
    assert(syms.CenterDisplay_create == NULL);
    assert(syms.ViewFactory_createContainer == NULL);
    assert(syms.Audio_proxy == NULL);
    assert(syms.QColor_ctor_rgb == NULL);
    assert(syms.QColor_setRgba == NULL);
    assert(syms.SkinColor_ctor_qcolor == NULL);
    assert(syms.Audio_asyncPlaySpeedAssistWarningChime == NULL);
    printf("[PASS] test_fail_closed_missing_symbol\n");
}

static void test_embedded_assets_lookup(void)
{
    const uint8_t *data = NULL;
    size_t len = 0u;
    const uint8_t *dark_tl = NULL;
    size_t dark_len = 0u;
    const uint8_t *night_tl = NULL;
    size_t night_len = 0u;
    int t;
    int ic;

    assert(SC_EMBEDDED_ASSET_COUNT == 28u);
    assert(SC_EMBEDDED_ASSET_TOTAL_BYTES < 32000u);

    for (t = 0; t <= 2; ++t) {
        for (ic = 0; ic <= 4; ++ic) {
            assert(sc_lookup_embedded_asset(SC_ASSET_KIND_MARKER, (ScAssetTheme)t, (ScAssetIcon)ic, &data, &len) == 0);
            assert(len > 24u && data[0] == 0x89u && data[1] == 'P' && data[2] == 'N' && data[3] == 'G');
            assert(sc_lookup_embedded_asset(SC_ASSET_KIND_TURN_LIST, (ScAssetTheme)t, (ScAssetIcon)ic, &data, &len) == 0);
            assert(len > 24u && data[0] == 0x89u && data[1] == 'P' && data[2] == 'N' && data[3] == 'G');
        }
        assert(sc_lookup_embedded_asset(SC_ASSET_KIND_CAPSULE, (ScAssetTheme)t, SC_ASSET_ICON_SPEED_CAMERA, &data, &len) == 0);
        assert(len > 24u && data[0] == 0x89u && data[1] == 'P' && data[2] == 'N' && data[3] == 'G');
    }

    assert(sc_asset_icon_from_cam_type(4u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(5u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(6u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(14u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(8u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(9u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(10u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_tsic_state(3u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    assert(sc_asset_icon_from_tsic_state(4u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    assert(sc_asset_icon_from_tsic_state(8u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_tsic_state(9u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);

    /* darkDay turn_list falls back to night */
    assert(sc_lookup_embedded_asset(SC_ASSET_KIND_TURN_LIST, SC_ASSET_THEME_DARK_DAY, SC_ASSET_ICON_SPEED_CAMERA, &dark_tl, &dark_len) == 0);
    assert(sc_lookup_embedded_asset(SC_ASSET_KIND_TURN_LIST, SC_ASSET_THEME_NIGHT, SC_ASSET_ICON_SPEED_CAMERA, &night_tl, &night_len) == 0);
    assert(dark_tl == night_tl && dark_len == night_len);

    printf("[PASS] test_embedded_assets_lookup\n");
}

static void test_materialize_assets_and_paths(void)
{
    char dir_template[] = "/tmp/sc-cid-assets-XXXXXX";
    char nested_dir[256];
    char out_path[512];
    char dark_tl_path[512];
    char night_tl_path[512];
    char var_dir_buf[64];
    int dir_tmp_fd;
    struct stat st;
    size_t i;

    snprintf(var_dir_buf, sizeof(var_dir_buf), "%s%s", "/v", "ar/tmp/sc_assets");
    assert(sc_cid_materialize_assets(NULL) == -1);
    assert(sc_cid_materialize_assets("") == -1);
    assert(sc_cid_materialize_assets(var_dir_buf) == -1);
    assert(sc_cid_get_asset_path(
               var_dir_buf,
               SC_ASSET_KIND_MARKER,
               SC_ASSET_THEME_DAY,
               SC_ASSET_ICON_SPEED_CAMERA,
               out_path,
               sizeof(out_path)) == -1);

    dir_tmp_fd = mkstemp(dir_template);
    assert(dir_tmp_fd >= 0);
    close(dir_tmp_fd);
    assert(unlink(dir_template) == 0);
    assert(mkdir(dir_template, 0755) == 0);
    snprintf(nested_dir, sizeof(nested_dir), "%s/sub/assets", dir_template);
    assert(sc_cid_materialize_assets(nested_dir) == 0);
    assert(stat(nested_dir, &st) == 0);
    assert(S_ISDIR(st.st_mode));
    assert((st.st_mode & 0777) == 0755);

    for (i = 0u; i < SC_EMBEDDED_ASSET_COUNT; ++i) {
        const ScEmbeddedAssetMeta *m = &sc_embedded_assets_manifest[i];
        char flat[128];
        char full[512];
        uint8_t buf[2048];
        size_t j;
        size_t rlen;
        FILE *fp;

        for (j = 0u; m->rel_path[j] != '\0'; ++j) {
            flat[j] = (m->rel_path[j] == '/') ? '_' : m->rel_path[j];
        }
        flat[j] = '\0';
        snprintf(full, sizeof(full), "%s/%s", nested_dir, flat);

        assert(stat(full, &st) == 0);
        assert((st.st_mode & 0777) == 0644);
        assert((size_t)st.st_size == m->len);
        assert(m->len <= sizeof(buf));

        fp = fopen(full, "rb");
        assert(fp != NULL);
        rlen = fread(buf, 1u, sizeof(buf), fp);
        fclose(fp);
        assert(rlen == m->len);
        assert(memcmp(buf, m->data, m->len) == 0);
        unlink(full);
    }

    assert(sc_cid_get_asset_path(
               nested_dir,
               SC_ASSET_KIND_TURN_LIST,
               SC_ASSET_THEME_DARK_DAY,
               SC_ASSET_ICON_DANGER_ZONE,
               dark_tl_path,
               sizeof(dark_tl_path)) == 0);
    assert(sc_cid_get_asset_path(
               nested_dir,
               SC_ASSET_KIND_TURN_LIST,
               SC_ASSET_THEME_NIGHT,
               SC_ASSET_ICON_DANGER_ZONE,
               night_tl_path,
               sizeof(night_tl_path)) == 0);
    assert(strcmp(dark_tl_path, night_tl_path) == 0);

    rmdir(nested_dir);
    snprintf(nested_dir, sizeof(nested_dir), "%s/sub", dir_template);
    rmdir(nested_dir);
    rmdir(dir_template);
    printf("[PASS] test_materialize_assets_and_paths\n");
}

static void test_cid_udp_rejects_missing_or_hostname_host(void)
{
    ScCidIcUdpSender s;

    assert(sc_cid_ic_udp_init(&s, true, NULL, 49180u) == -1);
    assert(s.enabled == false && s.sock_fd == -1);

    assert(sc_cid_ic_udp_init(&s, true, "", 49180u) == -1);
    assert(s.enabled == false && s.sock_fd == -1);

    assert(sc_cid_ic_udp_init(&s, true, "ic", 49180u) == -1);
    assert(s.enabled == false && s.sock_fd == -1);

    assert(sc_cid_ic_udp_init(&s, true, "127.0.0.1", 49180u) == 0);
    assert(s.enabled == true && s.sock_fd >= 0);
    sc_cid_ic_udp_close(&s);
    assert(s.enabled == false && s.sock_fd == -1);

    printf("[PASS] test_cid_udp_rejects_missing_or_hostname_host\n");
}

static void test_cid_udp_maybe_send_pins_dedup_clear_and_heartbeat(void)
{
    int sv[2];
    ScCidIcUdpSender sender;
    TsipPacket pkt;
    TsipPacket decoded;
    uint8_t wire[TSIP_PACKET_SIZE];
    ssize_t n;

    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    assert(sc_cid_ic_udp_attach_fd(&sender, sv[0]) == 0);

    memset(&pkt, 0, sizeof(pkt));
    pkt.magic[0] = TSIP_MAGIC_0;
    pkt.magic[1] = TSIP_MAGIC_1;
    pkt.magic[2] = TSIP_MAGIC_2;
    pkt.magic[3] = TSIP_MAGIC_3;
    pkt.version = TSIP_VERSION;
    pkt.ttl_ms = TSIC_DEFAULT_TTL_MS;

    /* Initial empty packet skipped */
    assert(sc_cid_ic_udp_maybe_send_pins(&sender, 100u, &pkt) == 0);

    /* First non-empty TSIP packet sends immediately */
    pkt.seq = 1u;
    pkt.flags = TSIP_FLAG_ROUTE_ACTIVE | TSIP_FLAG_NIGHT_MODE;
    pkt.pin_count = 2u;
    pkt.pins[0].lat_e6 = 51507400;
    pkt.pins[0].lon_e6 = -127800;
    pkt.pins[0].cam_type = TCDB_CAM_FIXED;
    pkt.pins[1].lat_e6 = 51510000;
    pkt.pins[1].lon_e6 = -130000;
    pkt.pins[1].cam_type = TCDB_CAM_DANGER_ZONE;
    assert(sc_cid_ic_udp_maybe_send_pins(&sender, 200u, &pkt) == 1);

    n = recvfrom(sv[1], wire, sizeof(wire), 0, NULL, NULL);
    assert(n == (ssize_t)TSIP_PACKET_SIZE);
    assert(tsip_decode(wire, (size_t)n, &decoded) == 0);
    assert(decoded.seq == 1u);
    assert(decoded.flags == pkt.flags);
    assert(decoded.pin_count == 2u);
    assert(decoded.pins[0].lat_e6 == 51507400);
    assert(decoded.pins[0].lon_e6 == -127800);
    assert(decoded.pins[0].cam_type == TCDB_CAM_FIXED);
    assert(decoded.pins[1].lat_e6 == 51510000);
    assert(decoded.pins[1].lon_e6 == -130000);
    assert(decoded.pins[1].cam_type == TCDB_CAM_DANGER_ZONE);

    /* Identical content at +200 ms skipped (even when seq bumps) */
    pkt.seq = 2u;
    assert(sc_cid_ic_udp_maybe_send_pins(&sender, 400u, &pkt) == 0);

    /* Identical content at +1000 ms heartbeat sends */
    pkt.seq = 3u;
    assert(sc_cid_ic_udp_maybe_send_pins(&sender, 1200u, &pkt) == 1);
    n = recvfrom(sv[1], wire, sizeof(wire), 0, NULL, NULL);
    assert(n == (ssize_t)TSIP_PACKET_SIZE);
    assert(tsip_decode(wire, (size_t)n, &decoded) == 0);
    assert(decoded.seq == 3u);
    assert(decoded.pin_count == 2u);

    /* Transition non-empty -> empty (pin_count = 0) sends clear packet */
    pkt.seq = 4u;
    pkt.pin_count = 0u;
    memset(pkt.pins, 0, sizeof(pkt.pins));
    assert(sc_cid_ic_udp_maybe_send_pins(&sender, 1300u, &pkt) == 1);
    n = recvfrom(sv[1], wire, sizeof(wire), 0, NULL, NULL);
    assert(n == (ssize_t)TSIP_PACKET_SIZE);
    assert(tsip_decode(wire, (size_t)n, &decoded) == 0);
    assert(decoded.seq == 4u);
    assert(decoded.pin_count == 0u);

    /* Subsequent empty packets skipped */
    pkt.seq = 5u;
    pkt.flags ^= TSIP_FLAG_DARK_DAY;
    assert(sc_cid_ic_udp_maybe_send_pins(&sender, 2500u, &pkt) == 0);

    sc_cid_ic_udp_close(&sender);
    close(sv[1]);
    printf("[PASS] test_cid_udp_maybe_send_pins_dedup_clear_and_heartbeat\n");
}

static void test_cid_desired_hides_capsule_by_default_and_truncates_when_enabled(void)
{
    ScEngineOutput eng_out;
    ScTelemetryInput tel_in;
    ScCidLayout layout;
    ScCidRenderDesired desired;
    ScConfig cfg;

    memset(&eng_out, 0, sizeof(eng_out));
    memset(&tel_in, 0, sizeof(tel_in));
    sc_compute_cid_layout(true, 500, false, &layout);

    eng_out.zone_active = true;
    eng_out.current_limit_mph = 50u;
    eng_out.avg_speed_mph = 49.96;
    eng_out.overspeed = false;
    eng_out.remaining_m = 1609u;

    /* Default ScConfig keeps CID capsule hidden */
    sc_cid_build_desired(&eng_out, &tel_in, &layout, NULL, 0u, &desired);
    assert(desired.capsule.visible == false);

    /* Explicit fallback enables capsule and truncates via floor() (Review Focus #2) */
    sc_config_default(&cfg);
    cfg.cid_capsule_fallback = true;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, NULL, 0u, &cfg, &desired);
    assert(desired.capsule.visible == true);
    assert(strcmp(desired.capsule.avg_text, "49") == 0);

    eng_out.avg_speed_mph = 50.01;
    eng_out.overspeed = true;
    sc_cid_build_desired_cfg(&eng_out, &tel_in, &layout, NULL, 0u, &cfg, &desired);
    assert(strcmp(desired.capsule.avg_text, "50") == 0);
    assert(desired.capsule.overspeed == true);

    printf("[PASS] test_cid_desired_hides_capsule_by_default_and_truncates_when_enabled\n");
}

static void test_cid_desired_danger_zone_pin_icon(void)
{
    assert(sc_asset_icon_from_cam_type(11u) == SC_ASSET_ICON_DANGER_ZONE);
    assert(sc_asset_icon_from_cam_type(12u) == SC_ASSET_ICON_DANGER_ZONE);
    assert(sc_asset_icon_from_cam_type(13u) == SC_ASSET_ICON_DANGER_ZONE);
    assert(sc_asset_icon_from_cam_type(8u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(9u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(10u) == SC_ASSET_ICON_MOBILE_SPEED_CAMERA);
    assert(sc_asset_icon_from_cam_type(14u) == SC_ASSET_ICON_AVERAGE_SPEED_CAMERA);
    printf("[PASS] test_cid_desired_danger_zone_pin_icon\n");
}

static void test_cid_desired_banner_dark_day_triggers_theme_setter(void)
{
    ScCidRenderShadow shadow;
    MockUiCtx ctx;
    ScEngineOutput eng_out;
    ScTelemetryInput tel_in;
    ScCidLayout layout;
    ScCidRenderDesired desired;
    uint32_t calls;

    sc_cid_shadow_init(&shadow);
    memset(&ctx, 0, sizeof(ctx));
    memset(&eng_out, 0, sizeof(eng_out));
    memset(&tel_in, 0, sizeof(tel_in));
    sc_compute_cid_layout(false, 0, false, &layout);

    eng_out.approach_active = true;
    eng_out.approach_state = TSIC_STATE_FIXED_SPEED_CAM;
    eng_out.banner_visible = true;
    snprintf(eng_out.banner_text, sizeof(eng_out.banner_text), "Speed camera ahead");

    tel_in.night_mode = true;
    tel_in.dark_day = false;
    sc_cid_build_desired(&eng_out, &tel_in, &layout, NULL, 0u, &desired);
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls > 0u);
    assert(ctx.banner_theme_calls == 1u);
    assert(ctx.last_banner_theme == SC_ASSET_THEME_NIGHT);
    assert(ctx.banner_icon_calls == 1u);
    assert(ctx.last_banner_icon_theme == SC_ASSET_THEME_NIGHT);

    /* Switching night -> dark_day invokes set_banner_theme(DARK_DAY) and set_banner_icon(DARK_DAY) */
    tel_in.night_mode = false;
    tel_in.dark_day = true;
    sc_cid_build_desired(&eng_out, &tel_in, &layout, NULL, 0u, &desired);
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 2u);
    assert(ctx.banner_theme_calls == 2u);
    assert(ctx.last_banner_theme == SC_ASSET_THEME_DARK_DAY);
    assert(ctx.banner_icon_calls == 2u);
    assert(ctx.last_banner_icon_theme == SC_ASSET_THEME_DARK_DAY);

    /* Repeat tick -> 0 setter calls */
    calls = sc_cid_shadow_apply(&shadow, &desired, &k_mock_ops, &ctx);
    assert(calls == 0u);

    printf("[PASS] test_cid_desired_banner_dark_day_triggers_theme_setter\n");
}

static void test_cid_desired_post_cull_active_nav_cap_10(void)
{
    ScEngineOutput eng_out;
    ScTelemetryInput tel_in;
    ScCidLayout layout;
    ScCidProjectedPin proj[12];
    ScCidRenderDesired desired;
    size_t i;

    memset(&eng_out, 0, sizeof(eng_out));
    memset(&tel_in, 0, sizeof(tel_in));
    memset(proj, 0, sizeof(proj));
    sc_compute_cid_layout(true, 400, false, &layout);

    tel_in.nav_active_route_status = 2u;
    eng_out.pin_count = 12u;

    /* Pin 0 at (100, 100); pins 1 and 2 <= 35.0 px Manhattan from pin 0; pins 3..11 well separated */
    for (i = 0u; i < 12u; ++i) {
        eng_out.pins[i].cam_type = TCDB_CAM_FIXED;
        proj[i].valid = true;
    }
    proj[0].screen_x = 100.0f;
    proj[0].screen_y = 100.0f;
    proj[1].screen_x = 115.0f;
    proj[1].screen_y = 120.0f; /* |15| + |20| = 35.0 <= 35.0 */
    proj[2].screen_x = 110.0f;
    proj[2].screen_y = 110.0f; /* |10| + |10| = 20.0 <= 35.0 */
    for (i = 3u; i < 12u; ++i) {
        proj[i].screen_x = 250.0f + (float)((i - 3u) % 3u) * 200.0f;
        proj[i].screen_y = 200.0f + (float)((i - 3u) / 3u) * 200.0f;
    }

    sc_cid_build_desired(&eng_out, &tel_in, &layout, proj, 12u, &desired);
    for (i = 0u; i < 10u; ++i) {
        assert(desired.pins[i].visible == true);
    }
    for (i = 10u; i < SC_CID_PIN_POOL_SIZE; ++i) {
        assert(desired.pins[i].visible == false);
    }
    assert(desired.pins[0].x == 100 - SC_CID_PIN_HALF_SIZE);
    assert(desired.pins[0].y == 100 - SC_CID_PIN_HALF_SIZE);
    for (i = 1u; i < 10u; ++i) {
        size_t src = i + 2u; /* pins 3..11 */
        int32_t exp_x = (int32_t)lroundf(proj[src].screen_x) - SC_CID_PIN_HALF_SIZE;
        int32_t exp_y = (int32_t)lroundf(proj[src].screen_y) - SC_CID_PIN_HALF_SIZE;
        assert(desired.pins[i].x == exp_x);
        assert(desired.pins[i].y == exp_y);
    }

    printf("[PASS] test_cid_desired_post_cull_active_nav_cap_10\n");
}

static void test_cid_theme_flags_and_pin_brightness(void)
{
    /* Banner/capsule theme selection: dark_day takes precedence over night_mode */
    assert(sc_asset_theme_from_flags(0, 0) == SC_ASSET_THEME_DAY);
    assert(sc_asset_theme_from_flags(0, 1) == SC_ASSET_THEME_DARK_DAY);
    assert(sc_asset_theme_from_flags(1, 1) == SC_ASSET_THEME_DARK_DAY);
    assert(sc_asset_theme_from_flags(1, 0) == SC_ASSET_THEME_NIGHT);

    /* Map pins stay bright DAY during daytime/darkDay, switching to NIGHT only at night */
    assert(sc_pin_asset_theme_from_flags(0, 0) == SC_ASSET_THEME_DAY);
    assert(sc_pin_asset_theme_from_flags(0, 1) == SC_ASSET_THEME_DAY);
    assert(sc_pin_asset_theme_from_flags(1, 1) == SC_ASSET_THEME_DAY);
    assert(sc_pin_asset_theme_from_flags(1, 0) == SC_ASSET_THEME_NIGHT);

    printf("[PASS] test_cid_theme_flags_and_pin_brightness\n");
}

typedef struct {
    int listen_fd;
    uint8_t rx_buf[128];
    size_t rx_len;
    bool eof_seen;
} NavAudioTcpMock;

static void *nav_audio_accept_thread(void *arg)
{
    NavAudioTcpMock *m = (NavAudioTcpMock *)arg;
    int cli = accept(m->listen_fd, NULL, NULL);
    if (cli >= 0) {
        ssize_t n;
        while (m->rx_len < sizeof(m->rx_buf) &&
               (n = recv(cli, m->rx_buf + m->rx_len, sizeof(m->rx_buf) - m->rx_len, 0)) > 0) {
            m->rx_len += (size_t)n;
        }
        if (n == 0) {
            m->eof_seen = true;
        }
        close(cli);
    }
    return NULL;
}

static void write_le16_test(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_le32_test(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void test_nav_audio_chime_decimate_load_and_tcp(void)
{
    int16_t in_s[6] = { 100, 300, -1000, -2000, 32767, 32767 };
    int16_t out_s[3] = { 0, 0, 0 };
    uint8_t *pcm = NULL;
    size_t pcm_len = 0u;
    char s16_path[] = "/tmp/sc_chime_s16_XXXXXX";
    char wav_path[] = "/tmp/sc_chime_wav_XXXXXX";
    int fd;
    NavAudioTcpMock mock;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    pthread_t tid;
    uint16_t open_port;
    int dead_fd;
    struct sockaddr_in dead_addr;
    socklen_t dead_len = sizeof(dead_addr);
    uint16_t dead_port;
    struct timespec t0, t1;
    long elapsed_ms;

    /* 1. Boxcar 2:1 decimation math */
    assert(sc_nav_chime_decimate_2x(in_s, 6u, out_s, 3u) == 3u);
    assert(out_s[0] == 200);
    assert(out_s[1] == -1500);
    assert(out_s[2] == 32767);

    /* 2. Load .s16 (decimated 2:1) */
    fd = mkstemp(s16_path);
    assert(fd >= 0);
    {
        uint8_t raw[8];
        write_le16_test(raw + 0, (uint16_t)1000);
        write_le16_test(raw + 2, (uint16_t)3000);
        write_le16_test(raw + 4, (uint16_t)(int16_t)-400);
        write_le16_test(raw + 6, (uint16_t)(int16_t)-600);
        assert(write(fd, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
    }
    close(fd);
    assert(sc_nav_chime_load_pcm(s16_path, NULL, &pcm, &pcm_len) == 0);
    assert(pcm_len == 4u);
    assert((int16_t)(uint16_t)(pcm[0] | ((uint16_t)pcm[1] << 8)) == 2000);
    assert((int16_t)(uint16_t)(pcm[2] | ((uint16_t)pcm[3] << 8)) == -500);
    free(pcm);
    pcm = NULL;
    unlink(s16_path);

    /* 3. Fallback to 22050 Hz .wav when .s16 is missing */
    fd = mkstemp(wav_path);
    assert(fd >= 0);
    {
        uint8_t wav[52];
        memset(wav, 0, sizeof(wav));
        memcpy(wav + 0, "RIFF", 4);
        write_le32_test(wav + 4, 44u);
        memcpy(wav + 8, "WAVE", 4);
        memcpy(wav + 12, "fmt ", 4);
        write_le32_test(wav + 16, 16u);
        write_le16_test(wav + 20, 1u);     /* PCM */
        write_le16_test(wav + 22, 1u);     /* mono */
        write_le32_test(wav + 24, 22050u); /* 22050 Hz */
        write_le32_test(wav + 28, 44100u);
        write_le16_test(wav + 32, 2u);
        write_le16_test(wav + 34, 16u);
        memcpy(wav + 36, "data", 4);
        write_le32_test(wav + 40, 8u);
        write_le16_test(wav + 44, 0x1234u);
        write_le16_test(wav + 46, 0x5678u);
        write_le16_test(wav + 48, 0x9abcu);
        write_le16_test(wav + 50, 0xdef0u);
        assert(write(fd, wav, sizeof(wav)) == (ssize_t)sizeof(wav));
    }
    close(fd);
    assert(sc_nav_chime_load_pcm("/nonexistent/missing.s16", wav_path, &pcm, &pcm_len) == 0);
    assert(pcm_len == 8u);
    assert(pcm[0] == 0x34u && pcm[1] == 0x12u && pcm[7] == 0xdeu);
    unlink(wav_path);

    /* 4a. Sandbox-safe AF_UNIX SOCK_STREAM send_fd delivers exact PCM bytes + EOF */
    {
        int sv[2];
        uint8_t rx_unix[64];
        size_t rx_n = 0u;
        ssize_t rn;
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        assert(sc_nav_chime_send_fd(sv[0], pcm, pcm_len, 500) == 0);
        while (rx_n < sizeof(rx_unix) &&
               (rn = recv(sv[1], rx_unix + rx_n, sizeof(rx_unix) - rx_n, 0)) > 0) {
            rx_n += (size_t)rn;
        }
        assert(rn == 0); /* EOF verified */
        assert(rx_n == pcm_len);
        assert(memcmp(rx_unix, pcm, pcm_len) == 0);
        close(sv[1]);
    }

    /* 4b. Loopback TCP send delivers exact PCM bytes + EOF (skipped only if sandbox EPERM) */
    memset(&mock, 0, sizeof(mock));
    mock.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(mock.listen_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(mock.listen_fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(mock.listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    open_port = ntohs(addr.sin_port);
    assert(listen(mock.listen_fd, 1) == 0);
    assert(pthread_create(&tid, NULL, nav_audio_accept_thread, &mock) == 0);

    errno = 0;
    if (sc_nav_chime_send_tcp("127.0.0.1", open_port, pcm, pcm_len, 500) == 0) {
        assert(pthread_join(tid, NULL) == 0);
        close(mock.listen_fd);
        assert(mock.rx_len == pcm_len);
        assert(memcmp(mock.rx_buf, pcm, pcm_len) == 0);
        assert(mock.eof_seen);
    } else {
        assert(errno == EPERM);
        /* Wake accept thread cleanly via shutdown/close */
        close(mock.listen_fd);
        (void)pthread_cancel(tid);
        (void)pthread_join(tid, NULL);
    }

    /* 5. Closed-port fast failure (< 500 ms) without SIGPIPE */
    signal(SIGPIPE, SIG_DFL);
    dead_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(dead_fd >= 0);
    memset(&dead_addr, 0, sizeof(dead_addr));
    dead_addr.sin_family = AF_INET;
    dead_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(dead_fd, (const struct sockaddr *)&dead_addr, sizeof(dead_addr)) == 0);
    assert(getsockname(dead_fd, (struct sockaddr *)&dead_addr, &dead_len) == 0);
    dead_port = ntohs(dead_addr.sin_port);
    close(dead_fd);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(sc_nav_chime_send_tcp("127.0.0.1", dead_port, pcm, pcm_len, 200) == -1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed_ms = (long)(t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    assert(elapsed_ms < 500L);

    free(pcm);
    printf("[PASS] test_nav_audio_chime_decimate_load_and_tcp\n");
}

typedef struct MockAlsaState {
    int open_rc;
    int nonblock_rc;
    int set_params_rc;
    int recover_rc;
    int drain_rc;
    int open_calls;
    int open_stream;
    int open_mode;
    char open_dev[64];
    int nonblock_calls;
    int nonblock_val;
    int set_params_calls;
    int fmt;
    int access;
    unsigned int channels;
    unsigned int rate;
    int soft_resample;
    unsigned int latency;
    int writei_calls;
    int inject_epipe_on_call;
    int fail_after_write_calls;
    int recover_calls;
    int drain_calls;
    int drop_calls;
    int close_calls;
    uint8_t rx_buf[16384];
    size_t rx_len;
} MockAlsaState;

static MockAlsaState g_mock_alsa;

static int mock_pcm_open(void **pcm, const char *name, int stream, int mode)
{
    g_mock_alsa.open_calls++;
    g_mock_alsa.open_stream = stream;
    g_mock_alsa.open_mode = mode;
    if (name != NULL) {
        snprintf(g_mock_alsa.open_dev, sizeof(g_mock_alsa.open_dev), "%s", name);
    }
    if (g_mock_alsa.open_rc < 0) {
        *pcm = NULL;
        return g_mock_alsa.open_rc;
    }
    *pcm = &g_mock_alsa;
    return 0;
}

static int mock_pcm_nonblock(void *pcm, int nonblock)
{
    assert(pcm == &g_mock_alsa);
    g_mock_alsa.nonblock_calls++;
    g_mock_alsa.nonblock_val = nonblock;
    return g_mock_alsa.nonblock_rc;
}

static int mock_pcm_set_params(
    void *pcm, int fmt, int access, unsigned int channels,
    unsigned int rate, int soft_resample, unsigned int latency)
{
    assert(pcm == &g_mock_alsa);
    g_mock_alsa.set_params_calls++;
    g_mock_alsa.fmt = fmt;
    g_mock_alsa.access = access;
    g_mock_alsa.channels = channels;
    g_mock_alsa.rate = rate;
    g_mock_alsa.soft_resample = soft_resample;
    g_mock_alsa.latency = latency;
    return g_mock_alsa.set_params_rc;
}

static long mock_pcm_writei(void *pcm, const void *buffer, unsigned long size)
{
    unsigned long take = size;
    assert(pcm == &g_mock_alsa);
    g_mock_alsa.writei_calls++;
    if (g_mock_alsa.inject_epipe_on_call == g_mock_alsa.writei_calls) {
        return -EPIPE;
    }
    if (g_mock_alsa.fail_after_write_calls > 0 &&
        g_mock_alsa.writei_calls >= g_mock_alsa.fail_after_write_calls) {
        return -EIO;
    }
    if (take > 500ul) {
        take = 500ul; /* exercise short-write chunk loop */
    }
    if (g_mock_alsa.rx_len + (size_t)take * 2u <= sizeof(g_mock_alsa.rx_buf)) {
        memcpy(g_mock_alsa.rx_buf + g_mock_alsa.rx_len, buffer, (size_t)take * 2u);
        g_mock_alsa.rx_len += (size_t)take * 2u;
    }
    return (long)take;
}

static int mock_pcm_recover(void *pcm, int err, int silent)
{
    assert(pcm == &g_mock_alsa);
    (void)err;
    (void)silent;
    g_mock_alsa.recover_calls++;
    return g_mock_alsa.recover_rc;
}

static int mock_pcm_drain(void *pcm)
{
    assert(pcm == &g_mock_alsa);
    g_mock_alsa.drain_calls++;
    return g_mock_alsa.drain_rc;
}

static int mock_pcm_drop(void *pcm)
{
    assert(pcm == &g_mock_alsa);
    g_mock_alsa.drop_calls++;
    return 0;
}

static int mock_pcm_close(void *pcm)
{
    assert(pcm == &g_mock_alsa);
    g_mock_alsa.close_calls++;
    return 0;
}

static ScAlsaOps make_mock_alsa_ops(void)
{
    ScAlsaOps ops;
    ops.pcm_open = mock_pcm_open;
    ops.pcm_nonblock = mock_pcm_nonblock;
    ops.pcm_set_params = mock_pcm_set_params;
    ops.pcm_writei = mock_pcm_writei;
    ops.pcm_recover = mock_pcm_recover;
    ops.pcm_drain = mock_pcm_drain;
    ops.pcm_drop = mock_pcm_drop;
    ops.pcm_close = mock_pcm_close;
    return ops;
}

static void test_nav_audio_chime_native_and_alsa(void)
{
    char s16_path[] = "/tmp/sc_native_s16_XXXXXX";
    char wav_path[] = "/tmp/sc_native_wav_XXXXXX";
    int fd;
    uint8_t s16_raw[5000];
    uint8_t wav_buf[44 + 400];
    uint8_t *pcm = NULL;
    size_t pcm_len = 0u;
    uint32_t rate = 0u;
    size_t i;
    ScAlsaOps ops = make_mock_alsa_ops();

    for (i = 0u; i < sizeof(s16_raw); i += 2u) {
        int16_t v = (int16_t)((i * 37u) % 30000u);
        s16_raw[i] = (uint8_t)((uint16_t)v & 0xFFu);
        s16_raw[i + 1u] = (uint8_t)(((uint16_t)v >> 8) & 0xFFu);
    }
    fd = mkstemp(s16_path);
    assert(fd >= 0);
    assert(write(fd, s16_raw, sizeof(s16_raw)) == (ssize_t)sizeof(s16_raw));
    close(fd);

    /* 1. Native .s16 loads verbatim at 44100 Hz without 2:1 decimation */
    assert(sc_nav_chime_load_native_pcm(s16_path, NULL, &pcm, &pcm_len, &rate) == 0);
    assert(rate == 44100u);
    assert(pcm_len == sizeof(s16_raw));
    assert(memcmp(pcm, s16_raw, sizeof(s16_raw)) == 0);
    free(pcm);
    pcm = NULL;

    /* 2. WAV fallback preserves 22050 Hz rate */
    memset(wav_buf, 0, sizeof(wav_buf));
    memcpy(wav_buf + 0, "RIFF", 4);
    {
        uint32_t riff_sz = (uint32_t)(sizeof(wav_buf) - 8u);
        uint32_t fmt_sz = 16u;
        uint32_t sr = 22050u;
        uint32_t br = sr * 2u;
        uint32_t data_sz = 400u;
        memcpy(wav_buf + 4, &riff_sz, 4);
        memcpy(wav_buf + 8, "WAVEfmt ", 8);
        memcpy(wav_buf + 16, &fmt_sz, 4);
        wav_buf[20] = 1u;
        wav_buf[22] = 1u;
        memcpy(wav_buf + 24, &sr, 4);
        memcpy(wav_buf + 28, &br, 4);
        wav_buf[32] = 2u;
        wav_buf[34] = 16u;
        memcpy(wav_buf + 36, "data", 4);
        memcpy(wav_buf + 40, &data_sz, 4);
        for (i = 0u; i < 400u; ++i) {
            wav_buf[44u + i] = (uint8_t)(i & 0xFFu);
        }
    }
    fd = mkstemp(wav_path);
    assert(fd >= 0);
    assert(write(fd, wav_buf, sizeof(wav_buf)) == (ssize_t)sizeof(wav_buf));
    close(fd);

    assert(sc_nav_chime_load_native_pcm("/tmp/sc_nonexistent_s16_file", wav_path, &pcm, &pcm_len, &rate) == 0);
    assert(rate == 22050u);
    assert(pcm_len == 400u);
    assert(memcmp(pcm, wav_buf + 44u, 400u) == 0);
    free(pcm);
    pcm = NULL;
    unlink(s16_path);
    unlink(wav_path);

    /* Reject missing / corrupt inputs */
    assert(sc_nav_chime_load_native_pcm("/tmp/sc_no_s16", "/tmp/sc_no_wav", &pcm, &pcm_len, &rate) == -1);
    assert(pcm == NULL && pcm_len == 0u && rate == 0u);

    /* 3. ALSA happy path + chunking + -EPIPE underrun recovery */
    memset(&g_mock_alsa, 0, sizeof(g_mock_alsa));
    g_mock_alsa.inject_epipe_on_call = 2;
    assert(sc_nav_chime_play_alsa_with_ops(&ops, "navigation", s16_raw, sizeof(s16_raw), 44100u) == 0);
    assert(g_mock_alsa.open_calls == 1);
    assert(strcmp(g_mock_alsa.open_dev, "navigation") == 0);
    assert(g_mock_alsa.open_stream == 0 && g_mock_alsa.open_mode == 1);
    assert(g_mock_alsa.nonblock_calls == 1 && g_mock_alsa.nonblock_val == 0);
    assert(g_mock_alsa.set_params_calls == 1);
    assert(g_mock_alsa.fmt == 2 && g_mock_alsa.access == 3 && g_mock_alsa.channels == 1u);
    assert(g_mock_alsa.rate == 44100u && g_mock_alsa.soft_resample == 1 && g_mock_alsa.latency == 50000u);
    assert(g_mock_alsa.recover_calls == 1);
    assert(g_mock_alsa.drain_calls == 1 && g_mock_alsa.drop_calls == 0 && g_mock_alsa.close_calls == 1);
    assert(g_mock_alsa.rx_len == sizeof(s16_raw));
    assert(memcmp(g_mock_alsa.rx_buf, s16_raw, sizeof(s16_raw)) == 0);

    /* 4. -EBUSY open -> clean fast failure without writei/close */
    memset(&g_mock_alsa, 0, sizeof(g_mock_alsa));
    g_mock_alsa.open_rc = -EBUSY;
    assert(sc_nav_chime_play_alsa_with_ops(&ops, "navigation", s16_raw, sizeof(s16_raw), 44100u) == -1);
    assert(g_mock_alsa.writei_calls == 0 && g_mock_alsa.close_calls == 0);

    /* 5. Unrecoverable write error -> drop + close */
    memset(&g_mock_alsa, 0, sizeof(g_mock_alsa));
    g_mock_alsa.fail_after_write_calls = 2;
    g_mock_alsa.recover_rc = -EIO;
    assert(sc_nav_chime_play_alsa_with_ops(&ops, "navigation", s16_raw, sizeof(s16_raw), 44100u) == -1);
    assert(g_mock_alsa.drop_calls == 1 && g_mock_alsa.close_calls == 1 && g_mock_alsa.drain_calls == 0);

    /* 6. Invalid args rejected */
    assert(sc_nav_chime_play_alsa_with_ops(NULL, "navigation", s16_raw, sizeof(s16_raw), 44100u) == -1);
    assert(sc_nav_chime_play_alsa_with_ops(&ops, "", s16_raw, sizeof(s16_raw), 44100u) == -1);
    assert(sc_nav_chime_play_alsa_with_ops(&ops, "navigation", s16_raw, 101u, 44100u) == -1);
    assert(sc_nav_chime_play_alsa_with_ops(&ops, "navigation", s16_raw, sizeof(s16_raw), 4000u) == -1);

    printf("[PASS] test_nav_audio_chime_native_and_alsa\n");
}

int main(void)
{
    test_shadow_delta_gating_and_pin_caps();
    test_tsic_udp_loopback();
    test_ipc_and_var_path_rejection();
    test_fail_closed_missing_symbol();
    test_embedded_assets_lookup();
    test_materialize_assets_and_paths();
    test_cid_udp_rejects_missing_or_hostname_host();
    test_cid_udp_maybe_send_pins_dedup_clear_and_heartbeat();
    test_cid_desired_hides_capsule_by_default_and_truncates_when_enabled();
    test_cid_desired_danger_zone_pin_icon();
    test_cid_desired_banner_dark_day_triggers_theme_setter();
    test_cid_desired_post_cull_active_nav_cap_10();
    test_cid_theme_flags_and_pin_brightness();
    test_nav_audio_chime_decimate_load_and_tcp();
    test_nav_audio_chime_native_and_alsa();
    printf("ALL CID HOST TESTS PASSED\n");
    return 0;
}
