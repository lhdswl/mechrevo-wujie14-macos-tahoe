/*
 * NinpiaDisplayLink.h — Clean-room in-kernel service contract between
 *                       NinpiaDisplay.kext and NinpiaKMD.kext.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Exchanged via IOService::callPlatformFunction / IORegistry property keys
 * with zero symbol coupling between kext Mach-O images (safe independent AuxKC
 * and OC_EFI loading).
 */
#ifndef NINPIA_DISPLAY_LINK_H
#define NINPIA_DISPLAY_LINK_H

#include <stdint.h>

#define NINPIA_PROP_GPU_READY      "ninpia-gpu-ready"
#define NINPIA_PROP_KMD_BUILD      "ninpia-kmd-build"
#define NINPIA_PROP_CU_ACTIVE      "ninpia-cu-active"
#define NINPIA_PROP_FB_MC_BASE     "ninpia-fb-mc-base"
#define NINPIA_PROP_FB_PHYS        "ninpia-fb-phys"
#define NINPIA_PROP_FB_SIZE        "ninpia-fb-size"
#define NINPIA_PROP_FB_APER_PHYS   "ninpia-fb-aper-phys"
#define NINPIA_PROP_FB_APER_LEN    "ninpia-fb-aper-len"
#define NINPIA_PROP_SURF_MARK_CB   "ninpia-surf-mark-fn"
#define NINPIA_PROP_RESUME_DISP_CB "ninpia-resume-disp-fn"
#define NINPIA_PROP_PROXY_OPEN_CB  "ninpia-proxy-open-fn"
#define NINPIA_PROP_VBL_REG_CB     "ninpia-vbl-reg-fn"
#define NINPIA_PROP_VBL_CTL_CB     "ninpia-vbl-ctl-fn"

/* Callback signatures exchanged in-kernel between NinpiaDisplay and NinpiaKMD */
typedef int (*NinpiaSurfMarkFn)(uint32_t iosurfaceId, uint32_t pending);
typedef int (*NinpiaResumeDisplayFn)(void);
typedef int (*NinpiaProxyOpenFn)(void *owningTask, void **outUserClient);
typedef void (*NinpiaHwVblFn)(uint32_t headMask);
typedef int (*NinpiaVblRegFn)(NinpiaHwVblFn cb, int queryOnly);
typedef int (*NinpiaVblCtlFn)(uint32_t head, int enable);

#endif /* NINPIA_DISPLAY_LINK_H */
