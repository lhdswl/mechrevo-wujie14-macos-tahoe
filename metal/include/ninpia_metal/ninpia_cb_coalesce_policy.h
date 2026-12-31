/*
 * ninpia_cb_coalesce_policy.h — Pure C++ policy for opportunistic zero-latency
 *                            queue-drain MTLCommandBuffer coalescing (v77).
 *
 * When a client (Chrome Skia Graphite / Dawn Metal, Electron, WindowServer) commits
 * bursts of small GPU command buffers (often 1 render pass + trailing SignalEvent each)
 * faster than _execQueue drains them, multiple consecutive compatible CBs accumulate
 * in NinpiaMTLCommandQueue._pendingCbs.
 *
 * Rather than executing each CB with its own _gpuSubmitLock acquisition, NinpiaExecCtx,
 * GFX11 preamble + attr_ring EOP drain, kernel ninpia_submit_ibs ioctl, MSI-X EOP IRQ,
 * and ninpia_wait_seq_blackbox wake, this policy selects maximal FIFO runs of up to
 * kNinpiaCbCoalesceMaxRun compatible CBs to flatten into a single GPU submission.
 *
 * Strict invariants:
 *   1. ZERO timer / ZERO artificial batching latency: if only 1 CB is queued, count == 1.
 *   2. Strict per-queue FIFO order preserved for GPU execution, trailing signals,
 *      presentDrawable:, scheduled/completed handlers, and resource reclamation.
 *   3. Any CB with WaitEvent / WaitFence, mid-CB signals followed by GPU batches,
 *      zero GPU batches, or invalid device is NEVER coalesced.
 *   4. A CB with presentDrawable: may terminate a coalesced run (allowing offscreen
 *      passes + final onscreen present of the same frame to coalesce), but NEVER
 *      absorbs subsequent CBs that would delay frame presentation.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace phx {

static constexpr size_t kNinpiaCbCoalesceMaxRun = 8u;
static constexpr uint32_t kNinpiaCbCoalesceMaxGpuBatches = 64u;
/* v80: Adaptive in-flight micro-burst coalescing window (strictly 0 ns on idle GPU!).
 * When GPU is ALREADY busy executing a prior CB on this queue (pending_wait_count > 0)
 * within kNinpiaCbBurstWindowNs (4 ms) of the last submit, tiny non-terminal CBs (e.g.
 * Chrome Skia Graphite / Dawn committing 20-30 single-pass CBs ~60-120 us apart)
 * wait up to min(150 us inter-CB gap, 250 us total cap) on _pendingCond — waking
 * immediately on max_run (8), presentDrawable:, sync barrier, or waitUntilScheduled/Completed. */
static constexpr uint64_t kNinpiaCbBurstWindowNs  = 4000000ull; /* 4 ms active burst memory */
static constexpr uint64_t kNinpiaCbBurstWaitMaxNs =  250000ull; /* 250 us hard total cap */
static constexpr uint64_t kNinpiaCbBurstWaitGapNs =  150000ull; /* 150 us inter-CB arrival gap */

struct NinpiaCbBurstWaitQuery {
    bool coalesce_enabled;       /* !NINPIA_NO_CB_COALESCE */
    bool burst_wait_enabled;     /* !NINPIA_NO_BURST_COALESCE */
    bool explicit_flush_req;     /* waitUntilScheduled / waitUntilCompleted / dealloc */
    uint32_t pending_wait_count; /* > 0 iff GPU is already executing a prior CB on this queue */
    uint64_t now_ns;
    uint64_t last_submit_ns;     /* monotonic ns of previous GPU submit on this queue */
    uint64_t first_enq_ns;       /* monotonic ns when head of current wait was observed */
    uint64_t last_enq_ns;        /* monotonic ns of most recently enqueued CB */
    size_t max_run;
    uint32_t max_gpu_batches;
};

struct NinpiaCbCoalesceDesc {
    uint32_t gpu_batch_count;        /* leading consecutive GPU batches */
    uint32_t trailing_signal_count;  /* trailing SignalEvent / SignalFence batches */
    bool has_non_trailing_sync;      /* any WaitEvent / WaitFence or GPU batch after sync */
    bool has_presentations;          /* presentDrawable: recorded (terminal CB only) */
    bool has_valid_device;           /* device + gpuSubmitLock initialized */
};

struct NinpiaCbCoalesceRun {
    size_t count;                    /* CBs selected from queue head (0 if empty, else 1..max_run) */
    uint32_t total_gpu_batches;      /* sum of gpu_batch_count across run[0..count-1] */
    bool coalesced;                  /* true iff count >= 2 */
};

