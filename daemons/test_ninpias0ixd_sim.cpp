/*
 * test_ninpias0ixd_sim.cpp — 12-scenario ASan+UBSan state-machine & fault-injection simulator
 * for ninpias0ixd (True S0i3, 15s darkwakelinger aborted sleep, lid bounce, Wrangler wake,
 * DarkWake-stay, double lid close, and idempotent WillNotSleep/HasPoweredOn transitions).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "ninpia_s0ix_fsm.h"
#include <cassert>
#include <cstdio>

int main() {
    /* S1: Normal True S0i3 (>20s lid close -> sleeps 0->1 -> user lid-open wake -> poweredOn) */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x00ul, 1000ull);
        assert(f.in_s0i3_sleep == 1 && f.saw_lid_closed == 1);
        /* During 15s darkwakelinger while lid closed: ZERO OTG0 probes and ZERO false actions! */
        for (uint64_t t = 1500ull; t <= 16000ull; t += 500ull) {
            assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 0, 0x00ul, 0, 0, t) == 0);
            assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x00ul, 0, 0, 0, 0, 0, 0, t) == NINPIA_S0IX_ACT_NONE);
        }
        /* Kernel enters & exits S0i3 on lid open (sleeps=1, lids=0x81, w0=0x4001) */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 1, 0x81ul, 0, 0, 0, 0x4001ul, 0x0ul, 0x03010040ul, 30000ull)
               == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE);
        assert(f.promote_active == 1);
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 1);
        assert(f.in_s0i3_sleep == 0);
        /* Duplicate poweredOn is idempotent */
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 0);
    }

    /* S2: Short lid close (<15s darkwakelinger) cancelled via kIOMessageSystemWillNotSleep */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 3, 0x00ul, 5000ull);
        assert(ninpia_s0ix_fsm_on_will_not_sleep(&f) == NINPIA_S0IX_ACT_RECOVER_ABORTED);
        assert(f.in_s0i3_sleep == 0);
        /* Subsequent duplicate WillNotSleep or stale HasPoweredOn must NOT re-trigger */
        assert(ninpia_s0ix_fsm_on_will_not_sleep(&f) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 0);
    }

    /* S3: Silent darkwakelinger abort — lid closed 8s then reopened, NO WillNotSleep / NO HasPoweredOn! */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x00ul, 10000ull);
        /* Lid stays closed for 8s */
        for (uint64_t t = 10500ull; t <= 18000ull; t += 500ull) {
            assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x00ul, 0, 0, 0, 0, 0, 0, t) == NINPIA_S0IX_ACT_NONE);
        }
        /* Lid reopens at t=18500ms while sleeps==0, gpu_sleeping==0, OTG0 dark */
        assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 0, 0x01ul, 0, 0, 18500ull) == 1);
        /* Tick 1 (+0.5s): debounce waits for 2nd consecutive tick */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 0, 0, 0, 0, 0, 18500ull) == NINPIA_S0IX_ACT_NONE);
        /* Tick 2 (+1.0s): triggers aborted-sleep display + Wi-Fi recovery! */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 0, 0, 0, 0, 0, 19000ull) == NINPIA_S0IX_ACT_RECOVER_ABORTED);
        assert(f.in_s0i3_sleep == 0);
    }

    /* S4: Lid bounces open 0.5s then closes again -> must NOT falsely recover! */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x00ul, 1000ull);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 0, 0, 0, 0, 0, 2500ull) == NINPIA_S0IX_ACT_NONE);
        assert(f.lid_reopen_ticks == 1);
        /* Closed again resets debounce counter */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x00ul, 0, 0, 0, 0, 0, 0, 3000ull) == NINPIA_S0IX_ACT_NONE);
        assert(f.lid_reopen_ticks == 0 && f.in_s0i3_sleep == 1);
    }

    /* S5: pmset sleepnow (lid stays open) aborted by keyboard/mouse -> Wrangler >= 3 triggers recovery */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 2, 0x01ul, 20000ull);
        assert(f.saw_lid_closed == 0);
        /* First 2s right after willSleep: Wrangler may still be transitioning -> no probe / no false trigger */
        assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 2, 0x01ul, 0, 4, 21500ull) == 0);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x01ul, 0, 4, 0, 0, 0, 0, 21500ull) == NINPIA_S0IX_ACT_NONE);
        /* While sleeping with Wrangler in power state 0/1: zero probe, stays asleep */
        assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 2, 0x01ul, 0, 1, 25000ull) == 0);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x01ul, 0, 1, 0, 0, 0, 0, 25000ull) == NINPIA_S0IX_ACT_NONE);
        /* User moves mouse -> Wrangler returns to 4 for 3 ticks (1.5s) while OTG0 still dark */
        assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 2, 0x01ul, 0, 4, 26000ull) == 1);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x01ul, 0, 4, 0, 0, 0, 0, 26000ull) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x01ul, 0, 4, 0, 0, 0, 0, 26500ull) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x01ul, 0, 4, 0, 0, 0, 0, 27000ull) == NINPIA_S0IX_ACT_RECOVER_ABORTED);
        assert(f.in_s0i3_sleep == 0);
    }

    /* S6: DarkWake while lid STILL closed -> MUST stay dark (never wake screen in backpack!) */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 5, 0x00ul, 1000ull);
        /* Even if w0/gpe0 fired, lids=0 keeps screen off */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 6, 0x00ul, 0, 0, 0, 0x0001ul, 0x0100ul, 0x808ul, 60000ull)
               == NINPIA_S0IX_ACT_STAY_DARKWAKE);
        assert(f.in_s0i3_sleep == 1 && f.prev_sleeps == 6 && f.promote_active == 0);
        /* Later user opens lid (sleeps=7, lids=1, pm1 power button) -> promotes! */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 7, 0x01ul, 0, 0, 0, 0x0ul, 0x0100ul, 0x0ul, 90000ull)
               == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE);
    }

    /* S7: Non-user DarkWake with lid open (e.g. RTC/USB noise w0=0 pm1=0 gpe0=0) -> STAY_DARKWAKE */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 1, 0x01ul, 1000ull);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x01ul, 0, 0, 0, 0x0ul, 0x0ul, 0x0ul, 25000ull)
               == NINPIA_S0IX_ACT_STAY_DARKWAKE);
    }

    /* S8: GPU actually sleeping (gpu_sleeping == 1) -> NEVER trigger aborted-sleep watchdog */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x00ul, 1000ull);
        assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 0, 0x01ul, 1, 4, 8000ull) == 0);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 1, 4, 0, 0, 0, 0, 8000ull) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 1, 4, 0, 0, 0, 0, 8500ull) == NINPIA_S0IX_ACT_NONE);
        assert(f.in_s0i3_sleep == 1);
    }

    /* S9: OTG0 already lit (otg0_lit == 1) -> NEVER trigger redundant aborted recovery */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x00ul, 1000ull);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 4, 1, 0, 0, 0, 8000ull) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 4, 1, 0, 0, 0, 8500ull) == NINPIA_S0IX_ACT_NONE);
        assert(f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0);
    }

    /* S10: Lid closes AFTER initial willSleep snapshot (willSleep ran with lids=1, lid closed 500ms later) */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x01ul, 1000ull);
        assert(f.saw_lid_closed == 0);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x00ul, 0, 0, 0, 0, 0, 0, 1500ull) == NINPIA_S0IX_ACT_NONE);
        assert(f.saw_lid_closed == 1);
        /* Reopens 4s later before S0i3 -> recovers in 2 ticks */
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 0, 0, 0, 0, 0, 5500ull) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 0, 0x01ul, 0, 0, 0, 0, 0, 0, 6000ull) == NINPIA_S0IX_ACT_RECOVER_ABORTED);
    }

    /* S11: Back-to-back sleep cycles cleanly reset all state */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 10, 0x00ul, 1000ull);
        assert(ninpia_s0ix_fsm_on_will_not_sleep(&f) == NINPIA_S0IX_ACT_RECOVER_ABORTED);
        ninpia_s0ix_fsm_enter_sleep(&f, 10, 0x00ul, 15000ull);
        assert(f.in_s0i3_sleep == 1 && f.saw_lid_closed == 1 && f.lid_reopen_ticks == 0);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 11, 0x01ul, 0, 0, 0, 0, 0, 0x800ul, 40000ull)
               == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE);
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 1);
    }

    /* S12: Awake idle ticks are strictly no-op */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        assert(ninpia_s0ix_fsm_should_probe_otg0(&f, 0, 0x01ul, 0, 4, 50000ull) == 0);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 5, 0x01ul, 0, 4, 0, 1, 0x100, 0x808, 50000ull) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_will_not_sleep(&f) == NINPIA_S0IX_ACT_NONE);
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 0);
    }

    /* S13: Sleep-commit lid-reopen abort (lid closed at willSleep, reopened at 15-17s commit ->
     * kernel aborted BSP S0i3 halt immediately with w0=0, pm1=0, gpe0=0, sleeps 0->1, lids=0x81)
     * MUST immediately promote DarkWake -> FullWake on first poll tick! */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x80ul, 1000ull);
        assert(f.saw_lid_closed == 1);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 1, 0x81ul, 0, 0, 0, 0x0ul, 0x0ul, 0x0ul, 18000ull)
               == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE);
        assert(f.promote_active == 1);
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 1);
    }

    /* S14: Kernel-daemon lid-reopen abort sync (BFS P0-8): sleep starts with lid open (saw_lid_closed=0),
     * user briefly closes lid between daemon ticks so kernel latches gLidClosedAtSleep=1, then reopens
     * during sleep-commit -> kernel increments lid_reopen_aborts (0->1) & sleeps (0->1) with w0=pm1=gpe0=0.
     * Observing lid_reopen_aborts sets saw_lid_closed=1 and promotes DarkWake immediately if lid is open,
     * while still staying dark if lid closed again! */
    {
        NinpiaS0ixFsm f;
        ninpia_s0ix_fsm_init(&f);
        ninpia_s0ix_fsm_enter_sleep(&f, 0, 0x81ul, 1000ull);
        ninpia_s0ix_fsm_set_lid_aborts(&f, 3);
        assert(f.saw_lid_closed == 0);
        assert(ninpia_s0ix_fsm_observe_lid_aborts(&f, 3) == 0 && f.saw_lid_closed == 0);
        assert(ninpia_s0ix_fsm_observe_lid_aborts(&f, 4) == 1 && f.saw_lid_closed == 1);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 1, 0x81ul, 0, 0, 0, 0ul, 0ul, 0ul, 12000ull)
               == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE);
        assert(ninpia_s0ix_fsm_on_powered_on(&f) == 1);

        /* Re-test with lid slammed shut again before poll tick -> MUST stay dark! */
        ninpia_s0ix_fsm_enter_sleep(&f, 1, 0x81ul, 20000ull);
        ninpia_s0ix_fsm_set_lid_aborts(&f, 4);
        assert(ninpia_s0ix_fsm_observe_lid_aborts(&f, 5) == 1 && f.saw_lid_closed == 1);
        assert(ninpia_s0ix_fsm_on_poll_tick(&f, 2, 0x80ul, 0, 0, 0, 0ul, 0ul, 0ul, 25000ull)
               == NINPIA_S0IX_ACT_STAY_DARKWAKE);
        assert(f.promote_active == 0);
    }

    std::printf("PASS: test_ninpias0ixd_sim (14/14 S0i3, darkwakelinger abort, sleep-commit lid-reopen abort & sync, lid-bounce, Wrangler-wake & DarkWake-stay scenarios)\n");
    return 0;
}
