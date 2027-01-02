// Host ASan+UBSan unit test for NinpiaCLPC per-core QoS/Urgency CPPC policy (NinpiaS0ix v22.0).
#include "NinpiaClpcPolicy.h"

#include <assert.h>
#include <stdio.h>

static void check_msr_invariants(const NinpiaClpcCaps *caps, const NinpiaClpcDecision *d) {
    assert(d->should_write);
    assert((d->req_msr >> 32) == 0ull);          // reserved high 32 bits must be 0
    assert(((d->req_msr >> 16) & 0xFFu) == 0u);  // desired_perf = 0 (autonomous active mode)
    const uint8_t max_p = (uint8_t)(d->req_msr & 0xFFu);
    const uint8_t min_p = (uint8_t)((d->req_msr >> 8) & 0xFFu);
    const uint8_t epp   = (uint8_t)((d->req_msr >> 24) & 0xFFu);
    assert(max_p == d->max_perf);
    assert(min_p == d->min_perf);
    assert(epp   == d->epp);
    assert(max_p <= caps->highest);
    assert(max_p >= caps->lowest);
    assert(min_p >= caps->lowest);
    assert(min_p <= max_p);
}

static void test_ryzen_7840hs_all_cores(void) {
    // Exact live Ryzen 7 7840HS CAP1 per-core highest values from debug.ninpia_cppc_dump
    static const uint8_t kHighest[8] = { 202, 232, 220, 232, 208, 196, 226, 214 };
    const NinpiaClpcProfile prof = ninpia_clpc_default_profile();

    for (int core = 0; core < 8; core++) {
        const uint64_t raw_cap1 = 16ull | (42ull << 8) | (145ull << 16) | ((uint64_t)kHighest[core] << 24);
        const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(raw_cap1);
        assert(ninpia_clpc_caps_valid(&caps));
        assert(caps.lowest == 16 && caps.lnl == 42 && caps.nominal == 145 && caps.highest == kHighest[core]);

        // Idle default (v22.3): BOTH AC and Battery skip WRMSR (-1, 0-WRMSR idle invariant)
        NinpiaClpcDecision d_idle_ac = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_NONE, 0, 0);
        assert(!d_idle_ac.should_write);
        assert(d_idle_ac.tier == NINPIA_CLPC_TIER_IDLE);
        NinpiaClpcDecision d_idle_dc = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NONE, 0, 0);
        assert(!d_idle_dc.should_write);
        assert(d_idle_dc.tier == NINPIA_CLPC_TIER_IDLE);

        // REAL_TIME on AC vs Battery: preserves each core's own preferred-core highest!
        NinpiaClpcDecision d_rt_ac = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_REAL_TIME, 8333333, 123456);
        check_msr_invariants(&caps, &d_rt_ac);
        assert(d_rt_ac.tier == NINPIA_CLPC_TIER_RT);
        assert(d_rt_ac.max_perf == kHighest[core]);
        assert(d_rt_ac.min_perf == 42);
        assert(d_rt_ac.epp == 0);

        NinpiaClpcDecision d_rt_dc = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_REAL_TIME, 8333333, 123456);
        check_msr_invariants(&caps, &d_rt_dc);
        assert(d_rt_dc.max_perf == kHighest[core]);
        assert(d_rt_dc.min_perf == 42);
        assert(d_rt_dc.epp == 16);

        // Default profile uses Apple-XCPM mode (use_task_qos=2): TIER_0 + TIER_0 -> FG
        NinpiaClpcDecision fg_ac = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
        check_msr_invariants(&caps, &fg_ac);
        assert(fg_ac.tier == NINPIA_CLPC_TIER_FG && fg_ac.epp == 32 && fg_ac.max_perf == kHighest[core] && fg_ac.min_perf == 42);

        // v22.6.0 White-Mac Race-to-Idle Battery FG: uncapped highest + min_perf=lowest(16) so idle drops to 400 MHz!
        NinpiaClpcDecision fg_dc = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
        check_msr_invariants(&caps, &fg_dc);
        assert(fg_dc.tier == NINPIA_CLPC_TIER_FG && fg_dc.epp == 48 && fg_dc.max_perf == kHighest[core] && fg_dc.min_perf == 16);

        // Default / TIER_1 -> NORM (v22.6 epp_norm_dc=128, uncapped, min_perf=16)
        NinpiaClpcDecision nm_dc = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
        check_msr_invariants(&caps, &nm_dc);
        assert(nm_dc.tier == NINPIA_CLPC_TIER_NORM && nm_dc.epp == 128 && nm_dc.max_perf == kHighest[core] && nm_dc.min_perf == 16);

        // Utility TIER_2 (3) & TIER_3 (4) (v22.6 epp_util_dc=176)
        for (uint64_t uq = NINPIA_QOS_TIER_2; uq <= NINPIA_QOS_TIER_3; uq++) {
            NinpiaClpcDecision ut_dc = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NORMAL, uq, 0);
            check_msr_invariants(&caps, &ut_dc);
            assert(ut_dc.tier == NINPIA_CLPC_TIER_UTIL && ut_dc.epp == 176 && ut_dc.max_perf == kHighest[core]);
        }

        // Background (urgency 1, urgency 4, or NORMAL with TIER_4=5 / TIER_5=6): capped to nominal=145 on Battery (v22.6 epp=192)!
        const int bg_urg[4] = { NINPIA_URG_BACKGROUND, NINPIA_URG_LOWPRI, NINPIA_URG_NORMAL, NINPIA_URG_NORMAL };
        const uint64_t bg_arg[4] = { 0, 0, NINPIA_QOS_TIER_4, NINPIA_QOS_TIER_5 };
        for (int k = 0; k < 4; k++) {
            NinpiaClpcDecision bg_dc = ninpia_clpc_decide(&caps, &prof, false, bg_urg[k], bg_arg[k], 0);
            check_msr_invariants(&caps, &bg_dc);
            assert(bg_dc.tier == NINPIA_CLPC_TIER_BG);
            assert(bg_dc.epp == 192);
            assert(bg_dc.max_perf == 145); // nominal efficiency ceiling on Battery!
            assert(bg_dc.min_perf == 16);

            NinpiaClpcDecision bg_ac = ninpia_clpc_decide(&caps, &prof, true, bg_urg[k], bg_arg[k], 0);
            check_msr_invariants(&caps, &bg_ac);
            assert(bg_ac.tier == NINPIA_CLPC_TIER_BG);
            assert(bg_ac.epp == 224);
            assert(bg_ac.max_perf == kHighest[core]); // bg_cap_mode=1 uncapped on AC
        }
    }
}

