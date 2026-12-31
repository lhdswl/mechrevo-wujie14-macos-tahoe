/*
 * NinpiaExtFbAbi.h — Clean-room external framebuffer hotplug & EDID configuration ABI.
 *
 * Shared between NinpiaDisplay.kext (debug.ninpia_fb{1,2,3}_config) and ninpiafbcfg.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_EXT_FB_ABI_H
#define NINPIA_EXT_FB_ABI_H

#include <stdint.h>

#define NINPIA_EXT_FB_CFG_VER 1u
#define NINPIA_EXT_FB_MAX_EDID 1024u

struct NinpiaFbExtConfig {
    uint32_t version;
    uint32_t online;
    uint32_t width;
    uint32_t height;
    uint32_t pitchPixels;
    uint32_t refreshMilliHz;
    uint32_t pixelClockKHz;
    uint32_t hTotal;
    uint32_t hSyncStart;
    uint32_t hSyncEnd;
    uint32_t vTotal;
    uint32_t vSyncStart;
    uint32_t vSyncEnd;
    uint32_t syncFlags;
    uint32_t edidLen;
    uint8_t  edid[NINPIA_EXT_FB_MAX_EDID];
};

/* Hardware status bits returned by debug.ninpia_fb{1,2,3}_hw (zero-GPU-wake MMIO read) */
#define NINPIA_FB_HW_HPD_HDMI  (1u << 0)  /* HPD1 0x53DC connected */
#define NINPIA_FB_HW_HPD_DP1   (1u << 1)  /* HPD2 0x53E4 connected (USB-C #1) */
#define NINPIA_FB_HW_HPD_DP2   (1u << 2)  /* HPD3 0x53EC connected (USB-C #2) */
#define NINPIA_FB_HW_OTG1_ON   (1u << 3)  /* Pipe 1 active */
#define NINPIA_FB_HW_OTG2_ON   (1u << 4)  /* Pipe 2 active */
#define NINPIA_FB_HW_OTG3_ON   (1u << 5)  /* Pipe 3 active */
#define NINPIA_FB_HW_ONLINE    (1u << 6)  /* This head is online in CoreDisplay */
#define NINPIA_FB_HW_HAS_H2    (1u << 7)  /* Head 2 framebuffer exists */
#define NINPIA_FB_HW_HAS_H3    (1u << 11) /* Head 3 framebuffer exists */

#endif /* NINPIA_EXT_FB_ABI_H */
