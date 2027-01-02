/*
 * ninpia_s0ix_fsm.h — Pure C/C++ True S0i3 & aborted-sleep (darkwakelinger) state machine.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Shared between ninpias0ixd.c (production daemon) and test_ninpias0ixd_sim.cpp
 * (ASan+UBSan host simulator with fault injection).
 */
#ifndef NINPIA_S0IX_FSM_H
#define NINPIA_S0IX_FSM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NINPIA_S0IX_ACT_NONE            = 0,
    NINPIA_S0IX_ACT_PROMOTE_DARKWAKE = 1,
    NINPIA_S0IX_ACT_STAY_DARKWAKE    = 2,
    NINPIA_S0IX_ACT_RECOVER_ABORTED  = 3,
} NinpiaS0ixAction;

typedef struct {
    int      in_s0i3_sleep;
    int      prev_sleeps;
    int      prev_lid_aborts;
    int      saw_lid_closed;
    uint64_t will_sleep_ms;
    int      lid_reopen_ticks;
    int      wrangler_awake_ticks;
    int      promote_active;
} NinpiaS0ixFsm;

static inline void ninpia_s0ix_fsm_init(NinpiaS0ixFsm *f) {
    if (!f) return;
    f->in_s0i3_sleep = 0;
    f->prev_sleeps = 0;
    f->prev_lid_aborts = 0;
    f->saw_lid_closed = 0;
    f->will_sleep_ms = 0ull;
    f->lid_reopen_ticks = 0;
    f->wrangler_awake_ticks = 0;
    f->promote_active = 0;
}

static inline void ninpia_s0ix_fsm_enter_sleep(NinpiaS0ixFsm *f, int prev_sleeps,
                                               unsigned long initial_lids, uint64_t now_ms) {
    if (!f) return;
    f->in_s0i3_sleep = 1;
    f->prev_sleeps = prev_sleeps;
    f->saw_lid_closed = ((initial_lids & 1ul) == 0ul) ? 1 : 0;
    f->will_sleep_ms = now_ms;
    f->lid_reopen_ticks = 0;
    f->wrangler_awake_ticks = 0;
    f->promote_active = 0;
}

static inline void ninpia_s0ix_fsm_resleep(NinpiaS0ixFsm *f, int cur_sleeps,
                                           unsigned long cur_lids, uint64_t now_ms) {
    if (!f) return;
    f->in_s0i3_sleep = 1;
    f->prev_sleeps = cur_sleeps;
    f->will_sleep_ms = now_ms;
    f->lid_reopen_ticks = 0;
    f->wrangler_awake_ticks = 0;
    f->promote_active = 0;
    if ((cur_lids & 1ul) == 0ul)
        f->saw_lid_closed = 1;
}

static inline void ninpia_s0ix_fsm_set_lid_aborts(NinpiaS0ixFsm *f, int lid_aborts) {
    if (!f) return;
    f->prev_lid_aborts = lid_aborts;
}

/*
 * Kernel-daemon lid-abort synchronization (BFS P0-8):
 * If sleep began with lid open, then the user briefly closed the lid between 500 ms daemon ticks
 * right as NinpiaS0ix::setPowerState(0) latched gLidClosedAtSleep=1 and reopened it before halt,
 * NinpiaS0ix aborts halt (incrementing debug.ninpia_s0ix_lid_reopen_aborts with w0=pm1=gpe0=0)
 * while daemon saw_lid_closed is still 0. Observing cur_lid_aborts > prev_lid_aborts promotes
 * saw_lid_closed=1 so Branch A wakes the display immediately if the lid is open (still staying
 * dark if the lid was closed again).
 */
static inline int ninpia_s0ix_fsm_observe_lid_aborts(NinpiaS0ixFsm *f, int cur_lid_aborts) {
    if (!f || !f->in_s0i3_sleep)
        return 0;
    if (cur_lid_aborts > f->prev_lid_aborts) {
        f->prev_lid_aborts = cur_lid_aborts;
        f->saw_lid_closed = 1;
        return 1;
    }
    return 0;
}

static inline void ninpia_s0ix_fsm_reset_sleep(NinpiaS0ixFsm *f) {
    if (!f) return;
    f->in_s0i3_sleep = 0;
    f->saw_lid_closed = 0;
    f->lid_reopen_ticks = 0;
    f->wrangler_awake_ticks = 0;
    f->promote_active = 0;
}

/* Called on kIOMessageSystemWillNotSleep: if we already ran edpsuspend, recover immediately! */
static inline NinpiaS0ixAction ninpia_s0ix_fsm_on_will_not_sleep(NinpiaS0ixFsm *f) {
    if (!f || !f->in_s0i3_sleep)
        return NINPIA_S0IX_ACT_NONE;
    ninpia_s0ix_fsm_reset_sleep(f);
    return NINPIA_S0IX_ACT_RECOVER_ABORTED;
}

