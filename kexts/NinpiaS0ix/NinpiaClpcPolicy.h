#ifndef NINPIA_CLPC_POLICY_H
#define NINPIA_CLPC_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// AMD Zen 4 (Phoenix) CPPC MSRs (AMD64 APM Vol. 2 / Linux arch/x86/include/asm/msr-index.h)
#define NINPIA_MSR_CPPC_CAP1   0xC00102B0u
#define NINPIA_MSR_CPPC_ENABLE 0xC00102B1u
#define NINPIA_MSR_CPPC_REQ    0xC00102B3u

// XNU urgency classes verified from macOS Tahoe 26.7.3 (25G342) _thread_get_urgency disassembly:
//   0 = THREAD_URGENCY_NONE (idle / null)
//   1 = THREAD_URGENCY_BACKGROUND (throttled background, pri <= 4)
//   2 = THREAD_URGENCY_NORMAL (arg1 = thread_qos 0..6, arg2 = task_qos 0..6)
//   3 = THREAD_URGENCY_REAL_TIME (WindowServer VSYNC, CoreAudio, HID; arg1=period, arg2=deadline)
//   4 = THREAD_URGENCY_LOWPRI (low priority, pri <= 4)
#define NINPIA_URG_NONE        0
#define NINPIA_URG_BACKGROUND  1
#define NINPIA_URG_NORMAL      2
#define NINPIA_URG_REAL_TIME   3
#define NINPIA_URG_LOWPRI      4

// XNU throughput/latency QoS tier values passed in _thread_get_urgency NORMAL (2) args.
// Empirically verified on live Tahoe 26.7.3 (25G342) via Stage 1 telemetry + _xcpm_qos_table_hsw_ult
// (rank table @ 0xffffff8000c7f460 = [5, 0, 6, 7, 8, 9, 10, 0]):
//   LOWER non-zero tier = HIGHER performance; HIGHER tier = MORE power-saving!
//   0 = UNSPECIFIED   (XCPM rank 5 -> NORMAL)
//   1 = TIER_0        (XCPM rank 0 -> HIGHEST non-RT / Foreground app)
//   2 = TIER_1        (XCPM rank 6 -> Interactive / Default; FG when task tier == TIER_0)
//   3 = TIER_2        (XCPM rank 7 -> UTILITY)
//   4 = TIER_3        (XCPM rank 8 -> LOW UTILITY)
//   5 = TIER_4        (XCPM rank 9 -> BACKGROUND)
//   6 = TIER_5        (XCPM rank 10 -> MAINTENANCE / MAX POWERSAVE)
#define NINPIA_QOS_TIER_UNSPECIFIED 0u
#define NINPIA_QOS_TIER_0           1u
#define NINPIA_QOS_TIER_1           2u
#define NINPIA_QOS_TIER_2           3u
#define NINPIA_QOS_TIER_3           4u
#define NINPIA_QOS_TIER_4           5u
#define NINPIA_QOS_TIER_5           6u

typedef enum NinpiaClpcTier {
    NINPIA_CLPC_TIER_IDLE = 0,
    NINPIA_CLPC_TIER_RT   = 1,
    NINPIA_CLPC_TIER_FG   = 2,
    NINPIA_CLPC_TIER_NORM = 3,
    NINPIA_CLPC_TIER_UTIL = 4,
    NINPIA_CLPC_TIER_BG   = 5,
    NINPIA_CLPC_TIER_COUNT = 6
} NinpiaClpcTier;

typedef struct NinpiaClpcCaps {
    uint8_t lowest;
    uint8_t lnl;      // lowest nonlinear perf
    uint8_t nominal;
    uint8_t highest;  // per-core preferred-core ceiling (196..232 on R7 7840HS)
} NinpiaClpcCaps;

typedef struct NinpiaClpcProfile {
    int epp_rt_ac;
    int epp_fg_ac;
    int epp_norm_ac;
    int epp_util_ac;
    int epp_bg_ac;

    int epp_rt_dc;
    int epp_fg_dc;
    int epp_norm_dc;
    int epp_util_dc;
    int epp_bg_dc;

    int idle_epp_ac;   // -1 = skip WRMSR on idle (0-WRMSR wake-to-same-tier), 0..255 = write idle EPP
    int idle_epp_dc;   // -1 = skip WRMSR on idle, 0..255 = write idle EPP

    // Background max_perf cap mode:
    //   0 = off (all tiers can reach own highest)
    //   1 = Battery BG capped to own nominal (145 on R7 7840HS — Apple E-core efficiency envelope)
    //   2 = AC + Battery BG capped to own nominal
    //   3 = Battery BG + UTIL capped to own nominal
    int bg_cap_mode;

    // NORMAL urgency QoS resolution:
    //   0 = thread_qos only
    //   1 = thread_qos, fallback to task_qos when thread_qos == UNSPECIFIED (0)
    //   2 = Apple XCPM max(rank[thread_qos], rank[task_qos])
    int use_task_qos;

    // v22.5.0 / v22.6.0: Optional Battery Zen 4 V/f efficiency ceilings (0 = uncapped highest;
    // >0 = Battery max_perf ceiling clamped to [nominal, highest], e.g. FG=168 (~4.3 GHz),
    // NORM=145 (3.8 GHz nominal)). On Battery, FG ALWAYS uses min_perf=lowest(16) so cores
    // left at FG under idle_epp_dc=-1 drop immediately to 400 MHz when idle even when uncapped.
    // AC and REAL_TIME are NEVER capped.
    int dc_max_perf_fg;
    int dc_max_perf_norm;

    // v22.7.0: Optional Virtual E-Core Battery BG/UTIL max_perf ceiling (0 = use standard
    // nominal/bg_cap_mode; >0 = clamped to [lnl, nominal], e.g. 96..112 ~2.5-2.9 GHz low-voltage
    // Zen 4 efficiency envelope). Applied ONLY on Battery, ONLY on designated Virtual E-Cores,
    // and ONLY for BG/UTIL tiers (AC, RT, FG, and NORM are NEVER capped by ecore_max_perf).
    int ecore_max_perf;
} NinpiaClpcProfile;

typedef struct NinpiaClpcDecision {
    bool should_write;
    uint64_t req_msr;
    uint8_t max_perf;
    uint8_t min_perf;
    uint8_t epp;
    NinpiaClpcTier tier;
} NinpiaClpcDecision;

// v22.6.0 White-Mac Race-to-Idle default profile:
//   - AC      : RT=0, FG=32, NORM=96, UTIL=176, BG=224, idle=-1 (uncapped)
//   - Battery : RT=16, FG=48 (uncapped, min=lowest), NORM=128 (uncapped, min=lowest),
//               UTIL=176, BG=192 (nominal-capped, avoids 2.1 GHz iconservices/QuickLook crawl),
//               idle=-1 (0-WRMSR idle invariant)
#define NINPIA_CLPC_DEFAULT_PROFILE_INIT \
    { 0, 32, 96, 176, 224, 16, 48, 128, 176, 192, -1, -1, 1, 2, 0, 0, 0 }

