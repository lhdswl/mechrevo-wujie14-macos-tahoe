/*
 * ninpiaddc.c — Clean-room open-drain GPIO bit-banged I2C over AMD DCN 3.1.4 DDC2 pads
 *               for HDMI EDID read, HDMI 2.0 SCDC (0x54), and DDC/CI VCP brightness (0x37).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ninpia/NinpiaKmdAbi.h"

/* DCN 3.1.4 DC_GPIO_DDC2_{MASK,A,EN,Y} & HPD1 register dword offsets */
enum {
    kDdc2Mask = 0x5D94u,
    kDdc2A    = 0x5D95u,
    kDdc2En   = 0x5D96u,
    kDdc2Y    = 0x5D97u,
    kHpd1Sts  = 0x53DCu,
};

static io_connect_t gConn = MACH_PORT_NULL;
static uint32_t gEn = 0u;
static useconds_t gDelayUs = 20u;

static uint32_t rreg(uint32_t reg) {
    uint64_t in[2] = { reg, 1ull };
    uint32_t val = 0u;
    size_t sz = sizeof(val);
    (void)IOConnectCallMethod(gConn, NINPIA_SEL_READ_REGS, in, 2, NULL, 0, NULL, NULL, &val, &sz);
    return val;
}

static void wreg(uint32_t reg, uint32_t val) {
    uint64_t in[3] = { reg, val, 1ull };
    uint64_t out[1] = { 0ull };
    uint32_t outCnt = 1u;
    (void)IOConnectCallScalarMethod(gConn, NINPIA_SEL_PRIV_WRITE_REG, in, 3, out, &outCnt);
}

static void bit_delay(void) { usleep(gDelayUs); }

static void set_scl(int hi) {
    if (hi) gEn &= ~1u; else gEn |= 1u;
    wreg(kDdc2En, gEn);
    bit_delay();
    if (hi) {
        for (int i = 0; i < 2000 && !(rreg(kDdc2Y) & 1u); i++)
            usleep(10);
    }
}

static void set_sda(int hi) {
    if (hi) gEn &= ~0x100u; else gEn |= 0x100u;
    wreg(kDdc2En, gEn);
    bit_delay();
}

static int read_sda(void) { return (int)((rreg(kDdc2Y) >> 8) & 1u); }

static void i2c_start(void) { set_sda(1); set_scl(1); set_sda(0); set_scl(0); }
static void i2c_stop(void)  { set_sda(0); set_scl(1); set_sda(1); }

static int i2c_tx_byte(uint8_t b) {
    for (int i = 7; i >= 0; i--) {
        set_sda((b >> i) & 1);
        set_scl(1);
        set_scl(0);
    }
    set_sda(1);
    set_scl(1);
    int nack = read_sda();
    set_scl(0);
    return nack;
}

static uint8_t i2c_rx_byte(int sendAck) {
    uint8_t b = 0u;
    set_sda(1);
    for (int i = 0; i < 8; i++) {
        set_scl(1);
        b = (uint8_t)((b << 1) | (uint8_t)read_sda());
        set_scl(0);
    }
    set_sda(sendAck ? 0 : 1);
    set_scl(1);
    set_scl(0);
    set_sda(1);
    return b;
}

static void i2c_bus_recover(void) {
    set_sda(1);
    for (int i = 0; i < 9; i++) {
        if ((rreg(kDdc2Y) & 0x101u) == 0x101u) break;
        set_scl(0);
        set_scl(1);
    }
    i2c_stop();
    usleep(2000);
}

static int i2c_read(uint8_t addr7, uint8_t off, uint8_t *buf, int n) {
    i2c_start();
    if (i2c_tx_byte((uint8_t)(addr7 << 1))) { i2c_stop(); return -1; }
    if (i2c_tx_byte(off)) { i2c_stop(); return -2; }
    i2c_start();
    if (i2c_tx_byte((uint8_t)((addr7 << 1) | 1u))) { i2c_stop(); return -3; }
    for (int i = 0; i < n; i++) buf[i] = i2c_rx_byte(i < n - 1);
    i2c_stop();
    return 0;
}