/* Called on kIOMessageSystemHasPoweredOn: returns 1 if an S0i3 sleep needs full recovery, else 0. */
static inline int ninpia_s0ix_fsm_on_powered_on(NinpiaS0ixFsm *f) {
    if (!f || !f->in_s0i3_sleep)
        return 0;
    ninpia_s0ix_fsm_reset_sleep(f);
    return 1;
}

/* Whether a 500 ms poll tick should even probe OTG0 MMIO (zero GPU/DCN reads while lid closed!). */
static inline int ninpia_s0ix_fsm_should_probe_otg0(const NinpiaS0ixFsm *f, int cur_sleeps,
                                                    unsigned long lids, int gpu_sleeping,
                                                    int wrangler_power, uint64_t now_ms) {
    if (!f || !f->in_s0i3_sleep) return 0;
    if (cur_sleeps > f->prev_sleeps) return 0;
    if (gpu_sleeping) return 0;
    if (now_ms < f->will_sleep_ms + 1000ull) return 0;
    if ((lids & 1ul) == 0ul) return 0;
    if (f->saw_lid_closed) return 1;
    if (wrangler_power >= 3 && now_ms >= f->will_sleep_ms + 2000ull) return 1;
    return 0;
}

/*
 * 500 ms timer decision during active S0i3 sleep / darkwakelinger:
 *  - Branch A (cur_sleeps > prev_sleeps): kernel completed True S0i3 -> promote only if lid open & user wake.
 *  - Branch B (cur_sleeps == prev_sleeps): kernel has NOT entered S0i3 yet (e.g. 15s darkwakelinger).
 *    If lid closed then reopened (>= 2 ticks = 1.0s) OR IODisplayWrangler returned >= 3 (>= 3 ticks = 1.5s
 *    after >= 2.0s post-willSleep) while GPU is NOT sleeping and OTG0 is dark, recover display & Wi-Fi!
 */
static inline NinpiaS0ixAction ninpia_s0ix_fsm_on_poll_tick(NinpiaS0ixFsm *f,
                                                            int cur_sleeps,
                                                            unsigned long lids,
                                                            int gpu_sleeping,
                                                            int wrangler_power,
                                                            int otg0_lit,
                                                            unsigned long w0,
                                                            unsigned long pm1_sts,
                                                            unsigned long gpe0_sts,
                                                            uint64_t now_ms) {
    if (!f || !f->in_s0i3_sleep)
        return NINPIA_S0IX_ACT_NONE;

    if ((lids & 1ul) == 0ul) {
        f->saw_lid_closed = 1;
        f->lid_reopen_ticks = 0;
    }

    if (cur_sleeps > f->prev_sleeps) {
        f->prev_sleeps = cur_sleeps;
        f->lid_reopen_ticks = 0;
        f->wrangler_awake_ticks = 0;
        /* If this sleep started with clamshell closed (saw_lid_closed) and the lid is now open
         * on wake, promote DarkWake -> FullWake even when w0/pm1_sts/gpe0_sts are 0 (e.g. BSP
         * S0i3 halt aborted immediately because lid reopened during sleep-commit window). */
        const int lid_opened = f->saw_lid_closed && ((lids & 1ul) != 0ul);
        const int user_wake = lid_opened ||
                              ((w0 & 1ul) != 0ul) ||
                              ((pm1_sts & 0x100ul) != 0ul) ||
                              ((gpe0_sts & 0x808ul) != 0ul);
        if (user_wake && (lids & 1ul) != 0ul) {
            f->promote_active = 1;
            return NINPIA_S0IX_ACT_PROMOTE_DARKWAKE;
        }
        return NINPIA_S0IX_ACT_STAY_DARKWAKE;
    }

    /* Still pre-S0i3 (e.g. macOS 15s darkwakelinger) */
    if (gpu_sleeping || otg0_lit || now_ms < f->will_sleep_ms + 1000ull) {
        f->lid_reopen_ticks = 0;
        f->wrangler_awake_ticks = 0;
        return NINPIA_S0IX_ACT_NONE;
    }

    if (f->saw_lid_closed && (lids & 1ul) != 0ul) {
        f->lid_reopen_ticks++;
        if (f->lid_reopen_ticks >= 2) {
            ninpia_s0ix_fsm_reset_sleep(f);
            return NINPIA_S0IX_ACT_RECOVER_ABORTED;
        }
    } else {
        f->lid_reopen_ticks = 0;
    }

    if ((lids & 1ul) != 0ul && wrangler_power >= 3 && now_ms >= f->will_sleep_ms + 2000ull) {
        f->wrangler_awake_ticks++;
        if (f->wrangler_awake_ticks >= 3) {
            ninpia_s0ix_fsm_reset_sleep(f);
            return NINPIA_S0IX_ACT_RECOVER_ABORTED;
        }
    } else {
        f->wrangler_awake_ticks = 0;
    }

    return NINPIA_S0IX_ACT_NONE;
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_S0IX_FSM_H */
