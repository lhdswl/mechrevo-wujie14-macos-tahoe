#include "ninpia_metal/ninpia_cb_coalesce_policy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { \
        ++g_pass; \
    } else { \
        ++g_fail; \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
    } \
} while (0)

static phx::NinpiaCbCoalesceDesc make_gpu_cb(uint32_t gpu_batches,
                                          uint32_t trailing_signals = 1u,
                                          bool has_present = false,
                                          bool has_sync = false,
                                          bool valid_dev = true) {
    phx::NinpiaCbCoalesceDesc d{};
    d.gpu_batch_count = gpu_batches;
    d.trailing_signal_count = trailing_signals;
    d.has_non_trailing_sync = has_sync;
    d.has_presentations = has_present;
    d.has_valid_device = valid_dev;
    return d;
}

int main() {
    /* 1. Empty / null / single-CB zero-latency cases. */
    {
        auto r0 = phx::ninpia_select_cb_coalesce_run(nullptr, 0u, true);
        CHECK(r0.count == 0u && !r0.coalesced && r0.total_gpu_batches == 0u,
              "empty queue returns 0");

        phx::NinpiaCbCoalesceDesc one = make_gpu_cb(2u);
        auto r1 = phx::ninpia_select_cb_coalesce_run(&one, 1u, true);
        CHECK(r1.count == 1u && !r1.coalesced && r1.total_gpu_batches == 2u,
              "single pending CB executes immediately without coalescing");
    }

    /* 2. Toggle disabled forces K=1 even on compatible bursts. */
    {
        phx::NinpiaCbCoalesceDesc burst[4] = {
            make_gpu_cb(1u), make_gpu_cb(1u), make_gpu_cb(1u), make_gpu_cb(1u)
        };
        auto r = phx::ninpia_select_cb_coalesce_run(burst, 4u, false);
        CHECK(r.count == 1u && !r.coalesced && r.total_gpu_batches == 1u,
              "NINPIA_NO_CB_COALESCE forces run=1");
    }

    /* 3. Chrome Dawn burst: 12 single-pass + SignalEvent CBs -> capped at kNinpiaCbCoalesceMaxRun (8). */
    {
        phx::NinpiaCbCoalesceDesc burst[12];
        for (size_t i = 0u; i < 12u; ++i) {
            burst[i] = make_gpu_cb(1u, 1u);
        }
        auto r = phx::ninpia_select_cb_coalesce_run(burst, 12u, true);
        CHECK(r.count == phx::kNinpiaCbCoalesceMaxRun && r.coalesced &&
              r.total_gpu_batches == phx::kNinpiaCbCoalesceMaxRun,
              "12-CB burst coalesces max 8 CBs");
    }

    /* 4. Offscreen passes + terminal presentDrawable: coalesce into 1 frame submit, stop before next frame. */
    {
        phx::NinpiaCbCoalesceDesc frameBurst[5] = {
            make_gpu_cb(2u, 1u, false), /* frame 0 offscreen 1 */
            make_gpu_cb(1u, 1u, false), /* frame 0 offscreen 2 */
            make_gpu_cb(1u, 1u, true),  /* frame 0 presentDrawable: (terminal) */
            make_gpu_cb(1u, 1u, false), /* frame 1 offscreen 1 (must NOT delay frame 0 present) */
            make_gpu_cb(1u, 1u, true),  /* frame 1 presentDrawable: */
        };
        auto r0 = phx::ninpia_select_cb_coalesce_run(frameBurst, 5u, true);
        CHECK(r0.count == 3u && r0.coalesced && r0.total_gpu_batches == 4u,
              "frame 0 offscreen + terminal present coalesces 3 CBs and stops");

        auto r1 = phx::ninpia_select_cb_coalesce_run(frameBurst + 3u, 2u, true);
        CHECK(r1.count == 2u && r1.coalesced && r1.total_gpu_batches == 2u,
              "frame 1 offscreen + present coalesces 2 CBs");

        /* Head CB already has presentDrawable: never absorbs next frame. */
        auto rHeadPres = phx::ninpia_select_cb_coalesce_run(frameBurst + 2u, 3u, true);
        CHECK(rHeadPres.count == 1u && !rHeadPres.coalesced,
              "head presentDrawable CB does not absorb subsequent CBs");
    }

    /* 5. WaitEvent / WaitFence / mid-CB sync / empty CB / invalid device act as hard barriers. */
    {
        phx::NinpiaCbCoalesceDesc waitHead[3] = {
            make_gpu_cb(1u, 0u, false, true),
            make_gpu_cb(1u, 1u),
            make_gpu_cb(1u, 1u),
        };
        auto rw0 = phx::ninpia_select_cb_coalesce_run(waitHead, 3u, true);
        CHECK(rw0.count == 1u && !rw0.coalesced,
              "non-trailing sync at head never coalesces");

        phx::NinpiaCbCoalesceDesc waitMid[4] = {
            make_gpu_cb(1u, 1u),
            make_gpu_cb(2u, 1u),
            make_gpu_cb(1u, 0u, false, true),
            make_gpu_cb(1u, 1u),
        };
        auto rw1 = phx::ninpia_select_cb_coalesce_run(waitMid, 4u, true);
        CHECK(rw1.count == 2u && rw1.coalesced && rw1.total_gpu_batches == 3u,
              "coalesces prefix before wait barrier");

        phx::NinpiaCbCoalesceDesc emptyMid[3] = {
            make_gpu_cb(1u, 1u),
            make_gpu_cb(0u, 1u), /* signal-only empty CB */
            make_gpu_cb(1u, 1u),
        };
        auto re = phx::ninpia_select_cb_coalesce_run(emptyMid, 3u, true);
        CHECK(re.count == 1u && !re.coalesced,
              "empty/signal-only CB stops coalescing");

        phx::NinpiaCbCoalesceDesc badDev[2] = {
            make_gpu_cb(1u, 0u, false, false, true),
            make_gpu_cb(1u, 0u, false, false, false),
        };
        auto rb = phx::ninpia_select_cb_coalesce_run(badDev, 2u, true);
        CHECK(rb.count == 1u && !rb.coalesced,
              "invalid device stops coalescing");
    }

    /* 6. Combined GPU batch budget cap & uint32 overflow safety. */
    {
        phx::NinpiaCbCoalesceDesc heavy[4] = {
            make_gpu_cb(30u),
            make_gpu_cb(34u),
            make_gpu_cb(1u),
            make_gpu_cb(1u),
        };
        auto rh = phx::ninpia_select_cb_coalesce_run(heavy, 4u, true);
        CHECK(rh.count == 2u && rh.coalesced && rh.total_gpu_batches == 64u,
              "respects exact 64 GPU batch budget");

        phx::NinpiaCbCoalesceDesc hugeHead[2] = {
            make_gpu_cb(100u),
            make_gpu_cb(1u),
        };
        auto rhh = phx::ninpia_select_cb_coalesce_run(hugeHead, 2u, true);
        CHECK(rhh.count == 1u && !rhh.coalesced && rhh.total_gpu_batches == 100u,
              "single CB exceeding budget executes alone without underflow");

        phx::NinpiaCbCoalesceDesc umaxNext[2] = {
            make_gpu_cb(1u),
            make_gpu_cb(UINT32_MAX),
        };
        auto ru = phx::ninpia_select_cb_coalesce_run(umaxNext, 2u, true);
        CHECK(ru.count == 1u && !ru.coalesced,
              "UINT32_MAX gpu_batch_count does not overflow");
    }

    /* 7. v80 adaptive in-flight micro-burst coalescing wait policy. */
    {
        const uint64_t t0 = 1000000000ull; /* 1.0s */
        phx::NinpiaCbCoalesceDesc one = make_gpu_cb(1u, 1u, false, false, true);
        phx::NinpiaCbBurstWaitQuery q{};
        q.coalesce_enabled = true;
        q.burst_wait_enabled = true;
        q.explicit_flush_req = false;
        q.pending_wait_count = 1u;
        q.now_ns = t0 + 100000ull;
        q.last_submit_ns = t0;
        q.first_enq_ns = q.now_ns;
        q.last_enq_ns = q.now_ns;
        q.max_run = phx::kNinpiaCbCoalesceMaxRun;
        q.max_gpu_batches = phx::kNinpiaCbCoalesceMaxGpuBatches;

        /* Active burst on busy GPU waits up to gap limit (150 us). */
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, q) == phx::kNinpiaCbBurstWaitGapNs,
              "busy GPU active burst waits 150us gap");

        /* Strict zero-latency when GPU is idle (pending_wait_count == 0). */
        phx::NinpiaCbBurstWaitQuery qIdle = q;
        qIdle.pending_wait_count = 0u;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qIdle) == 0ull,
              "idle GPU waits 0ns (strict zero-latency)");

        /* Outside 4 ms burst window -> 0ns. */
        phx::NinpiaCbBurstWaitQuery qStale = q;
        qStale.now_ns = t0 + phx::kNinpiaCbBurstWindowNs + 1ull;
        qStale.first_enq_ns = qStale.now_ns;
        qStale.last_enq_ns = qStale.now_ns;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qStale) == 0ull,
              "stale last_submit_ns waits 0ns");

        /* Explicit waitUntilScheduled/Completed flushes immediately (0ns). */
        phx::NinpiaCbBurstWaitQuery qFlush = q;
        qFlush.explicit_flush_req = true;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qFlush) == 0ull,
              "explicit waiter flushes immediately");

        /* Kill-switches disable burst wait cleanly. */
        phx::NinpiaCbBurstWaitQuery qOff1 = q;
        qOff1.coalesce_enabled = false;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qOff1) == 0ull,
              "NINPIA_NO_CB_COALESCE disables burst wait");
        phx::NinpiaCbBurstWaitQuery qOff2 = q;
        qOff2.burst_wait_enabled = false;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qOff2) == 0ull,
              "NINPIA_NO_BURST_COALESCE disables burst wait");

        /* presentDrawable or non-trailing sync barrier flushes immediately (0ns). */
        phx::NinpiaCbCoalesceDesc withPres[2] = { make_gpu_cb(1u), make_gpu_cb(1u, 1u, true) };
        CHECK(phx::ninpia_cb_burst_wait_ns(withPres, 2u, q) == 0ull,
              "queued presentDrawable flushes immediately");
        phx::NinpiaCbCoalesceDesc withSync[2] = { make_gpu_cb(1u), make_gpu_cb(1u, 0u, false, true) };
        CHECK(phx::ninpia_cb_burst_wait_ns(withSync, 2u, q) == 0ull,
              "queued sync barrier flushes immediately");

        /* Hard 250 us total cap even if CBs keep trickling in every 100 us. */
        phx::NinpiaCbBurstWaitQuery qCap = q;
        qCap.first_enq_ns = t0;
        qCap.last_enq_ns = t0 + 200000ull;
        qCap.now_ns = t0 + 200000ull;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qCap) == 50000ull,
              "clamps wait to remaining 50us of 250us hard total cap");
        qCap.now_ns = t0 + phx::kNinpiaCbBurstWaitMaxNs;
        CHECK(phx::ninpia_cb_burst_wait_ns(&one, 1u, qCap) == 0ull,
              "elapsed >= 250us returns 0ns");

        /* Full run (8 CBs) or full batch budget (64) flushes immediately. */
        phx::NinpiaCbCoalesceDesc full8[8];
        for (size_t i = 0u; i < 8u; ++i) full8[i] = make_gpu_cb(1u);
        CHECK(phx::ninpia_cb_burst_wait_ns(full8, 8u, q) == 0ull,
              "full max_run=8 flushes immediately");
        phx::NinpiaCbCoalesceDesc fullBatch = make_gpu_cb(64u);
        CHECK(phx::ninpia_cb_burst_wait_ns(&fullBatch, 1u, q) == 0ull,
              "full 64 GPU batch budget flushes immediately");

        /* Wake-waiter rules. */
        CHECK(!phx::ninpia_cb_should_wake_waiter(make_gpu_cb(1u), 2u),
              "intermediate non-terminal CB < max_run does not spuriously wake");
        CHECK(phx::ninpia_cb_should_wake_waiter(make_gpu_cb(1u), 8u),
              "reaching max_run=8 wakes immediately");
        CHECK(phx::ninpia_cb_should_wake_waiter(make_gpu_cb(1u, 1u, true), 2u),
              "presentDrawable wakes immediately");
        CHECK(phx::ninpia_cb_should_wake_waiter(make_gpu_cb(1u, 0u, false, true), 2u),
              "sync barrier wakes immediately");
    }

    std::printf("test_ninpia_cb_coalesce_policy_unit: pass=%d fail=%d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
