/*
 * test_ninpiappcd_unit.cpp — ASan+UBSan host unit tests for ninpiappcd_policy.hpp.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <cassert>
#include <cstdio>

#include "ninpiappcd_policy.hpp"

using namespace ninpia::ppcd;

int main() {
    // 1. Boot burst window (0..59s -> true, >=60s -> false, negative clock skew -> false)
    assert(evalBootBurst(1000, 1000) == true);
    assert(evalBootBurst(1059, 1000) == true);
    assert(evalBootBurst(1060, 1000) == false);
    assert(evalBootBurst(999, 1000) == false);

    // 1b. Post-S0i3 wake burst window (0..29s -> true, >=30s or unset -> false)
    assert(evalWakeBurst(2000, 0) == false);
    assert(evalWakeBurst(2000, 2000) == true);
    assert(evalWakeBurst(2029, 2000) == true);
    assert(evalWakeBurst(2030, 2000) == false);
    assert(evalWakeBurst(1999, 2000) == false);

    // 2. Virtual E-Core cluster selector parsing
    auto ec = parseEcoreConfig("auto", "2", "108");
    assert(ec.cnt == 2 && ec.cap == 108);
    ec = parseEcoreConfig("off", "2", "108");
    assert(ec.cnt == 0 && ec.cap == 0);
    ec = parseEcoreConfig("2-eco", "2", "108");
    assert(ec.cnt == 2 && ec.cap == 84);
    ec = parseEcoreConfig("1", "2", "108");
    assert(ec.cnt == 1 && ec.cap == 108);
    ec = parseEcoreConfig("auto", "bad", "bad");
    assert(ec.cnt == 2 && ec.cap == 108);

    // 3. Auto-boost: VCN trigger, heavy GPU 2-tick streak, 80C thermal guard, cooldown
    AutoBoostState ab{};
    assert(!evalAutoBoost(ab, true, true, false, "1", "auto", 55, false, 70)); // 1st heavy tick
    assert(ab.gpu_heavy_streak == 1 && ab.reason == "idle");
    assert(evalAutoBoost(ab, true, true, false, "1", "auto", 55, false, 70));  // 2nd heavy tick -> boost!
    assert(ab.reason == "gpu" && ab.hold_ticks == 3);
    assert(evalAutoBoost(ab, true, true, false, "1", "auto", 55, false, 10));  // hold 2
    assert(evalAutoBoost(ab, true, true, false, "1", "auto", 55, false, 10));  // hold 1
    assert(!evalAutoBoost(ab, true, true, false, "1", "auto", 55, false, 10)); // expired -> idle
    assert(ab.reason == "idle");
    assert(evalAutoBoost(ab, true, true, false, "1", "auto", 60, true, 10));   // VCN active -> instant 4-tick hold
    assert(ab.reason == "vcn" && ab.hold_ticks == 4);
    assert(!evalAutoBoost(ab, true, true, false, "1", "auto", 80, true, 90));  // 80C thermal cut!
    assert(ab.reason == "therm" && ab.hold_ticks == 0);
    assert(!evalAutoBoost(ab, true, true, true, "1", "auto", 50, true, 90));   // edpon_busy blocks boost
    // Eco mode also permits VCN auto-boost unless user explicitly disables auto-boost ("0")
    assert(evalAutoBoost(ab, true, true, false, "1", "eco", 55, true, 20));
    assert(ab.reason == "vcn" && ab.hold_ticks == 4);

    // 4. CLPC sacred invariants + Zen 4 Battery sweet-spot (156 FG / 128 NORM, 4000us down hold, 500us bg up hold)
    auto cl_batt = evalClpcPlan(true, "auto", "auto", "auto", "auto", {2, 108}, false);
    assert(cl_batt.clpc_val == 2 && cl_batt.ac == 0);
    assert(cl_batt.idle_epp_ac == -1 && cl_batt.idle_epp_dc == -1 && cl_batt.trace_awake == 0);
    assert(cl_batt.epp_fg == 56 && cl_batt.epp_norm == 144 && cl_batt.dc_max_fg == 156 && cl_batt.dc_max_norm == 128);
    assert(cl_batt.down_hold_us == 4000 && cl_batt.up_bg_hold_us == 500 && cl_batt.idle_cstate == 3);

    auto cl_boost = evalClpcPlan(true, "auto", "auto", "auto", "auto", {2, 108}, true);
    assert(cl_boost.epp_fg == 32 && cl_boost.epp_norm == 112 && cl_boost.dc_max_fg == 212 && cl_boost.dc_max_norm == 180);

    auto cl_eco = evalClpcPlan(true, "eco", "auto", "auto", "auto", {4, 96}, false);
    assert(cl_eco.dc_max_fg == 132 && cl_eco.dc_max_norm == 112 && cl_eco.bg_cap == 3);
    auto cl_eco_boost = evalClpcPlan(true, "eco", "auto", "auto", "auto", {4, 96}, true);
    assert(cl_eco_boost.dc_max_fg == 212 && cl_eco_boost.dc_max_norm == 180);

    auto cl_manual = evalClpcPlan(false, "auto", "auto", "auto", "epp 128", {2, 108}, false);
    assert(cl_manual.manual_epp == 128 && cl_manual.clpc_val == 1 && cl_manual.idle_cstate == 0);
    assert(cl_manual.idle_epp_ac == -1 && cl_manual.idle_epp_dc == -1);

    auto cl_ac_auto = evalClpcPlan(false, "auto", "auto", "auto", "auto", {2, 108}, false);
    assert(cl_ac_auto.clpc_val == 2 && cl_ac_auto.ac == 1 && cl_ac_auto.epp_rt == 0 &&
           cl_ac_auto.epp_fg == 0 && cl_ac_auto.epp_norm == 16 && cl_ac_auto.epp_util == 128);
    auto cl_ac_sprint = evalClpcPlan(false, "sprint", "auto", "auto", "auto", {0, 0}, false);
    assert(cl_ac_sprint.epp_fg == 0 && cl_ac_sprint.epp_norm == 0);
    auto cl_perf = evalClpcPlan(false, "auto", "auto", "auto", "perf", {0, 0}, false);
    assert(cl_perf.manual_epp == 0 && cl_perf.clpc_val == 1);

    // 5. True S0i3 sleep invariants
    auto sp_s0i3 = evalSleepPlan("s0i3", true);
    assert(sp_s0i3.effective_mode == "s0i3" && sp_s0i3.dcn_s0i3 == 127 && sp_s0i3.oshint == 1 && sp_s0i3.d3hot == 64 && sp_s0i3.trace_awake == 0);
    auto sp_compat = evalSleepPlan("s0i3", false);
    assert(sp_compat.effective_mode == "shallow-compat" && sp_compat.dcn_s0i3 == 127 && sp_compat.oshint == 0);
    auto sp_disp = evalSleepPlan("display", true);
    assert(sp_disp.disable_sleep && sp_disp.dcn_s0i3 == 0 && sp_disp.vcn_s0i3 == 0 &&
           sp_disp.oshint == 0 && sp_disp.d3hot == 0 && sp_disp.cstate == 2 &&
           sp_disp.gpe_only == 1 && sp_disp.gpe_mask == 51464 &&
           sp_disp.gpio_wake == 7 && sp_disp.ec_mods == 11 && sp_disp.trace_awake == 0);
    // Display-mode SleepDisabled drift guard (e.g. ToDesk_XPCHelper resetting disablesleep=0)
    assert(!shouldReassertDisableSleep(false, false, 1000, 0));
    assert(!shouldReassertDisableSleep(true, true, 1000, 0));
    assert(shouldReassertDisableSleep(true, false, 1000, 0));
    assert(!shouldReassertDisableSleep(true, false, 1059, 1000));
    assert(shouldReassertDisableSleep(true, false, 1060, 1000));

    // 6. RSMU Option A dual-track (Battery auto -> 15W dc15, auto-boost -> 28W dc) + wake defer
    RsmuState rs{};
    auto rd1 = evalRsmuStep(rs, false, false, "auto", false);
    assert(rd1.should_send && rd1.arg == "dc15" && rd1.fallback_arg == "dc" && rd1.target_key == "dc15:batt");
    rs.last_target = rd1.target_key;
    // VCN / heavy GPU auto-boost dynamically lifts Battery RSMU 15W -> 28W ("dc")!
    auto rd_boost = evalRsmuStep(rs, false, false, "auto", true);
    assert(rd_boost.should_send && rd_boost.arg == "dc" && rd_boost.target_key == "dc-boost:batt");
    rs.last_target = rd_boost.target_key;
    // Boost ends -> smoothly returns to 15W quiet wall
    auto rd_ret = evalRsmuStep(rs, false, false, "auto", false);
    assert(rd_ret.should_send && rd_ret.arg == "dc15" && rd_ret.target_key == "dc15:batt");
    rs.last_target = rd_ret.target_key;
    // Wake on Battery -> defer 4 ticks!
    auto rd_w = evalRsmuStep(rs, false, true, "dc15", false);
    assert(!rd_w.should_send && rs.wake_defer == 3 && rs.pending);
    for (int i = 0; i < 3; i++) assert(!evalRsmuStep(rs, false, false, "dc15", false).should_send);
    auto rd_post = evalRsmuStep(rs, false, false, "dc15", false);
    assert(rd_post.should_send && rd_post.arg == "dc15");
    // Wake on AC -> never defer & never corrupt AC
    rs.last_target = "auto:ac"; rs.pending = false; rs.wake_defer = 0;
    auto rd_ac = evalRsmuStep(rs, true, true, "auto", false);
    assert(!rd_ac.should_send && rs.wake_defer == 0);

    // 7. GPU DPM & Battery 1500 -> 1150 sustained / 2200 auto-boost guard
    GpuGuardState gs{};
    auto gp0 = evalGpuDpmStep(gs, "race", 1, true, false, false, 10, 45);
    assert(gp0.apply_full && gp0.gfx_max == 1500 && gp0.race_idle_cap == 1100 && gp0.burst_busy == 25);
    // 3 sustained busy ticks -> 1150 MHz
    assert(!evalGpuDpmStep(gs, "race", 1, true, false, false, 60, 55).apply_max_only);
    assert(!evalGpuDpmStep(gs, "race", 1, true, false, false, 60, 55).apply_max_only);
    auto gp_sus = evalGpuDpmStep(gs, "race", 1, true, false, false, 60, 55);
    assert(gp_sus.apply_max_only && gp_sus.gfx_max == 1150 && gs.cur_max_mhz == 1150);
    // Auto-boost jumps immediately to 2200 MHz
    auto gp_ab = evalGpuDpmStep(gs, "race", 1, true, false, true, 80, 65);
    assert(gp_ab.apply_max_only && gp_ab.gfx_max == 2200 && gs.cur_max_mhz == 2200);
    // Auto-boost ends -> returns cleanly to 1500 MHz
    auto gp_ret = evalGpuDpmStep(gs, "race", 1, true, false, false, 20, 55);
    assert(gp_ret.apply_max_only && gp_ret.gfx_max == 1500 && gs.cur_max_mhz == 1500);
    // AC 120 Hz smooth profile: 1800 MHz idle floor, eager burst (20 subs / 18% busy), 100 ms GFXOFF
    auto gp_ac = evalGpuDpmStep(gs, "race", 1, false, false, false, 10, 45);
    assert(gp_ac.apply_full && gp_ac.gfx_max == 0 && gp_ac.race_idle_cap == 1800 &&
           gp_ac.burst_subs == 20 && gp_ac.burst_busy == 18 && gp_ac.gfxoff_delay_ms == 100);

    // 8. Thermal hysteresis, DRR, Zero-Copy, AWDL, LPM, VCN watchdog & hang kill parser
    assert(shouldPushThermal(50, -1, false));
    assert(!shouldPushThermal(51, 50, false));
    assert(shouldPushThermal(52, 50, false));
    assert(shouldPushThermal(51, 50, true));

    auto drr_b = evalDrrPlan(false, "1", "0", "auto");
    assert(drr_b.drr_en == 1 && drr_b.idle_ms == 400 && drr_b.idle_hz == 48 && drr_b.vbl_staged == 1 && drr_b.vbl_idle_relax == 1);
    auto drr_b_off = evalDrrPlan(false, "1", "0", "0");
    assert(drr_b_off.vbl_idle_relax == 0);
    auto drr_a = evalDrrPlan(true, "1", "120", "auto");
    assert(drr_a.drr_en == 1 && drr_a.idle_ms == 600 && drr_a.fixed_hz == 120 && drr_a.vbl_idle_relax == 0);
    // Hardware VRR-gated auto DRR: non-VRR panel disables DRR & VBL relax automatically; VRR panel honors min Hz floor
    auto drr_novrr = evalDrrPlan(false, "auto", "0", "auto", false, 60);
    assert(drr_novrr.drr_en == 0 && drr_novrr.vbl_idle_relax == 0);
    auto drr_vrr60 = evalDrrPlan(false, "auto", "0", "auto", true, 60);
    assert(drr_vrr60.drr_en == 1 && drr_vrr60.idle_hz == 60 && drr_vrr60.vbl_idle_relax == 1);
    auto drr_force = evalDrrPlan(false, "1", "0", "auto", false, 60);
    assert(drr_force.drr_en == 1 && drr_force.idle_hz == 60);

    assert(evalZeroCopyAction("1", "0", true, 3, true) == ZeroCopyAction::kEnableAndClearFault);
    assert(evalZeroCopyAction("", "1", true, 1, false) == ZeroCopyAction::kForceOffFault);
    assert(evalZeroCopyAction("0", "1", true, 0, false) == ZeroCopyAction::kDisableUser);
    assert(evalZeroCopyAction("", "", false, 0, false) == ZeroCopyAction::kAutoEnable);
    assert(evalZeroCopyAction("", "", false, 0, true) == ZeroCopyAction::kNone);

    assert(evalAwdlTarget(false, "auto") == "down");
    assert(evalAwdlTarget(true, "auto") == "up");
    assert(evalLpmMode("off") == "off" && evalLpmMode("auto") == "auto" && evalLpmMode("1") == "on");
    assert(parseCscPreset("0") == 0 && parseCscPreset("2") == 2 && parseCscPreset("9") == 3 && parseCscPreset("bad") == 0);
    assert(evalVcnBoostLevel(true, false, "full") == 0);
    assert(evalVcnBoostLevel(true, true, "full") == 2);
    assert(evalVcnBoostLevel(false, false, "full") == 2);
    assert(evalVcnBoostLevel(true, false, "1") == 1);
    assert(evalVcnBoostLevel(false, false, "off") == 0);

    assert(parseKeyedInt("kills=3 recovered=1 lost fences 0", "kills=") == 3);
    assert(parseKeyedInt("ready=1 submits=42 stuck=0", "submits=") == 42);
    assert(vcnStatIndicatesStuck(0, "ready=0 stuck=0"));
    assert(vcnStatIndicatesStuck(1, "ready=1 stuck=2"));
    assert(!vcnStatIndicatesStuck(1, "ready=1 stuck=0"));

    int vstreak = 0;
    int64_t vrec = 0;
    assert(!evalVcnWatchdogTrigger(vstreak, vrec, 100, true));
    assert(evalVcnWatchdogTrigger(vstreak, vrec, 103, true));   // 2nd stuck tick -> recover
    assert(!evalVcnWatchdogTrigger(vstreak, vrec, 120, true));  // cooldown <60s
    assert(!evalVcnWatchdogTrigger(vstreak, vrec, 130, true));  // cooldown <60s
    assert(evalVcnWatchdogTrigger(vstreak, vrec, 170, true));   // >=60s -> recover again

    // 9. Issue #11 & #13: repair-all respects ctl/drr=0 and ctl/sleep-mode=shallow/display
    auto rp_def = evalRepairAllPlan("auto", true, 48, "s0i3", true);
    assert(rp_def.fb_drr == 1 && rp_def.drr_idle_hz == 48 && rp_def.dcn_s0i3 == 127);
    auto rp_fixed_ext = evalRepairAllPlan("0", true, 60, "s0i3", true);
    assert(rp_fixed_ext.fb_drr == 0 && rp_fixed_ext.drr_idle_hz == 60 && rp_fixed_ext.dcn_s0i3 == 127);
    auto rp_novrr = evalRepairAllPlan("auto", false, 60, "shallow", true);
    assert(rp_novrr.fb_drr == 0 && rp_novrr.dcn_s0i3 == 0);
    auto rp_disp = evalRepairAllPlan("1", false, 60, "display", true);
    assert(rp_disp.fb_drr == 1 && rp_disp.dcn_s0i3 == 0);

    printf("PASS: test_ninpiappcd_unit (all power/CLPC/GPU/RSMU/S0i3/ZC/VCN/repair policy assertions passed)\n");
    return 0;
}
