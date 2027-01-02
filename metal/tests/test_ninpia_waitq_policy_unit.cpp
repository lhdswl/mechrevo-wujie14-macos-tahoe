/*
 * test_ninpia_waitq_policy_unit.cpp — ASan+UBSan unit tests for NinpiaMTLCommandBuffer
 * async _waitQueue trailing-signal / IOSurface-seed handoff policy.
 */
#include <ninpia_metal/ninpia_waitq_policy.h>

#include <cstdio>
#include <cstdlib>

using namespace phx;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

static NinpiaWaitqHandoffInput base_input() {
    NinpiaWaitqHandoffInput in{};
    in.rc = 0;
    in.async_seq = 42ull;
    in.remaining_kinds = nullptr;
    in.remaining_count = 0u;
    in.gpu_shadow_done_count = 0u;
    in.cpu_shadow_out_count = 0u;
    in.direct_multiplane_out_count = 0u;
    in.has_wait_queue = true;
    in.async_waitq_enabled = true;
    return in;
}

int main() {
    /* 1. Clean direct-GPU CB with no trailing batches. */
    {
        auto in = base_input();
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(d.can_pipeline);
        CHECK(d.all_gpu_submitted);
        CHECK(!d.has_trailing_signals);
        CHECK(!d.needs_gpu_shadow_seed);
        CHECK(!d.needs_direct_multiplane_seed);
    }

    /* 2. Chrome Graphite hot path: trailing MTLSharedEvent signal(s) + odd-pitch GPU shadow. */
    {
        NinpiaBatchKind rem[] = { NINPIA_BATCH_SIGNAL_EVENT, NINPIA_BATCH_SIGNAL_FENCE };
        auto in = base_input();
        in.remaining_kinds = rem;
        in.remaining_count = 2u;
        in.gpu_shadow_done_count = 1u;
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(d.can_pipeline);
        CHECK(d.all_gpu_submitted);
        CHECK(d.has_trailing_signals);
        CHECK(d.needs_gpu_shadow_seed);
        CHECK(!d.needs_direct_multiplane_seed);
    }

    /* 3. VideoToolbox/NV12 multi-plane direct IOSurface + trailing event signal. */
    {
        NinpiaBatchKind rem[] = { NINPIA_BATCH_SIGNAL_EVENT };
        auto in = base_input();
        in.remaining_kinds = rem;
        in.remaining_count = 1u;
        in.direct_multiplane_out_count = 2u;
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(d.can_pipeline);
        CHECK(d.all_gpu_submitted);
        CHECK(d.has_trailing_signals);
        CHECK(!d.needs_gpu_shadow_seed);
        CHECK(d.needs_direct_multiplane_seed);
    }

    /* 4. Mid-CB signal followed by another GPU batch MUST stay synchronous. */
    {
        NinpiaBatchKind rem[] = { NINPIA_BATCH_SIGNAL_EVENT, NINPIA_BATCH_GPU };
        auto in = base_input();
        in.remaining_kinds = rem;
        in.remaining_count = 2u;
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(!d.can_pipeline);
        CHECK(!d.all_gpu_submitted);
        CHECK(!d.has_trailing_signals);
    }

    /* 5. Trailing wait event MUST stay synchronous. */
    {
        NinpiaBatchKind rem[] = { NINPIA_BATCH_WAIT_EVENT };
        auto in = base_input();
        in.remaining_kinds = rem;
        in.remaining_count = 1u;
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(!d.can_pipeline);
        CHECK(!d.all_gpu_submitted);
    }

    /* 6. Trailing signal followed by wait fence MUST stay synchronous. */
    {
        NinpiaBatchKind rem[] = { NINPIA_BATCH_SIGNAL_EVENT, NINPIA_BATCH_WAIT_FENCE };
        auto in = base_input();
        in.remaining_kinds = rem;
        in.remaining_count = 2u;
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(!d.can_pipeline);
        CHECK(!d.all_gpu_submitted);
    }

    /* 7. CPU shadow readback MUST stay synchronous (never stall _waitQueue on CPU copy). */
    {
        auto in = base_input();
        in.cpu_shadow_out_count = 1u;
        auto d = ninpia_eval_waitq_handoff(in);
        CHECK(!d.can_pipeline);
        CHECK(d.all_gpu_submitted);
    }

    /* 8. Error rc, zero seq, missing waitQueue, env kill-switch, or null remaining_kinds. */
    {
        auto in = base_input();
        in.rc = -5;
        CHECK(!ninpia_eval_waitq_handoff(in).can_pipeline);

        in = base_input();
        in.async_seq = 0ull;
        CHECK(!ninpia_eval_waitq_handoff(in).can_pipeline);

        in = base_input();
        in.has_wait_queue = false;
        CHECK(!ninpia_eval_waitq_handoff(in).can_pipeline);

        in = base_input();
        in.async_waitq_enabled = false;
        CHECK(!ninpia_eval_waitq_handoff(in).can_pipeline);

        in = base_input();
        in.remaining_count = 1u;
        in.remaining_kinds = nullptr;
        CHECK(!ninpia_eval_waitq_handoff(in).can_pipeline);
        CHECK(!ninpia_eval_waitq_handoff(in).all_gpu_submitted);
    }

    /* 9. Trailing signal error-vs-success action mapping. */
    {
        CHECK(ninpia_trailing_signal_action(NINPIA_BATCH_SIGNAL_EVENT, 0) == NINPIA_TRAILING_SIGNAL_EVENT);
        CHECK(ninpia_trailing_signal_action(NINPIA_BATCH_SIGNAL_EVENT, -110) == NINPIA_TRAILING_SIGNAL_EVENT);
        CHECK(ninpia_trailing_signal_action(NINPIA_BATCH_SIGNAL_FENCE, 0) == NINPIA_TRAILING_SIGNAL_FENCE);
        CHECK(ninpia_trailing_signal_action(NINPIA_BATCH_SIGNAL_FENCE, -110) == NINPIA_TRAILING_ABORT_FENCE);
        CHECK(ninpia_trailing_signal_action(NINPIA_BATCH_WAIT_EVENT, 0) == NINPIA_TRAILING_NONE);
        CHECK(ninpia_trailing_signal_action(NINPIA_BATCH_GPU, 0) == NINPIA_TRAILING_NONE);
    }

    /* 10. WindowServer early-Scheduled gating: display swapchain fast-path vs capture IOSurface sync. */
    {
        /* Confirmed display swapchain surface -> allow early Scheduled (zero display latency regression). */
        CHECK(ninpia_ws_can_early_schedule(0, 77ull, true, 0u, 0u, true, true));
        /* Non-display capture IOSurface (CGDisplayCreateImage/QQ/SCStream/ToDesk) -> MUST NOT early-schedule. */
        CHECK(!ninpia_ws_can_early_schedule(0, 77ull, true, 0u, 0u, true, false));
        /* Any error, zero seq, pending GPU batches, shadow/multiplane seed, or empty heldSids -> MUST NOT early-schedule. */
        CHECK(!ninpia_ws_can_early_schedule(-5, 77ull, true, 0u, 0u, true, true));
        CHECK(!ninpia_ws_can_early_schedule(0, 0ull, true, 0u, 0u, true, true));
        CHECK(!ninpia_ws_can_early_schedule(0, 77ull, false, 0u, 0u, true, true));
        CHECK(!ninpia_ws_can_early_schedule(0, 77ull, true, 1u, 0u, true, true));
        CHECK(!ninpia_ws_can_early_schedule(0, 77ull, true, 0u, 1u, true, true));
        CHECK(!ninpia_ws_can_early_schedule(0, 77ull, true, 0u, 0u, false, true));

        /* commitAndWaitUntilSubmitted completion wait gate: */
        CHECK(!ninpia_ws_commit_must_wait_completed(false, true, false, true, false)); /* non-WindowServer */
        CHECK(ninpia_ws_commit_must_wait_completed(true, true, true, false, true));    /* NINPIA_WS_WAIT_COMPLETION=1 */
        CHECK(!ninpia_ws_commit_must_wait_completed(true, false, true, false, false)); /* no IOSurface write */
        CHECK(!ninpia_ws_commit_must_wait_completed(true, false, true, true, true));   /* display swapchain fast-path */
        CHECK(ninpia_ws_commit_must_wait_completed(true, false, true, true, false));   /* capture/non-display IOSurface! */
        CHECK(ninpia_ws_commit_must_wait_completed(true, false, false, true, true));   /* surf_gpu_on=0 */
    }

    std::printf("PASS: test_ninpia_waitq_policy_unit (10/10 async _waitQueue & WS swapchain-gate cases)\n");
    return 0;
}