static void test_qos_modes_and_caps_edge_cases(void) {
    const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(16ull | (42ull << 8) | (145ull << 16) | (232ull << 24));
    NinpiaClpcProfile p = ninpia_clpc_default_profile();

    // use_task_qos == 1: TIER_0 (1) boosts FG, TIER_2/3 clamps UTIL, TIER_4/5 clamps BG
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, NINPIA_QOS_TIER_0, 1) == NINPIA_CLPC_TIER_FG);
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_5, 1) == NINPIA_CLPC_TIER_BG);
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_5, NINPIA_QOS_TIER_0, 1) == NINPIA_CLPC_TIER_BG);
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, NINPIA_QOS_TIER_2, 1) == NINPIA_CLPC_TIER_UTIL);

    // use_task_qos == 2: exact Tahoe XCPM max(rank[tq], rank[pq]) clamp
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0, 2) == NINPIA_CLPC_TIER_FG);
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_UNSPECIFIED, 2) == NINPIA_CLPC_TIER_NORM);
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_5, 2) == NINPIA_CLPC_TIER_BG);

    // use_task_qos == 0: thread tier only
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, NINPIA_QOS_TIER_0, 0) == NINPIA_CLPC_TIER_NORM);
    assert(ninpia_clpc_classify(NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_5, 0) == NINPIA_CLPC_TIER_FG);

    // bg_cap_mode == 2 caps AC BG too; bg_cap_mode == 3 caps Battery UTIL too
    p.bg_cap_mode = 2;
    assert(ninpia_clpc_decide(&caps, &p, true, NINPIA_URG_BACKGROUND, 0, 0).max_perf == 145);
    p.bg_cap_mode = 3;
    assert(ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_2, 0).max_perf == 145);
    p.bg_cap_mode = 0;
    assert(ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_BACKGROUND, 0, 0).max_perf == 232);

    // Optional idle_epp >= 0 writes idle EPP
    p.idle_epp_dc = 255;
    NinpiaClpcDecision d_ie = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NONE, 0, 0);
    check_msr_invariants(&caps, &d_ie);
    assert(d_ie.epp == 255 && d_ie.min_perf == 16 && d_ie.max_perf == 232);

    // Out-of-range EPP clamped cleanly
    p.epp_rt_ac = -99;
    assert(ninpia_clpc_decide(&caps, &p, true, NINPIA_URG_REAL_TIME, 0, 0).epp == 0);
    p.epp_bg_dc = 999;
    assert(ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_BACKGROUND, 0, 0).epp == 255);

    // Unknown urgency safely falls back to NORM
    assert(ninpia_clpc_classify(-1, 0, 0, 1) == NINPIA_CLPC_TIER_NORM);
    assert(ninpia_clpc_classify(99, 0, 0, 1) == NINPIA_CLPC_TIER_NORM);

    // Corrupt / uninitialized CAP1 MUST never authorize a WRMSR
    NinpiaClpcCaps bad0 = { 0, 0, 0, 0 };
    NinpiaClpcCaps bad1 = { 50, 40, 100, 30 };
    NinpiaClpcCaps bad2 = { 16, 250, 145, 200 };
    assert(!ninpia_clpc_caps_valid(&bad0));
    assert(!ninpia_clpc_caps_valid(&bad1));
    assert(!ninpia_clpc_caps_valid(&bad2));
    assert(!ninpia_clpc_decide(&bad0, &p, true, NINPIA_URG_REAL_TIME, 0, 0).should_write);
    assert(!ninpia_clpc_decide(&bad1, &p, true, NINPIA_URG_REAL_TIME, 0, 0).should_write);
    assert(!ninpia_clpc_decide(NULL, &p, true, NINPIA_URG_REAL_TIME, 0, 0).should_write);
    assert(!ninpia_clpc_decide(&caps, NULL, true, NINPIA_URG_REAL_TIME, 0, 0).should_write);
}

static void test_rt_idle_cstate_guard(void) {
    bool c1 = false;
    // Mode 0: off
    assert(!ninpia_clpc_idle_rt_guard(0, NINPIA_CLPC_TIER_RT, 500, 1, &c1) && !c1);
    // Mode 1: per-CPU RT < 2000 us -> cap C3 to C2 (force_c1=false)
    assert(ninpia_clpc_idle_rt_guard(1, NINPIA_CLPC_TIER_RT, 500, 0, &c1) && !c1);
    assert(!ninpia_clpc_idle_rt_guard(1, NINPIA_CLPC_TIER_RT, 2000, 1, &c1) && !c1); // long idle -> allow CC6!
    assert(!ninpia_clpc_idle_rt_guard(1, NINPIA_CLPC_TIER_BG, 500, 1, &c1) && !c1);
    // Mode 2: per-CPU RT < 2000 us -> force C1 HLT
    assert(ninpia_clpc_idle_rt_guard(2, NINPIA_CLPC_TIER_RT, 1999, 0, &c1) && c1);
    assert(!ninpia_clpc_idle_rt_guard(2, NINPIA_CLPC_TIER_RT, 2500, 1, &c1) && !c1);
    // Mode 3: global RT active -> cap C3 to C2
    assert(ninpia_clpc_idle_rt_guard(3, NINPIA_CLPC_TIER_BG, 5000, 1, &c1) && !c1);
    assert(!ninpia_clpc_idle_rt_guard(3, NINPIA_CLPC_TIER_RT, 500, 0, &c1) && !c1);
}

static void test_exhaustive_matrix(void) {
    const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(16ull | (42ull << 8) | (145ull << 16) | (220ull << 24));
    const NinpiaClpcProfile prof = ninpia_clpc_default_profile();
    for (int ac = 0; ac <= 1; ac++) {
        for (int u = 0; u <= 4; u++) {
            for (uint64_t a1 = 0; a1 < 8; a1++) {
                for (uint64_t a2 = 0; a2 < 8; a2++) {
                    NinpiaClpcDecision d = ninpia_clpc_decide(&caps, &prof, ac != 0, u, a1, a2);
                    assert(d.tier >= NINPIA_CLPC_TIER_IDLE && d.tier < NINPIA_CLPC_TIER_COUNT);
                    if (u == NINPIA_URG_NONE) {
                        assert(!d.should_write);
                    } else {
                        check_msr_invariants(&caps, &d);
                    }
                }
            }
        }
    }
}