static inline bool ninpia_cb_can_coalesce(const NinpiaCbCoalesceDesc &d) {
    return d.has_valid_device &&
           d.gpu_batch_count > 0u &&
           !d.has_non_trailing_sync;
}

static inline NinpiaCbCoalesceRun ninpia_select_cb_coalesce_run(
    const NinpiaCbCoalesceDesc *descs,
    size_t pending_count,
    bool coalesce_enabled,
    size_t max_run = kNinpiaCbCoalesceMaxRun,
    uint32_t max_gpu_batches = kNinpiaCbCoalesceMaxGpuBatches) {
    NinpiaCbCoalesceRun out{};
    if (!descs || pending_count == 0u) {
        return out;
    }

    out.count = 1u;
    out.total_gpu_batches = descs[0].gpu_batch_count;
    out.coalesced = false;

    if (!coalesce_enabled || max_run < 2u || pending_count < 2u) {
        return out;
    }
    if (!ninpia_cb_can_coalesce(descs[0])) {
        return out;
    }
    if (descs[0].has_presentations) {
        return out;
    }
    if (descs[0].gpu_batch_count >= max_gpu_batches) {
        return out;
    }

    size_t limit = pending_count;
    if (limit > max_run) {
        limit = max_run;
    }

    for (size_t i = 1u; i < limit; ++i) {
        const NinpiaCbCoalesceDesc &d = descs[i];
        if (!ninpia_cb_can_coalesce(d)) {
            break;
        }
        if (d.gpu_batch_count > max_gpu_batches - out.total_gpu_batches) {
            break;
        }
        out.total_gpu_batches += d.gpu_batch_count;
        out.count = i + 1u;
        if (d.has_presentations) {
            break;
        }
    }

    out.coalesced = (out.count >= 2u);
    return out;
}

static inline bool ninpia_cb_should_wake_waiter(const NinpiaCbCoalesceDesc &new_desc,
                                             size_t new_pending_count,
                                             size_t max_run = kNinpiaCbCoalesceMaxRun) {
    if (new_pending_count >= max_run) {
        return true;
    }
    if (!ninpia_cb_can_coalesce(new_desc) || new_desc.has_presentations) {
        return true;
    }
    return false;
}

static inline uint64_t ninpia_cb_burst_wait_ns(const NinpiaCbCoalesceDesc *descs,
                                            size_t pending_count,
                                            const NinpiaCbBurstWaitQuery &q) {
    if (!q.coalesce_enabled || !q.burst_wait_enabled || q.explicit_flush_req ||
        !descs || pending_count == 0u || q.max_run < 2u || q.max_gpu_batches == 0u) {
        return 0ull;
    }
    /* Strict zero-latency on idle GPU: first CB of a frame always executes immediately. */
    if (q.pending_wait_count == 0u) {
        return 0ull;
    }
    if (q.last_submit_ns == 0u || q.now_ns < q.last_submit_ns ||
        (q.now_ns - q.last_submit_ns) > kNinpiaCbBurstWindowNs) {
        return 0ull;
    }
    if (pending_count >= q.max_run) {
        return 0ull;
    }

    uint32_t total_batches = 0u;
    for (size_t i = 0u; i < pending_count; ++i) {
        const NinpiaCbCoalesceDesc &d = descs[i];
        if (!ninpia_cb_can_coalesce(d) || d.has_presentations) {
            return 0ull;
        }
        if (d.gpu_batch_count >= q.max_gpu_batches - total_batches) {
            return 0ull;
        }
        total_batches += d.gpu_batch_count;
    }

    const uint64_t first_ns = (q.first_enq_ns != 0u && q.first_enq_ns <= q.now_ns)
                                  ? q.first_enq_ns
                                  : q.now_ns;
    const uint64_t last_ns = (q.last_enq_ns != 0u && q.last_enq_ns <= q.now_ns)
                                 ? q.last_enq_ns
                                 : first_ns;

    const uint64_t cap_deadline = (first_ns <= UINT64_MAX - kNinpiaCbBurstWaitMaxNs)
                                      ? (first_ns + kNinpiaCbBurstWaitMaxNs)
                                      : UINT64_MAX;
    const uint64_t gap_deadline = (last_ns <= UINT64_MAX - kNinpiaCbBurstWaitGapNs)
                                      ? (last_ns + kNinpiaCbBurstWaitGapNs)
                                      : UINT64_MAX;
    const uint64_t deadline = (cap_deadline < gap_deadline) ? cap_deadline : gap_deadline;
    if (q.now_ns >= deadline) {
        return 0ull;
    }
    const uint64_t rem = deadline - q.now_ns;
    return (rem > kNinpiaCbBurstWaitMaxNs) ? kNinpiaCbBurstWaitMaxNs : rem;
}

} /* namespace phx */
