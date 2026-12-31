/*
 * ninpiadisp.c — Clean-room DCN 3.1.4 eDP/HDMI/DP status, DRR, Gamma, S0i3 snapshot & DDC/CI tool.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "ninpia/NinpiaKmdAbi.h"

/* DCN 3.1.4 public register dword offsets */
#define DCN_OTG0_CTRL        0x5001u
#define DCN_OTG0_HTOTAL      0x4FEAu
#define DCN_OTG0_VTOTAL      0x4FEFu
#define DCN_OTG0_VMIN        0x4FF3u
#define DCN_OTG0_VMAX        0x4FF4u
#define DCN_OTG0_VCTRL       0x4FF5u
#define DCN_OTG_STRIDE       0x00A7u
#define DCN_BL0_PWM_CNTL     0x5384u
#define DCN_MPCC_OGAM0_CTRL  0x41B0u
#define DCN_I2C_CONTROL      0x3480u
#define DCN_I2C_SW_STATUS    0x3484u
#define DCN_I2C_DATA         0x3488u

static io_connect_t open_kmd(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(NINPIA_SERVICE_NAME));
    if (!svc) return MACH_PORT_NULL;
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), NINPIA_UC_TYPE, &conn);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS) ? conn : MACH_PORT_NULL;
}

static int kmd_rreg(io_connect_t conn, uint32_t dw, uint32_t *val) {
    uint64_t in[2] = { dw, 1ull };
    uint32_t out[1] = { 0 };
    size_t sz = sizeof(out);
    kern_return_t kr = IOConnectCallMethod(conn, NINPIA_SEL_READ_REGS, in, 2, NULL, 0, NULL, NULL, out, &sz);
    if (kr != KERN_SUCCESS) return -1;
    *val = out[0];
    return 0;
}

static int kmd_wreg(io_connect_t conn, uint32_t dw, uint32_t val) {
    uint64_t in[3] = { dw, val, 0ull };
    uint64_t out[1] = { 0 };
    uint32_t outCnt = 1;
    return (IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_WRITE_REG, in, 3, out, &outCnt) == KERN_SUCCESS) ? 0 : -1;
}

static int cmd_status(io_connect_t conn) {
    for (uint32_t h = 0; h < 4u; h++) {
        uint32_t ctrl = 0, ht = 0, vt = 0, vmin = 0, vmax = 0;
        if (kmd_rreg(conn, DCN_OTG0_CTRL + h * DCN_OTG_STRIDE, &ctrl) != 0)
            return 1;
        (void)kmd_rreg(conn, DCN_OTG0_HTOTAL + h * DCN_OTG_STRIDE, &ht);
        (void)kmd_rreg(conn, DCN_OTG0_VTOTAL + h * DCN_OTG_STRIDE, &vt);
        (void)kmd_rreg(conn, DCN_OTG0_VMIN + h * DCN_OTG_STRIDE, &vmin);
        (void)kmd_rreg(conn, DCN_OTG0_VMAX + h * DCN_OTG_STRIDE, &vmax);
        printf("OTG%u: ctrl=0x%08x htotal=%u vtotal=%u drr_v=%u..%u\n",
               h, ctrl, ht + 1u, vt + 1u, vmin + 1u, vmax + 1u);
    }
    uint32_t bl = 0, ogam = 0;
    if (kmd_rreg(conn, DCN_BL0_PWM_CNTL, &bl) == 0 && kmd_rreg(conn, DCN_MPCC_OGAM0_CTRL, &ogam) == 0)
        printf("eDP0: bl_pwm=0x%08x mpcc_ogam0=0x%08x\n", bl, ogam);
    return 0;
}

static int cmd_edpsave(io_connect_t conn, const char *path) {
    static const uint32_t kSnapRegs[] = {
        DCN_OTG0_CTRL, DCN_OTG0_HTOTAL, DCN_OTG0_VTOTAL,
        DCN_OTG0_VMIN, DCN_OTG0_VMAX, DCN_OTG0_VCTRL, DCN_BL0_PWM_CNTL
    };
    FILE *fp = fopen(path, "w");
    if (!fp) return 1;
    for (size_t i = 0; i < sizeof(kSnapRegs) / sizeof(kSnapRegs[0]); i++) {
        uint32_t v = 0;
        if (kmd_rreg(conn, kSnapRegs[i], &v) == 0)
            fprintf(fp, "0x%05x 0x%08x\n", kSnapRegs[i], v);
    }
    fclose(fp);
    return 0;
}

static int cmd_edprestore(io_connect_t conn, const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 1;
    unsigned int reg = 0, val = 0;
    while (fscanf(fp, "%x %x", &reg, &val) == 2)
        (void)kmd_wreg(conn, reg, val);
    fclose(fp);
    return 0;
}

static int cmd_edpbl(io_connect_t conn, const char *hexVal) {
    uint32_t v = (uint32_t)strtoul(hexVal, NULL, 0);
    return kmd_wreg(conn, DCN_BL0_PWM_CNTL, v);
}

static int cmd_drr_set(const char *arg) {
    int hz = (strcmp(arg, "auto") == 0) ? 0 : atoi(arg);
    if (sysctlbyname("debug.ninpia_fb_drr_hz", NULL, NULL, &hz, sizeof(hz)) != 0) {
        perror("sysctl debug.ninpia_fb_drr_hz");
        return 1;
    }
    printf("ninpia_fb_drr_hz=%d\n", hz);
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "ninpiadisp — ninpia DCN 3.1.4 Display Utility\n"
            "Commands:\n"
            "  status                 Show OTG0..3 timings, DRR, backlight & gamma state\n"
            "  edpsave <file>         Snapshot live eDP DCN globals before S0i3 sleep\n"
            "  edprestore <file>      Restore eDP DCN globals after S0i3 wake\n"
            "  edpbl <0xVALUE>        Set eDP PWM backlight duty register\n"
            "  drr <48..120|auto>     Set DRR refresh override or auto ProMotion\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return (argc < 2) ? 2 : 0;
    }
    if (strcmp(argv[1], "drr") == 0 && argc >= 3)
        return cmd_drr_set(argv[2]);

    io_connect_t conn = open_kmd();
    if (!conn) {
        fprintf(stderr, "ninpiadisp: cannot open %s\n", NINPIA_SERVICE_NAME);
        return 1;
    }
    int rc = 2;
    if (strcmp(argv[1], "status") == 0) rc = cmd_status(conn);
    else if (strcmp(argv[1], "edpsave") == 0 && argc >= 3) rc = cmd_edpsave(conn, argv[2]);
    else if (strcmp(argv[1], "edprestore") == 0 && argc >= 3) rc = cmd_edprestore(conn, argv[2]);
    else if (strcmp(argv[1], "edpbl") == 0 && argc >= 3) rc = cmd_edpbl(conn, argv[2]);
    else usage();
    IOServiceClose(conn);
    return rc;
}
