/*
 * NinpiaBoardProfile.hpp — Multi-board AMD Phoenix / Hawk Point hardware auto-detection.
 *
 * Pure freestanding C++17 (zero FPU, zero heap, zero OS dependencies) so it compiles
 * cleanly inside XNU kexts (-mkernel -nostdinc), macOS userspace tools, and host
 * ASan+UBSan unit tests.
 *
 * Covers:
 *   - AMD Phoenix1 (1002:15BF: Radeon 780M / 760M), Phoenix2 (1002:15C8: Radeon 740M),
 *     and Hawk Point (1002:1900: Radeon 780M / 760M) PCI ID & CU-count auto-detection.
 *   - ACPI FADT (FACP) PM1a_EVT_BLK / PM_TMR_BLK / GPE0_BLK dynamic parsing with
 *     safe fallback to empirically-verified AMD Phoenix FCH ports (0x0800 / 0x0808 / 0x0820).
 *   - AMD Pink Sardine USB4 NHI1 (1022:1669) detection.
 *   - Integer-only EDID 1.4 panel capability parsing (resolution, refresh, VRR range,
 *     10-bit CIE chromaticity sRGB vs DCI-P3 gamut class, and 0xFC monitor name).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_BOARD_PROFILE_HPP
#define NINPIA_BOARD_PROFILE_HPP

#include <stddef.h>
#include <stdint.h>

namespace ninpia {

enum class AmdApuFamily : uint8_t {
    Unknown   = 0,
    Phoenix1  = 1,
    Phoenix2  = 2,
    HawkPoint = 3,
};

struct AmdGpuProfile {
    uint16_t     pciDevId;
    AmdApuFamily family;
    const char  *modelName;
    const char  *shortName;
    uint8_t      defaultCuCount;
    uint16_t     maxGfxClkMhz;
    uint8_t      gfxIpMajor;
    uint8_t      gfxIpMinor;
    uint8_t      gfxIpRev;
    uint8_t      vcnIpMajor;
    uint8_t      vcnIpMinor;
    uint8_t      vcnIpRev;
    uint8_t      dcnIpMajor;
    uint8_t      dcnIpMinor;
    uint8_t      dcnIpRev;
};

struct AcpiPmPorts {
    uint16_t pm1Sts;
    uint16_t pm1En;
    uint16_t pmTmr;
    uint16_t gpe0Sts;
    uint16_t gpe0En;
    uint32_t defaultGpeMask;
    bool     fromFadt;
};

struct EdidPanelProfile {
    bool     valid;
    uint16_t width;
    uint16_t height;
    uint16_t hTotal;
    uint16_t vTotal;
    uint32_t pixelClockKhz;
    uint16_t maxRefreshHz;
    uint16_t vrrMinHz;
    uint16_t vrrMaxHz;
    uint16_t mfgId;
    uint16_t redX10;
    uint16_t greenY10;
    bool     wideGamutP3;
    char     name[14];
};

static constexpr uint16_t kDefaultPm1Sts     = 0x0800u;
static constexpr uint16_t kDefaultPm1En      = 0x0802u;
static constexpr uint16_t kDefaultPmTmr      = 0x0808u;
static constexpr uint16_t kDefaultGpe0Sts    = 0x0820u;
static constexpr uint16_t kDefaultGpe0En     = 0x0824u;
static constexpr uint32_t kDefaultGpe0Mask   = (1u << 0x0Bu) | (1u << 0x0Eu); /* 0x4800 */

static inline bool isSupportedAmdApuGpu(uint16_t vendorId, uint16_t deviceId) {
    if (vendorId != 0x1002u)
        return false;
    return deviceId == 0x15BFu || deviceId == 0x15C8u || deviceId == 0x1900u;
}

static inline bool isAmdUsb4Nhi1(uint16_t vendorId, uint16_t deviceId) {
    return vendorId == 0x1022u && deviceId == 0x1669u;
}

