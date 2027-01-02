/*
 * vm_param.h — Host-only Mach task_t / kernel_task shim.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_SHIM_VM_PARAM_H
#define NINPIA_HOST_SHIM_VM_PARAM_H

#include <stdint.h>

using task_t = void *;

namespace ninpia::host_shim {
inline int gKernelTaskSentinel = 0;
}

#ifndef kernel_task
#define kernel_task (static_cast<task_t>(&ninpia::host_shim::gKernelTaskSentinel))
#endif

#ifndef PAGE_SIZE
#define PAGE_SIZE 4096u
#endif

#endif /* NINPIA_HOST_SHIM_VM_PARAM_H */
