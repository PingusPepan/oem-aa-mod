// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host regression test for AAP-owned SyncBit handling in svcjcinavi/merge.cpp.
// Exercises the exported HUD hooks directly against mock downstream setters:
//   - maneuver changes at 0 m distance on the same road advance SyncBit (PR #8)
//   - pure distance ticks and interleaved OEM TSR frames hold SyncBit steady
//     even when svcjcinavi's incoming disp->text_ID3 shifts, preventing HUD
//     maneuver approach progress-bar resets
//   - street-name changes advance SyncBit and keep maneuver + Msg2 paired
//   - SyncBit wraps cleanly within 1..7

#define LOG_LEVEL 5
#include "../mazda/patches/svcjcinavi/merge.cpp"

#include <cstdio>
#include <cstring>

static int g_fail = 0;
static int g_dummy_conn = 1;
static VbsNaviHudDisplay g_forwarded_display = {};
static VbsNaviHudMsg2 g_forwarded_msg2 = {};
static unsigned g_set_calls = 0;
static unsigned g_msg2_calls = 0;

#define CHECK_EQ_U(got, exp, msg) do {                                   \
        unsigned long _g = (unsigned long)(got), _e = (unsigned long)(exp); \
        if (_g != _e) { printf("  FAIL: %s (got %lu, want %lu)\n",       \
                               (msg), _g, _e); g_fail = 1; }             \
        else          { printf("  ok:   %s = %lu\n", (msg), _g); }       \
    } while (0)

#define CHECK_EQ_S(got, exp, msg) do {                                   \
        if (std::strcmp((got), (exp)) != 0) {                            \
            printf("  FAIL: %s (got \"%s\", want \"%s\")\n",             \
                   (msg), (got), (exp)); g_fail = 1; }                   \
        else { printf("  ok:   %s = \"%s\"\n", (msg), (got)); }          \
    } while (0)

static int mock_set(void *, VbsNaviHudDisplay *disp, void *, void *, void *)
{
    g_forwarded_display = *disp;
    ++g_set_calls;
    return 17;
}

static int mock_msg2(void *, VbsNaviHudMsg2 *msg2, void *, void *, void *)
{
    g_forwarded_msg2 = *msg2;
    ++g_msg2_calls;
    return 23;
}

static void reset_merge_state()
{
    g_gate_done      = true;
    g_enabled        = true;
    g_real_set       = mock_set;
    g_real_msg2      = mock_msg2;
    g_real_set_lanes = nullptr;
    g_cur_street     = nullptr;

    clear_aap_ownership();
    g_aap_last             = 0;
    g_last_sent_sync       = 0;
    g_msg2_sync            = 0;
    g_sync_bumped_in_frame = false;
    g_street_action        = STREET_PASSTHROUGH;
    g_lane_action          = LANE_PASSTHROUGH;
    g_lanes_spliced        = false;
    g_lane_capture_pending = false;
    g_oem_speed            = 0;
    g_oem_sunit            = 0;

    g_forwarded_display = {};
    g_forwarded_msg2    = {};
    g_set_calls         = 0;
    g_msg2_calls        = 0;
}

static int send_aap(uint32_t maneuver, uint16_t distance, uint8_t syncbit)
{
    VbsNaviHudDisplay disp = {};
    disp.nextManeuverInfo  = maneuver;
    disp.distanceValue     = distance;
    disp.displaySpeedLimit = kAapSpeedSentinel;
    disp.text_ID3          = syncbit;
    return VBS_NAVI_SetHUDDisplayMsgReq(&g_dummy_conn, &disp, nullptr, nullptr, nullptr);
}

static int send_oem(uint32_t maneuver, uint16_t distance, uint16_t speed,
                    uint8_t syncbit)
{
    VbsNaviHudDisplay disp = {};
    disp.nextManeuverInfo  = maneuver;
    disp.distanceValue     = distance;
    disp.displaySpeedLimit = speed;
    disp.text_ID3          = syncbit;
    return VBS_NAVI_SetHUDDisplayMsgReq(&g_dummy_conn, &disp, nullptr, nullptr, nullptr);
}

static int send_street(const char *road, uint8_t syncbit)
{
    VbsNaviHudMsg2 msg2 = {};
    msg2.guidancePointName = road;
    msg2.syncBit           = syncbit;
    return VBS_NAVI_TMC_SetHUD_Display_Msg2(&g_dummy_conn, &msg2, nullptr, nullptr, nullptr);
}