static int i2c_read_stopstart(uint8_t addr7, uint8_t off, uint8_t *buf, int n) {
    i2c_start();
    if (i2c_tx_byte((uint8_t)(addr7 << 1))) { i2c_stop(); return -1; }
    if (i2c_tx_byte(off)) { i2c_stop(); return -2; }
    i2c_stop();
    usleep(100);
    i2c_start();
    if (i2c_tx_byte((uint8_t)((addr7 << 1) | 1u))) { i2c_stop(); return -3; }
    for (int i = 0; i < n; i++) buf[i] = i2c_rx_byte(i < n - 1);
    i2c_stop();
    return 0;
}

static int i2c_write(uint8_t addr7, uint8_t off, uint8_t val) {
    i2c_start();
    int rc = i2c_tx_byte((uint8_t)(addr7 << 1)) ? -1 :
             i2c_tx_byte(off) ? -2 :
             i2c_tx_byte(val) ? -3 : 0;
    i2c_stop();
    return rc;
}

static int edid_read_block(int blk, uint8_t *buf) {
    uint8_t seg = (uint8_t)(blk / 2);
    uint8_t off = (uint8_t)((blk & 1) * 128);
    if (seg == 0) {
        int rc = i2c_read(0x50, off, buf, 128);
        if (rc == -3) rc = i2c_read_stopstart(0x50, off, buf, 128);
        return rc;
    }
    i2c_start();
    if (i2c_tx_byte(0x30u << 1)) { i2c_stop(); return -1; }
    if (i2c_tx_byte(seg)) { i2c_stop(); return -2; }
    i2c_start();
    if (i2c_tx_byte(0x50u << 1)) { i2c_stop(); return -1; }
    if (i2c_tx_byte(off)) { i2c_stop(); return -2; }
    i2c_start();
    if (i2c_tx_byte((0x50u << 1) | 1u)) { i2c_stop(); return -3; }
    for (int i = 0; i < 128; i++) buf[i] = i2c_rx_byte(i < 127);
    i2c_stop();
    return 0;
}

/* DDC/CI (MCCS over I2C 0x37) */
static int ddcci_write(const uint8_t *payload, int n) {
    uint8_t chk = (uint8_t)(0x6Eu ^ 0x51u ^ (uint8_t)(0x80u | (uint8_t)n));
    i2c_start();
    int rc = i2c_tx_byte(0x37u << 1) ? -1 :
             i2c_tx_byte(0x51u) ? -2 :
             i2c_tx_byte((uint8_t)(0x80u | (uint8_t)n)) ? -3 : 0;
    for (int i = 0; i < n && !rc; i++) {
        chk ^= payload[i];
        if (i2c_tx_byte(payload[i])) rc = -4;
    }
    if (!rc && i2c_tx_byte(chk)) rc = -5;
    i2c_stop();
    return rc;
}

static int ddcci_vcp_get(uint8_t code, unsigned *cur, unsigned *maxv) {
    const uint8_t q[2] = { 0x01u, code };
    int rc = ddcci_write(q, 2);
    if (rc) return rc;
    usleep(50000);
    uint8_t b[11];
    i2c_start();
    if (i2c_tx_byte((0x37u << 1) | 1u)) { i2c_stop(); return -6; }
    for (int i = 0; i < 11; i++) b[i] = i2c_rx_byte(i < 10);
    i2c_stop();
    uint8_t chk = 0x50u;
    for (int i = 0; i < 10; i++) chk ^= b[i];
    if (chk != b[10] || b[2] != 0x02u || b[3] != 0u || b[4] != code) return -7;
    *maxv = ((unsigned)b[6] << 8) | b[7];
    *cur  = ((unsigned)b[8] << 8) | b[9];
    return 0;
}