static inline NinpiaClpcProfile ninpia_clpc_default_profile(void) {
    const NinpiaClpcProfile p = NINPIA_CLPC_DEFAULT_PROFILE_INIT;
    return p;
}

static inline NinpiaClpcCaps ninpia_clpc_parse_cap1(uint64_t cap1) {
    NinpiaClpcCaps c;
    c.lowest  = (uint8_t)(cap1 & 0xFFu);
    c.lnl     = (uint8_t)((cap1 >> 8) & 0xFFu);
    c.nominal = (uint8_t)((cap1 >> 16) & 0xFFu);
    c.highest = (uint8_t)((cap1 >> 24) & 0xFFu);
    return c;
}

static inline bool ninpia_clpc_caps_valid(const NinpiaClpcCaps *c) {
    if (!c)
        return false;
    if (c->lowest == 0u || c->highest == 0u)
        return false;
    if (c->lowest > c->highest)
        return false;
    if (c->lnl > c->highest)
        return false;
    if (c->nominal > c->highest)
        return false;
    return true;
}

static inline uint8_t ninpia_clpc_clamp_u8(int v, uint8_t lo, uint8_t hi) {
    if (v < (int)lo)
        return lo;
    if (v > (int)hi)
        return hi;
    return (uint8_t)v;
}

static inline NinpiaClpcTier ninpia_clpc_classify(int urgency, uint64_t arg1, uint64_t arg2, int use_task_qos) {
    switch (urgency) {
    case NINPIA_URG_NONE:
        return NINPIA_CLPC_TIER_IDLE;
    case NINPIA_URG_REAL_TIME:
        return NINPIA_CLPC_TIER_RT;
    case NINPIA_URG_BACKGROUND:
    case NINPIA_URG_LOWPRI:
        return NINPIA_CLPC_TIER_BG;
    case NINPIA_URG_NORMAL: {
        // arg1 = thread throughput/latency tier (0=unspec, 1=TIER_0 fastest .. 6=TIER_5 slowest)
        // arg2 = task   throughput/latency tier (0=unspec, 1=TIER_0 fg app .. 6=TIER_5 bg clamp)
        const uint8_t tq = (uint8_t)(arg1 & 7u);
        const uint8_t pq = (uint8_t)(arg2 & 7u);
        if (use_task_qos == 2) {
            // Exact Tahoe 25G342 _xcpm_urgency clamp table @ 0xffffff8000c7f460: [5,0,6,7,8,9,10,0]
            // Larger rank = stronger power-saving clamp.
            static const uint8_t kXcpmRank[8] = { 5u, 0u, 6u, 7u, 8u, 9u, 10u, 5u };
            const uint8_t rt = kXcpmRank[tq];
            const uint8_t rp = kXcpmRank[pq];
            const uint8_t eff = (rp > rt) ? rp : rt;
            if (eff == 0u)
                return NINPIA_CLPC_TIER_FG;
            if (eff <= 6u)
                return NINPIA_CLPC_TIER_NORM;
            if (eff <= 8u)
                return NINPIA_CLPC_TIER_UTIL;
            return NINPIA_CLPC_TIER_BG;
        }
        // Explicit low-tier background/maintenance always stays throttled
        if (tq == NINPIA_QOS_TIER_4 || tq == NINPIA_QOS_TIER_5 ||
            (use_task_qos == 1 && (pq == NINPIA_QOS_TIER_4 || pq == NINPIA_QOS_TIER_5)))
            return NINPIA_CLPC_TIER_BG;
        // Utility tiers (TIER_2 / TIER_3)
        if (tq == NINPIA_QOS_TIER_2 || tq == NINPIA_QOS_TIER_3 ||
            (use_task_qos == 1 && (pq == NINPIA_QOS_TIER_2 || pq == NINPIA_QOS_TIER_3)))
            return NINPIA_CLPC_TIER_UTIL;
        // Foreground TIER_0 thread, or TIER_1/UNSPEC thread inside a TIER_0 foreground app task
        if (tq == NINPIA_QOS_TIER_0 || (use_task_qos == 1 && pq == NINPIA_QOS_TIER_0))
            return NINPIA_CLPC_TIER_FG;
        return NINPIA_CLPC_TIER_NORM;
    }
    default:
        return NINPIA_CLPC_TIER_NORM;
    }
}

static inline uint64_t ninpia_clpc_pack_req(uint8_t max_perf, uint8_t min_perf, uint8_t epp) {
    // desired_perf (bits 23:16) = 0 -> AMD CPPC active/autonomous hardware mode
    return (uint64_t)max_perf |
           ((uint64_t)min_perf << 8) |
           ((uint64_t)epp << 24);
}

// v22.2.1 / v22.9.0: Neutral BIOS-safe CPPC request applied once across all cores before Deep
// Idle (S0i3) entry so no core enters sleep or runs early wake (onActive/onWake/NinpiaKMD/
// WindowServer LockScreen) pinned at sluggish EPP=192..248 while gIdleSleepHold suspends CLPC
// WRMSRs. Using EPP=64 (AC) / 96 (Battery) keeps post-wake bring-up & typing responsive while
// preserving the zero-WRMSR sleep/early-wake safety boundary.
static inline bool ninpia_clpc_sleep_neutral_req(const NinpiaClpcCaps *caps,
                                              bool is_ac,
                                              uint64_t *req_out) {
    if (!ninpia_clpc_caps_valid(caps) || !req_out)
        return false;
    const uint8_t lowest  = caps->lowest;
    const uint8_t highest = caps->highest;
    const uint8_t lnl     = (caps->lnl >= lowest && caps->lnl <= highest) ? caps->lnl : lowest;
    const uint8_t epp     = is_ac ? 64u : 96u;
    *req_out = ninpia_clpc_pack_req(highest, lnl, epp);
    return true;
}

// v22.9.0: Exact AMD Phoenix DSDT RSMU ALIB profile command order (ADP1._PSR / EC0._REG -> LITS):
// Always switch power source (0x11 AC / 0x12 DC) and P3T peak limit (0x20) FIRST before writing
// STAPM (0x14), Slow PPT (0x16), Fast PPT (0x15), time constants (0x18/0x17), and Tctl (0x19),
// so Battery->AC hot-plug never writes 54W limits while SMU is still latched in DC mode.
typedef struct NinpiaRsmuCmd {
    uint32_t msg;
    uint32_t arg;
} NinpiaRsmuCmd;

static inline uint32_t ninpia_rsmu_build_profile_seq(bool is_ac,
                                                     uint32_t pwr_mw,
                                                     uint32_t p3t_mw,
                                                     NinpiaRsmuCmd out[8]) {
    if (!out)
        return 0u;
    const uint32_t src_msg = is_ac ? 0x11u : 0x12u;
    out[0].msg = src_msg; out[0].arg = 0u;      // 0x11 AC / 0x12 DC power source FIRST
    out[1].msg = 0x20u;   out[1].arg = p3t_mw;  // P3T peak platform power limit (mW)
    out[2].msg = 0x14u;   out[2].arg = pwr_mw;  // STAPM limit (mW)
    out[3].msg = 0x16u;   out[3].arg = pwr_mw;  // Slow PPT limit (mW)
    out[4].msg = 0x15u;   out[4].arg = pwr_mw;  // Fast PPT limit (mW)
    out[5].msg = 0x18u;   out[5].arg = 50u;     // STAPM time constant (s)
    out[6].msg = 0x17u;   out[6].arg = 5u;      // Slow PPT time constant (s)
    out[7].msg = 0x19u;   out[7].arg = 100u;    // Tctl temp limit (C)
    return 8u;
}