int main()
{
    reset_merge_state();

    printf("[1] maneuver changes at 0 m on same road advance SyncBit; TSR & distance ticks hold it steady\n");
    CHECK_EQ_U(send_oem(0, 0, 50, 1), 17, "idle OEM TSR frame seeds last sent SyncBit");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 1, "idle OEM SyncBit passed through");

    CHECK_EQ_U(send_aap(8, 0, 2), 17, "initial AAP maneuver forwarded");
    CHECK_EQ_U(g_forwarded_display.nextManeuverInfo, 8, "initial maneuver retained");
    CHECK_EQ_U(g_forwarded_display.distanceValue, 0, "initial distance is zero");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 2, "initial AAP SyncBit advances past idle OEM SyncBit");

    CHECK_EQ_U(send_street("MAIN STREET", 2), 23, "initial road forwarded");
    CHECK_EQ_S(g_forwarded_msg2.guidancePointName, "MAIN STREET",
               "initial road captured");
    CHECK_EQ_U(g_forwarded_msg2.syncBit, 2, "initial road matches AAP SyncBit");

    CHECK_EQ_U(send_aap(9, 0, 2), 17, "changed AAP maneuver at 0 m forwarded");
    CHECK_EQ_U(g_forwarded_display.nextManeuverInfo, 9, "new maneuver forwarded");
    CHECK_EQ_U(g_forwarded_display.distanceValue, 0,
               "distance remains zero for changed maneuver");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 3,
               "SyncBit advances when maneuver changes with unchanged 0 m distance");

    CHECK_EQ_U(send_street("MAIN STREET", 2), 23, "unchanged road forwarded");
    CHECK_EQ_U(g_forwarded_msg2.syncBit, 3,
               "AAP street strip matches incremented maneuver SyncBit");
    CHECK_EQ_S(g_forwarded_msg2.guidancePointName, "MAIN STREET",
               "road remains unchanged after maneuver update");

    CHECK_EQ_U(send_aap(9, 500, 5), 17, "distance tick with shifted OEM SyncBit forwarded");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 3,
               "pure distance tick with shifted OEM SyncBit holds AAP generation steady");
    CHECK_EQ_U(send_street("MAIN STREET", 5), 23, "paired street strip for distance tick");
    CHECK_EQ_U(g_forwarded_msg2.syncBit, 3, "paired street strip holds AAP generation steady");

    CHECK_EQ_U(send_aap(9, 400, 2), 17, "distance tick with lower OEM SyncBit forwarded");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 3,
               "lower OEM SyncBit neither rolls back nor bumps AAP generation");
    CHECK_EQ_U(send_street("MAIN STREET", 2), 23, "paired street strip for lower OEM SyncBit");

    CHECK_EQ_U(send_oem(0, 0, 60, 4), 17, "interleaved OEM TSR frame spliced while AAP is active");
    CHECK_EQ_U(g_forwarded_display.nextManeuverInfo, 9, "OEM TSR frame carries spliced AAP maneuver");
    CHECK_EQ_U(g_forwarded_display.displaySpeedLimit, 60, "OEM TSR frame updates spliced speed limit");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 3,
               "OEM TSR frame holds current AAP SyncBit steady");
    CHECK_EQ_U(send_street("OEM STREET", 4), 23, "OEM street strip replaced while AAP is active");
    CHECK_EQ_U(g_forwarded_msg2.syncBit, 3,
               "replaced OEM street strip matches current AAP generation");
    CHECK_EQ_S(g_forwarded_msg2.guidancePointName, "MAIN STREET",
               "replaced OEM street uses captured AAP street");

    CHECK_EQ_U(send_aap(9, 300, 6), 17, "post-TSR AAP distance tick forwarded");
    CHECK_EQ_U(g_forwarded_display.displaySpeedLimit, 60, "post-TSR AAP frame keeps updated OEM speed");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 3,
               "post-TSR AAP distance tick keeps SyncBit steady (no progress-bar reset)");
    CHECK_EQ_U(send_street("MAIN STREET", 6), 23, "post-TSR AAP street strip forwarded");

    CHECK_EQ_U(send_aap(9, 300, 6), 17, "same-maneuver frame preceding road change forwarded");
    CHECK_EQ_U(send_street("SECOND STREET", 6), 23, "changed road name forwarded");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 4,
               "road-only change re-emits maneuver on bumped SyncBit");
    CHECK_EQ_U(g_forwarded_msg2.syncBit, 4,
               "changed road strip advances and matches bumped SyncBit");
    CHECK_EQ_S(g_forwarded_msg2.guidancePointName, "SECOND STREET",
               "new road name captured");

    CHECK_EQ_U(send_aap(0, 0, 0), 17, "empty AAP frame relinquishes ownership");
    CHECK_EQ_U(send_oem(0, 0, 50, 2), 17, "OEM frame passes through after AAP stops");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 2,
               "inactive OEM maneuver retains its own SyncBit");
    CHECK_EQ_U(send_street("OEM STREET", 2), 23,
               "OEM street strip passes through after AAP stops");
    CHECK_EQ_U(g_forwarded_msg2.syncBit, 2,
               "inactive OEM street retains its own SyncBit");
    CHECK_EQ_S(g_forwarded_msg2.guidancePointName, "OEM STREET",
               "inactive OEM street is not replaced by stale AAP street");

    CHECK_EQ_U(g_set_calls, 11, "all maneuver frames (including street-change re-emit) reached setter");
    CHECK_EQ_U(g_msg2_calls, 8, "all road strips reached the real setter");

    reset_merge_state();
    printf("[2] locally generated SyncBit wraps within the HUD generation range\n");
    CHECK_EQ_U(send_aap(20, 0, 1), 17, "initial generation seeded at one");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 1, "initial SyncBit is one");
    for (uint32_t man = 21; man <= 26; ++man) {
        CHECK_EQ_U(send_aap(man, 0, 1), 17, "maneuver change advances AAP generation");
    }
    CHECK_EQ_U(g_forwarded_display.text_ID3, 7,
               "local SyncBit reaches the maximum generation value");
    CHECK_EQ_U(send_aap(27, 0, 1), 17, "eighth maneuver change wraps generation");
    CHECK_EQ_U(g_forwarded_display.text_ID3, 1,
               "local SyncBit wraps from seven to one");

    return g_fail ? 1 : 0;
}