static void test_preferred_core_choose_cpu(void) {
    // Exact 16 logical CPUs on MECHREVO AMD Phoenix (Ryzen 7 7840HS):
    // Core0(0,1)=202, Core1(2,3)=232, Core2(4,5)=220, Core3(6,7)=232,
    // Core4(8,9)=208, Core5(10,11)=196, Core6(12,13)=226, Core7(14,15)=214
    static const uint8_t kHi[16] = { 202,202, 232,232, 220,220, 232,232, 208,208, 196,196, 226,226, 214,214 };
    NinpiaClpcCpuView v[16];
    for (int i = 0; i < 16; i++) { v[i].highest = kHi[i]; v[i].online = 1; v[i].idle = 1; v[i].in_c3 = 0; v[i].cur_tier = NINPIA_CLPC_TIER_IDLE; }

    // 1. All idle, no preferred -> must pick Core 1 primary SMT0 (cpu 2, highest=232)
    NinpiaClpcChooseResult r = ninpia_clpc_choose_cpu(0, 15, -1, 12, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 2. Low preferred Core 5 (cpu 10, highest=196, gap 36 > margin 12) -> promoted to golden cpu 2 (232)!
    r = ninpia_clpc_choose_cpu(0, 15, 10, 12, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 3. Warm near-top preferred Core 2 (cpu 4, highest=220, gap 12 <= margin 12) -> keeps cache-warm cpu 4!
    r = ninpia_clpc_choose_cpu(0, 15, 4, 12, v, 16);
    assert(r.cpu == 4 && r.reason == NINPIA_CHOOSE_WARM_PREFERRED);

    // 4. Core 1 SMT0 busy (cpu 2 busy): MUST avoid SMT sibling cpu 3 and pick next clean golden Core 3 (cpu 6, 232)!
    v[2].idle = 0;
    r = ninpia_clpc_choose_cpu(0, 15, 3, 12, v, 16);
    assert(r.cpu == 6 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 5. Core 1 & Core 3 SMT0 busy -> picks Core 6 (cpu 12, 226), never Core 0 (202) or Core 5 (196)!
    v[6].idle = 0;
    r = ninpia_clpc_choose_cpu(0, 15, -1, 12, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 6. All 8 physical cores have SMT0 busy (8 active threads) -> 9th thread spills onto golden SMT1 cpu 3 (232)!
    for (int c = 0; c < 16; c += 2) v[c].idle = 0;
    r = ninpia_clpc_choose_cpu(0, 15, 11, 12, v, 16);
    assert(r.cpu == 3 && r.reason == NINPIA_CHOOSE_SMT_SPILL);

    // 7. All 16 CPUs busy -> returns -1 fallback
    for (int c = 0; c < 16; c++) v[c].idle = 0;
    r = ninpia_clpc_choose_cpu(0, 15, 2, 12, v, 16);
    assert(r.cpu == -1 && r.reason == NINPIA_CHOOSE_FALLBACK);

    // 8. Offline/halted golden core skipped cleanly
    v[2].idle = 1; v[2].online = 0;
    v[14].idle = 1; v[14].online = 1; v[15].idle = 1; v[15].online = 1;
    r = ninpia_clpc_choose_cpu(0, 15, -1, 12, v, 16);
    assert(r.cpu == 14 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);
}

static void test_v22_2_adaptive_c3_and_thermal_clpc(void) {
    // Adaptive C3 threshold:
    // AC or disabled always keeps base (400 us)
    assert(ninpia_clpc_adaptive_c3_min_us(false, false, 400, 160, NINPIA_CLPC_TIER_BG, 300, 100, 5) == 400);
    assert(ninpia_clpc_adaptive_c3_min_us(true,  true,  400, 160, NINPIA_CLPC_TIER_BG, 300, 100, 5) == 400);
    // RT always keeps base (400 us); heavy FG burst keeps base on short streak (<3)
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_RT, 300, 100, 5) == 400);
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_FG, 300, 2000, 2) == 400);
    // v22.6.0: Once a heavy non-RT burst finishes (quiet_streak >= 3), drop straight to CC6 floor (160 us)!
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_FG, 300, 2000, 3) == 160);
    // Calm Battery BG/UTIL/IDLE, short FG (<600 us), or NORM (<1500 us) after streak>=2 drops to floor (160 us)
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_BG,   250, 200, 2) == 160);
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_UTIL, 250, 200, 3) == 160);
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_NORM, 250, 900, 2) == 160);
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_FG,   250, 300, 2) == 160);
    // Midpoint hysteresis on streak==1 with last_idle>=220 us
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_BG, 240, 200, 1) == 280);
    // Heavy NORM burst (>=1500 us) with short streak (<3) keeps base (400 us), drops at streak>=3
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_NORM, 250, 2000, 2) == 400);
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 160, NINPIA_CLPC_TIER_NORM, 250, 2000, 3) == 160);
    // Floor safely clamped >= 120 us
    assert(ninpia_clpc_adaptive_c3_min_us(true, false, 400, 50, NINPIA_CLPC_TIER_BG, 250, 100, 2) == 120);

    // Thermal + sustained Battery duty closed-loop CLPC
    const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(16ull | (42ull << 8) | (145ull << 16) | (232ull << 24));
    const NinpiaClpcProfile prof = ninpia_clpc_default_profile();

    // Below 75C: zero thermal change
    NinpiaClpcDecision d_cool = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_BACKGROUND, 0, 0);
    const uint64_t orig_req = d_cool.req_msr;
    ninpia_clpc_thermal_adjust(&caps, true, 70, 500, &d_cool);
    assert(d_cool.req_msr == orig_req);

    // RT is NEVER capped even at 95C
    NinpiaClpcDecision d_rt = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_REAL_TIME, 8333333, 100000);
    const uint64_t rt_req = d_rt.req_msr;
    ninpia_clpc_thermal_adjust(&caps, true, 95, 20000, &d_rt);
    assert(d_rt.req_msr == rt_req);

    // Warm 80C on AC: BG capped to nominal (145) + EPP +16 (224 -> 240), FG untouched
    NinpiaClpcDecision d_bg_warm = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_BACKGROUND, 0, 0);
    ninpia_clpc_thermal_adjust(&caps, true, 80, 1000, &d_bg_warm);
    check_msr_invariants(&caps, &d_bg_warm);
    assert(d_bg_warm.max_perf == 145 && d_bg_warm.epp == 240);

    NinpiaClpcDecision d_fg_warm = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    const uint64_t fg_orig = d_fg_warm.req_msr;
    ninpia_clpc_thermal_adjust(&caps, true, 80, 1000, &d_fg_warm);
    assert(d_fg_warm.req_msr == fg_orig);

    // Hot 88C on AC: Phoenix 54W TjMax=100C -> AC NORM stays uncapped at 88C (only derates >=95C),
    // while Battery NORM smoothly derates at 88C (232 - 4*12 = 184).
    NinpiaClpcDecision d_nm_hot_ac = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    ninpia_clpc_thermal_adjust(&caps, true, 88, 1000, &d_nm_hot_ac);
    check_msr_invariants(&caps, &d_nm_hot_ac);
    assert(d_nm_hot_ac.max_perf == 232 && d_nm_hot_ac.epp == 96);

    NinpiaClpcDecision d_nm_hot_dc = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    ninpia_clpc_thermal_adjust(&caps, false, 88, 1000, &d_nm_hot_dc);
    check_msr_invariants(&caps, &d_nm_hot_dc);
    assert(d_nm_hot_dc.max_perf == 184 && d_nm_hot_dc.epp == 144);

    // Extreme 95C on AC: BG drops to lnl(42), NORM starts soft derate (232 - 12 = 220), FG nudges EPP +16
    NinpiaClpcDecision d_bg_ext = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_BACKGROUND, 0, 0);
    ninpia_clpc_thermal_adjust(&caps, true, 95, 1000, &d_bg_ext);
    check_msr_invariants(&caps, &d_bg_ext);
    assert(d_bg_ext.max_perf == 42 && d_bg_ext.epp == 248);

    NinpiaClpcDecision d_nm_ext_ac = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    ninpia_clpc_thermal_adjust(&caps, true, 95, 1000, &d_nm_ext_ac);
    check_msr_invariants(&caps, &d_nm_ext_ac);
    assert(d_nm_ext_ac.max_perf == 220 && d_nm_ext_ac.epp == 112);

    NinpiaClpcDecision d_fg_ext = ninpia_clpc_decide(&caps, &prof, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    ninpia_clpc_thermal_adjust(&caps, true, 95, 1000, &d_fg_ext);
    check_msr_invariants(&caps, &d_fg_ext);
    assert(d_fg_ext.epp == 48 && d_fg_ext.max_perf == 232);

    // v22.8.0: Sustained Battery NORM duty (>=40ms burst): EPP 128 -> 144, and capped NORM/FG
    // smoothly drop into Zen 4 V/f efficiency knee (~114 NORM / ~129 FG) while <40ms interactive
    // bursts (2ms/25ms app launch & icon load) and auto-boosted FG (>=200) stay unpenalized!
    NinpiaClpcDecision d_dc_short = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 2000, &d_dc_short);
    assert(d_dc_short.epp == 128 && d_dc_short.max_perf == 232);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 25000, &d_dc_short);
    assert(d_dc_short.epp == 128 && d_dc_short.max_perf == 232);

    NinpiaClpcDecision d_dc_long = ninpia_clpc_decide(&caps, &prof, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 65000, &d_dc_long);
    check_msr_invariants(&caps, &d_dc_long);
    assert(d_dc_long.epp == 144);

    // Battery sweet-spot capped NORM (128) and FG (156) drop to Zen 4 knee (114 / 129) on sustained burn
    NinpiaClpcProfile p_ss = prof;
    p_ss.dc_max_perf_fg = 156;
    p_ss.dc_max_perf_norm = 128;
    NinpiaClpcDecision d_nm_ss = ninpia_clpc_decide(&caps, &p_ss, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    assert(d_nm_ss.max_perf == 128);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 45000, &d_nm_ss);
    check_msr_invariants(&caps, &d_nm_ss);
    assert(d_nm_ss.max_perf == 114 && d_nm_ss.epp == 144);

    NinpiaClpcDecision d_fg_ss = ninpia_clpc_decide(&caps, &p_ss, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    assert(d_fg_ss.max_perf == 156);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 35000, &d_fg_ss); // <60ms interactive burst untouched!
    assert(d_fg_ss.max_perf == 156 && d_fg_ss.epp == 48);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 65000, &d_fg_ss); // >=60ms sustained Electron burn -> 129 knee!
    check_msr_invariants(&caps, &d_fg_ss);
    assert(d_fg_ss.max_perf == 129 && d_fg_ss.epp == 72);

    // Auto-boosted Battery FG (dc_max_perf_fg=212 >= 200) bypasses sustained FG cap for VCN editing!
    p_ss.dc_max_perf_fg = 212;
    NinpiaClpcDecision d_fg_boost = ninpia_clpc_decide(&caps, &p_ss, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    ninpia_clpc_thermal_adjust(&caps, false, 55, 80000, &d_fg_boost);
    assert(d_fg_boost.max_perf == 212 && d_fg_boost.epp == 48);

    // v22.9.0: Pre-sleep CPPC neutral reset request (AC=64, Battery=96, min=lnl, max=highest)
    // keeps early S0i3 wake responsive without WRMSR contention during gIdleSleepHold.
    uint64_t nreq_ac = 0, nreq_dc = 0;
    assert(ninpia_clpc_sleep_neutral_req(&caps, true, &nreq_ac));
    assert((nreq_ac & 0xFFu) == 232u && ((nreq_ac >> 8) & 0xFFu) == 42u && ((nreq_ac >> 16) & 0xFFu) == 0u && ((nreq_ac >> 24) & 0xFFu) == 64u);
    assert(ninpia_clpc_sleep_neutral_req(&caps, false, &nreq_dc));
    assert((nreq_dc & 0xFFu) == 232u && ((nreq_dc >> 8) & 0xFFu) == 42u && ((nreq_dc >> 16) & 0xFFu) == 0u && ((nreq_dc >> 24) & 0xFFu) == 96u);
    const NinpiaClpcCaps bad_caps = { 0, 0, 0, 0 };
    assert(!ninpia_clpc_sleep_neutral_req(&bad_caps, true, &nreq_ac));
    assert(!ninpia_clpc_sleep_neutral_req(&caps, true, NULL));

    // v22.9.0: DSDT-exact RSMU command ordering (0x11/0x12 source + 0x20 P3T FIRST, then 0x14/0x16/0x15)
    NinpiaRsmuCmd seq[8];
    assert(ninpia_rsmu_build_profile_seq(true, 54000u, 150000u, NULL) == 0u);
    assert(ninpia_rsmu_build_profile_seq(true, 54000u, 150000u, seq) == 8u);
    assert(seq[0].msg == 0x11u && seq[0].arg == 0u);
    assert(seq[1].msg == 0x20u && seq[1].arg == 150000u);
    assert(seq[2].msg == 0x14u && seq[2].arg == 54000u);
    assert(seq[3].msg == 0x16u && seq[3].arg == 54000u);
    assert(seq[4].msg == 0x15u && seq[4].arg == 54000u);
    assert(seq[7].msg == 0x19u && seq[7].arg == 100u);
    assert(ninpia_rsmu_build_profile_seq(false, 15000u, 100000u, seq) == 8u);
    assert(seq[0].msg == 0x12u && seq[0].arg == 0u);
    assert(seq[1].msg == 0x20u && seq[1].arg == 100000u);
    assert(seq[2].msg == 0x14u && seq[2].arg == 15000u);
}