static inline NinpiaClpcDecision ninpia_clpc_decide_ex(const NinpiaClpcCaps *caps,
                                                 const NinpiaClpcProfile *prof,
                                                 bool is_ac,
                                                 bool is_ecore,
                                                 int urgency,
                                                 uint64_t arg1,
                                                 uint64_t arg2) {
    NinpiaClpcDecision d;
    d.should_write = false;
    d.req_msr      = 0u;
    d.max_perf     = 0u;
    d.min_perf     = 0u;
    d.epp          = 0u;
    d.tier         = ninpia_clpc_classify(urgency, arg1, arg2, prof ? prof->use_task_qos : 1);

    if (!ninpia_clpc_caps_valid(caps) || !prof)
        return d;

    const uint8_t lowest  = caps->lowest;
    const uint8_t highest = caps->highest;
    const uint8_t lnl     = (caps->lnl >= lowest && caps->lnl <= highest) ? caps->lnl : lowest;
    const uint8_t nominal = (caps->nominal >= lowest && caps->nominal <= highest) ? caps->nominal : highest;

    int raw_epp = 128;
    uint8_t max_p = highest;
    uint8_t min_p = lnl;

    switch (d.tier) {
    case NINPIA_CLPC_TIER_IDLE: {
        const int ie = is_ac ? prof->idle_epp_ac : prof->idle_epp_dc;
        if (ie < 0)
            return d; // skip WRMSR on idle
        raw_epp = ie;
        max_p   = highest;
        min_p   = lowest;
        break;
    }
    case NINPIA_CLPC_TIER_RT:
        raw_epp = is_ac ? prof->epp_rt_ac : prof->epp_rt_dc;
        max_p   = highest;
        min_p   = lnl;
        break;
    case NINPIA_CLPC_TIER_FG:
        raw_epp = is_ac ? prof->epp_fg_ac : prof->epp_fg_dc;
        /* Allow Battery V/f sweet-spot ceilings down to lnl (not forced up to nominal 3.8 GHz),
         * while AC and RT always remain uncapped. */
        max_p   = (!is_ac && prof->dc_max_perf_fg > 0)
                      ? ninpia_clpc_clamp_u8(prof->dc_max_perf_fg, lnl, highest)
                      : highest;
        // v22.6.0: Battery FG ALWAYS uses min_perf=lowest (400 MHz) so cores left at FG under
        // idle_epp_dc=-1 (0-WRMSR idle invariant) drop cleanly to 400 MHz & CC6 between bursts.
        min_p   = is_ac ? lnl : lowest;
        break;
    case NINPIA_CLPC_TIER_NORM:
        raw_epp = is_ac ? prof->epp_norm_ac : prof->epp_norm_dc;
        max_p   = (!is_ac && prof->dc_max_perf_norm > 0)
                      ? ninpia_clpc_clamp_u8(prof->dc_max_perf_norm, lnl, highest)
                      : highest;
        min_p   = is_ac ? lnl : lowest;
        break;
    case NINPIA_CLPC_TIER_UTIL:
        raw_epp = is_ac ? prof->epp_util_ac : prof->epp_util_dc;
        if (!is_ac && is_ecore && prof->ecore_max_perf > 0)
            max_p = ninpia_clpc_clamp_u8(prof->ecore_max_perf, lnl, nominal);
        else
            max_p = (!is_ac && prof->bg_cap_mode >= 3) ? nominal : highest;
        min_p   = lowest;
        break;
    case NINPIA_CLPC_TIER_BG:
    default:
        raw_epp = is_ac ? prof->epp_bg_ac : prof->epp_bg_dc;
        if (!is_ac && is_ecore && prof->ecore_max_perf > 0)
            max_p = ninpia_clpc_clamp_u8(prof->ecore_max_perf, lnl, nominal);
        else if ((!is_ac && prof->bg_cap_mode >= 1) || (is_ac && prof->bg_cap_mode == 2))
            max_p = nominal;
        else
            max_p = highest;
        min_p = lowest;
        break;
    }

    // Hard hardware safety clamps: lowest <= min_p <= max_p <= highest
    if (max_p > highest) max_p = highest;
    if (max_p < lowest)  max_p = lowest;
    if (min_p < lowest)  min_p = lowest;
    if (min_p > max_p)   min_p = max_p;

    d.should_write = true;
    d.max_perf     = max_p;
    d.min_perf     = min_p;
    d.epp          = ninpia_clpc_clamp_u8(raw_epp, 0u, 255u);
    d.req_msr      = ninpia_clpc_pack_req(d.max_perf, d.min_perf, d.epp);
    return d;
}

static inline NinpiaClpcDecision ninpia_clpc_decide(const NinpiaClpcCaps *caps,
                                              const NinpiaClpcProfile *prof,
                                              bool is_ac,
                                              int urgency,
                                              uint64_t arg1,
                                              uint64_t arg2) {
    return ninpia_clpc_decide_ex(caps, prof, is_ac, false, urgency, arg1, arg2);
}

// Per-CPU RT C-state guard for amdPmMachineIdle (prevents 120Hz WindowServer / CoreAudio
// CC6 exit-latency micro-stutter on Battery without hurting 3.7W long-idle residency).
//   rt_cstate_mode == 0: disabled
//   rt_cstate_mode == 1: if THIS core's last non-idle tier was RT and recent idle < 2000 us -> cap C3 to C2
//   rt_cstate_mode == 2: if THIS core's last non-idle tier was RT and recent idle < 2000 us -> force C1 HLT
//   rt_cstate_mode == 3: if global active_rt_threads != 0 -> cap C3 to C2
static inline bool ninpia_clpc_idle_rt_guard(int rt_cstate_mode,
                                          uint8_t last_run_tier,
                                          uint32_t last_idle_us,
                                          int rt_active_global,
                                          bool *force_c1_out) {
    if (force_c1_out)
        *force_c1_out = false;
    if (rt_cstate_mode <= 0)
        return false;
    if (rt_cstate_mode == 1)
        return (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_RT) && (last_idle_us < 2000u);
    if (rt_cstate_mode == 2) {
        if ((last_run_tier == (uint8_t)NINPIA_CLPC_TIER_RT) && (last_idle_us < 2000u)) {
            if (force_c1_out)
                *force_c1_out = true;
            return true;
        }
        return false;
    }
    if (rt_cstate_mode == 3)
        return (rt_active_global != 0);
    return false;
}