static inline AmdGpuProfile detectAmdGpuProfile(uint16_t deviceId, uint8_t revId, uint32_t activeCuCount) {
    if (deviceId == 0x15BFu) {
        /* AMD Phoenix1 / Hawk Point GFX11.0.3:
         * 12 CU (rev 0xC1/0xC4/0xC5/0xC7/0xD1/0xD4/0xD5/0xD7) -> Radeon 780M;
         *  8 CU (rev 0xC2/0xC6/0xC8/0xD2/0xD6/0xD8 or activeCuCount <= 8) -> Radeon 760M. */
        const bool is760m = (activeCuCount >= 1u && activeCuCount <= 8u) ||
                            (activeCuCount == 0u &&
                             (revId == 0xC2u || revId == 0xC6u || revId == 0xC8u ||
                              revId == 0xD2u || revId == 0xD6u || revId == 0xD8u));
        const AmdApuFamily fam = (revId >= 0xD0u) ? AmdApuFamily::HawkPoint : AmdApuFamily::Phoenix1;
        if (is760m) {
            return {
                0x15BFu, fam, "AMD Radeon 760M", "760M",
                8u, 2600u, 11u, 0u, 3u, 4u, 0u, 2u, 3u, 1u, 4u
            };
        }
        return {
            0x15BFu, fam, "AMD Radeon 780M", "780M",
            12u, 2700u, 11u, 0u, 3u, 4u, 0u, 2u, 3u, 1u, 4u
        };
    }
    if (deviceId == 0x15C8u) {
        /* AMD Phoenix2 (Ryzen 5 7540U / 8540U): 4 CU GFX11.0.3 -> Radeon 740M */
        return {
            0x15C8u, AmdApuFamily::Phoenix2, "AMD Radeon 740M", "740M",
            4u, 2500u, 11u, 0u, 3u, 4u, 0u, 2u, 3u, 1u, 4u
        };
    }
    if (deviceId == 0x1900u) {
        /* AMD Hawk Point / GFX11.0.3 refresh (12 CU 780M or 8 CU 760M) */
        const bool is760m = (activeCuCount >= 1u && activeCuCount <= 8u);
        if (is760m) {
            return {
                0x1900u, AmdApuFamily::HawkPoint, "AMD Radeon 760M", "760M",
                8u, 2600u, 11u, 0u, 3u, 4u, 0u, 2u, 3u, 1u, 4u
            };
        }
        return {
            0x1900u, AmdApuFamily::HawkPoint, "AMD Radeon 780M", "780M",
            12u, 2700u, 11u, 0u, 3u, 4u, 0u, 2u, 3u, 1u, 4u
        };
    }
    return {
        deviceId, AmdApuFamily::Unknown, "AMD Radeon Graphics", "iGPU",
        8u, 2200u, 11u, 0u, 3u, 4u, 0u, 2u, 3u, 1u, 4u
    };
}

static inline uint32_t bpReadLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline AcpiPmPorts parseAcpiFadtPmPorts(const uint8_t *fadt, size_t len) {
    AcpiPmPorts p = {
        kDefaultPm1Sts, kDefaultPm1En, kDefaultPmTmr,
        kDefaultGpe0Sts, kDefaultGpe0En, kDefaultGpe0Mask,
        false
    };
    if (!fadt || len < 96u)
        return p;
    if (fadt[0] != 'F' || fadt[1] != 'A' || fadt[2] != 'C' || fadt[3] != 'P')
        return p;

    const uint32_t pm1aEvt = bpReadLe32(fadt + 56u);
    const uint32_t pmTmr   = bpReadLe32(fadt + 76u);
    const uint32_t gpe0Blk = bpReadLe32(fadt + 80u);
    const uint8_t  pm1Len  = fadt[88u];
    const uint8_t  gpe0Len = fadt[92u];

    bool gotPm1 = false;
    bool gotGpe = false;

    if (pm1aEvt >= 0x100u && pm1aEvt <= 0xFFE0u &&
        pm1Len >= 4u && pm1Len <= 16u && (pm1Len & 1u) == 0u) {
        p.pm1Sts = static_cast<uint16_t>(pm1aEvt);
        p.pm1En  = static_cast<uint16_t>(pm1aEvt + (pm1Len / 2u));
        gotPm1 = true;
    }
    if (pmTmr >= 0x100u && pmTmr <= 0xFFF8u) {
        p.pmTmr = static_cast<uint16_t>(pmTmr);
    }
    if (gpe0Blk >= 0x100u && gpe0Blk <= 0xFFE0u &&
        gpe0Len >= 4u && gpe0Len <= 32u && (gpe0Len & 1u) == 0u) {
        p.gpe0Sts = static_cast<uint16_t>(gpe0Blk);
        p.gpe0En  = static_cast<uint16_t>(gpe0Blk + (gpe0Len / 2u));
        gotGpe = true;
    }

    p.fromFadt = (gotPm1 && gotGpe);
    return p;
}