static void test_v22_3_hysteresis_and_cc6_packing(void) {
    // 1. Asymmetric WRMSR down-hysteresis (up-boost = 0 us, down-drop held for hold_tsc)
    const uint64_t req_fg   = ninpia_clpc_pack_req(232, 42, 64);
    const uint64_t req_norm = ninpia_clpc_pack_req(232, 16, 168);
    const uint64_t req_bg   = ninpia_clpc_pack_req(145, 16, 248);
    const uint64_t req_rt   = ninpia_clpc_pack_req(232, 42, 32);
    const uint64_t hold     = 1500ull * 3800ull; // 1.5 ms @ 3.8 GHz

    // Exact match always SKIP_SAME
    assert(ninpia_clpc_should_write_msr(req_fg, req_fg, 100000, 99000, hold) == NINPIA_CLPC_WRITE_SKIP_SAME);
    // Uninitialized (~0ull) always WRITE_NOW
    assert(ninpia_clpc_should_write_msr(~0ull, req_bg, 100000, 99000, hold) == NINPIA_CLPC_WRITE_NOW);
    // Down-drop (FG -> NORM or FG -> BG) within hold window -> SKIP_HYST!
    assert(ninpia_clpc_should_write_msr(req_fg, req_norm, 100000 + hold - 1, 100000, hold) == NINPIA_CLPC_WRITE_SKIP_HYST);
    assert(ninpia_clpc_should_write_msr(req_fg, req_bg,   100000 + hold / 2, 100000, hold) == NINPIA_CLPC_WRITE_SKIP_HYST);
    // Down-drop once hold window elapses -> WRITE_NOW!
    assert(ninpia_clpc_should_write_msr(req_fg, req_norm, 100000 + hold, 100000, hold) == NINPIA_CLPC_WRITE_NOW);
    // Up-boost (NORM -> FG, BG -> FG, FG -> RT, or higher max_perf) -> INSTANT WRITE_NOW even at +1 tick!
    assert(ninpia_clpc_should_write_msr(req_norm, req_fg, 100001, 100000, hold) == NINPIA_CLPC_WRITE_NOW);
    assert(ninpia_clpc_should_write_msr(req_bg,   req_fg, 100001, 100000, hold) == NINPIA_CLPC_WRITE_NOW);
    assert(ninpia_clpc_should_write_msr(req_fg,   req_rt, 100001, 100000, hold) == NINPIA_CLPC_WRITE_NOW);
    assert(ninpia_clpc_should_write_msr(ninpia_clpc_pack_req(145, 16, 168), req_norm, 100001, 100000, hold) == NINPIA_CLPC_WRITE_NOW);
    // hold == 0 disables hysteresis completely (clean A/B)
    assert(ninpia_clpc_should_write_msr(req_fg, req_norm, 100001, 100000, 0) == NINPIA_CLPC_WRITE_NOW);
    // TSC wrap / non-monotonic safety -> WRITE_NOW
    assert(ninpia_clpc_should_write_msr(req_fg, req_norm, 500, 100000, hold) == NINPIA_CLPC_WRITE_NOW);

    // 1b. v22.10 non-RT/non-FG up-bounce anti-thrash (bg_up_hold=500 us) with 0 us RT/FG guarantee!
    const uint64_t bg_up = 500ull * 3800ull; // 500 us @ 3.8 GHz
    const uint64_t req_util = ninpia_clpc_pack_req(145, 16, 192);
    // RT and FG up-boosts ALWAYS bypass bg_up_hold at +1 tick (0 us latency!)
    assert(ninpia_clpc_should_write_msr_v2(req_bg, req_rt, NINPIA_CLPC_TIER_RT, 100001, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_NOW);
    assert(ninpia_clpc_should_write_msr_v2(req_bg, req_fg, NINPIA_CLPC_TIER_FG, 100001, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_NOW);
    assert(ninpia_clpc_should_write_msr_v2(req_norm, req_fg, NINPIA_CLPC_TIER_FG, 100001, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_NOW);
    // Background/Utility -> NORM/UTIL micro-bounces within 500 us are coalesced (SKIP_HYST)
    assert(ninpia_clpc_should_write_msr_v2(req_bg, req_norm, NINPIA_CLPC_TIER_NORM, 100000 + bg_up - 1, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_SKIP_HYST);
    assert(ninpia_clpc_should_write_msr_v2(req_bg, req_util, NINPIA_CLPC_TIER_UTIL, 100000 + bg_up / 2, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_SKIP_HYST);
    // Once 500 us elapses (or bg_up == 0), BG -> NORM writes cleanly
    assert(ninpia_clpc_should_write_msr_v2(req_bg, req_norm, NINPIA_CLPC_TIER_NORM, 100000 + bg_up, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_NOW);
    assert(ninpia_clpc_should_write_msr_v2(req_bg, req_norm, NINPIA_CLPC_TIER_NORM, 100001, 100000, hold, 0ull) == NINPIA_CLPC_WRITE_NOW);
    // Down-drops still obey down_hold_tsc (not bg_up_hold)
    assert(ninpia_clpc_should_write_msr_v2(req_fg, req_norm, NINPIA_CLPC_TIER_NORM, 100000 + bg_up + 100, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_SKIP_HYST);
    assert(ninpia_clpc_should_write_msr_v2(req_fg, req_norm, NINPIA_CLPC_TIER_NORM, 100000 + hold, 100000, hold, bg_up) == NINPIA_CLPC_WRITE_NOW);

    // 2. Battery CC6-aware core packing (ninpia_clpc_choose_cpu_ex)
    static const uint8_t kHi[16] = { 202,202, 232,232, 220,220, 232,232, 208,208, 196,196, 226,226, 214,214 };
    NinpiaClpcCpuView v[16];
    for (int i = 0; i < 16; i++) { v[i].highest = kHi[i]; v[i].online = 1; v[i].idle = 1; v[i].in_c3 = 1; v[i].cur_tier = NINPIA_CLPC_TIER_IDLE; }

    // All 8 physical cores in deep CC6 -> wakes #1 golden core (cpu 2, 232), reason=GOLDEN_IDLE
    NinpiaClpcChooseResult r = ninpia_clpc_choose_cpu_ex(0, 15, -1, 12, true, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // Core 2 (cpus 4,5, hi=220) is shallow-idle (in_c3=0) while golden Core 1/3 are deep in CC6 (in_c3=1):
    // Battery pack=true MUST pack onto shallow-idle cpu 4 instead of waking CC6 cpu 2!
    v[4].in_c3 = 0; v[5].in_c3 = 0;
    r = ninpia_clpc_choose_cpu_ex(0, 15, -1, 12, true, v, 16);
    assert(r.cpu == 4 && r.reason == NINPIA_CHOOSE_CC6_PACK);
    // Even if preferred_cpu is CC6 cpu 2, Battery pack=true keeps cpu 2 asleep in CC6 and packs on cpu 4!
    r = ninpia_clpc_choose_cpu_ex(0, 15, 2, 12, true, v, 16);
    assert(r.cpu == 4 && r.reason == NINPIA_CHOOSE_CC6_PACK);
    // On AC (pack=false), ignores in_c3 and picks top golden cpu 2!
    r = ninpia_clpc_choose_cpu_ex(0, 15, -1, 12, false, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // If sibling (cpu 5) is still in CC6, core isn't fully shallow-idle; if both shallow + preferred within margin -> WARM
    v[12].in_c3 = 0; v[13].in_c3 = 0; // Core 6 (226) shallow too
    r = ninpia_clpc_choose_cpu_ex(0, 15, 4, 12, true, v, 16); // preferred cpu 4 (220) within margin 12 of 226 -> WARM
    assert(r.cpu == 4 && r.reason == NINPIA_CHOOSE_WARM_PREFERRED);
    r = ninpia_clpc_choose_cpu_ex(0, 15, -1, 12, true, v, 16); // picks higher shallow Core 6 (cpu 12, 226) -> CC6_PACK
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_CC6_PACK);

    // Zero SMT contention invariant: when shallow core 4 is BUSY (idle=0), do NOT collide on SMT sibling 5;
    // pick next shallow clean core 12 instead, and if none left, wake clean golden CC6 core 2!
    v[4].idle = 0;
    r = ninpia_clpc_choose_cpu_ex(0, 15, 5, 12, true, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_CC6_PACK);
    v[12].idle = 0;
    r = ninpia_clpc_choose_cpu_ex(0, 15, 5, 12, true, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);
}

static void test_v22_4_battery_bg_smt_packing(void) {
    static const uint8_t kHi[16] = { 202,202, 232,232, 220,220, 232,232, 208,208, 196,196, 226,226, 214,214 };
    NinpiaClpcCpuView v[16];
    for (int i = 0; i < 16; i++) {
        v[i].highest = kHi[i];
        v[i].online = 1;
        v[i].idle = 1;
        v[i].in_c3 = 1;
        v[i].cur_tier = NINPIA_CLPC_TIER_IDLE;
    }

    // Core 5 (cpus 10,11, hi=196) is awake running NORM on cpu 10, cpu 11 is shallow-idle;
    // Core 1 (cpus 2,3, hi=232) is awake running FG on cpu 2, cpu 3 is shallow-idle;
    // Core 3 (cpus 6,7, hi=232) is awake running RT on cpu 6, cpu 7 is shallow-idle;
    // All remaining clean cores are deep in CC6 (in_c3=1).
    v[10].idle = 0; v[10].in_c3 = 0; v[10].cur_tier = NINPIA_CLPC_TIER_NORM;
    v[11].idle = 1; v[11].in_c3 = 0; v[11].cur_tier = NINPIA_CLPC_TIER_IDLE;
    v[2].idle  = 0; v[2].in_c3  = 0; v[2].cur_tier  = NINPIA_CLPC_TIER_FG;
    v[3].idle  = 1; v[3].in_c3  = 0; v[3].cur_tier  = NINPIA_CLPC_TIER_IDLE;
    v[6].idle  = 0; v[6].in_c3  = 0; v[6].cur_tier  = NINPIA_CLPC_TIER_RT;
    v[7].idle  = 1; v[7].in_c3  = 0; v[7].cur_tier  = NINPIA_CLPC_TIER_IDLE;

    // 1. Battery BG wakeup -> MUST pack onto cpu 11 (NORM sibling) instead of waking CC6 Core 6 (cpu 12)!
    NinpiaClpcChooseResult r = ninpia_clpc_choose_cpu_v2(0, 15, 14, 12, true, true, NINPIA_CLPC_TIER_BG, v, 16);
    assert(r.cpu == 11 && r.reason == NINPIA_CHOOSE_BG_SMT_PACK);

    // 2. Battery UTIL wakeup -> also packs onto cpu 11 (efficiency bias)
    r = ninpia_clpc_choose_cpu_v2(0, 15, 14, 12, true, true, NINPIA_CLPC_TIER_UTIL, v, 16);
    assert(r.cpu == 11 && r.reason == NINPIA_CHOOSE_BG_SMT_PACK);

    // 3. Battery FG / RT / NORM wakeup -> NEVER SMT-packs:
    //    - with preferred=14 (hi=214, within margin 12 of Core 6 hi=226) -> WARM_PREFERRED cpu 14
    //    - with preferred=0 (hi=202, gap 24 > margin 12) -> promotes to clean golden CC6 Core 6 (cpu 12, hi=226)
    r = ninpia_clpc_choose_cpu_v2(0, 15, 14, 12, true, true, NINPIA_CLPC_TIER_FG, v, 16);
    assert(r.cpu == 14 && r.reason == NINPIA_CHOOSE_WARM_PREFERRED);
    r = ninpia_clpc_choose_cpu_v2(0, 15, 0, 12, true, true, NINPIA_CLPC_TIER_FG, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);
    r = ninpia_clpc_choose_cpu_v2(0, 15, 0, 12, true, true, NINPIA_CLPC_TIER_RT, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);
    r = ninpia_clpc_choose_cpu_v2(0, 15, 0, 12, true, true, NINPIA_CLPC_TIER_NORM, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 4. AC mode (pack_bg_smt=false) -> BG wakes clean core (never SMT-packs)
    r = ninpia_clpc_choose_cpu_v2(0, 15, 0, 12, false, false, NINPIA_CLPC_TIER_BG, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 5. RT/FG protection invariant: if ONLY FG (cpu 2) and RT (cpu 6) cores are awake (Core 5 goes back to CC6),
    // BG MUST NEVER pollute RT/FG SMT siblings (cpu 3 or cpu 7); wakes clean CC6 core 12 instead!
    v[10].idle = 1; v[10].in_c3 = 1; v[10].cur_tier = NINPIA_CLPC_TIER_IDLE;
    v[11].idle = 1; v[11].in_c3 = 1;
    r = ninpia_clpc_choose_cpu_v2(0, 15, 3, 12, true, true, NINPIA_CLPC_TIER_BG, v, 16);
    assert(r.cpu == 12 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 6. Clean shallow-idle core (Core 0 cpus 0,1) beats SMT packing even for BG (zero SMT + zero CC6 wake)!
    v[10].idle = 0; v[10].in_c3 = 0; v[10].cur_tier = NINPIA_CLPC_TIER_BG;
    v[11].idle = 1; v[11].in_c3 = 0;
    v[0].idle = 1; v[0].in_c3 = 0; v[1].idle = 1; v[1].in_c3 = 0;
    r = ninpia_clpc_choose_cpu_v2(0, 15, -1, 12, true, true, NINPIA_CLPC_TIER_BG, v, 16);
    assert(r.cpu == 0 && r.reason == NINPIA_CHOOSE_CC6_PACK);
}

static void test_v22_5_battery_vf_sweet_spot(void) {
    const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(16ull | (42ull << 8) | (145ull << 16) | (232ull << 24));
    NinpiaClpcProfile p = ninpia_clpc_default_profile();
    p.epp_fg_dc = 112;
    p.epp_norm_dc = 192;
    p.epp_util_dc = 224;
    p.bg_cap_mode = 3;
    p.dc_max_perf_fg = 168;
    p.dc_max_perf_norm = 145;

    // 1. Battery FG: capped at 168 (~4.3 GHz) + min_perf=lowest(16) so idle core drops to 400 MHz!
    NinpiaClpcDecision fg_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    check_msr_invariants(&caps, &fg_dc);
    assert(fg_dc.tier == NINPIA_CLPC_TIER_FG && fg_dc.max_perf == 168 && fg_dc.min_perf == 16 && fg_dc.epp == 112);

    // 2. Battery NORM: capped at nominal 145 (3.8 GHz) + min_perf=lowest(16)
    NinpiaClpcDecision nm_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    check_msr_invariants(&caps, &nm_dc);
    assert(nm_dc.tier == NINPIA_CLPC_TIER_NORM && nm_dc.max_perf == 145 && nm_dc.min_perf == 16 && nm_dc.epp == 192);

    // 3. Battery UTIL & BG: both capped at nominal 145
    NinpiaClpcDecision ut_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_2, 0);
    check_msr_invariants(&caps, &ut_dc);
    assert(ut_dc.tier == NINPIA_CLPC_TIER_UTIL && ut_dc.max_perf == 145 && ut_dc.min_perf == 16 && ut_dc.epp == 224);

    // 4. REAL_TIME on Battery MUST remain uncapped (highest=232, min=lnl=42) for zero audio/VSYNC stutter!
    NinpiaClpcDecision rt_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_REAL_TIME, 8333333, 123456);
    check_msr_invariants(&caps, &rt_dc);
    assert(rt_dc.tier == NINPIA_CLPC_TIER_RT && rt_dc.max_perf == 232 && rt_dc.min_perf == 42);

    // 5. AC mode MUST remain 100% uncapped (FG/NORM highest=232, min=lnl=42)!
    NinpiaClpcDecision fg_ac = ninpia_clpc_decide(&caps, &p, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    check_msr_invariants(&caps, &fg_ac);
    assert(fg_ac.max_perf == 232 && fg_ac.min_perf == 42);
    NinpiaClpcDecision nm_ac = ninpia_clpc_decide(&caps, &p, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    check_msr_invariants(&caps, &nm_ac);
    assert(nm_ac.max_perf == 232 && nm_ac.min_perf == 42);

    // 6. Clamping safety (v22.8): Battery sweet-spot caps below nominal (e.g. 120, 50) are honored down to lnl(42);
    //    values below lnl (e.g. 20) clamp up to lnl(42); >highest clamps to highest(232).
    p.dc_max_perf_fg = 120;
    p.dc_max_perf_norm = 20;
    fg_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    nm_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_1, 0);
    check_msr_invariants(&caps, &fg_dc);
    check_msr_invariants(&caps, &nm_dc);
    assert(fg_dc.max_perf == 120 && fg_dc.min_perf == 16);
    assert(nm_dc.max_perf == 42 && nm_dc.min_perf == 16);

    p.dc_max_perf_fg = 999;
    fg_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    check_msr_invariants(&caps, &fg_dc);
    assert(fg_dc.max_perf == 232 && fg_dc.min_perf == 16);
}

static void test_v22_6_white_mac_race_to_idle(void) {
    const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(16ull | (42ull << 8) | (145ull << 16) | (232ull << 24));
    const NinpiaClpcProfile p = ninpia_clpc_default_profile();

    // 1. Battery FG uncapped (dc_max_perf_fg=0) STILL sets min_perf=lowest(16) so cores drop to 400 MHz when idle!
    NinpiaClpcDecision fg_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    check_msr_invariants(&caps, &fg_dc);
    assert(fg_dc.max_perf == 232 && fg_dc.min_perf == 16 && fg_dc.epp == 48);

    // 2. AC FG stays uncapped with min_perf=lnl(42) for zero ramp latency on wall power
    NinpiaClpcDecision fg_ac = ninpia_clpc_decide(&caps, &p, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    check_msr_invariants(&caps, &fg_ac);
    assert(fg_ac.max_perf == 232 && fg_ac.min_perf == 42 && fg_ac.epp == 32);

    // 3. Battery BG (iconservicesagent/QuickLook PRI=4) runs at EPP=192 (not 248) within nominal 3.8 GHz cap
    NinpiaClpcDecision bg_dc = ninpia_clpc_decide(&caps, &p, false, NINPIA_URG_BACKGROUND, 0, 0);
    check_msr_invariants(&caps, &bg_dc);
    assert(bg_dc.max_perf == 145 && bg_dc.min_perf == 16 && bg_dc.epp == 192);
}

static void test_v22_7_virtual_ecore_cluster(void) {
    // Exact AMD Phoenix Ryzen 7 7840HS CPPC silicon ranks across 8 physical cores (16 logical CPUs):
    //   Core 0 (0,1)=202, Core 1 (2,3)=232, Core 2 (4,5)=220, Core 3 (6,7)=232,
    //   Core 4 (8,9)=208, Core 5 (10,11)=196, Core 6 (12,13)=226, Core 7 (14,15)=214
    static const uint8_t kHi[16] = { 202,202, 232,232, 220,220, 232,232, 208,208, 196,196, 226,226, 214,214 };

    // 1. E-Core mask computation (lowest-ranked physical cores selected deterministically)
    assert(ninpia_clpc_compute_ecore_mask(kHi, 16, 0) == 0x0000u);
    assert(ninpia_clpc_compute_ecore_mask(kHi, 16, 1) == 0x0C00u); // 7P+1E: Core 5 (CPUs 10,11, hi=196)
    const uint32_t m2 = ninpia_clpc_compute_ecore_mask(kHi, 16, 2);
    assert(m2 == 0x0C03u);                                      // 6P+2E: Core 5 (10,11) + Core 0 (0,1, hi=202)
    assert(ninpia_clpc_compute_ecore_mask(kHi, 16, 99) == 0xCF03u);// Clamped to <= half phys cores (4 cores: 5,0,4,7)

    // 2. Virtual E-Core Battery BG/UTIL strict caging (keeps ALL 6 Golden P-Cores asleep in deep CC6!)
    NinpiaClpcCpuView v[16];
    for (int i = 0; i < 16; i++) {
        v[i].highest = kHi[i];
        v[i].online = 1;
        v[i].idle = 1;
        v[i].in_c3 = 1;
        v[i].cur_tier = NINPIA_CLPC_TIER_IDLE;
    }

    // 2a. All 8 cores in CC6 -> Battery BG wakeup MUST wake E0 (cpu 10, Core 5 hi=196), NOT Golden cpu 2 (232)!
    NinpiaClpcChooseResult r = ninpia_clpc_choose_cpu_v3(0, 15, 2, 12, true, true, NINPIA_CLPC_TIER_BG, m2, v, 16);
    assert(r.cpu == 10 && r.reason == NINPIA_CHOOSE_ECORE_PACK);

    // 2b. Even if a Golden P-Core (Core 1 cpus 2,3) is shallow-idle, Battery BG STILL stays in E-Core cage!
    v[2].in_c3 = 0; v[3].in_c3 = 0;
    r = ninpia_clpc_choose_cpu_v3(0, 15, 2, 12, true, true, NINPIA_CLPC_TIER_BG, m2, v, 16);
    assert(r.cpu == 10 && r.reason == NINPIA_CHOOSE_ECORE_PACK);

    // 2c. When E0 cpu 10 is already awake running BG, second BG thread packs onto E0 SMT sibling cpu 11
    //     without waking E1 (Core 0) or any P-Core from CC6!
    v[10].idle = 0; v[10].in_c3 = 0; v[10].cur_tier = NINPIA_CLPC_TIER_BG;
    v[11].idle = 1; v[11].in_c3 = 0; v[11].cur_tier = NINPIA_CLPC_TIER_IDLE;
    r = ninpia_clpc_choose_cpu_v3(0, 15, 6, 12, true, true, NINPIA_CLPC_TIER_UTIL, m2, v, 16);
    assert(r.cpu == 11 && r.reason == NINPIA_CHOOSE_ECORE_PACK);

    // 2d. When BOTH E0 threads (10,11) are busy, third BG thread wakes E1 (cpu 0, Core 0), still sparing all P-Cores!
    v[11].idle = 0; v[11].cur_tier = NINPIA_CLPC_TIER_UTIL;
    r = ninpia_clpc_choose_cpu_v3(0, 15, 6, 12, true, true, NINPIA_CLPC_TIER_BG, m2, v, 16);
    assert(r.cpu == 0 && r.reason == NINPIA_CHOOSE_ECORE_PACK);

    // 2e. Zero starvation: when ALL 4 E-Core threads (0,1,10,11) are busy, BG cleanly spills to shallow P-Core!
    v[0].idle = 0; v[0].in_c3 = 0; v[0].cur_tier = NINPIA_CLPC_TIER_BG;
    v[1].idle = 0; v[1].in_c3 = 0; v[1].cur_tier = NINPIA_CLPC_TIER_BG;
    r = ninpia_clpc_choose_cpu_v3(0, 15, -1, 12, true, true, NINPIA_CLPC_TIER_BG, m2, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);
    // And if Golden Core 1 (cpu 2) is in CC6 while Core 2 (cpu 4, hi=220) is shallow -> spills to shallow cpu 4 (CC6_PACK)!
    v[2].in_c3 = 1; v[3].in_c3 = 1;
    v[4].in_c3 = 0; v[5].in_c3 = 0;
    r = ninpia_clpc_choose_cpu_v3(0, 15, -1, 12, true, true, NINPIA_CLPC_TIER_BG, m2, v, 16);
    assert(r.cpu == 4 && r.reason == NINPIA_CHOOSE_CC6_PACK);

    // 3. P-Core fast-path for RT/FG: even if an E-Core (cpu 0) is shallow-idle while P-Cores are in CC6,
    //    RT/FG wakeups pick a clean Golden P-Core (cpu 2, hi=232) instead of contending with E-Core cage!
    for (int i = 0; i < 16; i++) { v[i].idle = 1; v[i].in_c3 = 1; v[i].cur_tier = NINPIA_CLPC_TIER_IDLE; }
    v[0].in_c3 = 0; v[1].in_c3 = 0; // E1 shallow-idle
    r = ninpia_clpc_choose_cpu_v3(0, 15, 0, 12, true, true, NINPIA_CLPC_TIER_FG, m2, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);
    r = ninpia_clpc_choose_cpu_v3(0, 15, 0, 12, true, true, NINPIA_CLPC_TIER_RT, m2, v, 16);
    assert(r.cpu == 2 && r.reason == NINPIA_CHOOSE_GOLDEN_IDLE);

    // 4. Virtual E-Core low-voltage V/f cap (ecore_max_perf):
    //    Applies ONLY on Battery, ONLY on E-Cores, ONLY for BG/UTIL!
    const NinpiaClpcCaps caps_e = ninpia_clpc_parse_cap1(16ull | (42ull << 8) | (145ull << 16) | (196ull << 24));
    NinpiaClpcProfile p = ninpia_clpc_default_profile();
    p.ecore_max_perf = 96; // ~2.5 GHz ultra-efficient low-voltage Zen 4 knee

    NinpiaClpcDecision d_e_bg = ninpia_clpc_decide_ex(&caps_e, &p, false, true, NINPIA_URG_BACKGROUND, 0, 0);
    check_msr_invariants(&caps_e, &d_e_bg);
    assert(d_e_bg.max_perf == 96 && d_e_bg.min_perf == 16 && d_e_bg.epp == 192);

    NinpiaClpcDecision d_e_ut = ninpia_clpc_decide_ex(&caps_e, &p, false, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_2, 0);
    check_msr_invariants(&caps_e, &d_e_ut);
    assert(d_e_ut.max_perf == 96 && d_e_ut.min_perf == 16);

    // FG / NORM / RT on an E-Core (e.g. 8-core full load) MUST NOT be capped by ecore_max_perf!
    NinpiaClpcDecision d_e_fg = ninpia_clpc_decide_ex(&caps_e, &p, false, true, NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
    check_msr_invariants(&caps_e, &d_e_fg);
    assert(d_e_fg.max_perf == 196 && d_e_fg.min_perf == 16);

    NinpiaClpcDecision d_e_rt = ninpia_clpc_decide_ex(&caps_e, &p, false, true, NINPIA_URG_REAL_TIME, 8333333, 100000);
    check_msr_invariants(&caps_e, &d_e_rt);
    assert(d_e_rt.max_perf == 196 && d_e_rt.min_perf == 42);

    // P-Core BG ignores ecore_max_perf (uses standard nominal=145), and AC ignores ecore_max_perf completely!
    NinpiaClpcDecision d_p_bg = ninpia_clpc_decide_ex(&caps_e, &p, false, false, NINPIA_URG_BACKGROUND, 0, 0);
    assert(d_p_bg.max_perf == 145);
    NinpiaClpcDecision d_ac_bg = ninpia_clpc_decide_ex(&caps_e, &p, true, true, NINPIA_URG_BACKGROUND, 0, 0);
    assert(d_ac_bg.max_perf == 196);

    // Clamping safety: ecore_max_perf < lnl(42) clamps up to 42; > nominal(145) clamps down to 145
    p.ecore_max_perf = 10;
    d_e_bg = ninpia_clpc_decide_ex(&caps_e, &p, false, true, NINPIA_URG_BACKGROUND, 0, 0);
    assert(d_e_bg.max_perf == 42);
    p.ecore_max_perf = 220;
    d_e_bg = ninpia_clpc_decide_ex(&caps_e, &p, false, true, NINPIA_URG_BACKGROUND, 0, 0);
    assert(d_e_bg.max_perf == 145);
}

static void test_ui_fast_pid_promotion(void) {
    int pids[NINPIA_UI_FAST_PIDS_MAX] = {};
    uint32_t n = ninpia_clpc_parse_fast_pids("127, 657,657, 0, 1, 642 643,abc,999,1000,1001,1002,1003,1004", pids, NINPIA_UI_FAST_PIDS_MAX);
    assert(n == NINPIA_UI_FAST_PIDS_MAX);
    assert(pids[0] == 127 && pids[1] == 657 && pids[2] == 642 && pids[3] == 643);
    assert(ninpia_clpc_is_fast_pid(657, pids, n));
    assert(ninpia_clpc_is_fast_pid(127, pids, n));
    assert(!ninpia_clpc_is_fast_pid(0, pids, n));
    assert(!ninpia_clpc_is_fast_pid(1, pids, n));
    assert(!ninpia_clpc_is_fast_pid(1004, pids, n));
    assert(!ninpia_clpc_is_fast_pid(657, pids, 0u));
    assert(ninpia_clpc_parse_fast_pids("", pids, NINPIA_UI_FAST_PIDS_MAX) == 0u);
    assert(ninpia_clpc_parse_fast_pids("clear", pids, NINPIA_UI_FAST_PIDS_MAX) == 0u);
}

static void test_s0ix_clamshell_lid_reopen_guard(void) {
    /* Closed EC LIDS bytes: 0x00 (normal) and 0x80 (MODS=0x81) */
    assert(ninpia_s0ix_is_ec_lid_closed(0x00u));
    assert(ninpia_s0ix_is_ec_lid_closed(0x80u));
    assert(!ninpia_s0ix_is_ec_lid_open(0x00u));
    assert(!ninpia_s0ix_is_ec_lid_open(0x80u));

    /* Open EC LIDS bytes: 0x01 (normal) and 0x81 (MODS=0x81) */
    assert(!ninpia_s0ix_is_ec_lid_closed(0x01u));
    assert(!ninpia_s0ix_is_ec_lid_closed(0x81u));
    assert(ninpia_s0ix_is_ec_lid_open(0x01u));
    assert(ninpia_s0ix_is_ec_lid_open(0x81u));

    /* Invalid / absent EC RAM (0xFF on non-WUJIE14) must NEVER falsely trigger */
    assert(!ninpia_s0ix_is_ec_lid_closed(0xFFu));
    assert(!ninpia_s0ix_is_ec_lid_open(0xFFu));
    assert(!ninpia_s0ix_should_abort_halt_for_lid(true, 0xFFu));
    assert(!ninpia_s0ix_should_abort_halt_for_lid(false, 0xFFu));

    /* Clamshell sleep (lid closed at willSleep) + lid reopened before inb(0x415) -> ABORT halt! */
    assert(ninpia_s0ix_should_abort_halt_for_lid(true, 0x01u));
    assert(ninpia_s0ix_should_abort_halt_for_lid(true, 0x81u));

    /* Clamshell sleep + lid still closed -> proceed cleanly into True S0i3 */
    assert(!ninpia_s0ix_should_abort_halt_for_lid(true, 0x00u));
    assert(!ninpia_s0ix_should_abort_halt_for_lid(true, 0x80u));

    /* Apple Menu / Idle Sleep with lid open the entire time -> MUST NOT abort S0i3 */
    assert(!ninpia_s0ix_should_abort_halt_for_lid(false, 0x01u));
    assert(!ninpia_s0ix_should_abort_halt_for_lid(false, 0x81u));
    assert(!ninpia_s0ix_should_abort_halt_for_lid(false, 0x00u));
}

static void test_s0ix_gpe_wake_safety_guard(void) {
    bool strict = false;
    /* Full S0i3 / shallow / display config: gpe_mask=0xC908, gpe_only=1, gpio_wake=7 -> strict */
    assert(ninpia_s0ix_effective_gpe_en(0x00010800u, 0xC908u, 1, 7, &strict) == 0xC908u);
    assert(strict);
    /* Explicit EC+LID mask WITH GPIO wake armed -> strict allowed */
    assert(ninpia_s0ix_effective_gpe_en(0x00010800u, 0x4800u, 1, 7, &strict) == 0x4800u);
    assert(strict);
    /* Expanded XHC/USB mask even with gpio_wake=0 -> strict allowed */
    assert(ninpia_s0ix_effective_gpe_en(0x00010800u, 0xC908u, 1, 0, &strict) == 0xC908u);
    assert(strict);
    /* Deadly deaf-sleep trap: gpe_only=1 with bare default 0x4800 and gpio_wake=0 -> MUST preserve saved GPEs! */
    assert(ninpia_s0ix_effective_gpe_en(0x00010800u, 0x4800u, 1, 0, &strict) == 0x00014800u);
    assert(!strict);
    /* Zero mask must never wipe saved GPEs even with gpe_only=1 */
    assert(ninpia_s0ix_effective_gpe_en(0x00010800u, 0u, 1, 7, &strict) == 0x00010800u);
    assert(!strict);
    /* gpe_only=0 always ORs want mask onto saved GPEs */
    assert(ninpia_s0ix_effective_gpe_en(0x00010000u, 0x4800u, 0, 0, &strict) == 0x00014800u);
    assert(!strict);
}

int main(void) {
    test_ryzen_7840hs_all_cores();
    test_qos_modes_and_caps_edge_cases();
    test_rt_idle_cstate_guard();
    test_exhaustive_matrix();
    test_preferred_core_choose_cpu();
    test_v22_2_adaptive_c3_and_thermal_clpc();
    test_v22_3_hysteresis_and_cc6_packing();
    test_v22_4_battery_bg_smt_packing();
    test_v22_5_battery_vf_sweet_spot();
    test_v22_6_white_mac_race_to_idle();
    test_v22_7_virtual_ecore_cluster();
    test_ui_fast_pid_promotion();
    test_s0ix_clamshell_lid_reopen_guard();
    test_s0ix_gpe_wake_safety_guard();
    printf("PASS: test_ninpia_clpc_unit (Software-Defined Virtual E-Core Cluster + Race-to-Idle, UI-fast PID promotion, S0i3 lid-reopen & GPE wake-safety guards, all 8 Phoenix preferred cores, QoS modes, RT C-state guard, pmChooseCPU SMT steering, adaptive CC6, thermal closed-loop, WRMSR hysteresis, CC6/BG-SMT/E-Core packing, V/f caps, exhaustive matrix)\n");
    return 0;
}