// v22.3.0: Asymmetric CPPC WRMSR down-rate-limit / hysteresis (Apple XCPM & AMD SMU 1ms epoch).
// Up-boosts (lower EPP or higher max_perf) ALWAYS write immediately (0 us latency), while
// down-drops (higher EPP and <= max_perf) are coalesced within `hold_tsc` (default 1500 us)
// so sub-millisecond FG <-> NORM <-> FG lock/IPC bounces avoid serializing WRMSRs & SMU FIFO churn.
typedef enum NinpiaClpcWriteAction {
    NINPIA_CLPC_WRITE_SKIP_SAME = 0,
    NINPIA_CLPC_WRITE_SKIP_HYST = 1,
    NINPIA_CLPC_WRITE_NOW       = 2
} NinpiaClpcWriteAction;

// v22.10.0: Asymmetric CPPC WRMSR hysteresis with zero-latency RT/FG guarantee + background
// up-bounce anti-thrash coalescing (stops 1k-4k WRMSR/s SMU CPPC mailbox storms from BG<->NORM
// daemon churn on Battery while keeping RT & FG up-boosts strictly 0 us instant!).
static inline NinpiaClpcWriteAction ninpia_clpc_should_write_msr_v2(uint64_t cur_req,
                                                                    uint64_t new_req,
                                                                    NinpiaClpcTier new_tier,
                                                                    uint64_t now_tsc,
                                                                    uint64_t last_wr_tsc,
                                                                    uint64_t down_hold_tsc,
                                                                    uint64_t bg_up_hold_tsc) {
    if (new_req == cur_req)
        return NINPIA_CLPC_WRITE_SKIP_SAME;
    if (cur_req == ~0ull || last_wr_tsc == 0ull || now_tsc < last_wr_tsc)
        return NINPIA_CLPC_WRITE_NOW;
    const uint8_t cur_max = (uint8_t)(cur_req & 0xFFu);
    const uint8_t cur_epp = (uint8_t)((cur_req >> 24) & 0xFFu);
    const uint8_t new_max = (uint8_t)(new_req & 0xFFu);
    const uint8_t new_epp = (uint8_t)((new_req >> 24) & 0xFFu);
    const bool is_up = (new_epp < cur_epp || new_max > cur_max);
    if (is_up) {
        // RT and FG up-boosts ALWAYS bypass hysteresis (strictly 0 us latency!)
        if (new_tier == NINPIA_CLPC_TIER_RT || new_tier == NINPIA_CLPC_TIER_FG || bg_up_hold_tsc == 0ull)
            return NINPIA_CLPC_WRITE_NOW;
        if ((now_tsc - last_wr_tsc) >= bg_up_hold_tsc)
            return NINPIA_CLPC_WRITE_NOW;
        return NINPIA_CLPC_WRITE_SKIP_HYST;
    }
    if (down_hold_tsc == 0ull || (now_tsc - last_wr_tsc) >= down_hold_tsc)
        return NINPIA_CLPC_WRITE_NOW;
    return NINPIA_CLPC_WRITE_SKIP_HYST;
}

static inline NinpiaClpcWriteAction ninpia_clpc_should_write_msr(uint64_t cur_req,
                                                           uint64_t new_req,
                                                           uint64_t now_tsc,
                                                           uint64_t last_wr_tsc,
                                                           uint64_t hold_tsc) {
    return ninpia_clpc_should_write_msr_v2(
        cur_req, new_req, NINPIA_CLPC_TIER_FG, now_tsc, last_wr_tsc, hold_tsc, 0ull);
}

// Preferred-core & SMT-free CPU selection for XNU _machine_choose_processor (pmDispatch + 0xB8).
// Exploits per-core CPPC preferred-core variance (e.g. R7 7840HS highest 196..232 across 8 cores)
// while avoiding SMT sibling collision, preserving L2 cache warmth within `margin`, (v22.3.0)
// packing Battery light wakeups onto shallow-idle (non-CC6) clean cores, and (v22.4.0) packing
// Battery BG/UTIL wakeups onto an already-awake non-RT/non-FG physical core's SMT sibling when
// all clean idle cores are in deep CC6 (EAS-style core-wake avoidance).
typedef struct NinpiaClpcCpuView {
    uint8_t highest;
    uint8_t online;
    uint8_t idle;
    uint8_t in_c3;
    uint8_t cur_tier; // v22.4.0: NinpiaClpcTier currently running on this CPU
} NinpiaClpcCpuView;

typedef enum NinpiaClpcChooseReason {
    NINPIA_CHOOSE_FALLBACK       = 0,
    NINPIA_CHOOSE_WARM_PREFERRED = 1,
    NINPIA_CHOOSE_GOLDEN_IDLE    = 2,
    NINPIA_CHOOSE_SMT_SPILL      = 3,
    NINPIA_CHOOSE_CC6_PACK       = 4,
    NINPIA_CHOOSE_BG_SMT_PACK    = 5,
    NINPIA_CHOOSE_ECORE_PACK     = 6
} NinpiaClpcChooseReason;

typedef struct NinpiaClpcChooseResult {
    int cpu;
    uint8_t reason;
} NinpiaClpcChooseResult;

static inline bool ninpia_clpc_sibling_is_idle(int cpu, int lo, int hi, const NinpiaClpcCpuView *cpus) {
    const int sib = cpu ^ 1;
    if (sib < lo || sib > hi)
        return true;
    if (!cpus[sib].online)
        return true;
    return cpus[sib].idle != 0u;
}

static inline bool ninpia_clpc_core_is_shallow_idle(int cpu, int lo, int hi, const NinpiaClpcCpuView *cpus) {
    if (cpus[cpu].in_c3 != 0u)
        return false;
    const int sib = cpu ^ 1;
    if (sib >= lo && sib <= hi && cpus[sib].online && cpus[sib].in_c3 != 0u)
        return false;
    return true;
}

static inline bool ninpia_clpc_tier_is_bg_like(uint8_t tier) {
    return tier == (uint8_t)NINPIA_CLPC_TIER_BG || tier == (uint8_t)NINPIA_CLPC_TIER_UTIL;
}

static inline bool ninpia_clpc_tier_is_fg_or_rt(uint8_t tier) {
    return tier == (uint8_t)NINPIA_CLPC_TIER_RT || tier == (uint8_t)NINPIA_CLPC_TIER_FG;
}

