/*
 * ninpiafbcfg.c — Clean-room external display head configurator for NinpiaDisplay.kext.
 *
 * Configures debug.ninpia_fb{1,2,3}_config (selected via FB_HEAD=1|2|3).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include "ninpia/NinpiaExtFbAbi.h"

static void show_cfg(const struct NinpiaFbExtConfig *c) {
    printf("online %u  %ux%u pitch %u  %u.%03u Hz  pclk %u kHz  h %u/%u-%u/%u  v %u/%u-%u/%u  sync +h%u +v%u  EDID %u bytes\n",
           c->online, c->width, c->height, c->pitchPixels,
           c->refreshMilliHz / 1000u, c->refreshMilliHz % 1000u, c->pixelClockKHz,
           c->width, c->hSyncStart, c->hSyncEnd, c->hTotal,
           c->height, c->vSyncStart, c->vSyncEnd, c->vTotal,
           c->syncFlags & 1u, (c->syncFlags >> 1) & 1u, c->edidLen);
}

int main(int argc, char **argv) {
    struct NinpiaFbExtConfig c;
    size_t len = sizeof(c);
    const char *h = getenv("FB_HEAD");
    const char *oid = (h && strcmp(h, "3") == 0) ? "debug.ninpia_fb3_config" :
                      (h && strcmp(h, "2") == 0) ? "debug.ninpia_fb2_config" :
                                                   "debug.ninpia_fb1_config";
    memset(&c, 0, sizeof(c));
    if (argc < 2) {
        fprintf(stderr, "usage: ninpiafbcfg show | offline | online <edid.bin> [1440p|auto|mode w h pclk htot hss hse vtot vss vse flags]\n");
        return 2;
    }
    if (strcmp(argv[1], "show") == 0) {
        if (sysctlbyname(oid, &c, &len, NULL, 0) != 0) { perror(oid); return 1; }
        show_cfg(&c);
        return 0;
    }
    c.version = NINPIA_EXT_FB_CFG_VER;
    if (strcmp(argv[1], "online") == 0 && argc >= 3) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror(argv[2]); return 1; }
        c.edidLen = (uint32_t)fread(c.edid, 1, sizeof(c.edid), f) & ~127u;
        fclose(f);
        if (c.edidLen < 128u || memcmp(c.edid, "\0\xff\xff\xff\xff\xff\xff\0", 8) != 0) {
            fprintf(stderr, "%s is not a valid EDID\n", argv[2]);
            return 1;
        }
        uint32_t maxLen = 128u * (1u + (uint32_t)c.edid[126]);
        if (c.edidLen > maxLen) c.edidLen = maxLen;
        c.online = 1u;

        if (argc >= 14 && strcmp(argv[3], "mode") == 0) {
            uint32_t *dst[10] = {
                &c.width, &c.height, &c.pixelClockKHz, &c.hTotal, &c.hSyncStart,
                &c.hSyncEnd, &c.vTotal, &c.vSyncStart, &c.vSyncEnd, &c.syncFlags
            };
            for (int i = 0; i < 10; i++)
                *dst[i] = (uint32_t)strtoul(argv[4 + i], NULL, 0);
        } else {
            const int qhd = ((c.edid[54] | (c.edid[55] << 8)) == 24480) &&
                            ((c.edid[56] | ((c.edid[58] >> 4) << 8)) == 2560);
            if (argc >= 4 && (strcmp(argv[3], "1440p") == 0 || (strcmp(argv[3], "auto") == 0 && !qhd))) {
                c.width = 2560u; c.height = 1440u; c.pixelClockKHz = 244800u;
                c.hTotal = 2720u; c.hSyncStart = 2608u; c.hSyncEnd = 2640u;
                c.vTotal = 1500u; c.vSyncStart = 1443u; c.vSyncEnd = 1448u;
                c.syncFlags = 1u;
            } else {
                const uint8_t *d = c.edid + 54;
                const unsigned pclk = (unsigned)d[0] | ((unsigned)d[1] << 8);
                if (!pclk) { fprintf(stderr, "EDID DTD0 missing pixel clock\n"); return 1; }
                const unsigned ha  = (unsigned)d[2] | (((unsigned)d[4] >> 4) << 8);
                const unsigned hb  = (unsigned)d[3] | (((unsigned)d[4] & 15u) << 8);
                const unsigned va  = (unsigned)d[5] | (((unsigned)d[7] >> 4) << 8);
                const unsigned vb  = (unsigned)d[6] | (((unsigned)d[7] & 15u) << 8);
                const unsigned hso = (unsigned)d[8] | (((unsigned)d[11] >> 6) << 8);
                const unsigned hsw = (unsigned)d[9] | ((((unsigned)d[11] >> 4) & 3u) << 8);
                const unsigned vso = ((unsigned)d[10] >> 4) | ((((unsigned)d[11] >> 2) & 3u) << 4);
                const unsigned vsw = ((unsigned)d[10] & 15u) | (((unsigned)d[11] & 3u) << 4);
                c.width = ha; c.height = va; c.pixelClockKHz = pclk * 10u;
                c.hTotal = ha + hb; c.hSyncStart = ha + hso; c.hSyncEnd = ha + hso + hsw;
                c.vTotal = va + vb; c.vSyncStart = va + vso; c.vSyncEnd = va + vso + vsw;
                c.syncFlags = ((d[17] & 0x18u) == 0x18u) ? ((((d[17] >> 1) & 1u) | (((d[17] >> 2) & 1u) << 1))) : 1u;
            }
        }
        c.pitchPixels = (c.width + 63u) & ~63u;
        if (c.hTotal > 0u && c.vTotal > 0u)
            c.refreshMilliHz = (uint32_t)((uint64_t)c.pixelClockKHz * 1000000ull / ((uint64_t)c.hTotal * c.vTotal));
    } else if (strcmp(argv[1], "offline") != 0) {
        fprintf(stderr, "unknown command: %s\n", argv[1]);
        return 2;
    }

    if (sysctlbyname(oid, NULL, NULL, &c, sizeof(c)) != 0) { perror(oid); return 1; }
    show_cfg(&c);
    return 0;
}
