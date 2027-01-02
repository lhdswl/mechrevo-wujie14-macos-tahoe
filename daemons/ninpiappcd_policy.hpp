/*
 * ninpiappcd_policy.hpp — Clean-room pure C++17 power, CLPC, Virtual E-Core, GPU DPM,
 *                         DRR, Zero-Copy, RSMU, AWDL, VCN & True S0i3 policy engine.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Zero platform framework dependencies so every branch, thermal guard, wake defer,
 * and hardware invariant can be exhaustively verified under host ASan+UBSan tests.
 */
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ninpia::ppcd {

struct EcoreConfig {
    int cnt = 2;
    int cap = 108;
};

struct ClpcPlan {
    int clpc_val = 2;
    int use_task_qos = 2;
    int rt_cstate = 1;
    int ac = 0;
    int idle_epp_ac = -1; // Sacred 0-WRMSR idle invariant
    int idle_epp_dc = -1; // Sacred 0-WRMSR idle invariant
    int epp_rt = 16;
    int epp_fg = 48;
    int epp_norm = 136;
    int epp_util = 184;
    int epp_bg = 192;
    int dc_max_fg = 180;
    int dc_max_norm = 152;
    int bg_cap = 1;
    int down_hold_us = 4000;
    int up_bg_hold_us = 500;
    int choose_cpu = 2;
    int choose_pack = 1;
    int choose_bg_smt = 1;
    int ecore_cnt = 2;
    int ecore_max_perf = 108;
    int idle_cstate = 3;
    int trace_awake = 0;  // Sacred S0i3 invariant
    int manual_epp = -1;  // >= 0 if ctl/cppc-mode is "epp <0..255>"
};

struct AutoBoostState {
    int hold_ticks = 0;
    int gpu_heavy_streak = 0;
    std::string reason = "idle";
};

struct RsmuState {
    int wake_defer = 0;
    bool pending = false;
    std::string last_target;
};

struct RsmuDecision {
    bool should_send = false;
    std::string arg;          // "auto", "ac", "dc", "dc15", "dc10"
    std::string fallback_arg; // "dc" when primary is "dc15" or "dc10"
    std::string target_key;
};

struct GpuGuardState {
    std::string last_cfg;
    int cur_max_mhz = 1500;
    int hi_streak = 0;
    int lo_streak = 0;
    bool wake_pending = false;
};

struct GpuDpmPlan {
    bool apply_full = false;
    bool apply_max_only = false;
    int gfx_max = 1500;
    int race_idle_cap = 1100;
    int pm_up = 55;
    int burst_subs = 36;
    int burst_busy = 25;
    int pm_mode = 3;
    int pm_cg = 1;
    int gfxoff = 1;
    int gfxoff_fast = 1;
    int gfxoff_delay_ms = 10;
    int tlb_defer = 1;
    bool set_race_fields = true;
    bool set_pm_up = true;
};

struct DrrPlan {
    int drr_en = 1;
    int idle_ms = 600;
    int idle_hz = 48;
    int fixed_hz = 0;
    int vbl_staged = 1;
    int vbl_idle_relax = 0;
};

struct SleepPlan {
    std::string effective_mode; // "s0i3", "shallow", "shallow-compat", "display"
    int deep_idle_resume = 1;
    int cstate = 2;
    int oshint = 1;
    int hpetfix = 1;
    int gpe_only = 1;
    int gpe_mask = 51464;
    int gpe_clear = 1;
    int ec_drain = 1;
    int gpio_wake = 7;
    int gpio_pin = 0;
    int ec_mods = 11;
    int trace_cmos = 127;
    int trace_awake = 0;
    int d3hot = 64;
    int lps0 = 0;
    int pc6_en = 0;
    int aspm_l12 = 0;
    int acpi_ps3 = 0;
    int dcn_s0i3 = 127;
    int vcn_s0i3 = 1;
    bool disable_sleep = false;
};

enum class ZeroCopyAction {
    kNone,
    kEnableAndClearFault, // Explicit user request "1": rm marker + zc_faults=0 + zerocopy=1
    kForceOffFault,       // Kernel reported zc_faults > 0
    kDisableUser,         // User requested "0": touch marker + zerocopy=0
    kAutoEnable,          // Initial auto-enable when no zerocopy-off marker
};

static inline std::string trimAscii(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

static inline bool parseUnsignedInt(const std::string &s, int &out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    char *endp = nullptr;
    long v = std::strtol(s.c_str(), &endp, 10);
    if (!endp || *endp != '\0' || v < 0 || v > 1000000) return false;
    out = static_cast<int>(v);
    return true;
}

static inline bool evalBootBurst(int64_t now_epoch, int64_t boot_epoch) {
    int64_t up = now_epoch - boot_epoch;
    return (up >= 0 && up < 60);
}

/* 30-second post-S0i3 wake burst window on Battery: spans 3s edp-on + 4s Wi-Fi + 12s RSMU
 * wake_defer (4x3s ticks) + ~15s LockScreen/CoreDisplay/app resume storm so post-wake never
 * hits the 15 W quiet wall early, then smoothly settles back to 15 W. */
static inline bool evalWakeBurst(int64_t now_epoch, int64_t last_wake_epoch) {
    if (last_wake_epoch <= 0) return false;
    int64_t dt = now_epoch - last_wake_epoch;
    return (dt >= 0 && dt < 30);
}

static inline EcoreConfig parseEcoreConfig(const std::string &sel,
                                           const std::string &cnt_ctl,
                                           const std::string &cap_ctl) {
    if (sel == "0" || sel == "off") return {0, 0};
    if (sel == "1") return {1, 108};
    if (sel == "2-eco") return {2, 84};
    if (sel == "2-nom") return {2, 0};
    if (sel == "4") return {4, 108};
    if (sel == "4-eco") return {4, 96};
    EcoreConfig cfg{2, 108};
    int v = 0;
    if (parseUnsignedInt(cnt_ctl, v)) cfg.cnt = v;
    if (parseUnsignedInt(cap_ctl, v)) cfg.cap = v;
    return cfg;
}

static inline int parseManualEpp(const std::string &cppc_mode) {
    if (cppc_mode == "perf" || cppc_mode == "max") return 0;
    if (cppc_mode == "balanced") return 128;
    if (cppc_mode == "powersave") return 192;
    if (cppc_mode.rfind("epp ", 0) != 0) return -1;
    std::string rest = trimAscii(cppc_mode.substr(4));
    int v = -1;
    if (parseUnsignedInt(rest, v) && v <= 255) return v;
    return -1;
}

static inline bool evalAutoBoost(AutoBoostState &st,
                                 bool eff_is_batt,
                                 bool gpu_ready,
                                 bool edpon_busy,
                                 const std::string &auto_boost_req,
                                 const std::string &clpc_mode,
                                 int soc_temp_c,
                                 bool vcn_active,
                                 int busy_avg) {
    const bool mode_ok = (clpc_mode == "auto" || clpc_mode == "2" || clpc_mode == "eco");
    if (eff_is_batt && gpu_ready && !edpon_busy && auto_boost_req != "0" && mode_ok) {
        if (soc_temp_c >= 80) {
            st.hold_ticks = 0;
            st.gpu_heavy_streak = 0;
            st.reason = "therm";
        } else if (vcn_active) {
            st.hold_ticks = 4;
            st.gpu_heavy_streak = 0;
            st.reason = "vcn";
        } else if (busy_avg >= 65 && soc_temp_c < 78) {
            st.gpu_heavy_streak++;
            if (st.gpu_heavy_streak >= 2) {
                st.hold_ticks = 3;
                st.reason = "gpu";
            }
        } else {
            st.gpu_heavy_streak = 0;
            if (st.hold_ticks > 0) st.hold_ticks--;
            if (st.hold_ticks == 0) st.reason = "idle";
        }
        return st.hold_ticks > 0;
    }
    st.hold_ticks = 0;
    st.gpu_heavy_streak = 0;
    st.reason = "idle";
    return false;
}

static inline ClpcPlan evalClpcPlan(bool eff_is_batt,
                                    const std::string &clpc_mode,
                                    const std::string &choose_mode,
                                    const std::string &idle_cstate_req,
                                    const std::string &cppc_mode,
                                    const EcoreConfig &ecore,
                                    bool auto_boost_active) {
    ClpcPlan p{};
    p.ac = eff_is_batt ? 0 : 1;
    p.use_task_qos = 2;
    p.rt_cstate = 1;
    p.idle_epp_ac = -1; // Sacred 0-WRMSR invariant
    p.idle_epp_dc = -1; // Sacred 0-WRMSR invariant
    p.trace_awake = 0;  // Sacred S0i3 invariant
    p.choose_pack = 1;
    p.choose_bg_smt = 1;
    p.ecore_cnt = ecore.cnt;
    p.ecore_max_perf = ecore.cap;

    if (choose_mode == "0") p.choose_cpu = 0;
    else if (choose_mode == "1") p.choose_cpu = 1;
    else p.choose_cpu = 2;

    if (idle_cstate_req == "0" || idle_cstate_req == "1" ||
        idle_cstate_req == "2" || idle_cstate_req == "3") {
        p.idle_cstate = idle_cstate_req[0] - '0';
    } else {
        p.idle_cstate = eff_is_batt ? 3 : 0;
    }

    int rt_dc = 16, fg_dc = 56, norm_dc = 144, util_dc = 192, bg_dc = 200;
    int max_fg = 156, max_norm = 128, bg_cap = 1;
    // AC power: keep RT/FG at EPP=0 and NORM at EPP=16 (on AMD Phoenix SMU 13.0.4, EPP=64
    // costs ~19-24% boost on terminal/compiler/compute workloads classified as NORM under
    // XCPM use_task_qos=2), while UTIL=128 / BG=176 keep background daemons calm.
    int rt_ac = 0, fg_ac = 0, norm_ac = 16, util_ac = 128, bg_ac = 176;

    if (clpc_mode == "0") {
        p.clpc_val = 0;
    } else if (clpc_mode == "1") {
        p.clpc_val = 1;
    } else if (clpc_mode == "sprint") {
        p.clpc_val = 2;
        rt_dc = 16; fg_dc = 32; norm_dc = 112; util_dc = 160; bg_dc = 192;
        max_fg = 0; max_norm = 180; bg_cap = 1;
        rt_ac = 0; fg_ac = 0; norm_ac = 0; util_ac = 64; bg_ac = 128;
    } else if (clpc_mode == "eco") {
        p.clpc_val = 2;
        if (auto_boost_active) {
            rt_dc = 16; fg_dc = 32; norm_dc = 112; util_dc = 184; bg_dc = 208;
            max_fg = 212; max_norm = 180; bg_cap = 1;
        } else {
            rt_dc = 24; fg_dc = 80; norm_dc = 168; util_dc = 216; bg_dc = 224;
            max_fg = 132; max_norm = 112; bg_cap = 3;
        }
        rt_ac = 16; fg_ac = 48; norm_ac = 128; util_ac = 176; bg_ac = 192;
    } else {
        p.clpc_val = 2;
        if (auto_boost_active) {
            fg_dc = 32;
            norm_dc = 112;
            max_fg = 212;
            max_norm = 180;
        }
    }

    p.manual_epp = parseManualEpp(cppc_mode);
    if (p.manual_epp >= 0 && p.clpc_val == 2) {
        p.clpc_val = 1;
    }

    if (eff_is_batt) {
        p.epp_rt = rt_dc; p.epp_fg = fg_dc; p.epp_norm = norm_dc;
        p.epp_util = util_dc; p.epp_bg = bg_dc;
        p.dc_max_fg = max_fg; p.dc_max_norm = max_norm; p.bg_cap = bg_cap;
        p.down_hold_us = 4000;
        p.up_bg_hold_us = 500;
    } else {
        p.epp_rt = rt_ac; p.epp_fg = fg_ac; p.epp_norm = norm_ac;
        p.epp_util = util_ac; p.epp_bg = bg_ac;
        p.dc_max_fg = max_fg; p.dc_max_norm = max_norm; p.bg_cap = bg_cap;
        p.down_hold_us = 1500;
        p.up_bg_hold_us = 0;
    }
    return p;
}

static inline SleepPlan evalSleepPlan(const std::string &sleep_req, bool has_s0i3_kmd) {
    SleepPlan sp{};
    std::string eff = sleep_req.empty() ? "s0i3" : sleep_req;
    if (eff == "s0i3" && !has_s0i3_kmd) eff = "shallow-compat";
    sp.effective_mode = eff;

    if (eff == "s0i3") {
        sp.oshint = 1;
        sp.d3hot = 64;
        sp.dcn_s0i3 = 127;
        sp.vcn_s0i3 = 1;
        sp.disable_sleep = false;
    } else if (eff == "shallow" || eff == "shallow-compat") {
        sp.oshint = 0;
        sp.d3hot = 0;
        sp.vcn_s0i3 = 0;
        sp.dcn_s0i3 = (eff == "shallow") ? 0 : 127;
        sp.disable_sleep = false;
    } else {
        sp.effective_mode = "display";
        sp.oshint = 0;
        sp.dcn_s0i3 = 0;
        sp.vcn_s0i3 = 0;
        sp.d3hot = 0;
        sp.disable_sleep = true;
    }
    return sp;
}

/* Drift guard for ctl/sleep-mode=display: 3rd-party tools (e.g. ToDesk_XPCHelper) can
 * run `pmset -a disablesleep 0` after login, silently re-enabling Idle Sleep. Re-assert
 * at most once every 60s when IOPMrootDomain reports SleepDisabled == false. */
static inline bool shouldReassertDisableSleep(bool want_disable_sleep,
                                              bool sleep_disabled_live,
                                              int64_t now_sec,
                                              int64_t last_reassert_sec) {
    if (!want_disable_sleep || sleep_disabled_live) return false;
    if (last_reassert_sec <= 0) return true;
    return (now_sec - last_reassert_sec) >= 60;
}

static inline RsmuDecision evalRsmuStep(RsmuState &st,
                                        bool is_ac,
                                        bool woke,
                                        const std::string &rsmu_req,
                                        bool auto_boost_active = false) {
    RsmuDecision d{};
    const std::string src = is_ac ? "ac" : "batt";
    std::string target;
    if (rsmu_req == "0" || rsmu_req == "off") {
        target = "off";
    } else if (rsmu_req == "ac") {
        target = "ac";
    } else if (rsmu_req == "dc") {
        target = "dc";
    } else if (rsmu_req == "dc10") {
        target = (!is_ac && auto_boost_active) ? "dc-boost:batt" : ("dc10:" + src);
    } else if (rsmu_req == "dc15") {
        target = (!is_ac && auto_boost_active) ? "dc-boost:batt" : ("dc15:" + src);
    } else {
        /* Default "auto" Option A dual-track:
         *  - AC: "auto:ac" (preserves pristine BIOS AC SMU when dc_dirty == 0)
         *  - Battery steady-state: "dc15:batt" (15 W White-Mac quiet power wall)
         *  - Battery VCN editing / heavy GPU auto-boost: "dc-boost:batt" (28 W full battery wall) */
        if (is_ac) {
            target = "auto:ac";
        } else {
            target = auto_boost_active ? "dc-boost:batt" : "dc15:batt";
        }
    }

    if (woke && target != "auto:ac" && target != "dc15:ac" && target != "dc10:ac") {
        if (st.wake_defer < 4) st.wake_defer = 4;
        st.pending = true;
    }
    if (target == "off") {
        st.last_target = "off";
        st.pending = false;
        st.wake_defer = 0;
        return d;
    }
    if (st.wake_defer > 0) {
        st.wake_defer--;
        return d;
    }
    if (target != st.last_target || st.pending) {
        d.should_send = true;
        d.target_key = target;
        if (target == "ac") d.arg = "ac";
        else if (target == "dc" || target == "dc-boost:batt") d.arg = "dc";
        else if (target == "dc15:batt") { d.arg = "dc15"; d.fallback_arg = "dc"; }
        else if (target == "dc10:batt") { d.arg = "dc10"; d.fallback_arg = "dc"; }
        else d.arg = "auto";
    }
    return d;
}

static inline std::string evalLpmMode(const std::string &lpm_req) {
    if (lpm_req == "on" || lpm_req == "1") return "on";
    if (lpm_req == "auto") return "auto";
    return "off";
}

static inline GpuDpmPlan evalGpuDpmStep(GpuGuardState &st,
                                        const std::string &gpu_mode,
                                        int gfxoff_req,
                                        bool eff_is_batt,
                                        bool woke,
                                        bool auto_boost_active,
                                        int busy_avg,
                                        int soc_temp_c) {
    GpuDpmPlan plan{};
    plan.gfxoff = gfxoff_req;
    plan.pm_cg = 1;
    plan.gfxoff_fast = 1;
    plan.tlb_defer = 1;

    const std::string want_cfg = gpu_mode + ":" + std::to_string(gfxoff_req) + ":" + (eff_is_batt ? "batt" : "ac");
    if (want_cfg != st.last_cfg || woke || st.wake_pending) {
        st.wake_pending = false;
        plan.apply_full = true;
        if (gpu_mode == "silent") {
            plan.gfx_max = 800; plan.pm_mode = 1; plan.gfxoff_delay_ms = 10;
            plan.set_race_fields = false; plan.set_pm_up = false;
            st.cur_max_mhz = 800;
        } else if (gpu_mode == "eco") {
            plan.gfx_max = 1200; plan.pm_up = 55; plan.pm_mode = 2; plan.gfxoff_delay_ms = 10;
            plan.set_race_fields = false; plan.set_pm_up = true;
            st.cur_max_mhz = 1200;
        } else if (gpu_mode == "max") {
            plan.gfx_max = 0; plan.pm_mode = 0; plan.gfxoff_delay_ms = 30;
            plan.set_race_fields = false; plan.set_pm_up = false;
            st.cur_max_mhz = 2700;
        } else if (gpu_mode == "race-max") {
            plan.gfx_max = 0; plan.race_idle_cap = 1400; plan.pm_up = 55;
            plan.burst_subs = 40; plan.burst_busy = 25; plan.pm_mode = 3; plan.gfxoff_delay_ms = 30;
            st.cur_max_mhz = 2700;
        } else if (eff_is_batt) {
            plan.gfx_max = 1500; plan.race_idle_cap = 1100; plan.pm_up = 55;
            plan.burst_subs = 36; plan.burst_busy = 25; plan.pm_mode = 3; plan.gfxoff_delay_ms = 10;
            st.cur_max_mhz = 1500;
        } else {
            /* AC 120 Hz smooth profile: higher idle floor (1800 MHz), eager burst lift
             * (20 submits / 18% busy), and 100 ms GFXOFF hold to prevent 3-6 ms per-burst
             * GFXOFF wake jitter during 120 Hz Liquid Glass / Electron scrolling on AC. */
            plan.gfx_max = 0; plan.race_idle_cap = 1800; plan.pm_up = 45;
            plan.burst_subs = 20; plan.burst_busy = 18; plan.pm_mode = 3; plan.gfxoff_delay_ms = 100;
            st.cur_max_mhz = 2700;
        }
        st.last_cfg = want_cfg;
        st.hi_streak = 0;
        st.lo_streak = 0;
        return plan;
    }

    if (eff_is_batt && (gpu_mode == "race" || gpu_mode == "auto")) {
        if (auto_boost_active) {
            st.hi_streak = 0;
            st.lo_streak = 0;
            if (st.cur_max_mhz != 2200) {
                plan.apply_max_only = true;
                plan.gfx_max = 2200;
                st.cur_max_mhz = 2200;
            }
        } else if (st.cur_max_mhz == 2200) {
            plan.apply_max_only = true;
            plan.gfx_max = 1500;
            st.cur_max_mhz = 1500;
            st.hi_streak = 0;
            st.lo_streak = 0;
        } else if (busy_avg >= 55 || (busy_avg >= 45 && soc_temp_c >= 62)) {
            st.hi_streak++;
            st.lo_streak = 0;
            if (st.hi_streak >= 3 && st.cur_max_mhz != 1150) {
                plan.apply_max_only = true;
                plan.gfx_max = 1150;
                st.cur_max_mhz = 1150;
            }
        } else if (busy_avg <= 35 && soc_temp_c < 60) {
            st.lo_streak++;
            st.hi_streak = 0;
            if (st.lo_streak >= 2 && st.cur_max_mhz != 1500) {
                plan.apply_max_only = true;
                plan.gfx_max = 1500;
                st.cur_max_mhz = 1500;
            }
        } else {
            st.hi_streak = 0;
            st.lo_streak = 0;
        }
    }
    return plan;
}

static inline bool shouldPushThermal(int soc_tc, int last_therm_c, bool woke) {
    if (soc_tc <= 0 || soc_tc >= 120) return false;
    int delta = soc_tc - last_therm_c;
    if (delta < 0) delta = -delta;
    return (last_therm_c < 0 || woke || delta >= 2);
}

static inline DrrPlan evalDrrPlan(bool is_ac,
                                  const std::string &drr_req,
                                  const std::string &drr_hz_req,
                                  const std::string &vbl_relax_req = "auto",
                                  bool panel_vrr_ok = true,
                                  int panel_vrr_min_hz = 48) {
    DrrPlan p{};
    if (drr_req == "0" || drr_req == "off") {
        p.drr_en = 0;
    } else if (drr_req == "1" || drr_req == "force") {
        p.drr_en = 1;
    } else {
        /* Default "auto" / absent ctl/drr: only enable DRR when DPCD/EDID confirms VRR support */
        p.drr_en = panel_vrr_ok ? 1 : 0;
    }
    p.idle_hz = (panel_vrr_min_hz >= 48 && panel_vrr_min_hz <= 120) ? panel_vrr_min_hz : 48;
    p.idle_ms = is_ac ? 600 : 400;
    p.vbl_staged = 1; // NinpiaDisplay::shouldUseStagedVbl() auto-bypasses staged VBL at 48 Hz idle
    if (p.drr_en == 0 || vbl_relax_req == "0" || vbl_relax_req == "off") {
        p.vbl_idle_relax = 0;
    } else if (vbl_relax_req == "1" || vbl_relax_req == "on") {
        p.vbl_idle_relax = 1;
    } else {
        /* auto: enable Phase 3B safe 48->20 Hz static VBL relaxation on Battery only */
        p.vbl_idle_relax = is_ac ? 0 : 1;
    }
    int hz = 0;
    if (parseUnsignedInt(drr_hz_req, hz)) p.fixed_hz = hz;
    return p;
}

static inline ZeroCopyAction evalZeroCopyAction(const std::string &zc_req,
                                                const std::string &last_zc,
                                                bool zc_auto_done,
                                                int zc_faults,
                                                bool has_off_marker) {
    if (zc_req == "1" && zc_req != last_zc) return ZeroCopyAction::kEnableAndClearFault;
    if (zc_faults > 0) return ZeroCopyAction::kForceOffFault;
    if (zc_req == "0") {
        if (zc_req != last_zc) return ZeroCopyAction::kDisableUser;
        return ZeroCopyAction::kNone;
    }
    if (!zc_auto_done && !has_off_marker) return ZeroCopyAction::kAutoEnable;
    return ZeroCopyAction::kNone;
}

static inline int parseCscPreset(const std::string &s) {
    int v = 0;
    if (!parseUnsignedInt(s, v)) return 0;
    if (v > 3) return 3;
    return v;
}

/* Active-only VCN 4.0.2 VCLK/DCLK floor boost:
 * - Battery steady-state: 0 (native SMU 800 MHz DPM -> zero SoC/FCLK voltage spike on
 *   thumbnails/casual playback, saving ~1.5-2.5 W SoC power).
 * - AC or Battery auto-boost (heavy editing/transcoding): 2 (2400 MHz VCLK boost). */
static inline int evalVcnBoostLevel(bool eff_is_batt, bool auto_boost_active, const std::string &vcn_req) {
    if (vcn_req == "off" || vcn_req == "0") return 0;
    if (vcn_req == "2") return 2;
    if (vcn_req == "1") return 1;
    if (!eff_is_batt || auto_boost_active) return 2;
    return 0;
}

static inline std::string evalAwdlTarget(bool is_ac, const std::string &awdl_req) {
    if (awdl_req == "off") return "down";
    if (awdl_req == "on") return "up";
    return is_ac ? "up" : "down";
}

static inline int64_t parseKeyedInt(const std::string &line, const char *key) {
    size_t pos = line.find(key);
    if (pos == std::string::npos) return -1;
    pos += std::strlen(key);
    if (pos >= line.size() || !std::isdigit(static_cast<unsigned char>(line[pos]))) return -1;
    char *endp = nullptr;
    long long v = std::strtoll(line.c_str() + pos, &endp, 10);
    return (endp && endp > line.c_str() + pos) ? static_cast<int64_t>(v) : -1;
}

static inline bool vcnStatIndicatesStuck(int vcn_up, const std::string &vcn_stat) {
    if (vcn_up == 0) return true;
    int64_t stuck = parseKeyedInt(vcn_stat, "stuck=");
    return (stuck > 0);
}

static inline bool evalVcnWatchdogTrigger(int &streak,
                                          int64_t &last_recover_sec,
                                          int64_t now_sec,
                                          bool needs_recover) {
    if (!needs_recover) {
        streak = 0;
        return false;
    }
    streak++;
    if (streak >= 2 && (now_sec - last_recover_sec) >= 60) {
        last_recover_sec = now_sec;
        streak = 0;
        return true;
    }
    return false;
}

struct RepairAllPlan {
    int fb_drr = 1;
    int drr_idle_hz = 48;
    int dcn_s0i3 = 127;
};

/* Issue #11 & #13: repair-all must respect user ctl/drr=0 (fixed-refresh external
 * displays) and ctl/sleep-mode=shallow|display (dcn_s0i3=0) instead of hardcoding
 * fb_drr=1 / dcn_s0i3=127. Caller also invalidates last_drr_cfg & last_sleep_mode. */
static inline RepairAllPlan evalRepairAllPlan(const std::string &drr_req,
                                              bool panel_vrr_ok,
                                              int panel_vrr_min_hz,
                                              const std::string &sleep_req,
                                              bool has_s0i3_kmd) {
    RepairAllPlan rp{};
    rp.drr_idle_hz = (panel_vrr_min_hz >= 48 && panel_vrr_min_hz <= 120) ? panel_vrr_min_hz : 48;
    if (drr_req == "0") {
        rp.fb_drr = 0;
    } else if (drr_req == "1") {
        rp.fb_drr = 1;
    } else {
        rp.fb_drr = panel_vrr_ok ? 1 : 0;
    }
    SleepPlan sp = evalSleepPlan(sleep_req, has_s0i3_kmd);
    rp.dcn_s0i3 = sp.dcn_s0i3;
    return rp;
}

} // namespace ninpia::ppcd