// v22.7.0: Compute logical-CPU bitmask for the Software-Defined Virtual E-Core Cluster
// (7P+1E / 6P+2E on 8-core Ryzen 7 7840HS) by selecting the `ecore_cnt` physical cores
// (even/odd SMT pairs) with the LOWEST CPPC `highest` silicon rank (tie-break: higher
// physical core ID so Core 5 [10,11 hi=196] is E0 and Core 0 [0,1 hi=202] is E1).
// Never designates more than half of the valid physical cores as E-Cores.
static inline uint32_t ninpia_clpc_compute_ecore_mask(const uint8_t *highest_per_cpu,
                                                   int max_cpus,
                                                   int ecore_cnt) {
    if (!highest_per_cpu || max_cpus < 2 || ecore_cnt <= 0)
        return 0u;
    if (max_cpus > 32)
        max_cpus = 32;
    const int nphys = max_cpus / 2;
    uint8_t phys_hi[16];
    int valid_phys = 0;
    for (int p = 0; p < nphys; p++) {
        const uint8_t h0 = highest_per_cpu[p * 2];
        const uint8_t h1 = highest_per_cpu[p * 2 + 1];
        const uint8_t h = (h0 > 0u) ? h0 : h1;
        phys_hi[p] = h;
        if (h > 0u)
            valid_phys++;
    }
    if (valid_phys < 2)
        return 0u;
    int want = ecore_cnt;
    if (want > valid_phys / 2)
        want = valid_phys / 2;
    uint32_t mask = 0u;
    uint16_t picked = 0u;
    for (int k = 0; k < want; k++) {
        int best_p = -1;
        uint8_t best_h = 255u;
        for (int p = 0; p < nphys; p++) {
            if (phys_hi[p] == 0u || (picked & (1u << p)) != 0u)
                continue;
            if (best_p < 0 || phys_hi[p] < best_h ||
                (phys_hi[p] == best_h && p > best_p)) {
                best_p = p;
                best_h = phys_hi[p];
            }
        }
        if (best_p < 0)
            break;
        picked |= (uint16_t)(1u << best_p);
        mask |= (1u << (best_p * 2)) | (1u << (best_p * 2 + 1));
    }
    return mask;
}

static inline bool ninpia_clpc_is_ecore(int cpu, uint32_t ecore_mask) {
    return (cpu >= 0 && cpu < 32) && ((ecore_mask & (1u << cpu)) != 0u);
}

// v22.4.0: True when `cpu` is an idle SMT sibling on an already-awake physical core whose active
// sibling is NOT running latency-sensitive RT or FG work (so co-scheduling a BG/UTIL thread
// avoids waking a deep-CC6 core without introducing UI/audio jitter).
static inline bool ninpia_clpc_sibling_allows_bg_pack(int cpu, int lo, int hi, const NinpiaClpcCpuView *cpus) {
    if (cpus[cpu].in_c3 != 0u)
        return false;
    const int sib = cpu ^ 1;
    if (sib < lo || sib > hi)
        return false;
    if (!cpus[sib].online || cpus[sib].idle != 0u || cpus[sib].in_c3 != 0u)
        return false;
    const uint8_t st = cpus[sib].cur_tier;
    if (st == (uint8_t)NINPIA_CLPC_TIER_RT || st == (uint8_t)NINPIA_CLPC_TIER_FG)
        return false;
    return true;
}