static inline EdidPanelProfile parseEdidPanelProfile(const uint8_t *edid, size_t len) {
    EdidPanelProfile out = {};
    if (!edid || len < 128u)
        return out;

    /* Standard EDID 1.3/1.4 8-byte header */
    static constexpr uint8_t kHdr[8] = { 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u };
    for (size_t i = 0; i < 8u; ++i) {
        if (edid[i] != kHdr[i])
            return out;
    }

    /* Base 128-byte checksum must sum to 0 mod 256 */
    uint32_t sum = 0u;
    for (size_t i = 0; i < 128u; ++i)
        sum += edid[i];
    if ((sum & 0xFFu) != 0u)
        return out;

    out.mfgId = static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8) | edid[9]);

    /* 10-bit CIE chromaticity (integer-only, scale 1024):
     * sRGB red_x ~= 0.640 (655), green_y ~= 0.600 (614);
     * DCI-P3 red_x ~= 0.680 (696), green_y ~= 0.690 (706). */
    const uint16_t rx10 = static_cast<uint16_t>((static_cast<uint32_t>(edid[27]) << 2) |
                                                ((static_cast<uint32_t>(edid[25]) >> 6) & 0x03u));
    const uint16_t gy10 = static_cast<uint16_t>((static_cast<uint32_t>(edid[30]) << 2) |
                                                (static_cast<uint32_t>(edid[25]) & 0x03u));
    out.redX10 = rx10;
    out.greenY10 = gy10;
    out.wideGamutP3 = (rx10 >= 660u && gy10 >= 670u);

    /* Preferred Detailed Timing Descriptor (bytes 54..71) */
    const uint16_t pclk10k = static_cast<uint16_t>(static_cast<uint32_t>(edid[54]) |
                                                   (static_cast<uint32_t>(edid[55]) << 8));
    if (pclk10k == 0u)
        return out;

    const uint16_t hAct   = static_cast<uint16_t>(static_cast<uint32_t>(edid[56]) |
                                                  ((static_cast<uint32_t>(edid[58]) & 0xF0u) << 4));
    const uint16_t hBlank = static_cast<uint16_t>(static_cast<uint32_t>(edid[57]) |
                                                  ((static_cast<uint32_t>(edid[58]) & 0x0Fu) << 8));
    const uint16_t vAct   = static_cast<uint16_t>(static_cast<uint32_t>(edid[59]) |
                                                  ((static_cast<uint32_t>(edid[61]) & 0xF0u) << 4));
    const uint16_t vBlank = static_cast<uint16_t>(static_cast<uint32_t>(edid[60]) |
                                                  ((static_cast<uint32_t>(edid[61]) & 0x0Fu) << 8));
    if (hAct == 0u || vAct == 0u)
        return out;

    out.width         = hAct;
    out.height        = vAct;
    out.hTotal        = static_cast<uint16_t>(hAct + hBlank);
    out.vTotal        = static_cast<uint16_t>(vAct + vBlank);
    out.pixelClockKhz = static_cast<uint32_t>(pclk10k) * 10u;

    const uint64_t totalPixels = static_cast<uint64_t>(out.hTotal) * static_cast<uint64_t>(out.vTotal);
    if (totalPixels > 0ull) {
        const uint64_t pclkHz = static_cast<uint64_t>(out.pixelClockKhz) * 1000ull;
        const uint64_t hz = (pclkHz + totalPixels / 2ull) / totalPixels;
        out.maxRefreshHz = (hz > 1000ull) ? 1000u : static_cast<uint16_t>(hz);
    }

    /* Walk 4 18-byte descriptor blocks for Display Range Limits (0xFD) & Monitor Name (0xFC) */
    for (size_t off = 54u; off <= 108u; off += 18u) {
        if (edid[off] != 0u || edid[off + 1u] != 0u || edid[off + 2u] != 0u)
            continue;
        const uint8_t tag = edid[off + 3u];
        if (tag == 0xFDu) {
            const uint8_t offFlags = edid[off + 4u];
            uint16_t vmin = edid[off + 5u];
            uint16_t vmax = edid[off + 6u];
            if ((offFlags & 0x03u) == 0x03u) vmin = static_cast<uint16_t>(vmin + 255u);
            if ((offFlags & 0x03u) >= 0x02u) vmax = static_cast<uint16_t>(vmax + 255u);
            if (vmin > 0u && vmax >= vmin) {
                out.vrrMinHz = vmin;
                out.vrrMaxHz = vmax;
            }
        } else if (tag == 0xFCu && out.name[0] == '\0') {
            size_t n = 0u;
            for (size_t j = 0u; j < 13u; ++j) {
                const uint8_t c = edid[off + 5u + j];
                if (c == 0x0Au || c == 0x00u)
                    break;
                out.name[n++] = (c >= 0x20u && c <= 0x7Eu) ? static_cast<char>(c) : ' ';
            }
            while (n > 0u && out.name[n - 1u] == ' ')
                --n;
            out.name[n] = '\0';
        }
    }

    out.valid = true;
    return out;
}

} /* namespace ninpia */

#endif /* NINPIA_BOARD_PROFILE_HPP */
