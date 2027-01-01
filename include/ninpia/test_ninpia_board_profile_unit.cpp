/*
 * test_ninpia_board_profile_unit.cpp — ASan+UBSan unit tests for NinpiaBoardProfile.hpp.
 * SPDX-License-Identifier: MIT
 */
#include "ninpia/NinpiaBoardProfile.hpp"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void finalize_edid_checksum(uint8_t edid[128]) {
    uint32_t sum = 0u;
    for (int i = 0; i < 127; ++i) sum += edid[i];
    edid[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

int main(void) {
    /* 1. PCI ID + CU count + Rev ID detection across Phoenix1 / Phoenix2 / Hawk Point */
    assert(ninpia::isSupportedAmdApuGpu(0x1002u, 0x15BFu));
    assert(ninpia::isSupportedAmdApuGpu(0x1002u, 0x15C8u));
    assert(ninpia::isSupportedAmdApuGpu(0x1002u, 0x1900u));
    assert(!ninpia::isSupportedAmdApuGpu(0x8086u, 0x15BFu));
    assert(!ninpia::isSupportedAmdApuGpu(0x1002u, 0x73DFu));

    auto p780 = ninpia::detectAmdGpuProfile(0x15BFu, 0xC7u, 0u);
    assert(p780.family == ninpia::AmdApuFamily::Phoenix1);
    assert(strcmp(p780.modelName, "AMD Radeon 780M") == 0);
    assert(strcmp(p780.shortName, "780M") == 0);
    assert(p780.defaultCuCount == 12u && p780.maxGfxClkMhz == 2700u);

    auto p760Rev = ninpia::detectAmdGpuProfile(0x15BFu, 0xC6u, 0u);
    assert(strcmp(p760Rev.modelName, "AMD Radeon 760M") == 0);
    assert(p760Rev.defaultCuCount == 8u);

    /* Hardware-probed 12-CU 780M MUST override ambiguous revIds (0xC2/C6/C8/D2/D6/D8) */
    const uint8_t ambigRevs[] = {0xC2u, 0xC6u, 0xC8u, 0xD2u, 0xD6u, 0xD8u};
    for (uint8_t rev : ambigRevs) {
        auto p780Hw = ninpia::detectAmdGpuProfile(0x15BFu, rev, 12u);
        assert(strcmp(p780Hw.modelName, "AMD Radeon 780M") == 0);
        assert(p780Hw.defaultCuCount == 12u);
    }

    auto p760Cu = ninpia::detectAmdGpuProfile(0x15BFu, 0xC7u, 8u);
    assert(strcmp(p760Cu.modelName, "AMD Radeon 760M") == 0);

    auto p740 = ninpia::detectAmdGpuProfile(0x15C8u, 0xC1u, 4u);
    assert(p740.family == ninpia::AmdApuFamily::Phoenix2);
    assert(strcmp(p740.modelName, "AMD Radeon 740M") == 0);
    assert(p740.defaultCuCount == 4u);

    auto pHawk = ninpia::detectAmdGpuProfile(0x1900u, 0x01u, 12u);
    assert(pHawk.family == ninpia::AmdApuFamily::HawkPoint);
    assert(strcmp(pHawk.modelName, "AMD Radeon 780M") == 0);

    auto pUnk = ninpia::detectAmdGpuProfile(0x9999u, 0x00u, 0u);
    assert(pUnk.family == ninpia::AmdApuFamily::Unknown);
    assert(strcmp(pUnk.modelName, "AMD Radeon Graphics") == 0);

    /* 2. USB4 NHI1 detection */
    assert(ninpia::isAmdUsb4Nhi1(0x1022u, 0x1669u));
    assert(!ninpia::isAmdUsb4Nhi1(0x1022u, 0x15BAu));

    /* 3. ACPI FADT (FACP) parsing & fallback safety */
    auto fb = ninpia::parseAcpiFadtPmPorts(nullptr, 0u);
    assert(!fb.fromFadt);
    assert(fb.pm1Sts == 0x0800u && fb.pm1En == 0x0802u);
    assert(fb.pmTmr == 0x0808u && fb.gpe0Sts == 0x0820u && fb.gpe0En == 0x0824u);

    uint8_t facp[128] = {};
    facp[0] = 'F'; facp[1] = 'A'; facp[2] = 'C'; facp[3] = 'P';
    /* Non-default board ports: PM1a=0x1800(len=4), PM_TMR=0x1808, GPE0=0x1820(len=8) */
    facp[56] = 0x00u; facp[57] = 0x18u;
    facp[76] = 0x08u; facp[77] = 0x18u;
    facp[80] = 0x20u; facp[81] = 0x18u;
    facp[88] = 4u;
    facp[92] = 8u;
    auto parsed = ninpia::parseAcpiFadtPmPorts(facp, sizeof(facp));
    assert(parsed.fromFadt);
    assert(parsed.pm1Sts == 0x1800u && parsed.pm1En == 0x1802u);
    assert(parsed.pmTmr == 0x1808u);
    assert(parsed.gpe0Sts == 0x1820u && parsed.gpe0En == 0x1824u);

    /* Corrupt/bad signature must fall back safely */
    facp[0] = 'X';
    auto badSig = ninpia::parseAcpiFadtPmPorts(facp, sizeof(facp));
    assert(!badSig.fromFadt && badSig.pm1Sts == 0x0800u);

    /* 4. EDID 1.4 panel capability parsing (Tianma TL140ADXP24-0 2880x1800@120Hz sRGB + VRR 48..120) */
    uint8_t edid[128] = {};
    const uint8_t hdr[8] = { 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u };
    memcpy(edid, hdr, 8u);
    edid[8] = 0x51u; edid[9] = 0xE1u; /* TMA */
    /* sRGB chromaticity: red_x = 0.640 (655 = 0x28F -> hi=0xA3, lo=3), green_y = 0.600 (614 = 0x266 -> hi=0x99, lo=2) */
    edid[25] = static_cast<uint8_t>((3u << 6) | 2u);
    edid[27] = 0xA3u;
    edid[30] = 0x99u;
    /* DTD0: 2880x1800@60Hz base block (120Hz lives in DisplayID ext; 16-bit pclk max is 655.35 MHz):
     * hBlank=160 (hTot=3040), vBlank=89 (vTot=1889), pclk=344.55 MHz (34455 * 10kHz -> 60.00 Hz). */
    edid[54] = static_cast<uint8_t>(34455u & 0xFFu);
    edid[55] = static_cast<uint8_t>((34455u >> 8) & 0xFFu);
    edid[56] = static_cast<uint8_t>(2880u & 0xFFu);
    edid[57] = static_cast<uint8_t>(160u & 0xFFu);
    edid[58] = static_cast<uint8_t>(((2880u >> 4) & 0xF0u) | ((160u >> 8) & 0x0Fu));
    edid[59] = static_cast<uint8_t>(1800u & 0xFFu);
    edid[60] = static_cast<uint8_t>(89u & 0xFFu);
    edid[61] = static_cast<uint8_t>(((1800u >> 4) & 0xF0u) | ((89u >> 8) & 0x0Fu));
    /* Descriptor 1 (offset 72): 0xFD Display Range Limits (48..120 Hz) */
    edid[75] = 0xFDu; edid[77] = 48u; edid[78] = 120u;
    /* Descriptor 2 (offset 90): 0xFC Monitor Name ("TL140ADXP24-0") */
    edid[93] = 0xFCu;
    memcpy(edid + 95, "TL140ADXP24-0", 13u);
    finalize_edid_checksum(edid);

    auto ep = ninpia::parseEdidPanelProfile(edid, sizeof(edid));
    assert(ep.valid);
    assert(ep.width == 2880u && ep.height == 1800u);
    assert(ep.hTotal == 3040u && ep.vTotal == 1889u);
    assert(ep.maxRefreshHz == 60u);
    assert(ep.vrrMinHz == 48u && ep.vrrMaxHz == 120u);
    assert(!ep.wideGamutP3);
    assert(strcmp(ep.name, "TL140ADXP24-0") == 0);

    /* DCI-P3 panel chromaticity check: red_x = 0.680 (696 = 0x2B8 -> hi=0xAE), green_y = 0.690 (706 = 0x2C2 -> hi=0xB0) */
    edid[25] = 0x02u;
    edid[27] = 0xAEu;
    edid[30] = 0xB0u;
    finalize_edid_checksum(edid);
    auto epP3 = ninpia::parseEdidPanelProfile(edid, sizeof(edid));
    assert(epP3.valid && epP3.wideGamutP3);

    /* Bad checksum must reject cleanly */
    edid[127] ^= 0x01u;
    assert(!ninpia::parseEdidPanelProfile(edid, sizeof(edid)).valid);

    printf("PASS: test_ninpia_board_profile_unit (GPU 780M/760M/740M, FADT PM1/GPE0, USB4 NHI1, EDID 1.4)\n");
    return 0;
}