static inline NinpiaClpcChooseResult ninpia_clpc_choose_cpu_v3(int start_cpu,
                                                         int end_cpu,
                                                         int preferred_cpu,
                                                         int margin,
                                                         bool pack_cc6,
                                                         bool pack_bg_smt,
                                                         uint8_t pref_last_tier,
                                                         uint32_t ecore_mask,
                                                         const NinpiaClpcCpuView *cpus,
                                                         int max_cpus) {
    NinpiaClpcChooseResult r;
    r.cpu = -1;
    r.reason = (uint8_t)NINPIA_CHOOSE_FALLBACK;
    if (!cpus || max_cpus <= 0)
        return r;

    const int lo = (start_cpu < 0) ? 0 : start_cpu;
    const int hi = (end_cpu >= max_cpus) ? (max_cpus - 1) : end_cpu;
    if (lo > hi)
        return r;
    if (margin < 0)
        margin = 0;

    // v22.7.0 Software-Defined Virtual E-Core Cluster (Battery BG/UTIL strict caging):
    // Route Battery BG/UTIL wakeups into the lowest-ranked 1-2 physical cores (e.g. Core 5
    // [10,11] / Core 0 [0,1]) so Golden P-Cores stay completely untouched in deep CC6.
    // Priority inside ecore_mask:
    //   1. Clean shallow-idle E-Core (0 CC6 wake, 0 SMT collision)
    //   2. Awake non-RT/FG E-Core SMT sibling (0 CC6 wake)
    //   3. Clean deep-CC6 E-Core (wakes only an E-Core, keeps all P-Cores in CC6)
    //   4. Any idle E-Core SMT sibling whose active sibling is NOT RT/FG
    //   5. Spill cleanly to standard v2 P-Core selection ONLY if all E-Cores are busy.
    if (ecore_mask != 0u && ninpia_clpc_tier_is_bg_like(pref_last_tier)) {
        int e_shallow = -1; uint8_t e_shallow_hi = 255u;
        int e_smt     = -1; uint8_t e_smt_hi     = 255u;
        int e_cc6     = -1; uint8_t e_cc6_hi     = 255u;
        for (int c = lo; c <= hi; c++) {
            if (!ninpia_clpc_is_ecore(c, ecore_mask))
                continue;
            if (!cpus[c].online || !cpus[c].idle || cpus[c].highest == 0u)
                continue;
            const uint8_t h = cpus[c].highest;
            if (ninpia_clpc_sibling_is_idle(c, lo, hi, cpus)) {
                if (ninpia_clpc_core_is_shallow_idle(c, lo, hi, cpus)) {
                    if (e_shallow < 0 || c == preferred_cpu ||
                        (e_shallow != preferred_cpu &&
                         (h < e_shallow_hi || (h == e_shallow_hi && ((c & 1) == 0) && ((e_shallow & 1) != 0))))) {
                        e_shallow = c;
                        e_shallow_hi = h;
                    }
                } else {
                    if (e_cc6 < 0 || c == preferred_cpu ||
                        (e_cc6 != preferred_cpu &&
                         (h < e_cc6_hi || (h == e_cc6_hi && ((c & 1) == 0) && ((e_cc6 & 1) != 0))))) {
                        e_cc6 = c;
                        e_cc6_hi = h;
                    }
                }
            } else {
                const int sib = c ^ 1;
                const bool sib_rt_fg = (sib >= lo && sib <= hi && cpus[sib].online &&
                                        ninpia_clpc_tier_is_fg_or_rt(cpus[sib].cur_tier));
                if (!sib_rt_fg) {
                    if (e_smt < 0 || c == preferred_cpu ||
                        (e_smt != preferred_cpu && h < e_smt_hi)) {
                        e_smt = c;
                        e_smt_hi = h;
                    }
                }
            }
        }
        if (e_shallow >= 0) {
            r.cpu = e_shallow;
            r.reason = (uint8_t)NINPIA_CHOOSE_ECORE_PACK;
            return r;
        }
        if (e_smt >= 0 && pack_bg_smt) {
            r.cpu = e_smt;
            r.reason = (uint8_t)NINPIA_CHOOSE_ECORE_PACK;
            return r;
        }
        if (e_cc6 >= 0) {
            r.cpu = e_cc6;
            r.reason = (uint8_t)NINPIA_CHOOSE_ECORE_PACK;
            return r;
        }
        if (e_smt >= 0) {
            r.cpu = e_smt;
            r.reason = (uint8_t)NINPIA_CHOOSE_ECORE_PACK;
            return r;
        }
    }

    // v22.7.0 P-Core fast-path for RT/FG: when Virtual E-Cores are active, keep RT/FG on
    // clean P-Cores first so foreground UI/audio never contends with caged background work.
    const bool prefer_pcore = (ecore_mask != 0u) && ninpia_clpc_tier_is_fg_or_rt(pref_last_tier);

    int best_clean_cpu = -1;
    uint8_t best_clean_hi = 0u;
    int best_shallow_cpu = -1;
    uint8_t best_shallow_hi = 0u;
    int best_smt_cpu = -1;
    uint8_t best_smt_hi = 0u;
    int best_bg_smt_cpu = -1;
    uint8_t best_bg_smt_hi = 255u;

    int best_p_clean_cpu = -1;
    uint8_t best_p_clean_hi = 0u;
    int best_p_shallow_cpu = -1;
    uint8_t best_p_shallow_hi = 0u;

    const bool allow_bg_smt = pack_bg_smt && ninpia_clpc_tier_is_bg_like(pref_last_tier);

    for (int c = lo; c <= hi; c++) {
        if (!cpus[c].online || !cpus[c].idle || cpus[c].highest == 0u)
            continue;
        const uint8_t h = cpus[c].highest;
        const bool is_p = !ninpia_clpc_is_ecore(c, ecore_mask);
        if (ninpia_clpc_sibling_is_idle(c, lo, hi, cpus)) {
            if (best_clean_cpu < 0 || h > best_clean_hi ||
                (h == best_clean_hi && ((c & 1) == 0) && ((best_clean_cpu & 1) != 0)) ||
                (h == best_clean_hi && ((c & 1) == (best_clean_cpu & 1)) && c == preferred_cpu)) {
                best_clean_cpu = c;
                best_clean_hi  = h;
            }
            if (prefer_pcore && is_p) {
                if (best_p_clean_cpu < 0 || h > best_p_clean_hi ||
                    (h == best_p_clean_hi && ((c & 1) == 0) && ((best_p_clean_cpu & 1) != 0)) ||
                    (h == best_p_clean_hi && ((c & 1) == (best_p_clean_cpu & 1)) && c == preferred_cpu)) {
                    best_p_clean_cpu = c;
                    best_p_clean_hi  = h;
                }
            }
            if (pack_cc6 && ninpia_clpc_core_is_shallow_idle(c, lo, hi, cpus)) {
                if (best_shallow_cpu < 0 || h > best_shallow_hi ||
                    (h == best_shallow_hi && ((c & 1) == 0) && ((best_shallow_cpu & 1) != 0)) ||
                    (h == best_shallow_hi && ((c & 1) == (best_shallow_cpu & 1)) && c == preferred_cpu)) {
                    best_shallow_cpu = c;
                    best_shallow_hi  = h;
                }
                if (prefer_pcore && is_p) {
                    if (best_p_shallow_cpu < 0 || h > best_p_shallow_hi ||
                        (h == best_p_shallow_hi && ((c & 1) == 0) && ((best_p_shallow_cpu & 1) != 0)) ||
                        (h == best_p_shallow_hi && ((c & 1) == (best_p_shallow_cpu & 1)) && c == preferred_cpu)) {
                        best_p_shallow_cpu = c;
                        best_p_shallow_hi  = h;
                    }
                }
            }
        } else {
            if (best_smt_cpu < 0 || h > best_smt_hi ||
                (h == best_smt_hi && c == preferred_cpu)) {
                best_smt_cpu = c;
                best_smt_hi  = h;
            }
            if (allow_bg_smt && ninpia_clpc_sibling_allows_bg_pack(c, lo, hi, cpus)) {
                if (best_bg_smt_cpu < 0 || c == preferred_cpu ||
                    (best_bg_smt_cpu != preferred_cpu && h < best_bg_smt_hi)) {
                    best_bg_smt_cpu = c;
                    best_bg_smt_hi  = h;
                }
            }
        }
    }

    // For RT/FG when Virtual E-Cores are active, steer onto P-Core candidates if any P-Core is clean.
    if (prefer_pcore && best_p_clean_cpu >= 0) {
        best_clean_cpu = best_p_clean_cpu;
        best_clean_hi  = best_p_clean_hi;
        if (best_p_shallow_cpu >= 0) {
            best_shallow_cpu = best_p_shallow_cpu;
            best_shallow_hi  = best_p_shallow_hi;
        } else {
            best_shallow_cpu = -1;
            best_shallow_hi  = 0u;
        }
    }

    const bool pref_valid = (preferred_cpu >= lo && preferred_cpu <= hi &&
                             cpus[preferred_cpu].online && cpus[preferred_cpu].idle &&
                             cpus[preferred_cpu].highest > 0u &&
                             (!prefer_pcore || best_p_clean_cpu < 0 || !ninpia_clpc_is_ecore(preferred_cpu, ecore_mask)));

    if (pack_cc6 && best_shallow_cpu >= 0) {
        if (pref_valid && ninpia_clpc_sibling_is_idle(preferred_cpu, lo, hi, cpus) &&
            ninpia_clpc_core_is_shallow_idle(preferred_cpu, lo, hi, cpus) &&
            ((int)cpus[preferred_cpu].highest + margin >= (int)best_shallow_hi)) {
            r.cpu = preferred_cpu;
            r.reason = (uint8_t)NINPIA_CHOOSE_WARM_PREFERRED;
            return r;
        }
        const bool saved_cc6 =
            (best_clean_cpu >= 0 && !ninpia_clpc_core_is_shallow_idle(best_clean_cpu, lo, hi, cpus)) ||
            (pref_valid && !ninpia_clpc_core_is_shallow_idle(preferred_cpu, lo, hi, cpus));
        r.cpu = best_shallow_cpu;
        r.reason = (uint8_t)(saved_cc6 ? NINPIA_CHOOSE_CC6_PACK : NINPIA_CHOOSE_GOLDEN_IDLE);
        return r;
    }

    // v22.4.0: When every remaining clean idle core is in deep CC6 and we are waking a Battery
    // BG/UTIL thread, pack it onto an already-awake non-RT/non-FG core's SMT sibling instead
    // of waking a sleeping CC6 physical core.
    if (allow_bg_smt && best_bg_smt_cpu >= 0 && best_shallow_cpu < 0 &&
        best_clean_cpu >= 0 && !ninpia_clpc_core_is_shallow_idle(best_clean_cpu, lo, hi, cpus)) {
        r.cpu = best_bg_smt_cpu;
        r.reason = (uint8_t)NINPIA_CHOOSE_BG_SMT_PACK;
        return r;
    }

    if (best_clean_cpu >= 0) {
        if (pref_valid && ninpia_clpc_sibling_is_idle(preferred_cpu, lo, hi, cpus) &&
            ((int)cpus[preferred_cpu].highest + margin >= (int)best_clean_hi)) {
            r.cpu = preferred_cpu;
            r.reason = (uint8_t)NINPIA_CHOOSE_WARM_PREFERRED;
            return r;
        }
        r.cpu = best_clean_cpu;
        r.reason = (uint8_t)NINPIA_CHOOSE_GOLDEN_IDLE;
        return r;
    }

    if (best_smt_cpu >= 0) {
        if (pref_valid && ((int)cpus[preferred_cpu].highest + margin >= (int)best_smt_hi)) {
            r.cpu = preferred_cpu;
            r.reason = (uint8_t)NINPIA_CHOOSE_WARM_PREFERRED;
            return r;
        }
        r.cpu = best_smt_cpu;
        r.reason = (uint8_t)NINPIA_CHOOSE_SMT_SPILL;
        return r;
    }

    return r;
}