static int ddcci_vcp_set(uint8_t code, unsigned val) {
    const uint8_t q[4] = { 0x03u, code, (uint8_t)(val >> 8), (uint8_t)val };
    return ddcci_write(q, 4);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: ninpiaddc edid [out.bin] | rd <addr7> <off> <n> | wr <addr7> <off> <val> | vcp <code> [val]\n");
        return 2;
    }
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(NINPIA_SERVICE_NAME));
    if (!svc || IOServiceOpen(svc, mach_task_self(), NINPIA_UC_TYPE, &gConn) != KERN_SUCCESS) {
        if (svc) IOObjectRelease(svc);
        fprintf(stderr, "ninpiaddc: cannot open %s\n", NINPIA_SERVICE_NAME);
        return 1;
    }
    IOObjectRelease(svc);

    const uint32_t m0 = rreg(kDdc2Mask);
    const uint32_t a0 = rreg(kDdc2A);
    const uint32_t e0 = rreg(kDdc2En);
    printf("DDC2: mask 0x%08x a 0x%x en 0x%x y 0x%x (HPD 0x%08x)\n", m0, a0, e0, rreg(kDdc2Y), rreg(kHpd1Sts));
    wreg(kDdc2A, 0u);
    gEn = 0u;
    wreg(kDdc2En, 0u);
    wreg(kDdc2Mask, m0 | 0x1111u);
    usleep(3000);

    int rc = 0;
    if (strcmp(argv[1], "edid") == 0) {
        static uint8_t edid[128 * 8];
        static const useconds_t delays[3] = { 20u, 60u, 120u };
        int nb = 1;
        rc = -1;
        for (int a = 0; a < 3; a++) {
            gDelayUs = delays[a];
            i2c_bus_recover();
            rc = edid_read_block(0, edid);
            if (rc == 0) {
                static const uint8_t hdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
                unsigned sum = 0u;
                for (int i = 0; i < 128; i++) sum += edid[i];
                if (memcmp(edid, hdr, 8) != 0 || (sum & 0xFFu) != 0u) rc = -4;
            }
            if (rc == 0) {
                nb = 1 + (edid[126] > 7 ? 7 : edid[126]);
                for (int b = 1; b < nb && rc == 0; b++)
                    rc = edid_read_block(b, edid + b * 128);
            }
            if (rc == 0) break;
            usleep(50000);
        }
        if (rc != 0) {
            printf("EDID read failed (%d)\n", rc);
        } else {
            printf("EDID: %d block(s), checksum ok\n", nb);
            if (argc > 2) {
                FILE *f = fopen(argv[2], "wb");
                if (f) { fwrite(edid, 1, (size_t)nb * 128u, f); fclose(f); }
            }
        }
    } else if (strcmp(argv[1], "rd") == 0 && argc >= 5) {
        if ((rreg(kDdc2Y) & 0x101u) != 0x101u) i2c_bus_recover();
        uint8_t b[64];
        int n = atoi(argv[4]);
        if (n < 1) n = 1;
        if (n > 64) n = 64;
        rc = i2c_read((uint8_t)strtoul(argv[2], NULL, 0), (uint8_t)strtoul(argv[3], NULL, 0), b, n);
        if (rc != 0) printf("read failed (%d)\n", rc);
        else {
            for (int i = 0; i < n; i++) printf("%02x ", b[i]);
            printf("\n");
        }
    } else if (strcmp(argv[1], "wr") == 0 && argc >= 5) {
        if ((rreg(kDdc2Y) & 0x101u) != 0x101u) i2c_bus_recover();
        rc = i2c_write((uint8_t)strtoul(argv[2], NULL, 0), (uint8_t)strtoul(argv[3], NULL, 0),
                       (uint8_t)strtoul(argv[4], NULL, 0));
        printf("write %s (%d)\n", rc ? "failed" : "ok", rc);
    } else if (strcmp(argv[1], "vcp") == 0 && argc >= 3) {
        if ((rreg(kDdc2Y) & 0x101u) != 0x101u) i2c_bus_recover();
        const uint8_t code = (uint8_t)strtoul(argv[2], NULL, 0);
        if (argc >= 4) {
            rc = ddcci_vcp_set(code, (unsigned)strtoul(argv[3], NULL, 0));
            printf("vcp 0x%02x set %s (%d)\n", code, rc ? "failed" : "ok", rc);
        } else {
            unsigned cur = 0u, maxv = 0u;
            for (int t = 0; t < 3 && (rc = ddcci_vcp_get(code, &cur, &maxv)) != 0; t++)
                usleep(100000);
            if (rc != 0) printf("vcp 0x%02x read failed (%d)\n", code, rc);
            else printf("vcp 0x%02x = %u max %u\n", code, cur, maxv);
        }
    } else {
        rc = 2;
    }

    wreg(kDdc2En, e0);
    wreg(kDdc2A, a0);
    wreg(kDdc2Mask, m0);
    IOServiceClose(gConn);
    return rc ? 1 : 0;
}
