/*
 * ninpia_waitq_policy.h — Pure C++ policy for NinpiaMTLCommandBuffer async _waitQueue handoff.
 *
 * Chrome (Skia Graphite / Dawn Metal) and Electron apps routinely end every GPU
 * MTLCommandBuffer with encodeSignalEvent: (MTLSharedEvent) and/or write odd-pitch
 * IOSurfaces (whose GPU tile-to-linear writeback is already submitted in async_seq)
 * or multi-plane direct IOSurfaces (NV12/P010 seed bump).
 *
 * Previously, any trailing batch (bi < nBatches), gpuShadowDone, or directMultiPlaneOuts
 * disabled async _waitQueue pipelining, forcing _execQueue to block synchronously in
 * ninpia_wait_seq_blackbox (~84% of Chrome GPU dispatch queue wall time under heavy blur).
 *
 * This policy formalizes the exact conditions under which trailing signal-only batches
 * (MTLSharedEvent/MTLEvent signal, MTLFence signal) and post-wait IOSurface seed bumps
 * can safely run in strict FIFO order on the per-queue serial _waitQueue after
 * ninpia_wait_seq_blackbox completes, while keeping all mid-CB signals, waits, and CPU
 * shadow readbacks on the synchronous path.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace phx {

enum NinpiaBatchKind : uint8_t {
    NINPIA_BATCH_GPU          = 0u,
    NINPIA_BATCH_SIGNAL_EVENT = 1u,
    NINPIA_BATCH_WAIT_EVENT   = 2u,
    NINPIA_BATCH_SIGNAL_FENCE = 3u,
    NINPIA_BATCH_WAIT_FENCE   = 4u,
};

enum NinpiaTrailingSignalAction : uint8_t {
    NINPIA_TRAILING_NONE         = 0u,
    NINPIA_TRAILING_SIGNAL_EVENT = 1u,
    NINPIA_TRAILING_SIGNAL_FENCE = 2u,
    NINPIA_TRAILING_ABORT_FENCE  = 3u,
};

struct NinpiaWaitqHandoffInput {
    int rc;
    uint64_t async_seq;
    const NinpiaBatchKind *remaining_kinds;
    size_t remaining_count;
    size_t gpu_shadow_done_count;
    size_t cpu_shadow_out_count;
    size_t direct_multiplane_out_count;
    bool has_wait_queue;
    bool async_waitq_enabled;
};

struct NinpiaWaitqHandoffDecision {
    bool can_pipeline;
    bool all_gpu_submitted;
    bool has_trailing_signals;
    bool needs_gpu_shadow_seed;
    bool needs_direct_multiplane_seed;
};

static inline bool ninpia_batch_kind_is_trailing_signal(NinpiaBatchKind kind) {
    return kind == NINPIA_BATCH_SIGNAL_EVENT || kind == NINPIA_BATCH_SIGNAL_FENCE;
}

static inline NinpiaWaitqHandoffDecision ninpia_eval_waitq_handoff(const NinpiaWaitqHandoffInput &in) {
    NinpiaWaitqHandoffDecision out{};

    bool all_signals = true;
    if (in.remaining_count > 0u) {
        if (!in.remaining_kinds) {
            all_signals = false;
        } else {
            for (size_t i = 0u; i < in.remaining_count; ++i) {
                if (!ninpia_batch_kind_is_trailing_signal(in.remaining_kinds[i])) {
                    all_signals = false;
                    break;
                }
            }
        }
    }

    out.all_gpu_submitted = all_signals;
    out.has_trailing_signals = (all_signals && in.remaining_count > 0u);
    out.can_pipeline =
        (in.rc == 0 &&
         in.async_seq != 0ull &&
         out.all_gpu_submitted &&
         in.cpu_shadow_out_count == 0u &&
         in.has_wait_queue &&
         in.async_waitq_enabled);
    out.needs_gpu_shadow_seed = (out.can_pipeline && in.gpu_shadow_done_count > 0u);
    out.needs_direct_multiplane_seed = (out.can_pipeline && in.direct_multiplane_out_count > 0u);
    return out;
}

static inline NinpiaTrailingSignalAction ninpia_trailing_signal_action(NinpiaBatchKind kind, int wait_rc) {
    if (kind == NINPIA_BATCH_SIGNAL_EVENT) {
        /* Always signal trailing MTLEvent/MTLSharedEvent even on GPU wait failure so
         * cross-queue listeners/waiters never stall until their 10s timeout. */
        return NINPIA_TRAILING_SIGNAL_EVENT;
    }
    if (kind == NINPIA_BATCH_SIGNAL_FENCE) {
        return (wait_rc == 0) ? NINPIA_TRAILING_SIGNAL_FENCE : NINPIA_TRAILING_ABORT_FENCE;
    }
    return NINPIA_TRAILING_NONE;
}

/* WindowServer early-Scheduled gate:
 * Only allow WindowServer to signal Scheduled (and let commitAndWaitUntilSubmitted return)
 * before GPU retirement when EVERY written IOSurface in the command buffer was confirmed by
 * NinpiaDisplayPipe as a live display swapchain surface (NINPIA_SURF_MARK_DISPLAY_SWAPCHAIN).
 * Non-display IOSurfaces (CGDisplayCreateImage / CGWindowListCreateImage / SCStream / ToDesk /
 * OBS / CARenderServer offscreen snapshots) bypass NinpiaDisplay and are read directly over
 * Mach IPC / CPU IOSurfaceLock, so they MUST wait for GPU retirement + GL2 writeback. */
static inline bool ninpia_ws_can_early_schedule(int rc,
                                                uint64_t async_seq,
                                                bool all_gpu_submitted,
                                                size_t gpu_shadow_done_count,
                                                size_t direct_multiplane_out_count,
                                                bool has_held_sids,
                                                bool all_display_swapchain) {
    return (rc == 0 &&
            async_seq != 0ull &&
            all_gpu_submitted &&
            gpu_shadow_done_count == 0u &&
            direct_multiplane_out_count == 0u &&
            has_held_sids &&
            all_display_swapchain);
}

static inline bool ninpia_ws_commit_must_wait_completed(bool is_windowserver,
                                                        bool force_wait_env,
                                                        bool kernel_waits,
                                                        bool writes_iosurfaces,
                                                        bool allow_early_schedule) {
    if (!is_windowserver) {
        return false;
    }
    if (force_wait_env) {
        return true;
    }
    if (!writes_iosurfaces) {
        return false;
    }
    return (!kernel_waits || !allow_early_schedule);
}

} /* namespace phx */