static inline NinpiaClpcChooseResult ninpia_clpc_choose_cpu_v2(int start_cpu,
                                                         int end_cpu,
                                                         int preferred_cpu,
                                                         int margin,
                                                         bool pack_cc6,
                                                         bool pack_bg_smt,
                                                         uint8_t pref_last_tier,
                                                         const NinpiaClpcCpuView *cpus,
                                                         int max_cpus) {
    return ninpia_clpc_choose_cpu_v3(start_cpu, end_cpu, preferred_cpu, margin,
                                  pack_cc6, pack_bg_smt, pref_last_tier, 0u,
                                  cpus, max_cpus);
}

static inline NinpiaClpcChooseResult ninpia_clpc_choose_cpu_ex(int start_cpu,
                                                         int end_cpu,
                                                         int preferred_cpu,
                                                         int margin,
                                                         bool pack_cc6,
                                                         const NinpiaClpcCpuView *cpus,
                                                         int max_cpus) {
    return ninpia_clpc_choose_cpu_v2(start_cpu, end_cpu, preferred_cpu, margin, pack_cc6,
                                  false, (uint8_t)NINPIA_CLPC_TIER_NORM, cpus, max_cpus);
}

static inline NinpiaClpcChooseResult ninpia_clpc_choose_cpu(int start_cpu,
                                                      int end_cpu,
                                                      int preferred_cpu,
                                                      int margin,
                                                      const NinpiaClpcCpuView *cpus,
                                                      int max_cpus) {
    return ninpia_clpc_choose_cpu_ex(start_cpu, end_cpu, preferred_cpu, margin, false, cpus, max_cpus);
}

// v22.2.0 / v22.6.0: Adaptive CC6 entry threshold for Battery desktop idle (amdPmMachineIdle mode=3).
// On Battery during calm non-RT idle streaks, lowers c3_min_us from base (400 us) down
// toward floor (default 160 us, near Zen 4 CC6 break-even) so desktop cores enter deep
// CC6 right after Race-to-Idle bursts complete instead of lingering in shallow C2, while
// keeping AC and Real-Time (WindowServer VSYNC / CoreAudio) 100% guarded at base_min_us.
static inline uint32_t ninpia_clpc_adaptive_c3_min_us(bool adapt_en,
                                                   bool is_ac,
                                                   uint32_t base_min_us,
                                                   uint32_t floor_us,
                                                   uint8_t last_run_tier,
                                                   uint32_t last_idle_us,
                                                   uint32_t busy_burst_us,
                                                   uint8_t quiet_streak) {
    if (base_min_us == 0u)
        base_min_us = 400u;
    if (!adapt_en || is_ac)
        return base_min_us;
    if (floor_us < 120u)
        floor_us = 120u;
    if (floor_us > base_min_us)
        floor_us = base_min_us;
    if (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_RT)
        return base_min_us;

    const bool calm_tier = (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_BG) ||
                           (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_UTIL) ||
                           (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_IDLE) ||
                           (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_NORM && busy_burst_us < 1500u) ||
                           (last_run_tier == (uint8_t)NINPIA_CLPC_TIER_FG && busy_burst_us < 600u);
    if (quiet_streak >= 2u && calm_tier)
        return floor_us;
    // v22.6.0: Once a heavier non-RT burst finishes and the core has stayed genuinely idle for
    // >= 3 consecutive >=140 us sleeps, drop straight to CC6 floor instead of lingering in C2.
    if (quiet_streak >= 3u)
        return floor_us;
    if (quiet_streak >= 1u && last_idle_us >= 220u && calm_tier)
        return (base_min_us + floor_us) >> 1;
    return base_min_us;
}

// v22.2.0: Thermal & sustained-Battery-duty closed-loop adjustment on top of ninpia_clpc_decide().
// Pure lock-free arithmetic (zero MMIO/SMN inside IF=0 scheduler hot path); therm_temp_c is fed
// lazily via sysctl debug.ninpia_s0ix_clpc_therm_c (0 = disabled/unknown). RT tier is NEVER capped.
static inline void ninpia_clpc_thermal_adjust(const NinpiaClpcCaps *caps,
                                           bool is_ac,
                                           int therm_temp_c,
                                           uint32_t busy_burst_us,
                                           NinpiaClpcDecision *dec) {
    if (!dec || !dec->should_write || !ninpia_clpc_caps_valid(caps))
        return;
    if (dec->tier == NINPIA_CLPC_TIER_RT || dec->tier == NINPIA_CLPC_TIER_IDLE)
        return;

    const uint8_t lowest  = caps->lowest;
    const uint8_t highest = caps->highest;
    const uint8_t lnl     = (caps->lnl >= lowest && caps->lnl <= highest) ? caps->lnl : lowest;
    const uint8_t nominal = (caps->nominal >= lowest && caps->nominal <= highest) ? caps->nominal : highest;

    int epp = (int)dec->epp;
    uint8_t max_p = dec->max_perf;
    uint8_t min_p = dec->min_perf;

    if (therm_temp_c >= 75) {
        if (therm_temp_c < 85) {
            if (dec->tier == NINPIA_CLPC_TIER_BG || dec->tier == NINPIA_CLPC_TIER_UTIL) {
                epp += 16;
                if (dec->tier == NINPIA_CLPC_TIER_BG && max_p > nominal)
                    max_p = nominal;
            }
        } else {
            if (dec->tier == NINPIA_CLPC_TIER_BG) {
                epp += 24;
                const uint8_t cap_bg = (therm_temp_c >= 92) ? lnl : nominal;
                if (max_p > cap_bg)
                    max_p = cap_bg;
            } else if (dec->tier == NINPIA_CLPC_TIER_UTIL) {
                epp += 24;
                if (max_p > nominal)
                    max_p = nominal;
            } else if (dec->tier == NINPIA_CLPC_TIER_NORM) {
                // On AC power (54W BIOS TDP, TjMax=100C), Phoenix normally cruises at 85-94C
                // under full multi-core boost; only derate NORM at >=95C on AC while keeping
                // Battery's >=85C thermal guard intact.
                const int norm_hot_c = is_ac ? 95 : 85;
                if (therm_temp_c >= norm_hot_c) {
                    epp += 16;
                    if (max_p > nominal) {
                        const uint32_t over = (uint32_t)(therm_temp_c - (norm_hot_c - 1));
                        const uint32_t drop = over * 12u;
                        const uint32_t span = (uint32_t)(max_p - nominal);
                        max_p = (drop >= span) ? nominal : (uint8_t)(max_p - drop);
                    }
                }
            } else if (dec->tier == NINPIA_CLPC_TIER_FG && therm_temp_c >= (is_ac ? 95 : 90)) {
                epp += 16;
            }
        }
    }

    // v22.8.0: Dual-stage Zen 4 V/f Race-to-Idle -> Sweet-Spot sustained Battery backoff:
    //   - Short interactive bursts (<40 ms NORM / <60 ms FG: taps, typing, icon loads, app launch)
    //     stay 100% unpenalized at snappy Race-to-Idle clocks.
    //   - Sustained Battery CPU burn (Electron animations, JS loops, background rendering) smoothly
    //     steps into the Zen 4 N4 efficiency knee (~2.8 GHz NORM / ~3.1 GHz FG, ~0.82-0.88 V,
    //     cutting core watts by 50-60% vs 4.2 GHz).
    //   - When auto-boost / Sprint explicitly unlocks FG >= 200 (e.g. VCN editing / heavy GPU),
    //     sustained FG stays uncapped so editing/exports run at full burst speed.
    if (!is_ac) {
        const uint8_t span = (nominal > lnl) ? (uint8_t)(nominal - lnl) : 0u;
        if (dec->tier == NINPIA_CLPC_TIER_NORM && busy_burst_us >= 40000u) {
            if (epp < 248) {
                epp += 16;
                if (epp > 248) epp = 248;
            }
            const uint8_t sweet_norm = (uint8_t)(lnl + ((uint32_t)span * 70u) / 100u); /* ~114 on 7840HS */
            if (max_p > sweet_norm && max_p < 200u) {
                max_p = sweet_norm;
            }
        } else if (dec->tier == NINPIA_CLPC_TIER_FG && busy_burst_us >= 60000u && max_p < 200u) {
            if (epp < 192) {
                epp += 24;
                if (epp > 192) epp = 192;
            }
            const uint8_t sweet_fg = (uint8_t)(lnl + ((uint32_t)span * 85u) / 100u); /* ~129 on 7840HS */
            if (max_p > sweet_fg) {
                max_p = sweet_fg;
            }
        }
    }

    // Re-enforce hard hardware safety clamps: lowest <= min_p <= max_p <= highest
    if (max_p > highest) max_p = highest;
    if (max_p < lowest)  max_p = lowest;
    if (min_p < lowest)  min_p = lowest;
    if (min_p > max_p)   min_p = max_p;

    dec->max_perf = max_p;
    dec->min_perf = min_p;
    dec->epp      = ninpia_clpc_clamp_u8(epp, 0u, 255u);
    dec->req_msr  = ninpia_clpc_pack_req(dec->max_perf, dec->min_perf, dec->epp);
}

// Lock-free UI-critical PID fast-path matcher (iconservicesagent, iconservicesd, QuickLook, ThumbnailsAgent).
// Apple launches these services at PRI=4T (BG urgency); matching their PID in 1 cache line (<5 ns at IF=0)
// promotes them to P-Core FG Race-to-Idle without raising idle power (0.0% CPU at idle).
#define NINPIA_UI_FAST_PIDS_MAX 8u

static inline bool ninpia_clpc_is_fast_pid(int pid, const int *pids, uint32_t count) {
    if (pid <= 1 || !pids || count == 0u) return false;
    if (count > NINPIA_UI_FAST_PIDS_MAX) count = NINPIA_UI_FAST_PIDS_MAX;
    for (uint32_t i = 0u; i < count; i++) {
        if (pids[i] == pid) return true;
    }
    return false;
}

static inline uint32_t ninpia_clpc_parse_fast_pids(const char *s, int *out_pids, uint32_t cap) {
    if (!s || !out_pids || cap == 0u) return 0u;
    if (cap > NINPIA_UI_FAST_PIDS_MAX) cap = NINPIA_UI_FAST_PIDS_MAX;
    uint32_t n = 0u;
    const char *p = s;
    while (*p && n < cap) {
        while (*p && (*p < '0' || *p > '9')) p++;
        if (!*p) break;
        uint64_t val = 0u;
        while (*p >= '0' && *p <= '9') {
            val = val * 10u + (uint64_t)(*p - '0');
            if (val > 0x7FFFFFFFull) val = 0x7FFFFFFFull;
            p++;
        }
        if (val > 1u && val < 0x7FFFFFFFull) {
            const int pid = (int)val;
            if (!ninpia_clpc_is_fast_pid(pid, out_pids, n)) {
                out_pids[n++] = pid;
            }
        }
    }
    return n;
}

// Clamshell S0i3 entry-boundary lid-reopen guard:
// Prevents gEcDrain / gGpeClear in amdPmCPUHalt() from swallowing a lid-open event that
// arrived during macOS's 12-15s darkwakelinger -> Entering Sleep commit window and trapping
// the machine in True S0i3 with the clamshell already wide open.
// EC RAM 0x7F bit 0 is 0=closed (0x00/0x80), 1=open (0x01/0x81); 0xFF indicates absent/invalid EC.
static inline bool ninpia_s0ix_is_ec_lid_closed(uint8_t ec_lids_byte) {
    return (ec_lids_byte != 0xFFu) && ((ec_lids_byte & 1u) == 0u);
}

static inline bool ninpia_s0ix_is_ec_lid_open(uint8_t ec_lids_byte) {
    return (ec_lids_byte != 0xFFu) && ((ec_lids_byte & 1u) != 0u);
}

static inline bool ninpia_s0ix_should_abort_halt_for_lid(bool lid_closed_at_sleep,
                                                         uint8_t ec_lids_now) {
    return lid_closed_at_sleep && ninpia_s0ix_is_ec_lid_open(ec_lids_now);
}

// Wake-safety GPE0_EN guard:
// Never allow gpe_only=1 with only the bare default mask (0x4800 = EC0|LID) and gpio_wake=0
// to wipe out XHC/USB/HID/PCIe wake GPEs during Deep Idle halt (which leaves the system
// completely deaf to keyboard/mouse/touchpad wake if Idle Sleep triggers unexpectedly).
// Strict gpe_only restriction is applied ONLY when at least one additional wake source is
// armed (gpio_wake != 0 OR non-default wake GPE bits outside 0x4800 are present in gpe_mask).
static inline uint32_t ninpia_s0ix_effective_gpe_en(uint32_t saved_gpe,
                                                    uint32_t gpe_mask,
                                                    int gpe_only,
                                                    int gpio_wake,
                                                    bool *strict_applied_out) {
    const bool strict_safe = (gpe_only != 0) && (gpe_mask != 0u) &&
                             ((gpio_wake != 0) || ((gpe_mask & ~0x4800u) != 0u));
    if (strict_applied_out)
        *strict_applied_out = strict_safe;
    if (strict_safe)
        return gpe_mask;
    return saved_gpe | gpe_mask;
}

#ifdef __cplusplus
}
#endif

#endif // NINPIA_CLPC_POLICY_H
