/*
 * ninpiadmub.c — Clean-room AMD DCN 3.1.4 DMUB firmware loader, mailbox, DP AUX/link-train,
 *                and True S0i3 zero-flash eDP cold-wake engine over NinpiaKMD ABI v1.12.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <IOKit/IOKitLib.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>
#include "ninpia/NinpiaKmdAbi.h"

static io_connect_t conn;
static int logfd = -1, logsync;

static void say(const char *fmt, ...) {
   char b[1024]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b - 1, fmt, ap); va_end(ap);
   if (n < 0) n = 0;
   if (n >= (int)sizeof(b) - 1) n = (int)sizeof(b) - 2;
   b[n++] = '\n'; fwrite(b, 1, n, stdout); fflush(stdout);
   if (logfd >= 0) { write(logfd, b, n); if (logsync) { fsync(logfd); fcntl(logfd, F_FULLFSYNC); } }
}
static int open_kext(void) {
   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(NINPIA_SERVICE_NAME));
   if (!svc) { fprintf(stderr, "ninpiadmub: %s not found\n", NINPIA_SERVICE_NAME); return -1; }
   kern_return_t kr = IOServiceOpen(svc, mach_task_self(), NINPIA_UC_TYPE, &conn);
   IOObjectRelease(svc);
   uint64_t hout[4]; uint32_t hn = 4;
   if (kr == 0) kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_HANDSHAKE, NULL, 0, hout, &hn);
   if (kr) { fprintf(stderr, "ninpiadmub: open failed 0x%x\n", kr); return -1; }
   return 0;
}
static uint32_t rd(uint32_t reg) {
   uint64_t in[2] = {reg, 1ull}; uint32_t v = 0; size_t sz = sizeof(v);
   IOConnectCallMethod(conn, NINPIA_SEL_READ_REGS, in, 2, NULL, 0, NULL, NULL, &v, &sz);
   return v;
}
static int quiet;
static void wr(uint32_t reg, uint32_t val, const char *name) {
   if (!quiet) say("w %-28s 0x%05x = 0x%08x", name, reg, val);
   uint64_t in[3] = {reg, val, 1ull}, out[1] = {0}; uint32_t n = 1;
   IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_WRITE_REG, in, 3, out, &n);
}
static void vw(uint64_t off, uint32_t v) {
   uint64_t in[3] = {1ull, off, (uint64_t)v};
   IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_VRAM_RW, in, 3, NULL, NULL);
}
static uint32_t vr(uint64_t off) {
   uint64_t in[3] = {0ull, off, 1ull}; uint32_t v = 0; size_t sz = sizeof(v);
   IOConnectCallMethod(conn, NINPIA_SEL_PRIV_VRAM_RW, in, 3, NULL, 0, NULL, NULL, &v, &sz);
   return v;
}

// VRAM (offsets in BAR0; MC address = 0x80_0000_0000 + offset), above mesboot's areas (which end at 0x2578000)
#define FBHI   0x80u
#define CW3_O  0x2800000u   // VBIOS copy, 0x4200
#define CW4_O  0x2810000u   // inbox1 0x2000 + outbox1 0x2000
#define CW5_O  0x2820000u   // trace buffer / region 5, 0x10040
#define CW6_O  0x2840000u   // firmware state, 0xcd00
// DMCUB registers (dword index)
enum { INBOX1_BASE = 0x3694, INBOX1_SIZE, INBOX1_WPTR, INBOX1_RPTR, OUTBOX0_BASE, OUTBOX0_SIZE, OUTBOX0_WPTR, OUTBOX0_RPTR,
       OUTBOX1_BASE, OUTBOX1_SIZE, OUTBOX1_WPTR, OUTBOX1_RPTR,
       SCRATCH0 = 0x36a3, SCRATCH1 = 0x36a4, SCRATCH7 = 0x36aa, SCRATCH14 = 0x36b1, SCRATCH15 = 0x36b2, CNTL = 0x36b6, GPINT1 = 0x36b8, CNTL2 = 0x36c0,
       R5_OFF = 0x3658, R5_OFFH = 0x3659, R5_TOP = 0x3662, MMHUBBUB_SOFT_RESET = 0x3802 };

static void status(void) {
   say("DMCUB_CNTL 0x%08x CNTL2 0x%08x SCRATCH0 0x%08x SCRATCH1(fw ver) 0x%08x SCRATCH14 0x%08x SCRATCH15 0x%08x", rd(CNTL), rd(CNTL2), rd(SCRATCH0), rd(SCRATCH1), rd(SCRATCH14), rd(SCRATCH15));
   say("inbox1 base 0x%08x size 0x%x wptr 0x%x rptr 0x%x | outbox1 base 0x%08x wptr 0x%x rptr 0x%x", rd(INBOX1_BASE), rd(INBOX1_SIZE), rd(INBOX1_WPTR), rd(INBOX1_RPTR), rd(OUTBOX1_BASE), rd(OUTBOX1_WPTR), rd(OUTBOX1_RPTR));
   say("CW3 off 0x%08x:%x base 0x%08x top 0x%08x | CW4 off 0x%08x base 0x%08x top 0x%08x", rd(0x367b), rd(0x367c), rd(0x3668), rd(0x3670), rd(0x367d), rd(0x3669), rd(0x3671));
   say("HPD2 0x%08x  DIG1_BE_EN 0x%08x  CC_DC_PIPE_DIS 0x%08x", rd(0x53dc), rd(0x5672), rd(0x358a));
}

static int start(const char *vbios) {
   FILE *f = fopen(vbios, "rb"); if (!f) { perror(vbios); return 1; }
   static uint8_t vb[0x4200]; size_t n = fread(vb, 1, sizeof vb, f); fclose(f);
   say("== start: vbios %zu bytes", n);
   status();
   say("clear and fill VRAM windows");
   for (uint32_t o = 0; o < 0x4200; o += 4) { uint32_t v; memcpy(&v, vb + o, 4); vw(CW3_O + o, v); }
   for (uint32_t o = 0; o < 0x4000; o += 4) vw(CW4_O + o, 0);
   for (uint32_t o = 0; o < 0x11000; o += 4) vw(CW5_O + o, 0);
   for (uint32_t o = 0; o < 0xd000; o += 4) vw(CW6_O + o, 0);
   say("vram check: cw3[0]=0x%08x (file 0x%02x%02x%02x%02x le)", vr(CW3_O), vb[3], vb[2], vb[1], vb[0]);
   // dmub_dcn31_reset: ask the running firmware to stop, then force the reset
   if (!(rd(CNTL2) & 1)) {
      wr(GPINT1, 0x80020000, "GPINT STOP_FW");
      for (int i = 0; i < 100 && (rd(GPINT1) & 0x80000000u); i++) usleep(1000);
      say("gpint after stop: datain 0x%08x", rd(GPINT1));
      usleep(30000);
   }
   wr(CNTL2, rd(CNTL2) | 1, "DMCUB_CNTL2 soft reset");
   wr(CNTL, rd(CNTL) & ~0x10000u, "DMCUB_CNTL enable=0");
   wr(MMHUBBUB_SOFT_RESET, rd(MMHUBBUB_SOFT_RESET) | 1, "MMHUBBUB_SOFT_RESET dmuif=1");
   wr(INBOX1_RPTR, 0, "INBOX1_RPTR"); wr(INBOX1_WPTR, 0, "INBOX1_WPTR"); wr(OUTBOX1_RPTR, 0, "OUTBOX1_RPTR"); wr(OUTBOX1_WPTR, 0, "OUTBOX1_WPTR");
   wr(OUTBOX0_RPTR, 0, "OUTBOX0_RPTR"); wr(OUTBOX0_WPTR, 0, "OUTBOX0_WPTR"); wr(SCRATCH0, 0, "SCRATCH0"); wr(GPINT1, 0, "GPINT_DATAIN1");
   // windows: OFFSET = low 32 bits of the MC address, OFFSET_HIGH = 0x80, BASE/TOP as Linux
   wr(0x367b, CW3_O, "CW3_OFFSET"); wr(0x367c, FBHI, "CW3_OFFSET_HIGH"); wr(0x3668, 0x63000000, "CW3_BASE"); wr(0x3670, 0x83004200, "CW3_TOP");
   wr(0x367d, CW4_O, "CW4_OFFSET"); wr(0x367e, FBHI, "CW4_OFFSET_HIGH"); wr(0x3669, 0x64000000, "CW4_BASE"); wr(0x3671, 0x84004000, "CW4_TOP");
   wr(0x367f, CW5_O, "CW5_OFFSET"); wr(0x3680, FBHI, "CW5_OFFSET_HIGH"); wr(0x366a, 0x65000000, "CW5_BASE"); wr(0x3672, 0x85010040, "CW5_TOP");
   wr(R5_OFF, CW5_O, "REGION5_OFFSET"); wr(R5_OFFH, FBHI, "REGION5_OFFSET_HIGH"); wr(R5_TOP, 0x8001003f, "REGION5_TOP");
   wr(0x3681, CW6_O, "CW6_OFFSET"); wr(0x3682, FBHI, "CW6_OFFSET_HIGH"); wr(0x366b, 0x66000000, "CW6_BASE"); wr(0x3673, 0x8600cd00, "CW6_TOP");
   wr(OUTBOX0_BASE, 0xa0000010, "OUTBOX0_BASE"); wr(OUTBOX0_SIZE, 0x00010030, "OUTBOX0_SIZE");
   wr(INBOX1_BASE, 0x64000000, "INBOX1_BASE"); wr(INBOX1_SIZE, 0x2000, "INBOX1_SIZE");
   wr(OUTBOX1_BASE, 0x64002000, "OUTBOX1_BASE"); wr(OUTBOX1_SIZE, 0x2000, "OUTBOX1_SIZE");
   wr(SCRATCH14, 0x08000280, "SCRATCH14 boot options");
   wr(MMHUBBUB_SOFT_RESET, rd(MMHUBBUB_SOFT_RESET) & ~1u, "MMHUBBUB_SOFT_RESET dmuif=0");
   wr(SCRATCH15, 0, "SCRATCH15");
   wr(CNTL, (rd(CNTL) & ~0x100000u) | 0x10000u, "DMCUB_CNTL enable=1");
   wr(CNTL2, rd(CNTL2) & ~1u, "DMCUB_CNTL2 release reset");
   uint32_t s = 0;
   for (int i = 0; i < 500; i++) { s = rd(SCRATCH0); if ((s & 3) == 3) break; usleep(1000); }
   say("boot status SCRATCH0 = 0x%08x (%s)", s, (s & 3) == 3 ? "DAL firmware running, mailbox ready" : "NOT up");
   status();
   return (s & 3) == 3 ? 0 : 2;
}

static int cmdw(const uint64_t *w);
static int cmd(int argc, char **argv) {
   uint64_t w[8] = {0};
   for (int i = 0; i < argc && i < 8; i++) w[i] = strtoull(argv[i], NULL, 16);
   return cmdw(w);
}
static int cmdw(const uint64_t *w) {
   uint32_t wp = rd(INBOX1_WPTR), rp = rd(INBOX1_RPTR), sz = rd(INBOX1_SIZE);
   if (!sz || sz > 0x2000u || wp >= sz || (wp & 0x3fu) != 0 || wp != rp) {
      say("inbox not idle/invalid: wptr 0x%x rptr 0x%x size 0x%x", wp, rp, sz);
      return 1;
   }
   say("cmd at 0x%x: %016llx %016llx %016llx %016llx", wp, w[0], w[1], w[2], w[3]);
   for (int i = 0; i < 8; i++) { vw(CW4_O + wp + i * 8, (uint32_t)w[i]); vw(CW4_O + wp + i * 8 + 4, (uint32_t)(w[i] >> 32)); }
   (void)vr(CW4_O + wp);
   uint32_t nw = (wp + 0x40) % sz;
   wr(INBOX1_WPTR, nw, "INBOX1_WPTR");
   int i; for (i = 0; i < 2000 && rd(INBOX1_RPTR) != nw; i++) usleep(500);
   say("rptr 0x%x after %d polls (%s); reply words: %08x%08x %08x%08x", rd(INBOX1_RPTR), i, rd(INBOX1_RPTR) == nw ? "consumed" : "TIMEOUT",
       vr(CW4_O + wp + 4), vr(CW4_O + wp), vr(CW4_O + wp + 12), vr(CW4_O + wp + 8));
   return rd(INBOX1_RPTR) == nw ? 0 : 2;
}

// run <plan>: one step per line, logged before it runs:  w <reg> <val> <name> | d <w0> <w1> [..w7] | p <reg> <mask> <val> <name> (poll) | s <ms>
static int run(const char *path) {
   FILE *f = fopen(path, "r"); if (!f) { perror(path); return 1; }
   char line[512]; int n = 0;
   while (fgets(line, sizeof line, f)) {
      char op = line[0]; n++;
      if (op == 'w') { unsigned reg, val; char name[128] = ""; if (sscanf(line + 1, "%x %x %127s", &reg, &val, name) >= 2) wr(reg, val, name); }
      else if (op == 'd') {
         char *argvv[8]; int c = 0; char *tok = strtok(line + 1, " \n");
         while (tok && c < 8) { argvv[c++] = tok; tok = strtok(NULL, " \n"); }
         if (cmd(c, argvv)) { say("plan line %d: DMUB command not consumed, stopping", n); fclose(f); return 2; }
      } else if (op == 'p') {
         unsigned reg = 0, mask = 0, val = 0; char name[128] = "";
         if (sscanf(line + 1, "%x %x %x %127s", &reg, &mask, &val, name) >= 3) {
            int i; uint32_t v = 0; for (i = 0; i < 400; i++) { v = rd(reg); if ((v & mask) == val) break; usleep(500); }
            say("p %-28s 0x%05x = 0x%08x after %d polls%s", name, reg, v, i, i == 400 ? " (TIMEOUT)" : "");
         }
      } else if (op == 's') {
         long ms = strtol(line + 1, NULL, 10);
         if (ms > 0) { if (ms > 60000) ms = 60000; usleep((useconds_t)ms * 1000u); }
      }
      else if (op == '#') { line[strcspn(line, "\n")] = 0; say("%s", line); }
   }
   fclose(f); say("plan done: %d lines", n); return 0;
}

// ---- DisplayPort on USB-C ports (DP_PORT=2: UNIPHY_C/DIG2/DP2/AUX2/DDC3/HPD2 0x53e4; DP_PORT=3: UNIPHY_D/DIG3/DP3/AUX3/DDC4/HPD3 0x53ec) ----
enum { AUX_CTRL_5 = 0x5ddd };
static int g_dp_port = 2;
static uint32_t dp_aux_base(void) { return g_dp_port == 3 ? 0x5464u : 0x5448u; }
static uint32_t dp_ddc_base(void) { return g_dp_port == 3 ? 0x5d9cu : 0x5d98u; }
static uint32_t dp_aux_i2c_mask(void) { return g_dp_port == 3 ? 0x8000u : 0x4000u; }
static uint32_t dp_hpd_reg(void) { return g_dp_port == 3 ? 0x53ecu : 0x53e4u; }
static uint32_t dp_reg(uint32_t r2) { return r2 + (g_dp_port == 3 ? 0x100u : 0u); }
static void aux_init(void) {
   const uint32_t ax = dp_aux_base(), ddc = dp_ddc_base();
   quiet = 1;
   wr(ddc + 0, 0xcf411010u, ""); wr(ddc + 1, 0, ""); wr(ddc + 2, 0, ""); wr(AUX_CTRL_5, rd(AUX_CTRL_5) & ~dp_aux_i2c_mask(), "");
   const uint32_t aux_ctl = g_dp_port == 3 ? 0x01340001u : 0x01240001u;
   if (rd(ax + 0) != aux_ctl) wr(ax + 0, aux_ctl, "");
   wr(ax + 11, 0x00004510u, "");
   quiet = 0;
}
// one AUX transaction; returns the reply byte (>> 4: 0 ACK, 1 NACK, 2 DEFER, 4 I2C NACK, 8 I2C DEFER), < 0 on failure
static int aux_xfer(unsigned cmd4, uint32_t addr, const uint8_t *w, int wlen, int rlen, uint8_t *r, int *got, int addr_only) {
   const uint32_t ax = dp_aux_base();
   const uint32_t sw_ctl = ax + 1, arb_ctl = ax + 2, int_ctl = ax + 3, sw_sts = ax + 4, sw_data = ax + 6;
   int rc = -1; quiet = 1; if (got) *got = 0;
   wr(arb_ctl, 0x10000, "");
   int i; for (i = 0; i < 200 && (rd(arb_ctl) & 0xc) != 0x4; i++) usleep(50);
   if (i == 200) { quiet = 0; say("aux(port %d): engine not granted (0x%x)", g_dp_port, rd(arb_ctl)); return -2; }
   wr(int_ctl, 0x42, "");
   for (i = 0; i < 200 && (rd(sw_sts) & 1); i++) usleep(50);
   const int n = 3 + (addr_only ? 0 : 1) + wlen;
   wr(sw_ctl, (uint32_t)n << 16, "");
   wr(sw_data, 0x80000000u | ((cmd4 << 4 | ((addr >> 16) & 0xf)) << 8), "");
   wr(sw_data, ((addr >> 8) & 0xff) << 8, ""); wr(sw_data, (addr & 0xff) << 8, "");
   if (!addr_only) wr(sw_data, (uint32_t)((wlen ? wlen : rlen) - 1) << 8, "");
   for (i = 0; i < wlen; i++) wr(sw_data, (uint32_t)w[i] << 8, "");
   wr(sw_ctl, (uint32_t)n << 16 | 1, "");
   uint32_t st = 0; for (i = 0; i < 2000; i++) { st = rd(sw_sts); if (st & 1) break; usleep(10); }
   if (!(st & 1)) rc = -3;                       // no DONE
   else if (st & 0x200) rc = -4;                 // HPD_DISCON
   else if (st & 0x00f0f0f0u & ~0u && ((st >> 24) & 0x1f) == 0) rc = -5;   // error bits and no reply
   else {
      const int cnt = (st >> 24) & 0x1f;
      const int maxr = (r && rlen > 0) ? (rlen < 16 ? rlen : 16) : 0;
      wr(sw_data, 0x80000001u, "");
      rc = (rd(sw_data) >> 8) & 0xff;
      for (i = 0; i + 1 < cnt && i < 16; i++) { const uint8_t b = (rd(sw_data) >> 8) & 0xff; if (i < maxr) r[i] = b; }
      if (got) *got = (i < maxr) ? i : maxr;
   }
   wr(arb_ctl, 0x20004, "");
   quiet = 0;
   if (rc < 0) say("aux(port %d): transaction failed (%d, status 0x%08x)", g_dp_port, rc, st);
   return rc;
}
static int dpcd_rd(uint32_t addr, uint8_t *b, int n) {
   for (int done = 0; done < n; ) {
      int k = n - done > 16 ? 16 : n - done, got = 0, rep = -1;
      for (int t = 0; t < 8; t++) { rep = aux_xfer(9, addr + done, NULL, 0, k, b + done, &got, 0); if (rep < 0 || (rep >> 4) != 2) break; usleep(1000); }
      if (rep < 0 || (rep >> 4) != 0 || got <= 0) { say("dpcd read 0x%05x failed (reply 0x%02x)", addr + done, rep); return -1; }
      done += got;
   }
   return 0;
}
static int dpcd_wr(uint32_t addr, const uint8_t *b, int n) {
   int rep = -1;
   for (int t = 0; t < 8; t++) { rep = aux_xfer(8, addr, b, n, 0, NULL, NULL, 0); if (rep < 0 || (rep >> 4) != 2) break; usleep(1000); }
   if (rep < 0 || (rep >> 4) != 0) { say("dpcd write 0x%05x failed (reply 0x%02x)", addr, rep); return -1; }
   return 0;
}
static int dpcd_wr1(uint32_t addr, uint8_t v) { return dpcd_wr(addr, &v, 1); }
// EDID through I2C-over-AUX (address 0x50), 16 bytes a transaction; DEFERs are repeated
static uint32_t i2c_addr = 0x50;
static int i2c_aux(unsigned cmd4, const uint8_t *w, int wlen, int rlen, uint8_t *r, int *got, int addr_only) {
   int rep = -1;
   for (int t = 0; t < 30; t++) { rep = aux_xfer(cmd4, i2c_addr, w, wlen, rlen, r, got, addr_only); if (rep < 0 || !((rep >> 4) & 0xa)) break; usleep(800); }
   return rep;
}
// DDC/CI (monitor control, I2C address 0x37) through I2C-over-AUX: read or set a VCP feature (0x10 brightness, 0x62 volume)
static int aux_vcp(unsigned code, int set, unsigned val) {
   aux_init(); i2c_addr = 0x37;
   uint8_t q[8]; int n;
   if (set) { q[0] = 0x51; q[1] = 0x84; q[2] = 0x03; q[3] = (uint8_t)code; q[4] = (uint8_t)(val >> 8); q[5] = (uint8_t)val; n = 6; }
   else { q[0] = 0x51; q[1] = 0x82; q[2] = 0x01; q[3] = (uint8_t)code; n = 4; }
   uint8_t chk = 0x6e; for (int i = 0; i < n; i++) chk ^= q[i]; q[n++] = chk;
   int rc = i2c_aux(0, q, n, 0, NULL, NULL, 0);
   if (set) { printf("vcp 0x%02x set %s (%d)\n", code, rc ? "failed" : "ok", rc); i2c_addr = 0x50; return rc ? 1 : 0; }
   if (rc) { printf("vcp 0x%02x read failed (%d)\n", code, rc); i2c_addr = 0x50; return 1; }
   usleep(50000);
   uint8_t b[16] = {0}; int got = 0;
   rc = i2c_aux(1, NULL, 0, 11, b, &got, 0);
   i2c_addr = 0x50;
   if (rc || got < 11) { printf("vcp 0x%02x read failed (%d, %d bytes)\n", code, rc, got); return 1; }
   chk = 0x50; for (int i = 0; i < 10; i++) chk ^= b[i];
   if (chk != b[10] || b[2] != 0x02 || b[3] != 0 || b[4] != code) { printf("vcp 0x%02x read failed (%d, %d bytes)\n", code, rc, got); return 1; }
   printf("vcp 0x%02x = %u max %u\n", code, b[8] << 8 | b[9], b[6] << 8 | b[7]);
   return 0;
}
static int aux_edid(const char *path) {
   static uint8_t e[1024]; int blocks = 1;
   memset(e, 0, sizeof e);
   aux_init();
   for (int b = 0; b < blocks && b < 8; b++) {
      uint8_t off = (uint8_t)(b * 128);
      if (i2c_aux(4, &off, 1, 0, NULL, NULL, 0) != 0) { say("EDID: offset write for block %d not acknowledged", b); return 1; }
      for (int done = 0; done < 128; ) {
         int req = (128 - done < 16) ? (128 - done) : 16;
         int got = 0; if (i2c_aux(5, NULL, 0, req, e + b * 128 + done, &got, 0) != 0 || got <= 0) { say("EDID: read failed at %d", b * 128 + done); return 1; }
         done += got;
      }
      i2c_aux(1, NULL, 0, 0, NULL, NULL, 1);     // address-only, no MOT: I2C stop
      if (b == 0) {
         blocks += e[126];
         if (blocks > 8) blocks = 8;
      }
   }
   unsigned sum = 0; for (int i = 0; i < 128; i++) sum += e[i];
   say("EDID: %d block(s), header %02x%02x%02x%02x%02x%02x%02x%02x, block 0 checksum %s", blocks, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], (sum & 0xff) ? "BAD" : "ok");
   if (path) { FILE *f = fopen(path, "wb"); if (f) { fwrite(e, 1, (size_t)blocks * 128, f); fclose(f); } }
   return (sum & 0xff) ? 1 : 0;
}
static int tx_cmd(unsigned action, unsigned laneset, unsigned lanes, unsigned rate) {
   // DIG1_TRANSMITTER_CONTROL: port 2 = UNIPHY_C (phy=2, hpd=3, conn=0x13); port 3 = UNIPHY_D (phy=3, hpd=4, conn=0x13)
   const uint64_t phy = (g_dp_port == 3) ? 3ull : 2ull;
   const uint64_t hpd = (g_dp_port == 3) ? 4ull : 3ull;
   const uint64_t sym = (uint64_t)rate * 2700;
   uint64_t w[8] = {0};
   w[0] = (0x000000003c000180ull | (phy << 32)) | (uint64_t)action << 40 | (uint64_t)laneset << 48 | (uint64_t)lanes << 56;
   w[1] = action == 1  ? (0xf400000000000000ull | (hpd << 32) | sym)
        : action == 11 ? (0xf613000000000000ull | (hpd << 32) | sym)
        :                (0xf413000000000000ull | (hpd << 32));
   if (action == 0) w[0] = 0x000000003c000180ull | (phy << 32);
   return cmdw(w);
}
static int vbios_smu_send(uint32_t msg, uint32_t arg);

// dptrain [lanes rate]: PHY on and DP 1.2/1.4 link training (CR with TPS1, EQ with TPS4/TPS3/TPS2),
// trying 4-lane HBR2 and 2-lane HBR3 first and falling back cleanly to 2-lane / 1-lane lower rates.
static int dp_train(int want_lanes, int want_rate) {
   uint8_t caps[16];
   aux_init();
   if (!(rd(dp_hpd_reg()) & 0x10)) { say("no DP sink on USB-C port %d (HPD 0x%04x = 0x%08x)", g_dp_port, dp_hpd_reg(), rd(dp_hpd_reg())); return 1; }
   if (dpcd_rd(0x000, caps, 16)) return 1;
   int max_lanes = caps[2] & 0x1f, max_rate = caps[1];
   int enh = (caps[2] >> 7) & 1, tps3 = (caps[2] >> 6) & 1, tps4 = (caps[3] >> 7) & 1;
   if (caps[0x0e] & 0x80) {
      uint8_t ecaps[16];
      if (!dpcd_rd(0x2200, ecaps, 16)) {
         if (ecaps[1] > max_rate) max_rate = ecaps[1];
         if ((ecaps[2] & 0x1f) > max_lanes) max_lanes = ecaps[2] & 0x1f;
         enh |= (ecaps[2] >> 7) & 1;
         tps3 |= (ecaps[2] >> 6) & 1;
         tps4 |= (ecaps[3] >> 7) & 1;
      }
   }
   say("DPCD rev %x.%x, max rate 0x%02x, max lanes %d, enhanced framing %d, TPS3 %d, TPS4 %d, training interval 0x%02x",
       caps[0] >> 4, caps[0] & 15, max_rate, max_lanes, enh, tps3, tps4, caps[14]);
   if (max_lanes < 1) max_lanes = 1;
   if (max_lanes > 4) max_lanes = 4;
   int cap_rate = tps4 ? 0x1e : 0x14;
   if (max_rate > cap_rate) max_rate = cap_rate;

   struct { int lanes, rate; } cands[10];
   int ncands = 0;
   if (want_lanes > 0 && want_rate > 0) {
      int wl = want_lanes <= max_lanes ? want_lanes : max_lanes;
      int wrate = want_rate <= max_rate ? want_rate : max_rate;
      if (wrate == 0x1e && !tps4) wrate = 0x14;
      cands[ncands].lanes = wl;
      cands[ncands].rate = wrate;
      ncands++;
   } else {
      static const int order[][2] = {
         {4, 0x14}, {2, 0x1e}, {4, 0x0a}, {2, 0x14},
         {4, 0x06}, {2, 0x0a}, {2, 0x06}, {1, 0x14},
         {1, 0x0a}, {1, 0x06}
      };
      for (unsigned ci = 0; ci < sizeof(order) / sizeof(order[0]); ci++) {
         int cl = order[ci][0], cr = order[ci][1];
         if (cl > max_lanes || cr > max_rate) continue;
         if (cr == 0x1e && !tps4) continue;
         cands[ncands].lanes = cl;
         cands[ncands].rate = cr;
         ncands++;
      }
   }

   for (int ci = 0; ci < ncands; ci++) {
      const int lanes = cands[ci].lanes;
      const int lr = cands[ci].rate;
      say("link training: %d lane(s) at rate 0x%02x", lanes, lr);
      if (lr >= 0x14) vbios_smu_send(0x09, lr == 0x1e ? 810 : 594);
      tx_cmd(0, 0, 0, 0); usleep(20000);
      wr(dp_reg(0x57cb), (uint32_t)lanes - 1, "DP2_DP_CONFIG"); wr(dp_reg(0x57de), 0x0101ff10, "DP2_DP_DPHY_SCRAM_CNTL");
      if (tx_cmd(1, 0, (unsigned)lanes, (unsigned)lr)) return 2;
      int ok = -1; for (int t = 0; t < 10 && (ok = dpcd_wr1(0x600, 1)); t++) usleep(1000);
      if (ok) return 1;
      dpcd_wr1(0x102, 0); dpcd_wr1(0x108, 1); dpcd_wr1(0x107, 0x10);
      dpcd_wr1(0x101, (uint8_t)((enh ? 0x80 : 0) | lanes)); dpcd_wr1(0x100, (uint8_t)lr);
      int vs = 0, pe = 0, pass = 0; uint8_t st[6];
      // clock recovery
      wr(dp_reg(0x57d8), 0, "DP2_DP_DPHY_TRAINING_PATTERN_SEL"); wr(dp_reg(0x57c8), 0, "DP2_DP_LINK_CNTL"); wr(dp_reg(0x57d7), 0, "DP2_DP_DPHY_CNTL"); wr(dp_reg(0x57dd), 0x7fffff00, "DP2_DP_DPHY_PRBS_CNTL");
      for (int it = 0, same = 0; it < 10 && !pass; it++) {
         const uint8_t ls = (uint8_t)(vs | (vs == 3 ? 4 : 0) | pe << 3 | (pe == 3 ? 0x20 : 0));
         for (int l = 0; l < lanes; l++) tx_cmd(11, (unsigned)(vs | pe << 3), (unsigned)lanes, (unsigned)lr);
         uint8_t t[5] = { 0x21, ls, ls, ls, ls };
         if (dpcd_wr(0x102, t, 1 + lanes)) return 1;
         usleep(2000);
         if (dpcd_rd(0x202, st, 6)) return 1;
         say("  CR  VS %d PE %d: status %02x %02x %02x, adjust %02x %02x", vs, pe, st[0], st[1], st[2], st[4], st[5]);
         int done = 1; for (int l = 0; l < lanes; l++) if (!((st[l / 2] >> (l % 2 * 4)) & 1)) done = 0;
         if (done) { pass = 1; break; }
         int nvs = 0, npe = 0;
         for (int l = 0; l < lanes; l++) { const int a = (st[4 + l / 2] >> (l % 2 * 4)) & 15; if ((a & 3) > nvs) nvs = a & 3; if ((a >> 2) > npe) npe = a >> 2; }
         if (nvs + npe > 3) npe = 3 - nvs;
         same = (nvs == vs) ? same + 1 : 0;
         if (same >= 5 || (vs == 3 && nvs == 3)) break;
         vs = nvs; pe = npe;
      }
      if (pass) {      // channel equalization
         pass = 0;
         const int use_tps4 = (lr == 0x1e && tps4);
         wr(dp_reg(0x57d8), use_tps4 ? 3u : (tps3 ? 2u : 1u), "DP2_DP_DPHY_TRAINING_PATTERN_SEL"); wr(dp_reg(0x57c8), 0, "DP2_DP_LINK_CNTL"); wr(dp_reg(0x57d7), 0, "DP2_DP_DPHY_CNTL"); wr(dp_reg(0x57dd), 0x7fffff00, "DP2_DP_DPHY_PRBS_CNTL");
         for (int it = 0; it < 6 && !pass; it++) {
            const uint8_t ls = (uint8_t)(vs | (vs == 3 ? 4 : 0) | pe << 3 | (pe == 3 ? 0x20 : 0));
            for (int l = 0; l < lanes; l++) tx_cmd(11, (unsigned)(vs | pe << 3), (unsigned)lanes, (unsigned)lr);
            const uint8_t eq_pat = use_tps4 ? 0x07 : (tps3 ? 0x23 : 0x22);
            uint8_t t[5] = { eq_pat, ls, ls, ls, ls };
            if (dpcd_wr(0x102, t, 1 + lanes)) return 1;
            usleep((caps[14] & 0x7f) ? (caps[14] & 0x7f) * 4000 : 1000);
            if (dpcd_rd(0x202, st, 6)) return 1;
            say("  EQ  VS %d PE %d: status %02x %02x %02x, adjust %02x %02x", vs, pe, st[0], st[1], st[2], st[4], st[5]);
            int cr = 1, eq = 1;
            for (int l = 0; l < lanes; l++) { const int s = (st[l / 2] >> (l % 2 * 4)) & 15; if (!(s & 1)) cr = 0; if ((s & 7) != 7) eq = 0; }
            if (!cr) break;
            if (eq && (st[2] & 1)) { pass = 1; break; }
            int nvs = 0, npe = 0;
            for (int l = 0; l < lanes; l++) { const int a = (st[4 + l / 2] >> (l % 2 * 4)) & 15; if ((a & 3) > nvs) nvs = a & 3; if ((a >> 2) > npe) npe = a >> 2; }
            if (nvs + npe > 3) npe = 3 - nvs;
            vs = nvs; pe = npe;
         }
      }
      dpcd_wr1(0x102, 0);
      if (pass) {
         wr(dp_reg(0x57cf), 0, "DP2_DP_DPHY_INTERNAL_CTRL"); wr(dp_reg(0x57d3), enh ? 0x10102000 : 0x00102000, "DP2_DP_LINK_FRAMING_CNTL"); wr(dp_reg(0x57de), 0x0101ff10, "DP2_DP_DPHY_SCRAM_CNTL");
         wr(dp_reg(0x57c8), 0x10, "DP2_DP_LINK_CNTL training complete"); wr(dp_reg(0x57d7), 0, "DP2_DP_DPHY_CNTL"); wr(dp_reg(0x57dd), 0x7fffff00, "DP2_DP_DPHY_PRBS_CNTL");
         dpcd_rd(0x200, st, 6);
         say("LINK UP: %d lane(s), rate 0x%02x, VS %d PE %d; sink status %02x %02x %02x %02x", lanes, lr, vs, pe, st[0], st[1], st[2], st[3]);
         printf("link %d %d\n", lanes, lr);
         return 0;
      }
      say("training failed at %d lane(s) rate 0x%02x", lanes, lr);
   }
   tx_cmd(0, 0, 0, 0);
   return 3;
}

// ---- Built-in eDP on Pipe 0 (WUJIE 14: UNIPHY_A phy=0, DIG0/DP0, DP_AUX0 on DDC1, HPD0 at 0x53d4, 2880x1800@120Hz) ----
enum {
   AUX0_CONTROL = 0x5410, AUX0_SW_CONTROL = 0x5411, AUX0_ARB_CONTROL = 0x5412, AUX0_INT_CONTROL = 0x5413,
   AUX0_SW_STATUS = 0x5414, AUX0_SW_DATA = 0x5416, AUX0_RX_CTRL0 = 0x541a, AUX0_RX_CTRL1 = 0x541b,
   DDC1_MASK = 0x5d90, DDC1_A = 0x5d91, DDC1_EN = 0x5d92, HPD0_STS = 0x53d4, HPD0_CTRL = 0x53d6, GPIO_HPD_Y = 0x5db7,
   VBIOS_SMU_MSG = 0x16283, VBIOS_SMU_ARG = 0x16293, VBIOS_SMU_RESP = 0x1629b
};

static int vbios_smu_send(uint32_t msg, uint32_t arg) {
   quiet = 1;
   wr(VBIOS_SMU_RESP, 0, "");
   wr(VBIOS_SMU_ARG, arg, "");
   wr(VBIOS_SMU_MSG, msg, "");
   uint32_t r = 0;
   for (int i = 0; i < 50000; i++) { r = rd(VBIOS_SMU_RESP); if (r) break; usleep(10); }
   quiet = 0;
   say("vbios_smu msg 0x%02x arg %u -> resp 0x%x out %u", msg, arg, r, rd(VBIOS_SMU_ARG));
   return r == 1 ? 0 : -1;
}

static int edp_clks(void) {
   vbios_smu_send(0x15, 0);     // AllowZstatesEntry(0)
   vbios_smu_send(0x12, 0);     // SetDisplayIdleOptimizations(0)
   vbios_smu_send(0x17, 1);     // SetDtbClk(1 -> 600 MHz)
   vbios_smu_send(0x09, 540);   // SetPhyclkVoltageByFreq(540 MHz for HBR2 5.40 Gbps)
   vbios_smu_send(0x07, 400);   // SetHardMinDcfclkByFreq(400 MHz -> 25.6 GB/s SDP, matches NinpiaSmuPm dcnS0i3Wake)
   vbios_smu_send(0x08, 100);   // SetMinDeepSleepDcfclk(100 MHz; avoids pinning FCLK=1599 / SOCCLK=1028 MHz)
   vbios_smu_send(0x04, 738);   // SetDispclkFreq(738 MHz >= 689 MHz pixel clock)
   vbios_smu_send(0x06, 738);   // SetDppclkFreq(738 MHz)
   vbios_smu_send(0x0a, 0);     // GetFclkFrequency (telemetry)
   vbios_smu_send(0x13, 0);     // GetDprefclkFreq (telemetry)
   vbios_smu_send(0x14, 0);     // GetDtbclkFreq (telemetry)
   return 0;
}

static int dcf_relax(void) {
   int r1 = vbios_smu_send(0x07, 400); // SetHardMinDcfclkByFreq(400 MHz single-eDP floor)
   int r2 = vbios_smu_send(0x08, 100); // SetMinDeepSleepDcfclk(100 MHz)
   return (r1 == 0 && r2 == 0) ? 0 : 1;
}

static int hdmi_pclk(uint32_t mhz) {
   if (mhz < 340) mhz = 340;
   if (mhz > 810) mhz = 810;
   uint32_t disp = 738;
   uint32_t d124 = rd(0x124);
   uint32_t div0 = d124 & 0x7fu;
   say("hdmipclk: requesting PHYCLK=%u MHz DISPCLK/DPPCLK=%u MHz (0x124=0x%08x)", mhz, disp, d124);
   vbios_smu_send(0x07, 1200);  // SetHardMinDcfclkByFreq (full fabric bandwidth for dual/multi-display)
   vbios_smu_send(0x08, 400);   // SetMinDeepSleepDcfclk
   vbios_smu_send(0x09, mhz);   // SetPhyclkVoltageByFreq (e.g. 594 MHz HDMI 2.0 / HBR2, 810 MHz HBR3)
   if (div0 == 0u || div0 > 0x0cu) {
      vbios_smu_send(0x04, disp);  // SetDispclkFreq (>= 738 MHz)
      vbios_smu_send(0x06, disp);  // SetDppclkFreq (>= 738 MHz)
   }
   return 0;
}

struct EdpGlobalReg {
   uint32_t reg;
   uint32_t def_val;
   const char *name;
};

// Global MMHUBBUB / DCHUBBUB / DCN_VM / DCHVM registers wiped by True S0i3 (VDD=0).
// Golden fallback defaults verified from WUJIE 14 cold-boot Stage 0 probe (dcn-stage0-probe-20261201-132918.log).
static const struct EdpGlobalReg kEdpGlobalRegs[] = {
   { 0x037f3u, 0x00000000u, "MMHUBBUB_CTRL" },
   { 0x03800u, 0x00000000u, "MMHUBBUB_MEM_PWR_CNTL" },
   { 0x03801u, 0x00000000u, "MMHUBBUB_CLOCK_CNTL" },
   { 0x0392fu, 0x18008007u, "DCHUBBUB_SDPIF_CFG0" },
   { 0x03930u, 0x00000000u, "DCHUBBUB_SDPIF_CFG1" },
   { 0x03931u, 0x00000000u, "DCHUBBUB_SDPIF_CFG2" },
   { 0x03935u, 0x00008000u, "DCN_VM_FB_LOCATION_BASE" },
   { 0x03936u, 0x0000801fu, "DCN_VM_FB_LOCATION_TOP" },
   { 0x03937u, 0x00000400u, "DCN_VM_FB_OFFSET" },
   { 0x03938u, 0x00000000u, "DCN_VM_AGP_BOT" },
   { 0x03939u, 0x00000000u, "DCN_VM_AGP_TOP" },
   { 0x0393au, 0x00000000u, "DCN_VM_AGP_BASE" },
   { 0x0393bu, 0x00000400u, "DCN_VM_LOCAL_HBM_ADDRESS_START" },
   { 0x0393cu, 0x0000041fu, "DCN_VM_LOCAL_HBM_ADDRESS_END" },
   { 0x03943u, 0x00000000u, "DCHUBBUB_SDPIF_MEM_PWR_CTRL" },
   { 0x0396fu, 0x00000000u, "DCHUBBUB_RET_PATH_MEM_PWR_CTRL" },
   { 0x03980u, 0x00000000u, "DCHUBBUB_MEM_PWR_MODE_CTRL" },
   { 0x039f2u, 0x00000000u, "DCHUBBUB_CLOCK_CNTL" },
   { 0x039f3u, 0x00000000u, "DCFCLK_CNTL" },
   { 0x06ac3u, 0x00000000u, "DCHVM_CTRL0" },
   { 0x06ac4u, 0x00000000u, "DCHVM_CTRL1" },
   { 0x06ac5u, 0x00000a00u, "DCHVM_CLK_CTRL" },
   { 0x06ac6u, 0x00000010u, "DCHVM_MEM_CTRL" },
   { 0x06ac7u, 0x00000000u, "DCHVM_RIOMMU_CTRL0" },
   { 0x03a89u, 0x00000000u, "DCN_VM_DEFAULT_ADDR_MSB" },
   { 0x03a8au, 0x00000000u, "DCN_VM_DEFAULT_ADDR_LSB" },
};
#define NUM_EDP_GLOBAL_REGS ((int)(sizeof(kEdpGlobalRegs) / sizeof(kEdpGlobalRegs[0])))

// DCN 3.1.4 DCCG clock-gate, SYMCLKA/PHYASYMCLK, DPREFCLK, timebase dividers, and DIO/DCIO/UNIPHY_A clock-routing registers
// wiped by True S0i3 (VDD=0). Saved live pre-sleep as tag 'd' and restored only if loaded from snapshot.
static const struct EdpGlobalReg kEdpDccgRegs[] = {
   { 0x00100u, 0x00000000u, "PHYPLLA_PIXCLK_RESYNC_CNTL" },
   { 0x00104u, 0x00000000u, "DP_DTO_DBUF_EN" },
   { 0x00108u, 0x00000000u, "DPREFCLK_CGTT_BLK_CTRL_REG" },
   { 0x00109u, 0x00000000u, "DCCG_GATE_DISABLE_CNTL4" },
   { 0x0010au, 0x00000000u, "DPSTREAMCLK_CNTL" },
   { 0x0010bu, 0x00000000u, "REFCLK_CGTT_BLK_CTRL_REG" },
   { 0x00118u, 0x00000000u, "DPREFCLK_CNTL" },
   { 0x00125u, 0x00000000u, "SYMCLK32_SE_CNTL" },
   { 0x00126u, 0x00000000u, "SYMCLK32_LE_CNTL" },
   { 0x00128u, 0x00000000u, "DTBCLK_P_CNTL" },
   { 0x00129u, 0x00000000u, "DCCG_GATE_DISABLE_CNTL5" },
   { 0x0012fu, 0x00000000u, "OTG_PIXEL_RATE_DIV" },
   { 0x00130u, 0x00000000u, "MILLISECOND_TIME_BASE_DIV" },
   { 0x00131u, 0x00000000u, "DISPCLK_FREQ_CHANGE_CNTL" },
   { 0x00132u, 0x00000000u, "DC_MEM_GLOBAL_PWR_REQ_CNTL" },
   { 0x00134u, 0x00000000u, "DCCG_GATE_DISABLE_CNTL" },
   { 0x00135u, 0x00000000u, "DISPCLK_CGTT_BLK_CTRL_REG" },
   { 0x0013bu, 0x00000000u, "MICROSECOND_TIME_BASE_DIV" },
   { 0x0013cu, 0x00000000u, "DCCG_GATE_DISABLE_CNTL2" },
   { 0x0013du, 0x00000000u, "SYMCLK_CGTT_BLK_CTRL_REG" },
   { 0x0013fu, 0x00000000u, "DCCG_DISP_CNTL_REG" },
   { 0x00143u, 0x00000000u, "OTG0_PHYPLL_PIXEL_RATE_CNTL" },
   { 0x00158u, 0x00000000u, "DPPCLK_CGTT_BLK_CTRL_REG" },
   { 0x00160u, 0x00000000u, "SYMCLKA_CLOCK_ENABLE" },
   { 0x0017au, 0x00000000u, "FORCE_SYMCLK_DISABLE" },
   { 0x03512u, 0x00000000u, "PHYASYMCLK_CLOCK_CNTL" },
   { 0x0351au, 0x00000000u, "DCCG_GATE_DISABLE_CNTL3" },
   { 0x03527u, 0x00000000u, "DMCUBCLK_CNTL" },
   { 0x04292u, 0x00000000u, "CM0_CM_MEM_PWR_CTRL" },
   { 0x042ceu, 0x00000000u, "CM0_CM_MEM_PWR_CTRL2" },
   { 0x0539eu, 0x00000000u, "DIO_MEM_PWR_CTRL" },
   { 0x0539fu, 0x00000000u, "DIO_MEM_PWR_CTRL2" },
   { 0x05d2au, 0x00000000u, "DCIO_CLOCK_CNTL" },
   { 0x05d2bu, 0x00000000u, "DC_REF_CLK_CNTL" },
   { 0x05d2du, 0x00000000u, "UNIPHYA_LINK_CNTL" },
   { 0x05d2eu, 0x00000000u, "UNIPHYA_CHANNEL_XBAR_CNTL" },
};
#define NUM_EDP_DCCG_REGS ((int)(sizeof(kEdpDccgRegs) / sizeof(kEdpDccgRegs[0])))

// Extra DCHUBBUB + DCN_VM_CONTEXT0 registers wiped by True S0i3 (VDD=0).
// Saved live pre-sleep as tag 'h' and restored in edp_globals() BEFORE edptrain/HUBP0 (never touches DCCG/UNIPHY_A!).
static const struct EdpGlobalReg kEdpHubbubExtraRegs[] = {
   { 0x03932u, 0x00000000u, "DCHUBBUB_VM_REQUEST_PHYSICAL" },
   { 0x03981u, 0x00000000u, "COMPBUF_MEM_PWR_CTRL_1" },
   { 0x03982u, 0x00000000u, "COMPBUF_MEM_PWR_CTRL_2" },
   { 0x03984u, 0x00000000u, "COMPBUF_RESERVED_SPACE" },
   { 0x03985u, 0x00000000u, "DCHUBBUB_DEBUG_CTRL_0" },
   { 0x039fdu, 0x00000000u, "DCHUBBUB_TIMEOUT_DETECTION_CTRL1" },
   { 0x039feu, 0x00000000u, "DCHUBBUB_TIMEOUT_DETECTION_CTRL2" },
   { 0x03a19u, 0x00000000u, "DCN_VM_CONTEXT0_CNTL" },
   { 0x03a1au, 0x00000000u, "DCN_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32" },
   { 0x03a1bu, 0x00000000u, "DCN_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32" },
   { 0x03a1cu, 0x00000000u, "DCN_VM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32" },
   { 0x03a1du, 0x00000000u, "DCN_VM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32" },
   { 0x03a1eu, 0x00000000u, "DCN_VM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32" },
   { 0x03a1fu, 0x00000000u, "DCN_VM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32" },
};
#define NUM_EDP_HUBBUB_EXTRA_REGS ((int)(sizeof(kEdpHubbubExtraRegs) / sizeof(kEdpHubbubExtraRegs[0])))

// Save live pre-sleep DCN 3.1.4 global + HUBBUB + DCCG + CRB + ARB watermark + Pipe 0 registers while desktop is lit on VMID=0.
static int edp_save(const char *path) {
   /* Refuse to overwrite the golden snapshot if Pipe 0 is already cold/suspended (e.g. DarkWake re-sleep). */
   const uint32_t otg0  = rd(0x05001u);
   const uint32_t sdpif = rd(0x0392fu);
   const uint32_t fbloc = rd(0x03935u);
   const uint32_t det0  = rd(0x0397bu);
   if ((otg0 & 1u) == 0u || otg0 == 0xffffffffu ||
       (sdpif & 7u) != 7u || sdpif == 0xffffffffu ||
       fbloc == 0u || fbloc == 0xffffffffu ||
       (det0 & 0xffu) == 0u || det0 == 0xffffffffu) {
      say("edp_save: REFUSED (Pipe 0 cold/asleep: OTG0=0x%08x SDPIF0=0x%08x FB_LOC=0x%08x DET0=0x%08x) — preserving %s",
          otg0, sdpif, fbloc, det0, path);
      return 1;
   }
   char tmp_path[512];
   if (snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path) >= (int)sizeof tmp_path) {
      say("edp_save: path too long: %s", path);
      return 1;
   }
   FILE *f = fopen(tmp_path, "w");
   if (!f) { perror(tmp_path); return 1; }
   fprintf(f, "# WUJIE 14 live DCN 3.1.4 global snapshot (pre-S0i3)\n");
   for (int i = 0; i < NUM_EDP_GLOBAL_REGS; i++)
      fprintf(f, "g %05x %08x %s\n", kEdpGlobalRegs[i].reg, rd(kEdpGlobalRegs[i].reg), kEdpGlobalRegs[i].name);
   for (int i = 0; i < NUM_EDP_HUBBUB_EXTRA_REGS; i++)
      fprintf(f, "h %05x %08x %s\n", kEdpHubbubExtraRegs[i].reg, rd(kEdpHubbubExtraRegs[i].reg), kEdpHubbubExtraRegs[i].name);
   for (int i = 0; i < NUM_EDP_DCCG_REGS; i++)
      fprintf(f, "d %05x %08x %s\n", kEdpDccgRegs[i].reg, rd(kEdpDccgRegs[i].reg), kEdpDccgRegs[i].name);
   // CRB (COMPBUF + DET0..3)
   fprintf(f, "c %05x %08x DCHUBBUB_COMPBUF_CTRL\n", 0x0397au, rd(0x0397au));
   fprintf(f, "c %05x %08x DCHUBBUB_DET0_CTRL\n",    0x0397bu, rd(0x0397bu));
   fprintf(f, "c %05x %08x DCHUBBUB_DET1_CTRL\n",    0x0397cu, rd(0x0397cu));
   fprintf(f, "c %05x %08x DCHUBBUB_DET2_CTRL\n",    0x0397du, rd(0x0397du));
   fprintf(f, "c %05x %08x DCHUBBUB_DET3_CTRL\n",    0x0397eu, rd(0x0397eu));
   // ARB watermarks & QoS (0x039b9 .. 0x039e1, 0x039e3) + GLOBAL_TIMER_CNTL (0x039e4)
   for (uint32_t r = 0x039b9u; r <= 0x039e1u; r++)
      fprintf(f, "a %05x %08x DCHUBBUB_ARB_%04x\n", r, rd(r), r);
   fprintf(f, "a %05x %08x DCHUBBUB_ARB_TIMEOUT_ENABLE\n", 0x039e3u, rd(0x039e3u));
   fprintf(f, "t %05x %08x DCHUBBUB_GLOBAL_TIMER_CNTL\n",  0x039e4u, rd(0x039e4u));
   // Extra Pipe 0 aperture / color / oppbuf / vmpg / flip2 state
   fprintf(f, "p %05x %08x HUBPREQ0_SYS_APERTURE_LO\n",   0x03af5u, rd(0x03af5u));
   fprintf(f, "p %05x %08x HUBPREQ0_SYS_APERTURE_HI\n",   0x03af6u, rd(0x03af6u));
   fprintf(f, "p %05x %08x HUBP0_DCHUBP_VMPG_CONFIG\n",   0x03ab5u, rd(0x03ab5u));
   fprintf(f, "p %05x %08x HUBPREQ0_FLIP_CONTROL2\n",     0x03adcu, rd(0x03adcu));
   fprintf(f, "p %05x %08x CNVC_CFG0_PRE_CSC_MODE\n",     0x0419fu, rd(0x0419fu));
   fprintf(f, "p %05x %08x OPPBUF0_OPPBUF_CONTROL\n",     0x04d44u, rd(0x04d44u));
   fprintf(f, "p %05x %08x OPPBUF0_OPPBUF_CONTROL1\n",    0x04d49u, rd(0x04d49u));
   fflush(f);
   fsync(fileno(f));
   fclose(f);
   chmod(tmp_path, 0644);
   if (rename(tmp_path, path) != 0) {
      perror("rename");
      unlink(tmp_path);
      return 1;
   }
   say("edp_save: saved live DCN globals to %s (SDPIF0=0x%08x FB=0x%x..0x%x/+0x%x COMPBUF=0x%08x DET0=0x%08x GTIMER=0x%08x SYS_AP=0x%x..0x%x)",
       path, rd(0x0392fu), rd(0x03935u), rd(0x03936u), rd(0x03937u), rd(0x0397au), rd(0x0397bu), rd(0x039e4u), rd(0x03af5u), rd(0x03af6u));
   say("edp_save DCCG: SYMCLKA=0x%08x PHYASYM=0x%08x DPREF=0x%08x OTG_DIV=0x%08x GATE1=0x%08x GATE2=0x%08x GATE3=0x%08x US_DIV=0x%08x MS_DIV=0x%08x",
       rd(0x00160u), rd(0x03512u), rd(0x00118u), rd(0x0012fu), rd(0x00134u), rd(0x0013cu), rd(0x0351au), rd(0x0013bu), rd(0x00130u));
   return 0;
}

// Restore DCN 3.1.4 global DCHUBBUB / DCN_VM / CRB / ARB / GLOBAL_TIMER state BEFORE edptrain (leaves DCCG/UNIPHY_A untouched!).
static int edp_globals(const char *path) {
   uint32_t gvals[NUM_EDP_GLOBAL_REGS];
   for (int i = 0; i < NUM_EDP_GLOBAL_REGS; i++) gvals[i] = kEdpGlobalRegs[i].def_val;
   uint32_t hvals[NUM_EDP_HUBBUB_EXTRA_REGS];
   uint8_t hvalid[NUM_EDP_HUBBUB_EXTRA_REGS];
   memset(hvals, 0, sizeof hvals);
   memset(hvalid, 0, sizeof hvalid);
   uint32_t compbuf = 3u, det0 = 3u, gtimer = 1u;
   uint32_t arb_vals[0x039e4u - 0x039b9u] = {0};
   int have_arb = 0, loaded = 0, have_hubbub = 0;

   if (path) {
      FILE *f = fopen(path, "r");
      if (f) {
         char line[256];
         while (fgets(line, sizeof line, f)) {
            char tag = 0; unsigned reg = 0, val = 0;
            if (sscanf(line, "%c %x %x", &tag, &reg, &val) != 3) continue;
            if (tag == 'g') {
               for (int i = 0; i < NUM_EDP_GLOBAL_REGS; i++)
                  if (kEdpGlobalRegs[i].reg == reg) { gvals[i] = val; loaded++; break; }
            } else if (tag == 'h' || tag == 'd') {
               for (int i = 0; i < NUM_EDP_HUBBUB_EXTRA_REGS; i++)
                  if (kEdpHubbubExtraRegs[i].reg == reg) { hvals[i] = val; hvalid[i] = 1; have_hubbub++; break; }
            } else if (tag == 'c') {
               if (reg == 0x0397au) compbuf = val & 0xFFu;
               else if (reg == 0x0397bu && (val & 0xFFu)) det0 = val & 0xFFu;
            } else if (tag == 'a' && reg >= 0x039b9u && reg <= 0x039e3u) {
               arb_vals[reg - 0x039b9u] = val;
               have_arb = 1;
            } else if (tag == 't' && reg == 0x039e4u) {
               gtimer = val | 1u;
            }
         }
         fclose(f);
      }
   }

   // 1. Ensure HUBP0 (DOMAIN0) & DPP0 (DOMAIN1) power gates are ON (PG_STATUS bits[31:30] == 0)
   uint32_t pg0 = rd(0x03541u), pg1 = rd(0x03543u);
   if (((pg0 >> 30) & 3u) != 0 || ((pg1 >> 30) & 3u) != 0) {
      wr(0x03555u, 1u, "DC_IP_REQUEST_CNTL=1");
      wr(0x03540u, 1u, "DOMAIN0_PG_CONFIG FORCEON");
      wr(0x03542u, 1u, "DOMAIN1_PG_CONFIG FORCEON");
      for (int i = 0; i < 1000 && ((((rd(0x03541u) >> 30) & 3u) != 0) || (((rd(0x03543u) >> 30) & 3u) != 0)); i++) usleep(10);
      wr(0x03555u, 0u, "DC_IP_REQUEST_CNTL=0");
   }

   // 1.5 Restore extra DCHUBBUB + DCN_VM_CONTEXT0 registers (VM_REQUEST_PHYSICAL=0x9, COMPBUF_MEM_PWR, DEBUG_CTRL_0, TIMEOUT)
   if (have_hubbub) {
      for (int i = 0; i < NUM_EDP_HUBBUB_EXTRA_REGS; i++) {
         if (hvalid[i]) wr(kEdpHubbubExtraRegs[i].reg, hvals[i], kEdpHubbubExtraRegs[i].name);
      }
      say("edp_globals: HUBBUB_EXTRA restored (%d regs, VM_REQ_PHYS=0x%08x COMPBUF_PWR1=0x%08x DBG0=0x%08x)",
          have_hubbub, rd(0x03932u), rd(0x03981u), rd(0x03985u));
   }

   // 2. Restore MMHUBBUB, SDPIF_CFG0..2, DCN_VM_FB_LOCATION_*, AGP_*, DCHVM_*, DEFAULT_ADDR_*
   for (int i = 0; i < NUM_EDP_GLOBAL_REGS; i++)
      wr(kEdpGlobalRegs[i].reg, gvals[i], kEdpGlobalRegs[i].name);

   // Clear & arm DCN_VM_FAULT_CNTL
   wr(0x03a8bu, 1u, "DCN_VM_FAULT_CNTL clear");
   wr(0x03a8bu, 0u, "DCN_VM_FAULT_CNTL arm");

   // 3. Ordered CRB restore (shrink unused DETs & COMPBUF first so COMPBUF + DET0 never overflows CRB!)
   wr(0x0397cu, 0u, "DCHUBBUB_DET1_CTRL=0");
   wr(0x0397du, 0u, "DCHUBBUB_DET2_CTRL=0");
   wr(0x0397eu, 0u, "DCHUBBUB_DET3_CTRL=0");
   wr(0x0397bu, 0u, "DCHUBBUB_DET0_CTRL=0");
   for (int i = 0; i < 500 && (((rd(0x0397bu) >> 8) & 0xFFu) != 0u); i++) usleep(10);

   wr(0x0397au, compbuf, "DCHUBBUB_COMPBUF_CTRL");
   for (int i = 0; i < 1000 && (((rd(0x0397au) >> 8) & 0xFFu) != compbuf); i++) usleep(10);

   wr(0x0397bu, det0, "DCHUBBUB_DET0_CTRL");
   for (int i = 0; i < 1000 && (((rd(0x0397bu) >> 8) & 0xFFu) != det0); i++) usleep(10);
   say("edp_globals: CRB restored (loaded=%d COMPBUF=0x%08x DET0=0x%08x)", loaded, rd(0x0397au), rd(0x0397bu));

   // 4. Restore DCHUBBUB_ARB watermarks & latch via WATERMARK_CHANGE_CNTL (0x039e2)
   if (have_arb) {
      quiet = 1;
      for (uint32_t r = 0x039b9u; r <= 0x039e1u; r++) wr(r, arb_vals[r - 0x039b9u], "");
      wr(0x039e3u, arb_vals[0x039e3u - 0x039b9u], "");
      quiet = 0;
      uint32_t wmc = rd(0x039e2u);
      wr(0x039e2u, (wmc ^ 1u) | 0x100u, "DCHUBBUB_ARB_WATERMARK_CHANGE_CNTL");
   }

   // 5. Enable DCHUBBUB_GLOBAL_TIMER_CNTL
   wr(0x039e4u, gtimer | 1u, "DCHUBBUB_GLOBAL_TIMER_CNTL");
   return 0;
}

// Unconditionally write all 36 DCN 3.1.4 DCCG / DCIO / UNIPHY_A / CM0_MEM registers AFTER cold UNIPHY_A warmup
// and BEFORE plan_edp_pre.txt + warm edptrain (proven at 09:50 & 10:04: shadow/clock-enable registers require an explicit write strobe!).
static int edp_dccg(const char *path) {
   uint32_t dvals[NUM_EDP_DCCG_REGS];
   uint8_t dvalid[NUM_EDP_DCCG_REGS];
   memset(dvals, 0, sizeof dvals);
   memset(dvalid, 0, sizeof dvalid);
   int have_dccg = 0;
   if (path) {
      FILE *f = fopen(path, "r");
      if (f) {
         char line[256];
         while (fgets(line, sizeof line, f)) {
            char tag = 0; unsigned reg = 0, val = 0;
            if (sscanf(line, "%c %x %x", &tag, &reg, &val) != 3) continue;
            if (tag == 'd') {
               for (int i = 0; i < NUM_EDP_DCCG_REGS; i++)
                  if (kEdpDccgRegs[i].reg == reg) { dvals[i] = val; dvalid[i] = 1; have_dccg++; break; }
            }
         }
         fclose(f);
      }
   }
   for (int i = 0; i < NUM_EDP_DCCG_REGS; i++) {
      if (dvalid[i]) wr(kEdpDccgRegs[i].reg, dvals[i], kEdpDccgRegs[i].name);
   }
   say("edp_dccg: unconditionally strobed %d regs (SYMCLKA=0x%08x PHYASYM=0x%08x OTG_DIV=0x%08x US_DIV=0x%08x XBAR=0x%08x)",
       have_dccg, rd(0x00160u), rd(0x03512u), rd(0x0012fu), rd(0x0013bu), rd(0x05d2eu));
   return 0;
}

static int edp_postplane(const char *path) {
   uint32_t sys_lo = 0x00200000u, sys_hi = 0x0800003fu;
   uint32_t pre_csc = 0u, opp0 = 0u, opp1 = 0u, vmpg = 0u, flip2 = 0u;
   int have_p = 0, have_vmpg = 0, have_flip2 = 0;
   uint32_t d_symclka = 0, d_phyasym = 0, d_otgdiv = 0;
   int have_symclka = 0, have_phyasym = 0, have_otgdiv = 0;
   if (path) {
      FILE *f = fopen(path, "r");
      if (f) {
         char line[256];
         while (fgets(line, sizeof line, f)) {
            char tag = 0; unsigned reg = 0, val = 0;
            if (sscanf(line, "%c %x %x", &tag, &reg, &val) != 3) continue;
            if (tag == 'p') {
               if (reg == 0x03af5u && val) sys_lo = val;
               else if (reg == 0x03af6u && val) sys_hi = val;
               else if (reg == 0x03ab5u) { vmpg = val; have_vmpg = 1; }
               else if (reg == 0x03adcu) { flip2 = val; have_flip2 = 1; }
               else if (reg == 0x0419fu) { pre_csc = val; have_p = 1; }
               else if (reg == 0x04d44u) { opp0 = val; have_p = 1; }
               else if (reg == 0x04d49u) { opp1 = val; have_p = 1; }
            } else if (tag == 'd') {
               if (reg == 0x00160u) { d_symclka = val; have_symclka = 1; }
               else if (reg == 0x03512u) { d_phyasym = val; have_phyasym = 1; }
               else if (reg == 0x0012fu) { d_otgdiv = val; have_otgdiv = 1; }
            }
         }
         fclose(f);
      }
   }
   wr(0x03af5u, sys_lo, "HUBPREQ0_SYS_APERTURE_LO");
   wr(0x03af6u, sys_hi, "HUBPREQ0_SYS_APERTURE_HI");
   if (have_vmpg)  wr(0x03ab5u, vmpg,  "HUBP0_DCHUBP_VMPG_CONFIG");
   if (have_flip2) wr(0x03adcu, flip2, "HUBPREQ0_FLIP_CONTROL2");
   if (have_p) {
      wr(0x0419fu, pre_csc, "CNVC_CFG0_PRE_CSC_MODE");
      wr(0x04d44u, opp0,    "OPPBUF0_OPPBUF_CONTROL");
      wr(0x04d49u, opp1,    "OPPBUF0_OPPBUF_CONTROL1");
   }
   if (have_symclka && rd(0x00160u) != d_symclka) wr(0x00160u, d_symclka, "SYMCLKA_CLOCK_ENABLE");
   if (have_phyasym && rd(0x03512u) != d_phyasym) wr(0x03512u, d_phyasym, "PHYASYMCLK_CLOCK_CNTL");
   if (have_otgdiv  && rd(0x0012fu) != d_otgdiv)  wr(0x0012fu, d_otgdiv,  "OTG_PIXEL_RATE_DIV");

   uint32_t fc0 = rd(0x0500cu);
   usleep(25000);
   uint32_t fc1 = rd(0x0500cu);
   say("edp_postplane DIAG1: OTG0_FC=%u->%u(+%u/25ms) POS=0x%08x SYNC=0x%08x FIFO0=0x%08x FIFO1=0x%08x SYMCLKA=0x%08x PHYASYM=0x%08x DPREF=0x%08x OTG_DIV=0x%08x",
       fc0, fc1, fc1 - fc0, rd(0x0500au), rd(0x05049u), rd(0x05551u), rd(0x05552u),
       rd(0x00160u), rd(0x03512u), rd(0x00118u), rd(0x0012fu));
   say("edp_postplane DIAG2: SDPIF0=0x%08x COMPBUF=0x%08x DET0=0x%08x SYS_AP=0x%x..0x%x SCL=0x%x HUBP_CNTL=0x%08x EARLIEST=0x%x_%08x FAULT=0x%08x VRAM[1M]=0x%08x VRAM[8M]=0x%08x",
       rd(0x0392fu), rd(0x0397au), rd(0x0397bu),
       rd(0x03af5u), rd(0x03af6u), rd(0x041bbu),
       rd(0x03ab3u), rd(0x03ae6u), rd(0x03ae5u),
       rd(0x03a8cu), vr(0x100000ull), vr(0x800000ull));
   return 0;
}

typedef struct {
   uint32_t w, h, pitch;
   unsigned lanes;
   unsigned sym_10khz;
   uint8_t  bw_byte;
   int      rate_idx;
   uint32_t pwm_ref1, pwm_ref2, pwm_period;
   uint32_t vrr_ok, vrr_min_hz, vrr_max_hz;
} EdpHostLinkCfg;

static void load_edp_host_link_cfg(const char *path, EdpHostLinkCfg *cfg);

static uint32_t detect_edp_fb_mc_hi(void) {
   const uint32_t fb_base_reg = rd(0x03935u) & 0xffffffu;
   return fb_base_reg ? (fb_base_reg >> 8) : 0x80u;
}

/* Always return physical native panel dimensions (post-DSCL0 RECOUT / host capture),
 * NEVER oversized pre-scaler HUBP0 viewports (e.g. 3360x2100 / 3840x2400) so DPG0
 * curtains and edp_clear() cannot mismatch panel timing or overflow into VRAM+0x02000000! */
static void detect_edp_geom(uint32_t *out_w, uint32_t *out_h, uint32_t *out_pitch_px) {
   EdpHostLinkCfg cfg;
   load_edp_host_link_cfg(NULL, &cfg);
   uint32_t w = cfg.w, h = cfg.h, pitch = cfg.pitch;
   const uint32_t scl = rd(0x041bbu);
   const uint32_t recout = rd(0x041d2u); /* DSCL0_RECOUT_SIZE (post-scaler native panel) */
   const uint32_t vp = rd(0x03aaau);     /* HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION */
   const uint32_t dim = (recout != 0u && recout != 0xffffffffu) ? recout : (((scl & 1u) == 0u) ? vp : 0u);
   if (dim != 0u && dim != 0xffffffffu) {
      const uint32_t vw = dim & 0x3fffu;
      const uint32_t vh = (dim >> 16) & 0x3fffu;
      if (vw >= 640u && vw <= 8192u && vh >= 400u && vh <= 8192u) {
         w = vw;
         h = vh;
         pitch = (cfg.w == vw && cfg.h == vh && cfg.pitch >= vw) ? cfg.pitch : vw;
         if ((scl & 1u) == 0u) {
            const uint32_t pr = rd(0x03ac7u);
            if (pr != 0u && pr != 0xffffffffu) {
               const uint32_t p = (pr & 0x3fffu) + 1u;
               if (p >= vw && p <= vw * 2u)
                  pitch = p;
            }
         }
      }
   }
   if (out_w) *out_w = w;
   if (out_h) *out_h = h;
   if (out_pitch_px) *out_pitch_px = pitch;
}

static int edp_black(void) {
   // Arm OPP0 hardware pure-black DPG0 curtain (DPG_MODE=3, RGB=0) and suppress BLON=0
   // so even if NinpiaAMDFramebuffer::setHardwareBrightness() races BLON=1 on mid-wake, the panel only scans pure black.
   uint32_t w = 2880u, h = 1800u;
   detect_edp_geom(&w, &h, NULL);
   wr(0x04d16u, (w << 16) | h, "DPG0_DPG_DIMENSIONS");
   wr(0x04d1au, 0x00000000u, "DPG0_DPG_OFFSET_SEGMENT");
   wr(0x04d17u, 0x00000000u, "DPG0_DPG_COLOUR_R_CR");
   wr(0x04d18u, 0x00000000u, "DPG0_DPG_COLOUR_G_Y");
   wr(0x04d19u, 0x00000000u, "DPG0_DPG_COLOUR_B_CB");
   wr(0x04d14u, 0x00000031u, "DPG0_DPG_CONTROL=SOLID_BLACK");
   return 0;
}

static int edp_clear(void) {
   /* Zero Head 0 linear BAR0 VRAM [0 .. min(pitch*h*4, 32 MiB)) via bulk 4 KiB op=2 writes (~12 ms)
    * while WindowServer is still paused; strictly capped at 0x02000000 so SMU_Table (0x02000000)
    * and PSP_KM_Ring (0x02010000) are NEVER touched even on 4K/scaled configurations. */
   static const uint8_t zpage[4096] = {0};
   uint32_t w = 2880u, h = 1800u, pitch = 2880u;
   detect_edp_geom(&w, &h, &pitch);
   uint64_t total = ((uint64_t)pitch * (uint64_t)h * 4ull + 4095ull) & ~4095ull;
   if (total > 0x02000000ull) total = 0x02000000ull;
   for (uint64_t off = 0; off < total; off += 4096ull) {
      uint64_t in[3] = {2ull, off, 0ull};
      if (IOConnectCallMethod(conn, NINPIA_SEL_PRIV_VRAM_RW, in, 3,
                              zpage, sizeof(zpage), NULL, NULL, NULL, NULL) != KERN_SUCCESS) {
         say("edpclear: bulk write failed at 0x%llx", (unsigned long long)off);
         return 1;
      }
   }
   say("edpclear: zeroed %llu B linear VRAM+0x0 (%ux%u pitch=%u) cleanly",
       (unsigned long long)total, w, h, pitch);
   return 0;
}

static int edp_kick(void) {
   // Keep DPG0=0x31 pure-black curtain UP and BLON=0 while atomically latching HUBP0 onto VMID=0
   // under OTG0_OTG_MASTER_UPDATE_LOCK; lift DPG0=0 ONLY after EARLIEST_INUSE settles on VRAM.
   uint32_t w = 2880u, h = 1800u, pitch_px = 2880u;
   detect_edp_geom(&w, &h, &pitch_px);
   const uint32_t fb_mc_hi = detect_edp_fb_mc_hi();
   if (rd(0x63d4u) & 1u)
      wr(0x63d4u, 0x00030010u, "PANEL_PWRSEQ0_CNTL suppress early BLON");
   usleep(20000);
   if ((rd(0x0392fu) & 7u) != 7u) wr(0x0392fu, 0x18008007u, "DCHUBBUB_SDPIF_CFG0");
   wr(0x03a8bu, 1u, "DCN_VM_FAULT_CNTL clear");
   wr(0x03a8bu, 0u, "DCN_VM_FAULT_CNTL arm");
   if (rd(0x03ab3u) & 5u) {
      wr(0x03ab3u, 0x000f1002u, "HUBP0_DCHUBP_CNTL=UNBLANK");
      usleep(10000);
   }
   // Arm pure-black SOLID_KICK (0x31, DPG_MODE=3) BEFORE latching HUBP0 — never BARS_KICK (0x01).
   wr(0x04d16u, (w << 16) | h, "DPG0_DPG_DIMENSIONS");
   wr(0x04d1au, 0x00000000u, "DPG0_DPG_OFFSET_SEGMENT");
   wr(0x04d17u, 0x00000000u, "DPG0_DPG_COLOUR_R_CR");
   wr(0x04d18u, 0x00000000u, "DPG0_DPG_COLOUR_G_Y");
   wr(0x04d19u, 0x00000000u, "DPG0_DPG_COLOUR_B_CB");
   wr(0x04d14u, 0x00000031u, "DPG0_DPG_CONTROL=SOLID_KICK");

   // Atomically latch HUBP0 pitch/VMID=0/VRAM under OTG0_MASTER_UPDATE_LOCK while curtained.
   // If DSCL0 is active, keep HUBP0 on the dedicated scaled linear buffer (+0x16000000) rather
   // than pointing an oversized scaled viewport at VRAM+0x0!
   uint32_t pitch = pitch_px - 1u, ahi = fb_mc_hi, alo = 0x00000000u;
   if ((rd(0x041bbu) & 1u) != 0u) {
      if (rd(0x03acbu) == fb_mc_hi && rd(0x03acau) != 0u) {
         pitch = rd(0x03ac7u);
         alo   = rd(0x03acau);
      } else {
         const uint32_t vp = rd(0x03aaau);
         const uint32_t sw = (vp != 0u && vp != 0xffffffffu) ? (vp & 0x3fffu) : 0u;
         if (sw >= 640u && sw <= 3840u) {
            pitch = ((sw + 63u) & ~63u) - 1u;
            alo   = 0x16000000u;
         }
      }
   }
   wr(0x0504au, 1u,          "OTG0_OTG_MASTER_UPDATE_LOCK=1");
   for (int i = 0; i < 10 && !(rd(0x0504au) & 0x100u); i++) usleep(10);
   /* Ensure 8-bit ARGB8888 pixel format (0x08) and VSYNC flip type (bit 0 == 0) */
   {
      const uint32_t sc = rd(0x03aa5u);
      const uint32_t cf = rd(0x0418fu);
      const uint32_t fc = rd(0x03adbu);
      if (sc != 0xffffffffu && (sc & 0x7fu) != 0x08u)
         wr(0x03aa5u, (sc & ~0x7fu) | 0x08u, "HUBP0_DCSURF_SURFACE_CONFIG=ARGB8888");
      if (cf != 0xffffffffu && (cf & 0x7fu) != 0x08u)
         wr(0x0418fu, (cf & ~0x7fu) | 0x08u, "CNVC_CFG0_SURFACE_PIXEL_FORMAT=ARGB8888");
      if (fc != 0xffffffffu && (fc & 1u) != 0u)
         wr(0x03adbu, fc & ~1u, "HUBPREQ0_DCSURF_FLIP_CONTROL=VSYNC");
   }
   wr(0x03ac7u, pitch,       "HUBPREQ0_SURFACE_PITCH");
   wr(0x03ac9u, 0x00000000u, "HUBPREQ0_VMID_SETTINGS_0=0");
   wr(0x03acbu, ahi,         "HUBPREQ0_SURFACE_ADDR_HI");
   wr(0x03acau, alo,         "HUBPREQ0_SURFACE_ADDR_LO");
   wr(0x0504au, 0u,          "OTG0_OTG_MASTER_UPDATE_LOCK=0");
   uint32_t remap = rd(0x0e4du);
   if (remap && remap != 0xffffffffu && (remap & 3u) == 0) wr(remap >> 2, 0u, "HDP_FLUSH");
   usleep(30000);
   if (rd(0x03ae6u) != ahi || rd(0x03ae5u) != alo) {
      wr(0x03acau, alo,      "HUBPREQ0_SURFACE_ADDR_LO_2");
      usleep(20000);
   }

   // Lift pure-black DPG0 curtain ONLY AFTER HUBP0 is cleanly latched on VMID=0 VRAM (BLON still 0)
   wr(0x04d14u, 0x00000000u, "DPG0_DPG_CONTROL=OFF");
   usleep(20000);
   say("edpkick: SDPIF0=0x%08x HUBP_CNTL=0x%08x FLIP_CTL=0x%08x BL0=0x%08x INUSE=0x%x_%08x EARLIEST=0x%x_%08x VRAM[0]=0x%08x VRAM[1M]=0x%08x",
       rd(0x0392fu), rd(0x03ab3u), rd(0x03adbu), rd(0x063d4u), rd(0x03ae2u), rd(0x03ae1u),
       rd(0x03ae6u), rd(0x03ae5u), vr(0x0ull), vr(0x100000ull));
   return 0;
}

static int edp_vm0(void) {
   // Clean atomic re-latch of HUBP0 onto VMID=0 physical VRAM after DCN_VM_CONTEXT15 fault teardown
   if ((rd(0x0392fu) & 7u) != 7u) wr(0x0392fu, 0x18008007u, "DCHUBBUB_SDPIF_CFG0");
   wr(0x03b03u, 0u, "HUBPREQ0_DCN_VM_MX_L1_TLB_CNTL=0");
   wr(0x03a8bu, 1u, "DCN_VM_FAULT_CNTL clear");
   wr(0x03a8bu, 0u, "DCN_VM_FAULT_CNTL arm");
   uint32_t w = 2880u, h = 1800u, pitch_px = 2880u;
   detect_edp_geom(&w, &h, &pitch_px);
   const uint32_t fb_mc_hi = detect_edp_fb_mc_hi();
   uint32_t pitch = rd(0x03ac7u), ahi = rd(0x03acbu), alo = rd(0x03acau);
   if (ahi != fb_mc_hi) {
      ahi = fb_mc_hi;
      if ((rd(0x041bbu) & 1u) != 0u) {
         const uint32_t vp = rd(0x03aaau);
         const uint32_t sw = (vp != 0u && vp != 0xffffffffu) ? (vp & 0x3fffu) : pitch_px;
         pitch = ((sw + 63u) & ~63u) - 1u;
         alo = 0x16000000u;
      } else {
         pitch = pitch_px - 1u;
         alo = 0x00000000u;
      }
   }
   if (rd(0x03ab3u) & 5u) wr(0x03ab3u, 0x000f1002u, "HUBP0_DCHUBP_CNTL=UNBLANK");
   wr(0x0504au, 1u,          "OTG0_OTG_MASTER_UPDATE_LOCK=1");
   for (int i = 0; i < 10 && !(rd(0x0504au) & 0x100u); i++) usleep(10);
   {
      const uint32_t sc = rd(0x03aa5u);
      const uint32_t cf = rd(0x0418fu);
      const uint32_t fc = rd(0x03adbu);
      if (sc != 0xffffffffu && (sc & 0x7fu) != 0x08u)
         wr(0x03aa5u, (sc & ~0x7fu) | 0x08u, "HUBP0_DCSURF_SURFACE_CONFIG=ARGB8888");
      if (cf != 0xffffffffu && (cf & 0x7fu) != 0x08u)
         wr(0x0418fu, (cf & ~0x7fu) | 0x08u, "CNVC_CFG0_SURFACE_PIXEL_FORMAT=ARGB8888");
      if (fc != 0xffffffffu && (fc & 1u) != 0u)
         wr(0x03adbu, fc & ~1u, "HUBPREQ0_DCSURF_FLIP_CONTROL=VSYNC");
   }
   wr(0x03ac7u, pitch,       "HUBPREQ0_SURFACE_PITCH");
   wr(0x03ac9u, 0x00000000u, "HUBPREQ0_VMID_SETTINGS_0=0");
   wr(0x03acbu, ahi,         "HUBPREQ0_SURFACE_ADDR_HI");
   wr(0x03acau, alo,         "HUBPREQ0_SURFACE_ADDR_LO");
   wr(0x0504au, 0u,          "OTG0_OTG_MASTER_UPDATE_LOCK=0");
   uint32_t remap = rd(0x0e4du);
   if (remap && remap != 0xffffffffu && (remap & 3u) == 0) wr(remap >> 2, 0u, "HDP_FLUSH");
   usleep(16000);
   say("edpvm0: SDPIF0=0x%08x HUBP_CNTL=0x%08x VMID=0x%x EARLIEST=0x%x_%08x FAULT=0x%08x VRAM[1M]=0x%08x",
       rd(0x0392fu), rd(0x03ab3u), rd(0x03ac9u), rd(0x03ae6u), rd(0x03ae5u), rd(0x03a8cu), vr(0x100000ull));
   return 0;
}

static int edp_diag(void) {
   uint32_t fc0 = rd(0x0500cu);
   usleep(25000);
   uint32_t fc1 = rd(0x0500cu);
   say("edpdiag 1: OTG0_FC=%u->%u(+%u/25ms) POS=0x%08x SYNC=0x%08x OTG0=0x%08x VID0=0x%08x LINK=0x%08x SYMCLKA=0x%08x PHYASYM=0x%08x",
       fc0, fc1, fc1 - fc0, rd(0x0500au), rd(0x05049u), rd(0x05001u), rd(0x055ccu), rd(0x055c8u),
       rd(0x00160u), rd(0x03512u));
   say("edpdiag 2: SDPIF0=0x%08x HUBP_CNTL=0x%08x FLIP=0x%08x VMID=0x%x ADDR=0x%x_%08x INUSE=0x%x_%08x EARLIEST=0x%x_%08x FAULT=0x%08x FADDR=0x%x_%08x RIOMMU=0x%08x TLB=0x%x VRAM[0]=0x%08x VRAM[1M]=0x%08x VRAM[8M]=0x%08x",
       rd(0x0392fu), rd(0x03ab3u), rd(0x03adbu), rd(0x03ac9u), rd(0x03acbu), rd(0x03acau),
       rd(0x03ae2u), rd(0x03ae1u), rd(0x03ae6u), rd(0x03ae5u), rd(0x03a8cu), rd(0x03a8du), rd(0x03a8eu), rd(0x06ac8u), rd(0x03b03u),
       vr(0x0ull), vr(0x100000ull), vr(0x800000ull));
   say("edpdiag 3: CNVC0=0x%08x CM0=0x%08x FMT0=0x%08x/0x%08x XBAR=0x%08x FIFO0=0x%08x FIFO1=0x%08x LB_CTRL=0x%08x MEM_PWR=0x%08x/0x%08x",
       rd(0x04190u), rd(0x041e0u), rd(0x04d00u), rd(0x04d01u), rd(0x05d2eu), rd(0x05551u), rd(0x05552u), rd(0x041d5u), rd(0x04292u), rd(0x042ceu));
   return 0;
}

static int bars(uint64_t off, int w, int h, int pitch);
static int edp_bar(void) {
   edp_diag();
   uint32_t w = 2880u, h = 1800u, pitch = 2880u;
   detect_edp_geom(&w, &h, &pitch);
   say("edpbar: step 1 -> DPG0 color bars (0x01) for 1.5s (%ux%u, bypasses VRAM/HUBP)", w, h);
   wr(0x04d16u, (w << 16) | h, "DPG0_DPG_DIMENSIONS");
   wr(0x04d1au, 0x00000000u, "DPG0_DPG_OFFSET_SEGMENT");
   wr(0x04d17u, 0x00000000u, "DPG0_DPG_COLOUR_R_CR");
   wr(0x04d18u, 0x00000000u, "DPG0_DPG_COLOUR_G_Y");
   wr(0x04d19u, 0x00000000u, "DPG0_DPG_COLOUR_B_CB");
   wr(0x04d14u, 0x00000001u, "DPG0_DPG_CONTROL=COLOR_BARS");
   usleep(1500000);
   say("edpbar: step 2 -> DPG0 solid GREEN (0x31) for 1.0s");
   wr(0x04d18u, 0x00003fffu, "DPG0_DPG_COLOUR_G_Y=MAX");
   wr(0x04d14u, 0x00000031u, "DPG0_DPG_CONTROL=SOLID");
   usleep(1000000);
   wr(0x04d18u, 0x00000000u, "DPG0_DPG_COLOUR_G_Y=0");
   wr(0x04d14u, 0x00000000u, "DPG0_DPG_CONTROL=OFF");
   say("edpbar: step 3 -> latching existing VRAM +0x0 (VMID=0) & pausing 2.0s BEFORE writing zebra stripes");
   wr(0x03ac9u, 0u, "HUBPREQ0_VMID_SETTINGS_0=0");
   wr(0x03acbu, 0x80u, "HUBPREQ0_SURFACE_ADDR_HI");
   wr(0x03acau, 0u, "HUBPREQ0_SURFACE_ADDR_LO");
   wr(0x03ac7u, pitch - 1u, "HUBPREQ0_SURFACE_PITCH");
   sleep(2);
   say("edpbar: step 4 -> writing BAR0 RGB horizontal bands to VRAM +0x0 (%ux%u pitch=%u)", w, h, pitch);
   bars(0, (int)w, (int)h, (int)pitch);
   say("edpbar: after BAR0 fill VRAM[0]=0x%08x VRAM[1M]=0x%08x EARLIEST=0x%x_%08x",
       vr(0x0ull), vr(0x100000ull), rd(0x03ae6u), rd(0x03ae5u));
   return 0;
}

static int dpg_test(int bars_ms, int green_ms) {
   if (bars_ms < 0) bars_ms = 1500;
   if (green_ms < 0) green_ms = 1500;
   uint32_t w = 2880u, h = 1800u;
   detect_edp_geom(&w, &h, NULL);
   say("dpgtest: DPG0 color bars %dms -> solid green %dms -> OFF (%ux%u)", bars_ms, green_ms, w, h);
   wr(0x04d16u, (w << 16) | h, "DPG0_DPG_DIMENSIONS");
   wr(0x04d1au, 0x00000000u, "DPG0_DPG_OFFSET_SEGMENT");
   wr(0x04d17u, 0x00000000u, "DPG0_DPG_COLOUR_R_CR");
   wr(0x04d18u, 0x00000000u, "DPG0_DPG_COLOUR_G_Y");
   wr(0x04d19u, 0x00000000u, "DPG0_DPG_COLOUR_B_CB");
   if (bars_ms > 0) {
      wr(0x04d14u, 0x00000001u, "DPG0_DPG_CONTROL=COLOR_BARS");
      usleep((useconds_t)bars_ms * 1000u);
   }
   if (green_ms > 0) {
      wr(0x04d18u, 0x00003fffu, "DPG0_DPG_COLOUR_G_Y=MAX");
      wr(0x04d14u, 0x00000031u, "DPG0_DPG_CONTROL=SOLID_GREEN");
      usleep((useconds_t)green_ms * 1000u);
   }
   wr(0x04d18u, 0x00000000u, "DPG0_DPG_COLOUR_G_Y=0");
   wr(0x04d14u, 0x00000000u, "DPG0_DPG_CONTROL=OFF");
   return 0;
}

static int edp_dump(const char *path) {
   static const uint32_t kPipe0Dump[] = {
      0x00124u, 0x00140u, 0x00141u, 0x00142u, 0x00159u, 0x00176u,
      0x03540u, 0x03541u, 0x03542u, 0x03543u, 0x0358au,
      0x036a3u, 0x036a4u, 0x036b1u, 0x036b2u, 0x036b6u, 0x036c0u,
      0x0397au, 0x0397bu, 0x039e4u, 0x039edu, 0x03a8cu, 0x03aa5u, 0x03aa6u, 0x03aa7u,
      0x03aa9u, 0x03aaau, 0x03aabu, 0x03aacu, 0x03aadu, 0x03aaeu, 0x03aafu, 0x03ab0u,
      0x03ab1u, 0x03ab2u, 0x03ab3u, 0x03ab4u, 0x03ab6u, 0x03ab7u, 0x03ac7u, 0x03ac9u,
      0x03acau, 0x03acbu, 0x03adau, 0x03adbu, 0x03ae5u, 0x03ae6u, 0x03ae9u, 0x03aeau,
      0x03aebu, 0x03aecu, 0x03aedu, 0x03af4u, 0x03af5u, 0x03af6u, 0x03b03u, 0x03b04u,
      0x03b05u, 0x03b06u, 0x03b07u, 0x03b08u, 0x03b09u, 0x03b0au, 0x03b0bu, 0x03b0du,
      0x03b12u, 0x03b13u, 0x03b16u, 0x03b17u, 0x03b1du, 0x03b2cu, 0x03b38u,
      0x04185u, 0x0418fu, 0x04190u, 0x0419fu, 0x041adu, 0x041aeu, 0x041bbu, 0x041bdu,
      0x041ccu, 0x041d1u, 0x041d2u, 0x041d3u, 0x041d4u, 0x041d5u, 0x041d7u,
      0x041e0u, 0x041e1u, 0x041eeu, 0x041fdu, 0x04247u, 0x04291u, 0x04297u, 0x042d0u,
      0x04cffu, 0x04d00u, 0x04d01u, 0x04d02u, 0x04d03u, 0x04d04u, 0x04d05u, 0x04d09u,
      0x04d14u, 0x04d16u, 0x04d44u, 0x04d49u, 0x04d4cu,
      0x04f8bu, 0x04f8cu, 0x04f8fu, 0x04f90u, 0x04feau, 0x04febu, 0x04fecu, 0x04fedu,
      0x04feeu, 0x04fefu, 0x04ff0u, 0x04ff1u, 0x04ff3u, 0x04ff6u, 0x04ff7u, 0x04ff8u,
      0x04ff9u, 0x05001u, 0x0500au, 0x05026u, 0x05041u, 0x05045u, 0x05046u, 0x05047u,
      0x05048u, 0x05049u, 0x0504au, 0x05051u,
      0x053d4u, 0x053d6u, 0x0552du, 0x0554bu, 0x05551u, 0x05552u, 0x05571u, 0x05572u,
      0x055c8u, 0x055c9u, 0x055cau, 0x055cbu, 0x055ccu, 0x055cdu, 0x055ceu, 0x055cfu,
      0x055d0u, 0x055d1u, 0x055d2u, 0x055d3u, 0x055d7u, 0x055d8u, 0x055ddu, 0x055deu,
      0x055ebu, 0x055f0u, 0x0560cu, 0x0560du, 0x0560eu, 0x0560fu,
      0x063d4u, 0x063d5u, 0x063d9u, 0x063dbu,
      0x09000u, 0x09001u, 0x09002u, 0x09003u, 0x09005u, 0x09006u, 0x09007u, 0x09008u,
      0x09009u, 0x0900au, 0x0900bu, 0x0900cu, 0x09100u, 0x0914bu,
      0x09580u, 0x095a1u, 0x095a2u, 0x095a3u, 0x095a4u, 0x095a5u, 0x095a6u, 0x095a7u,
   };
   FILE *f = fopen(path, "w");
   if (!f) { perror(path); return 1; }
   for (int i = 0; i < NUM_EDP_GLOBAL_REGS; i++)
      fprintf(f, "%05x %08x %s\n", kEdpGlobalRegs[i].reg, rd(kEdpGlobalRegs[i].reg), kEdpGlobalRegs[i].name);
   for (int i = 0; i < NUM_EDP_HUBBUB_EXTRA_REGS; i++)
      fprintf(f, "%05x %08x %s\n", kEdpHubbubExtraRegs[i].reg, rd(kEdpHubbubExtraRegs[i].reg), kEdpHubbubExtraRegs[i].name);
   for (int i = 0; i < NUM_EDP_DCCG_REGS; i++)
      fprintf(f, "%05x %08x %s\n", kEdpDccgRegs[i].reg, rd(kEdpDccgRegs[i].reg), kEdpDccgRegs[i].name);
   for (size_t i = 0; i < sizeof(kPipe0Dump) / sizeof(kPipe0Dump[0]); i++)
      fprintf(f, "%05x %08x PIPE0_%05x\n", kPipe0Dump[i], rd(kPipe0Dump[i]), kPipe0Dump[i]);
   fflush(f);
   fclose(f);
   chmod(path, 0644);
   say("edpdump: wrote %d regs to %s",
       (int)(NUM_EDP_GLOBAL_REGS + NUM_EDP_HUBBUB_EXTRA_REGS + NUM_EDP_DCCG_REGS + sizeof(kPipe0Dump) / sizeof(kPipe0Dump[0])), path);
   return 0;
}

static void aux0_init(void);
static int dpcd0_wr1(uint32_t addr, uint8_t v);
static int edp_tx_cmd(unsigned action, unsigned laneset, unsigned lanes, unsigned sym_10khz);
static int edp_off(void) {
   say("edpoff: blanking Pipe 0 + disabling DP0 + powering down eDP VDD (550ms T12 wait)...");
   aux0_init();
   wr(0x055ccu, rd(0x055ccu) & ~1u, "DP0_DP_VID_STREAM_CNTL=0");
   wr(0x055c8u, 0u, "DP0_DP_LINK_CNTL=0");
   wr(0x05572u, 0u, "DIG0_DIG_BE_EN_CNTL=0");
   wr(0x05001u, 0x00001200u, "OTG0_OTG_CONTROL=0");
   wr(0x03ab3u, 0x000f1003u, "HUBP0_DCHUBP_CNTL=BLANK");
   dpcd0_wr1(0x600, 2);
   edp_tx_cmd(0, 0, 0, 0);
   usleep(30000);
   wr(0x063d4u, 0x00030000u, "PANEL_PWRSEQ0_CNTL DIGON=0 BLON=0");
   usleep(550000);
   say("edpoff: done (PWRSEQ0_STATE=0x%08x OTG0=0x%08x VID0=0x%08x)", rd(0x063d5u), rd(0x05001u), rd(0x055ccu));
   return 0;
}

static int edp_suspend(void) {
   say("edpsuspend: blanking Pipe 0 + DP0/OTG0 off + UNIPHY_A off + DMUB D3 for True S0i3...");
   uint32_t vps = rd(0x7e02u);
   if (vps != 0xffffffffu && (vps & 4u)) {
      wr(0x7e02u, (vps & ~7u) | 1u, "UVD_POWER_STATUS disarm PG_EN");
   }
   wr(0x03ab3u, rd(0x03ab3u) | 1u, "HUBP0_DCHUBP_CNTL=BLANK");
   usleep(20000);
   aux0_init();
   dpcd0_wr1(0x600, 2);
   wr(0x055ccu, rd(0x055ccu) & ~1u, "DP0_DP_VID_STREAM_CNTL=0");
   usleep(16000);
   wr(0x055c8u, 0u, "DP0_DP_LINK_CNTL=0");
   wr(0x05572u, 0u, "DIG0_DIG_BE_EN_CNTL=0");
   wr(0x05001u, rd(0x05001u) & ~1u, "OTG0_OTG_CONTROL=0");
   usleep(16000);
   uint32_t s0 = rd(0x036a3u);
   if ((s0 & 3u) == 3u) {
      edp_tx_cmd(0, 0, 0, 0);
      wr(0x063d4u, 0x00030000u, "PANEL_PWRSEQ0_CNTL DIGON=0 BLON=0");
      wr(0x036b8u, 0x10080000u, "DMCUB_GPINT_NOTIFY_STREAM0");
      usleep(2000);
      uint64_t w_init[8] = { 0x0000000000000148ull, 0, 0, 0, 0, 0, 0, 0 };
      cmdw(w_init);
      uint64_t w_d3[8]   = { 0x0000000804000348ull, 0, 0, 0, 0, 0, 0, 0 };
      cmdw(w_d3);
   } else {
      wr(0x063d4u, 0x00030000u, "PANEL_PWRSEQ0_CNTL DIGON=0 BLON=0");
   }
   say("edpsuspend: done (SCRATCH0=0x%08x OTG0=0x%08x VID0=0x%08x PWRSEQ0=0x%08x)",
       rd(0x036a3u), rd(0x05001u), rd(0x055ccu), rd(0x063d4u));
   return 0;
}

static void aux0_init(void) {
   quiet = 1;
   wr(DDC1_MASK, 0xcf410000u, ""); wr(DDC1_A, 0, ""); wr(DDC1_EN, 0, "");
   wr(AUX_CTRL_5, rd(AUX_CTRL_5) & ~0x1000u, "");
   wr(AUX0_CONTROL, 0x01040101u, "");
   wr(AUX0_RX_CTRL0, 0x103d1110u, "");
   wr(AUX0_RX_CTRL1, 0x00016400u, "");
   quiet = 0;
}

static int aux0_xfer_ex(unsigned cmd4, uint32_t addr, const uint8_t *w, int wlen, int rlen, uint8_t *r, int *got, int addr_only) {
   int rc = -1; quiet = 1; if (got) *got = 0;
   wr(AUX0_ARB_CONTROL, 0x10000, "");
   int i; for (i = 0; i < 200 && (rd(AUX0_ARB_CONTROL) & 0xc) != 0x4; i++) usleep(50);
   if (i == 200) { quiet = 0; say("aux0: engine not granted (0x%x)", rd(AUX0_ARB_CONTROL)); return -2; }
   wr(AUX0_INT_CONTROL, 0x42, "");
   for (i = 0; i < 200 && (rd(AUX0_SW_STATUS) & 1); i++) usleep(50);
   const int n = 3 + (addr_only ? 0 : 1) + wlen;
   wr(AUX0_SW_CONTROL, (uint32_t)n << 16, "");
   wr(AUX0_SW_DATA, 0x80000000u | ((cmd4 << 4 | ((addr >> 16) & 0xf)) << 8), "");
   wr(AUX0_SW_DATA, ((addr >> 8) & 0xff) << 8, ""); wr(AUX0_SW_DATA, (addr & 0xff) << 8, "");
   if (!addr_only) wr(AUX0_SW_DATA, (uint32_t)((wlen ? wlen : rlen) - 1) << 8, "");
   for (i = 0; i < wlen; i++) wr(AUX0_SW_DATA, (uint32_t)w[i] << 8, "");
   wr(AUX0_SW_CONTROL, (uint32_t)n << 16 | 1, "");
   uint32_t st = 0; for (i = 0; i < 2000; i++) { st = rd(AUX0_SW_STATUS); if (st & 1) break; usleep(10); }
   if (!(st & 1)) rc = -3;
   else if (st & 0x200) rc = -4;
   else if ((st & 0x00f0f0f0u) && ((st >> 24) & 0x1f) == 0) rc = -5;
   else {
      const int cnt = (st >> 24) & 0x1f;
      const int maxr = (r && rlen > 0) ? (rlen < 16 ? rlen : 16) : 0;
      wr(AUX0_SW_DATA, 0x80000001u, "");
      rc = (rd(AUX0_SW_DATA) >> 8) & 0xff;
      for (i = 0; i + 1 < cnt && i < 16; i++) { const uint8_t b = (rd(AUX0_SW_DATA) >> 8) & 0xff; if (i < maxr) r[i] = b; }
      if (got) *got = (i < maxr) ? i : maxr;
   }
   wr(AUX0_ARB_CONTROL, 0x20004, "");
   quiet = 0;
   if (rc < 0) say("aux0: transaction failed (%d, status 0x%08x)", rc, st);
   return rc;
}

static int aux0_xfer(unsigned cmd4, uint32_t addr, const uint8_t *w, int wlen, int rlen, uint8_t *r, int *got) {
   return aux0_xfer_ex(cmd4, addr, w, wlen, rlen, r, got, 0);
}

static int i2c0_aux(unsigned cmd4, uint32_t i2c_dev, const uint8_t *w, int wlen, int rlen, uint8_t *r, int *got, int addr_only) {
   int rep = -1;
   for (int t = 0; t < 30; t++) {
      rep = aux0_xfer_ex(cmd4, i2c_dev, w, wlen, rlen, r, got, addr_only);
      if (rep < 0 || !((rep >> 4) & 0xa)) break;
      usleep(800);
   }
   return rep;
}

static int dpcd0_rd(uint32_t addr, uint8_t *b, int n);

/* Query DMCUB PSR state via GPINT (DMUB_GPINT__GET_PSR_STATE = 7; response in SCRATCH7). */
static int dmub_psr_get_state(uint32_t *out_state) {
   if ((rd(SCRATCH0) & 3u) != 3u) return -1;
   const uint32_t cmd_base = (7u << 16);
   quiet = 1;
   wr(GPINT1, 0x10000000u | cmd_base, "");
   int ok = 0;
   for (int i = 0; i < 400; i++) {
      if (rd(GPINT1) == cmd_base) { ok = 1; break; }
      usleep(20);
   }
   uint32_t st = ok ? rd(SCRATCH7) : 0xFFFFFFFFu;
   quiet = 0;
   if (out_state) *out_state = st;
   return ok ? 0 : -2;
}

static int edp_psr_status(void) {
   uint32_t fw_st = 0xFFFFFFFFu;
   int gp_rc = dmub_psr_get_state(&fw_st);
   uint8_t psr_cfg = 0, psr_st[5] = {0};
   int dp_ok = (rd(AUX0_CONTROL) & 1u) && (dpcd0_rd(0x00170, &psr_cfg, 1) == 0) &&
               (dpcd0_rd(0x02006, psr_st, 5) == 0);
   say("psrstatus: SCRATCH0=0x%08x fw_psr_state=%s(0x%x) dpcd_170=0x%02x err=0x%02x evt=0x%02x sts=0x%02x",
       rd(SCRATCH0), gp_rc == 0 ? "ok" : "err", fw_st,
       dp_ok ? psr_cfg : 0xFFu,
       dp_ok ? psr_st[0] : 0xFFu, dp_ok ? psr_st[1] : 0xFFu, dp_ok ? psr_st[2] : 0xFFu);
   return (gp_rc == 0) ? 0 : 1;
}

/* Arm PSR1 configuration in DPCD 0x170 + DMCUB (SET_VERSION=PSR1 + COPY_SETTINGS) without entering PSR yet. */
static int edp_psr_init(void) {
   if ((rd(SCRATCH0) & 3u) != 3u || !(rd(AUX0_CONTROL) & 1u)) {
      say("psrinit: DMCUB or AUX0 not ready (SCRATCH0=0x%08x AUX0=0x%08x)", rd(SCRATCH0), rd(AUX0_CONTROL));
      return 1;
   }
   uint8_t caps[2] = {0};
   if (dpcd0_rd(0x00070, caps, 2) != 0 || caps[0] == 0u) {
      say("psrinit: panel does not advertise PSR support (DPCD 0x70=0x%02x)", caps[0]);
      return 1;
   }
   /* Enable sink PSR1 in DPCD 0x170: bit 0 = PSR_ENABLE, bit 1 = MAIN_LINK_ACTIVE=0 (link off in PSR1),
    * bit 5 = CRC_VERIFICATION=0; keep minimal safe PSR1 flags. */
   if (dpcd0_wr1(0x00170, 0x01u) != 0) {
      say("psrinit: DPCD 0x170 write failed");
      return 1;
   }
   /* 1. DMUB_CMD__PSR_SET_VERSION (type=64, sub_type=0, payload=8; version=0 PSR1, cmd_ver=1, panel=0) */
   uint8_t buf[64];
   memset(buf, 0, sizeof(buf));
   buf[0] = 64u; buf[1] = 0u; buf[2] = 0u; buf[3] = 8u;
   buf[8] = 1u;  /* cmd_version = 1 */
   buf[9] = 0u;  /* panel_inst = 0 */
   uint64_t w[8];
   memcpy(w, buf, sizeof(w));
   if (cmdw(w) != 0) {
      dpcd0_wr1(0x00170, 0x00u);
      say("psrinit: DMUB PSR_SET_VERSION failed");
      return 2;
   }
   /* 2. DMUB_CMD__PSR_COPY_SETTINGS (type=64, sub_type=1, payload=44) for WUJIE 14 Pipe 0 2880x1800@120Hz */
   memset(buf, 0, sizeof(buf));
   buf[0] = 64u; buf[1] = 1u; buf[2] = 0u; buf[3] = 44u;
   /* data starts at buf[4]: debug=0 (4B), psr_level=1 (2B), dpp..aux=0 (8B), smu_opt=0, ... */
   buf[8]  = 0x01u; buf[9]  = 0x00u; /* psr_level = 0x0001 (conservative PSR1) */
   buf[24] = 30u;   buf[25] = 0u;    /* init_sdp_deadline = 30 lines */
   buf[28] = 4u;                     /* line_time_in_us = 4 us (8333us / 1889 lines) */
   buf[34] = 1u;                     /* cmd_version = 1 */
   buf[35] = 0u;                     /* panel_inst = 0 */
   memcpy(w, buf, sizeof(w));
   if (cmdw(w) != 0) {
      dpcd0_wr1(0x00170, 0x00u);
      say("psrinit: DMUB PSR_COPY_SETTINGS failed");
      return 2;
   }
   say("psrinit: PSR1 armed (DPCD_0x70=0x%02x CAPS=0x%02x); run 'psren' or sysctl debug.ninpia_fb_psr=1 to test",
       caps[0], caps[1]);
   return edp_psr_status();
}

static int edp_psr_toggle(int enable) {
   if ((rd(SCRATCH0) & 3u) != 3u) {
      say("psr%s: DMCUB not ready", enable ? "en" : "dis");
      return 1;
   }
   uint64_t w[8] = {0};
   w[0] = (0x0000000100000040ull) | ((uint64_t)(enable ? 2u : 3u) << 8);
   if (cmdw(w) != 0) {
      say("psr%s: DMUB mailbox command failed", enable ? "en" : "dis");
      return 2;
   }
   uint32_t st = 0xFFFFFFFFu;
   for (int i = 0; i < 400; i++) {
      if (dmub_psr_get_state(&st) == 0) {
         if ((enable && st != 0u) || (!enable && st == 0u)) break;
      }
      usleep(500);
   }
   if (!enable && (rd(AUX0_CONTROL) & 1u))
      (void)dpcd0_wr1(0x00170, 0x00u);
   say("psr%s: done (fw_psr_state=0x%x)", enable ? "en" : "dis", st);
   return ((enable && st != 0u) || (!enable && st == 0u)) ? 0 : 3;
}

/* 100% read-only eDP DPCD PSR/VRR capability & EDID primaries probe (never writes DPCD or pipe regs). */
static int edp_psr_probe(const char *edid_out_path) {
   const uint32_t hpd = rd(HPD0_STS);
   const uint32_t auxctl = rd(AUX0_CONTROL);
   const uint32_t otg0 = rd(0x05001u);
   say("psrprobe: HPD0=0x%08x AUX0_CTL=0x%08x OTG0=0x%08x (read-only DPCD+EDID probe)", hpd, auxctl, otg0);
   if ((auxctl & 1u) == 0u) {
      say("psrprobe: AUX0_CONTROL disabled (0x%08x) — refusing to alter DCN registers; panel must be lit", auxctl);
      return 1;
   }

   uint8_t base[16] = {0}, psr[5] = {0}, psr_cfg = 0, psr_st[5] = {0}, edp_cap[4] = {0};
   if (dpcd0_rd(0x00000, base, 16) != 0) {
      say("psrprobe: DPCD 0x00000 read failed");
      return 1;
   }
   const int msa_ignored = (base[7] >> 6) & 1;
   say("psrprobe: DPCD rev=%x.%x max_rate=0x%02x max_lanes=%d eDP_cfg_cap=0x%02x MSA_TIMING_PAR_IGNORED=%d",
       base[0] >> 4, base[0] & 0xf, base[1], base[2] & 0x1f, base[0x0d], msa_ignored);

   if (dpcd0_rd(0x00070, psr, 5) == 0) {
      const uint16_t su_x = (uint16_t)psr[2] | ((uint16_t)psr[3] << 8);
      say("psrprobe: DPCD 0x00070..74 = %02x %02x %02x %02x %02x (PSR_VER=0x%02x PSR_CAPS=0x%02x SU_X=%u SU_Y=%u)",
          psr[0], psr[1], psr[2], psr[3], psr[4], psr[0], psr[1], su_x, psr[4]);
   }
   if (dpcd0_rd(0x00170, &psr_cfg, 1) == 0) {
      say("psrprobe: DPCD 0x00170 PSR_EN_CFG=0x%02x", psr_cfg);
   }
   if (dpcd0_rd(0x02006, psr_st, 5) == 0) {
      say("psrprobe: DPCD 0x02006..0A = err=0x%02x evt=0x%02x sts=0x%02x crc=%02x%02x",
          psr_st[0], psr_st[1], psr_st[2], psr_st[4], psr_st[3]);
   }
   if (dpcd0_rd(0x00700, edp_cap, 4) == 0) {
      say("psrprobe: DPCD 0x00700..03 eDP_rev=0x%02x cap1=0x%02x cap2=0x%02x cap3=0x%02x",
          edp_cap[0], edp_cap[1], edp_cap[2], edp_cap[3]);
   }

   const char *psr_verdict = "UNSUPPORTED";
   if (psr[0] == 0x01) psr_verdict = "SUPPORTED_PSR1";
   else if (psr[0] == 0x02) psr_verdict = "SUPPORTED_PSR2";
   else if (psr[0] == 0x03) psr_verdict = "SUPPORTED_PSR2_YCOORD";
   else if (psr[0] == 0x04) psr_verdict = "SUPPORTED_PSR2_EARLY_TRANSPORT";
   else if (psr[0] != 0x00) psr_verdict = "SUPPORTED_EXTENDED";
   say("PSR_VERDICT: %s (DPCD_0x70=0x%02x CAPS=0x%02x LINK_TRAIN_REQ=%d SETUP_TIME_US=%d)",
       psr_verdict, psr[0], psr[1], (psr[1] & 1) ? 0 : 1, 330 - 55 * ((psr[1] >> 1) & 7));

   /* Read EDID block 0 (+ optional block 1) via I2C-over-AUX0 (0x50), 100% read-only. */
   uint8_t edid[256];
   memset(edid, 0, sizeof(edid));
   int blocks = 1, edid_ok = 1;
   for (int b = 0; b < blocks && b < 2; b++) {
      uint8_t off = (uint8_t)(b * 128);
      if (i2c0_aux(4, 0x50, &off, 1, 0, NULL, NULL, 0) != 0) { edid_ok = 0; break; }
      for (int done = 0; done < 128; ) {
         int req = (128 - done < 16) ? (128 - done) : 16;
         int got = 0;
         if (i2c0_aux(5, 0x50, NULL, 0, req, edid + b * 128 + done, &got, 0) != 0 || got <= 0) {
            edid_ok = 0;
            break;
         }
         done += got;
      }
      i2c0_aux(1, 0x50, NULL, 0, 0, NULL, NULL, 1);
      if (!edid_ok) break;
      if (b == 0 && edid[126] > 0) blocks = 2;
   }
   if (edid_ok && edid[0] == 0x00 && edid[1] == 0xff && edid[6] == 0xff && edid[7] == 0x00) {
      unsigned sum = 0;
      for (int i = 0; i < 128; i++) sum += edid[i];
      uint16_t mfg = ((uint16_t)edid[8] << 8) | edid[9];
      char mfg_str[4] = {
         (char)('A' + ((mfg >> 10) & 31) - 1),
         (char)('A' + ((mfg >> 5) & 31) - 1),
         (char)('A' + (mfg & 31) - 1),
         '\0'
      };
      uint16_t prod = (uint16_t)edid[10] | ((uint16_t)edid[11] << 8);
      int bpc_code = (edid[20] >> 4) & 7;
      static const int bpc_tbl[8] = {0, 6, 8, 10, 12, 14, 16, 0};
      int bpc = (edid[20] & 0x80) ? bpc_tbl[bpc_code] : 0;

      /* Decode 10-bit CIE 1931 chromaticity coordinates (EDID bytes 25..34) */
      uint16_t rx = ((uint16_t)edid[27] << 2) | ((edid[25] >> 6) & 3);
      uint16_t ry = ((uint16_t)edid[28] << 2) | ((edid[25] >> 4) & 3);
      uint16_t gx = ((uint16_t)edid[29] << 2) | ((edid[25] >> 2) & 3);
      uint16_t gy = ((uint16_t)edid[30] << 2) | (edid[25] & 3);
      uint16_t bx = ((uint16_t)edid[31] << 2) | ((edid[26] >> 6) & 3);
      uint16_t by = ((uint16_t)edid[32] << 2) | ((edid[26] >> 4) & 3);
      uint16_t wx = ((uint16_t)edid[33] << 2) | ((edid[26] >> 2) & 3);
      uint16_t wy = ((uint16_t)edid[34] << 2) | (edid[26] & 3);
      double rxf = rx / 1024.0, ryf = ry / 1024.0;
      double gxf = gx / 1024.0, gyf = gy / 1024.0;
      double bxf = bx / 1024.0, byf = by / 1024.0;
      double wxf = wx / 1024.0, wyf = wy / 1024.0;
      double area = 0.5 * (rxf * (gyf - byf) + gxf * (byf - ryf) + bxf * (ryf - gyf));
      if (area < 0.0) area = -area;
      double srgb_ratio = area / 0.11205 * 100.0;
      double p3_ratio = area / 0.15165 * 100.0;
      const char *gamut_cls = (rxf >= 0.665 && gyf >= 0.670) ? "DCI-P3_WIDE"
                            : (rxf >= 0.630 && gyf >= 0.590) ? "SRGB_100"
                            : "NARROW_SRGB";

      /* Parse 18-byte descriptor blocks (54, 72, 90, 108) for DTD, Panel Name (0xFC), V-range (0xFD) */
      char panel_name[16] = "unknown";
      int vmin_hz = 0, vmax_hz = 0;
      int pref_w = 0, pref_h = 0, pref_hz = 0;
      for (int off = 54; off <= 108; off += 18) {
         const uint8_t *d = edid + off;
         if (d[0] != 0 || d[1] != 0) {
            if (pref_w == 0) {
               unsigned pclk_10khz = (unsigned)d[0] | ((unsigned)d[1] << 8);
               unsigned hact = d[2] | (((unsigned)d[4] & 0xf0u) << 4);
               unsigned hblk = d[3] | (((unsigned)d[4] & 0x0fu) << 8);
               unsigned vact = d[5] | (((unsigned)d[7] & 0xf0u) << 4);
               unsigned vblk = d[6] | (((unsigned)d[7] & 0x0fu) << 8);
               unsigned htot = hact + hblk, vtot = vact + vblk;
               pref_w = (int)hact; pref_h = (int)vact;
               if (htot && vtot) pref_hz = (int)((pclk_10khz * 10000ULL + (uint64_t)htot * vtot / 2) / ((uint64_t)htot * vtot));
            }
         } else if (d[3] == 0xfc || d[3] == 0xfe) {
            if (!strcmp(panel_name, "unknown")) {
               int k = 0;
               for (int j = 5; j < 18 && d[j] != '\n' && d[j] != '\0'; j++) {
                  if (d[j] >= 0x20 && d[j] < 0x7f) panel_name[k++] = (char)d[j];
               }
               while (k > 0 && panel_name[k - 1] == ' ') k--;
               panel_name[k] = '\0';
            }
         } else if (d[3] == 0xfd) {
            vmin_hz = d[5];
            vmax_hz = d[6];
         }
      }
      say("EDID_PANEL: mfg=%s prod=0x%04x name=\"%s\" bpc=%d pref=%dx%d@%dHz blocks=%d csum=%s",
          mfg_str, prod, panel_name, bpc, pref_w, pref_h, pref_hz, blocks, (sum & 0xff) ? "BAD" : "ok");
      say("VRR_VERDICT: MSA_IGNORED=%d EDID_VRANGE=%d..%dHz", msa_ignored, vmin_hz, vmax_hz);
      say("GAMUT_VERDICT: %s R=(%.4f,%.4f) G=(%.4f,%.4f) B=(%.4f,%.4f) W=(%.4f,%.4f) area=%.4f (%.1f%% sRGB, %.1f%% P3)",
          gamut_cls, rxf, ryf, gxf, gyf, bxf, byf, wxf, wyf, area, srgb_ratio, p3_ratio);
      if (edid_out_path) {
         FILE *ef = fopen(edid_out_path, "wb");
         if (ef) { fwrite(edid, 1, (size_t)blocks * 128, ef); fclose(ef); say("psrprobe: saved %dB EDID to %s", blocks * 128, edid_out_path); }
      }
   } else {
      say("EDID_PANEL: I2C-over-AUX0 EDID read unavailable (edid_ok=%d hdr=%02x%02x)", edid_ok, edid[0], edid[1]);
      say("VRR_VERDICT: MSA_IGNORED=%d EDID_VRANGE=unknown", msa_ignored);
   }
   return 0;
}

static int dpcd0_rd(uint32_t addr, uint8_t *b, int n) {
   for (int done = 0; done < n; ) {
      int k = n - done > 16 ? 16 : n - done, got = 0, rep = -1;
      for (int t = 0; t < 8; t++) { rep = aux0_xfer(9, addr + done, NULL, 0, k, b + done, &got); if (rep < 0 || (rep >> 4) != 2) break; usleep(1000); }
      if (rep < 0 || (rep >> 4) != 0 || got <= 0) { say("dpcd0 read 0x%05x failed (reply 0x%02x)", addr + done, rep); return -1; }
      done += got;
   }
   return 0;
}

static int dpcd0_wr(uint32_t addr, const uint8_t *b, int n) {
   int rep = -1;
   for (int t = 0; t < 8; t++) { rep = aux0_xfer(8, addr, b, n, 0, NULL, NULL); if (rep < 0 || (rep >> 4) != 2) break; usleep(1000); }
   if (rep < 0 || (rep >> 4) != 0) { say("dpcd0 write 0x%05x failed (reply 0x%02x)", addr, rep); return -1; }
   return 0;
}
static int dpcd0_wr1(uint32_t addr, uint8_t v) { return dpcd0_wr(addr, &v, 1); }

static int edp_tx_cmd(unsigned action, unsigned laneset, unsigned lanes, unsigned sym_10khz) {
   // DIG1_TRANSMITTER_CONTROL for UNIPHY_A (phyid=0, hpdsel=1 HPD0, digfe_sel=0 DIG0, connobj_id=0x14 eDP)
   uint64_t w[8] = {0};
   w[0] = 0x000000003c000180ull | (uint64_t)action << 40 | (uint64_t)laneset << 48 | (uint64_t)lanes << 56;
   w[1] = action == 1  ? (0xf400000100000000ull | sym_10khz)
        : action == 11 ? (0xf614000100000000ull | sym_10khz)
        :                 0xf414000100000000ull;
   if (action == 0) w[0] = 0x000000003c000180ull;
   return cmdw(w);
}

static int edp_panel_vdd_on(void) {
   // Ensure panel VDD (DIGON, 0x63d4 bit 4) is up and wait up to 300ms for real eDP HPD0_STS (0x53d4 bit 1) + PWRSEQ settled
   wr(HPD0_CTRL, 0x10fa09c4u, "HPD0_DC_HPD_CONTROL");
   uint32_t pwr = rd(0x63d4);
   int need_settle = 0;
   if ((pwr & 0x00030011u) != 0x00030010u || (rd(0x63d5) & 0x400u) != 0 || (rd(HPD0_STS) & 2u) == 0) {
      if ((pwr & 0x00030011u) != 0x00030010u)
         wr(0x63d4, 0x00030010u, "PANEL_PWRSEQ0_CNTL DIGON=1 BLON=0");
      need_settle = 1;
   }
   int t;
   for (t = 0; t < 300; t++) {
      if (rd(0x63d4) & 1u)
         wr(0x63d4, 0x00030010u, "PANEL_PWRSEQ0_CNTL suppress early BLON");
      if ((rd(HPD0_STS) & 2u) && (rd(0x63d5) & 0x400u) == 0) break;
      usleep(1000);
   }
   if (need_settle) usleep(25000);
   say("edp: VDD on after %d ms (PWRSEQ0_STATE=0x%08x HPD0=0x%08x GPIO_Y=0x%x)",
       t, rd(0x63d5), rd(HPD0_STS), rd(GPIO_HPD_Y));
   aux0_init();
   return ((rd(GPIO_HPD_Y) & 1u) || (rd(HPD0_STS) & 2u)) ? 0 : 1;
}

static void load_edp_host_link_cfg(const char *path, EdpHostLinkCfg *cfg) {
   cfg->w = 2880u; cfg->h = 1800u; cfg->pitch = 2880u;
   cfg->lanes = 4u; cfg->sym_10khz = 54000u; cfg->bw_byte = 0x14u; cfg->rate_idx = -1;
   cfg->pwm_ref1 = 0x00030f9fu; cfg->pwm_ref2 = 0x00001802u; cfg->pwm_period = 0x000c0fa0u;
   cfg->vrr_ok = 1u; cfg->vrr_min_hz = 48u; cfg->vrr_max_hz = 120u;
   if (!path) path = "/Users/Shared/ninpia/display/edp_link_host.txt";
   FILE *f = fopen(path, "r");
   if (!f) return;
   char k[64]; unsigned v = 0;
   while (fscanf(f, "%63s %x", k, &v) == 2) {
      if (!strcmp(k, "w") && v >= 640u && v <= 8192u) cfg->w = v;
      else if (!strcmp(k, "h") && v >= 400u && v <= 8192u) cfg->h = v;
      else if (!strcmp(k, "pitch") && v >= 640u && v <= 16384u) cfg->pitch = v;
      else if (!strcmp(k, "lanes") && (v == 1u || v == 2u || v == 4u)) cfg->lanes = v;
      else if (!strcmp(k, "sym_10khz") && v >= 16200u && v <= 81000u) cfg->sym_10khz = v;
      else if (!strcmp(k, "bw_byte")) cfg->bw_byte = (uint8_t)(v & 0xffu);
      else if (!strcmp(k, "rate_idx")) cfg->rate_idx = (v < 8u) ? (int)v : -1;
      else if (!strcmp(k, "pwm_ref1") && v) cfg->pwm_ref1 = v;
      else if (!strcmp(k, "pwm_ref2") && v) cfg->pwm_ref2 = v;
      else if (!strcmp(k, "pwm_period") && (v & 0xffffu)) cfg->pwm_period = v;
      else if (!strcmp(k, "vrr_ok")) cfg->vrr_ok = (v != 0u) ? 1u : 0u;
      else if (!strcmp(k, "vrr_min_hz") && v >= 30u && v <= 240u) cfg->vrr_min_hz = v;
      else if (!strcmp(k, "vrr_max_hz") && v >= 30u && v <= 360u) cfg->vrr_max_hz = v;
   }
   fclose(f);
}

static int atomic_write_finish(FILE *f, const char *tmp, const char *dst) {
   fflush(f);
   fsync(fileno(f));
   fclose(f);
   chmod(tmp, 0644);
   if (rename(tmp, dst) != 0) {
      perror("rename");
      unlink(tmp);
      return 1;
   }
   return 0;
}

/* Capture host-specific golden cold-boot eDP Pipe 0 register plans & link config so ANY
 * Phoenix/Hawk Point panel (2560x1600, 1920x1200, 1920x1080, 3200x2000, 2880x1800) can
 * perform True S0i3 cold retrain without hardcoded 2880x1800 register tables! */
static int edp_capture_plans(const char *disp_dir) {
   if (!disp_dir || !disp_dir[0]) disp_dir = "/Users/Shared/ninpia/display";
   const uint32_t otg0   = rd(0x05001u);
   const uint32_t vid0   = rd(0x055ccu);
   const uint32_t sdpif  = rd(0x0392fu);
   const uint32_t det0   = rd(0x0397bu);
   const uint32_t vp0    = rd(0x03aaau);
   const uint32_t recout = rd(0x041d2u);
   const uint32_t scl    = rd(0x041bbu);
   const int is_scaled   = ((scl & 1u) != 0u) && (vp0 != 0u) && (recout != 0u) && (vp0 != recout);
   if ((otg0 & 1u) == 0u || otg0 == 0xffffffffu ||
       (vid0 & 1u) == 0u || vid0 == 0xffffffffu ||
       (sdpif & 7u) != 7u || (det0 & 0xffu) == 0u ||
       is_scaled) {
      say("edpcapture: skipped (Pipe 0 cold/scaled: OTG0=0x%08x VID0=0x%08x SDPIF0=0x%08x DET0=0x%08x VP=0x%08x RECOUT=0x%08x SCL=0x%08x)",
          otg0, vid0, sdpif, det0, vp0, recout, scl);
      return 1;
   }

   uint32_t w = 0u, h = 0u, pitch = 0u;
   detect_edp_geom(&w, &h, &pitch);
   const uint32_t vp_dim = (h << 16) | w;
   const uint32_t dpg_dim = (w << 16) | h;
   const uint32_t fb_base_reg = rd(0x03935u) & 0xffffffu;
   const uint32_t fb_mc_hi = fb_base_reg ? (fb_base_reg >> 8) : 0x80u;

   char gpath[512];
   snprintf(gpath, sizeof gpath, "%s/edp_globals.txt", disp_dir);
   (void)edp_save(gpath);

   /* Probe live eDP DPCD lane count, link rate, and VRR/Adaptive-Sync capability (100% read-only) */
   unsigned lanes = (rd(0x055cbu) & 3u) + 1u;
   if (lanes != 1u && lanes != 2u && lanes != 4u) lanes = 4u;
   unsigned sym_10khz = 54000u;
   uint8_t bw_byte = 0x14u;
   int rate_idx = -1;
   int dpcd_ok = 0;
   unsigned vrr_ok = 0u, vrr_min_hz = 0u, vrr_max_hz = 0u;
   aux0_init();
   uint8_t caps[32] = {0}, cfg100[2] = {0}, r115 = 0;
   if (dpcd0_rd(0x000, caps, 32) == 0 && dpcd0_rd(0x100, cfg100, 2) == 0) {
      dpcd_ok = 1;
      vrr_ok = (caps[7] >> 6) & 1u; /* DPCD 0x00007 bit 6: MSA_TIMING_PAR_IGNORED */
      unsigned dl = cfg100[1] & 0x1fu;
      if (dl == 1u || dl == 2u || dl == 4u) lanes = dl;
      bw_byte = cfg100[0];
      if (bw_byte == 0u && dpcd0_rd(0x115, &r115, 1) == 0 && r115 < 8u) {
         uint16_t raw = (uint16_t)caps[16 + r115 * 2] | ((uint16_t)caps[16 + r115 * 2 + 1] << 8);
         if (raw > 0u) {
            rate_idx = (int)r115;
            sym_10khz = (unsigned)raw * 2u; /* 200 kHz units * 2 = 10 kHz units (e.g. 27000 -> 54000) */
         }
      } else if (bw_byte >= 0x06u && bw_byte <= 0x1eu) {
         sym_10khz = (unsigned)bw_byte * 2700u; /* 0x0a->27000, 0x14->54000, 0x1e->81000 */
      }
      /* Read EDID block 0 (read-only I2C-over-AUX0) to extract 0xFD vertical refresh range */
      uint8_t edid0[128] = {0};
      uint8_t off0 = 0u;
      int edid_ok = (i2c0_aux(4, 0x50, &off0, 1, 0, NULL, NULL, 0) == 0);
      for (int done = 0; edid_ok && done < 128; ) {
         int req = (128 - done < 16) ? (128 - done) : 16;
         int got = 0;
         if (i2c0_aux(5, 0x50, NULL, 0, req, edid0 + done, &got, 0) != 0 || got <= 0)
            edid_ok = 0;
         else
            done += got;
      }
      i2c0_aux(1, 0x50, NULL, 0, 0, NULL, NULL, 1);
      if (edid_ok && edid0[0] == 0x00 && edid0[1] == 0xff && edid0[6] == 0xff && edid0[7] == 0x00) {
         for (int eo = 54; eo <= 108; eo += 18) {
            if (edid0[eo] == 0u && edid0[eo + 1] == 0u && edid0[eo + 3] == 0xfdu) {
               vrr_min_hz = edid0[eo + 5];
               vrr_max_hz = edid0[eo + 6];
               break;
            }
         }
         if (vrr_ok && vrr_min_hz > 0u && vrr_max_hz > 0u && vrr_min_hz >= vrr_max_hz)
            vrr_ok = 0u; /* Single fixed vertical refresh rate: do not stretch OTG0_V_TOTAL */
      }
   }

   /* 1. Write edp_link_host.txt */
   char dst[512], tmp[528];
   snprintf(dst, sizeof dst, "%s/edp_link_host.txt", disp_dir);
   snprintf(tmp, sizeof tmp, "%s.tmp", dst);
   FILE *f = fopen(tmp, "w");
   if (!f) { perror(tmp); return 1; }
   fprintf(f, "# Auto-captured host eDP link, PWM & VRR config (%ux%u pitch=%u)\n", w, h, pitch);
   fprintf(f, "w %x\nh %x\npitch %x\nlanes %x\nsym_10khz %x\nbw_byte %x\nrate_idx %x\n",
           w, h, pitch, lanes, sym_10khz, (unsigned)bw_byte, rate_idx >= 0 ? (unsigned)rate_idx : 0xffu);
   fprintf(f, "pwm_ref1 %x\npwm_ref2 %x\npwm_period %x\n", rd(0x63d8u), rd(0x63ddu), rd(0x63dbu));
   if (dpcd_ok)
      fprintf(f, "vrr_ok %x\nvrr_min_hz %x\nvrr_max_hz %x\n", vrr_ok, vrr_min_hz, vrr_max_hz);
   if (atomic_write_finish(f, tmp, dst)) return 1;

   /* 2. Write plans/plan_edp_pre_host.txt */
   char pdir[512];
   snprintf(pdir, sizeof pdir, "%s/plans", disp_dir);
   mkdir(pdir, 0755);
   snprintf(dst, sizeof dst, "%s/plans/plan_edp_pre_host.txt", disp_dir);
   snprintf(tmp, sizeof tmp, "%s.tmp", dst);
   f = fopen(tmp, "w");
   if (!f) { perror(tmp); return 1; }
   const uint32_t vt_live = rd(0x4fefu);
   const uint32_t vtg_live = rd(0x39edu);
   const uint32_t otg_base = otg0 & ~0x00010001u;
   fprintf(f, "# Auto-captured host eDP Pipe 0 pre-train plan (%ux%u, %u lanes @ %u0 kHz)\n", w, h, lanes, sym_10khz);
   fprintf(f, "w 124 %x DENTIST_DISPCLK_CNTL\n", rd(0x124u));
   fprintf(f, "w 176 %x DPPCLK_DTO_CTRL\n", rd(0x176u));
   fprintf(f, "w 55d8 0 DP0_DP_DPHY_TRAINING_PATTERN_SEL\n");
   fprintf(f, "w 55c8 0 DP0_DP_LINK_CNTL\n");
   fprintf(f, "w 55cf %x DP0_DP_DPHY_INTERNAL_CTRL\n", rd(0x55cfu));
   fprintf(f, "w 159 %x DPPCLK0_DTO_PARAM\n", rd(0x159u));
   fprintf(f, "w 4f8f %x ODM0_OPTC_INPUT_CLOCK_CONTROL\n", rd(0x4f8fu));
   fprintf(f, "w 5045 %x OTG0_OTG_CLOCK_CONTROL\n", rd(0x5045u));
   fprintf(f, "w 141 %x DP_DTO0_PHASE\n", rd(0x141u));
   fprintf(f, "w 142 %x DP_DTO0_MODULO\n", rd(0x142u));
   fprintf(f, "w 140 %x OTG0_PIXEL_RATE_CNTL\n", rd(0x140u));
   fprintf(f, "w 4fea %x OTG0_OTG_H_TOTAL\n", rd(0x4feau));
   fprintf(f, "w 4fec %x OTG0_OTG_H_SYNC_A\n", rd(0x4fecu));
   fprintf(f, "w 4feb %x OTG0_OTG_H_BLANK_START_END\n", rd(0x4febu));
   fprintf(f, "w 4fed %x OTG0_OTG_H_SYNC_A_CNTL\n", rd(0x4fedu));
   fprintf(f, "w 4fef %x OTG0_OTG_V_TOTAL\n", vt_live);
   fprintf(f, "w 4ff1 %x OTG0_OTG_V_TOTAL_MAX\n", vt_live);
   fprintf(f, "w 4ff0 %x OTG0_OTG_V_TOTAL_MIN\n", vt_live);
   fprintf(f, "w 4ff7 %x OTG0_OTG_V_SYNC_A\n", rd(0x4ff7u));
   fprintf(f, "w 4ff6 %x OTG0_OTG_V_BLANK_START_END\n", rd(0x4ff6u));
   fprintf(f, "w 4ff8 %x OTG0_OTG_V_SYNC_A_CNTL\n", rd(0x4ff8u));
   fprintf(f, "w 39ed %x VTG0_CONTROL\n", vtg_live & ~0x80000000u);
   fprintf(f, "w 5001 %x OTG0_OTG_CONTROL\n", otg_base);
   fprintf(f, "w 5046 %x OTG0_OTG_VSTARTUP_PARAM\n", rd(0x5046u));
   fprintf(f, "w 5047 %x OTG0_OTG_VUPDATE_PARAM\n", rd(0x5047u));
   fprintf(f, "w 5048 %x OTG0_OTG_VREADY_PARAM\n", rd(0x5048u));
   fprintf(f, "w 39ed %x VTG0_CONTROL\n", vtg_live & ~0x80000000u);
   fprintf(f, "w 4f8c %x ODM0_OPTC_DATA_FORMAT_CONTROL\n", rd(0x4f8cu));
   fprintf(f, "w 4fee %x OTG0_OTG_H_TIMING_CNTL\n", rd(0x4feeu));
   fprintf(f, "w 9580 400f MPC_OUT0_MUX\n");
   fprintf(f, "w 4d4c %x OPP_PIPE0_OPP_PIPE_CONTROL\n", rd(0x4d4cu));
   fprintf(f, "w 4d09 %x FMT0_FMT_422_CONTROL\n", rd(0x4d09u));
   fprintf(f, "w 4d16 %x DPG0_DPG_DIMENSIONS\n", dpg_dim);
   fprintf(f, "w 4d1a 0 DPG0_DPG_OFFSET_SEGMENT\n");
   fprintf(f, "w 4d19 0 DPG0_DPG_COLOUR_B_CB\n");
   fprintf(f, "w 4d18 0 DPG0_DPG_COLOUR_G_Y\n");
   fprintf(f, "w 4d17 0 DPG0_DPG_COLOUR_R_CR\n");
   fprintf(f, "w 4d14 30 DPG0_DPG_CONTROL\n");
   fprintf(f, "w 4d16 %x DPG0_DPG_DIMENSIONS\n", dpg_dim);
   fprintf(f, "w 4f8b %x ODM0_OPTC_DATA_SOURCE_SELECT\n", rd(0x4f8bu));
   fprintf(f, "w 39ed %x VTG0_CONTROL\n", vtg_live | 0x80000000u);
   fprintf(f, "w 5001 %x OTG0_OTG_CONTROL\n", otg_base | 1u);
   fprintf(f, "w 4ff3 0 OTG0_OTG_V_TOTAL_CONTROL\n");
   fprintf(f, "w 4ff1 0 OTG0_OTG_V_TOTAL_MAX\n");
   fprintf(f, "w 4ff0 0 OTG0_OTG_V_TOTAL_MIN\n");
   fprintf(f, "w 5041 %x OTG0_OTG_STATIC_SCREEN_CONTROL\n", rd(0x5041u));
   fprintf(f, "w 5026 0 OTG0_OTG_VERTICAL_INTERRUPT2_POSITION\n");
   fprintf(f, "w 554b %x DIG0_DIG_FE_CNTL\n", rd(0x554bu));
   fprintf(f, "w 554e %x DIG0_DIG_CLOCK_PATTERN\n", rd(0x554eu));
   fprintf(f, "w 5571 %x DIG0_DIG_BE_CNTL\n", rd(0x5571u));
   fprintf(f, "w 5572 %x DIG0_DIG_BE_EN_CNTL\n", rd(0x5572u));
   fprintf(f, "w 5001 %x OTG0_OTG_CONTROL\n", otg0);
   fprintf(f, "w 554b %x DIG0_DIG_FE_CNTL\n", rd(0x554bu));
   fprintf(f, "w 55c9 %x DP0_DP_PIXEL_FORMAT\n", rd(0x55c9u));
   fprintf(f, "w 55ca %x DP0_DP_MSA_COLORIMETRY\n", rd(0x55cau));
   fprintf(f, "w 55ce %x DP0_DP_MSA_MISC\n", rd(0x55ceu));
   fprintf(f, "w 560c %x DP0_DP_MSA_TIMING_PARAM1\n", rd(0x560cu));
   fprintf(f, "w 560d %x DP0_DP_MSA_TIMING_PARAM2\n", rd(0x560du));
   fprintf(f, "w 560e %x DP0_DP_MSA_TIMING_PARAM3\n", rd(0x560eu));
   fprintf(f, "w 560f %x DP0_DP_MSA_TIMING_PARAM4\n", rd(0x560fu));
   fprintf(f, "w 55f0 %x DP0_DP_SEC_FRAMING4\n", rd(0x55f0u));
   fprintf(f, "w 552d 0 VPG0_VPG_MEM_PWR\n");
   fprintf(f, "w 55eb 0 DP0_DP_SEC_CNTL\n");
   fprintf(f, "w 5571 %x DIG0_DIG_BE_CNTL\n", rd(0x5571u));
   fprintf(f, "w 5551 1c DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1e DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1c DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1d DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 55cb %x DP0_DP_CONFIG\n", lanes - 1u);
   fprintf(f, "w 55de %x DP0_DP_DPHY_SCRAM_CNTL\n", rd(0x55deu));
   if (atomic_write_finish(f, tmp, dst)) return 1;

   /* 3. Write plans/plan_edp_post_host.txt */
   snprintf(dst, sizeof dst, "%s/plans/plan_edp_post_host.txt", disp_dir);
   snprintf(tmp, sizeof tmp, "%s.tmp", dst);
   f = fopen(tmp, "w");
   if (!f) { perror(tmp); return 1; }
   const uint32_t pixfmt = rd(0x55c9u);
   const uint32_t vid_n = rd(0x55d1u);
   const uint32_t vid_m = rd(0x55d2u);
   fprintf(f, "# Auto-captured host eDP Pipe 0 post-train stream enable (%ux%u)\n", w, h);
   fprintf(f, "w 5571 %x DIG0_DIG_BE_CNTL\n", rd(0x5571u));
   fprintf(f, "w 5572 %x DIG0_DIG_BE_EN_CNTL\n", rd(0x5572u));
   fprintf(f, "w 5551 1d DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1f DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 10001d DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1d DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 55eb 0 DP0_DP_SEC_CNTL\n");
   fprintf(f, "w 55c9 %x DP0_DP_PIXEL_FORMAT\n", pixfmt);
   fprintf(f, "w 55d0 0 DP0_DP_VID_TIMING\n");
   fprintf(f, "w 55d1 %x DP0_DP_VID_N\n", vid_n ? vid_n : 0x8000u);
   fprintf(f, "w 55d2 %x DP0_DP_VID_M\n", vid_m);
   fprintf(f, "w 55d0 100 DP0_DP_VID_TIMING\n");
   fprintf(f, "w 55c9 %x DP0_DP_PIXEL_FORMAT\n", pixfmt);
   fprintf(f, "w 55cc %x DP0_DP_VID_STREAM_CNTL\n", vid0 & ~1u);
   fprintf(f, "w 55cd 3f000001 DP0_DP_STEER_FIFO\n");
   fprintf(f, "w 55cd 3f000000 DP0_DP_STEER_FIFO\n");
   fprintf(f, "w 55cc %x DP0_DP_VID_STREAM_CNTL\n", vid0 | 1u);
   fprintf(f, "w 5551 1d DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1f DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 10001d DIG0_DIG_FIFO_CTRL0\n");
   fprintf(f, "w 5551 1d DIG0_DIG_FIFO_CTRL0\n");
   if (atomic_write_finish(f, tmp, dst)) return 1;

   /* 4. Write plans/plan_edp_plane_host.txt */
   snprintf(dst, sizeof dst, "%s/plans/plan_edp_plane_host.txt", disp_dir);
   snprintf(tmp, sizeof tmp, "%s.tmp", dst);
   f = fopen(tmp, "w");
   if (!f) { perror(tmp); return 1; }
   fprintf(f, "# Auto-captured host eDP Pipe 0 plane setup (%ux%u pitch=%u, physical VRAM VMID=0)\n", w, h, pitch);
   fprintf(f, "w 159 %x DPPCLK0_DTO_PARAM\ns 2\n", rd(0x159u));
   fprintf(f, "w 5051 0 OTG0_OTG_GLOBAL_CONTROL2\n");
   fprintf(f, "w 504a 1 OTG0_OTG_MASTER_UPDATE_LOCK\n");
   fprintf(f, "w 4d16 %x DPG0_DPG_DIMENSIONS\n", dpg_dim);
   fprintf(f, "w 4d1a 0 DPG0_DPG_OFFSET_SEGMENT\n");
   fprintf(f, "w 4d14 31 DPG0_DPG_CONTROL\n");
   fprintf(f, "w 4d17 0 DPG0_DPG_COLOUR_R_CR\n");
   fprintf(f, "w 4d18 0 DPG0_DPG_COLOUR_G_Y\n");
   fprintf(f, "w 4d19 0 DPG0_DPG_COLOUR_B_CB\n");
   fprintf(f, "w 4d15 0 DPG0_DPG_RAMP_CONTROL\n");
   fprintf(f, "w 5046 %x OTG0_OTG_VSTARTUP_PARAM\n", rd(0x5046u));
   fprintf(f, "w 5047 %x OTG0_OTG_VUPDATE_PARAM\n", rd(0x5047u));
   fprintf(f, "w 5048 %x OTG0_OTG_VREADY_PARAM\ns 5\n", rd(0x5048u));
   fprintf(f, "w 39ed %x VTG0_CONTROL\n", vtg_live | 0x80000000u);
   fprintf(f, "w 4f8b %x ODM0_OPTC_DATA_SOURCE_SELECT\n", rd(0x4f8bu));
   fprintf(f, "w 4fee %x OTG0_OTG_H_TIMING_CNTL\n", rd(0x4feeu));
   fprintf(f, "w 4f90 %x ODM0_OPTC_MEMORY_CONFIG\n", rd(0x4f90u));
   fprintf(f, "w 3ab4 %x HUBP0_HUBP_CLK_CNTL\n", rd(0x3ab4u));
   fprintf(f, "w 3ab7 %x HUBP0_HUBPREQ_DEBUG\n", rd(0x3ab7u));
   fprintf(f, "w 3ab3 f1003 HUBP0_DCHUBP_CNTL\n");
   fprintf(f, "w 4d4c %x OPP_PIPE0_OPP_PIPE_CONTROL\n", rd(0x4d4cu));
   fprintf(f, "w 3af5 %x HUBPREQ0_DCN_VM_SYSTEM_APERTURE_LOW_ADDR\n", rd(0x3af5u));
   fprintf(f, "w 3af6 %x HUBPREQ0_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR\n", rd(0x3af6u));
   fprintf(f, "w 3b03 0 HUBPREQ0_DCN_VM_MX_L1_TLB_CNTL\n");
   fprintf(f, "w 397b %x DCHUBBUB_DET0_CTRL\n", det0 & 0xffu);
   static const uint32_t kPlaneCopyRegs[] = {
      0x4185u, 0x0159u, 0x3ab6u, 0x3b2cu, 0x3b2du, 0x3ae9u, 0x3ab1u, 0x3ab2u,
      0x3b04u, 0x3b05u, 0x3b06u, 0x3b07u, 0x3b1du, 0x3b0bu, 0x3b12u, 0x3b13u,
      0x3b16u, 0x3b17u, 0x3b1bu, 0x3b0cu, 0x3b14u, 0x3b15u, 0x3b18u, 0x3b19u,
      0x3aeau, 0x3aecu, 0x3aeeu, 0x3af0u, 0x3b10u, 0x3af4u, 0x3b38u, 0x3b40u,
      0x3b08u, 0x3b09u, 0x3b0au, 0x3b0fu, 0x3b0du, 0x3b0eu, 0x3b11u, 0x3b1au,
      0x3aedu, 0x3aefu, 0x3af1u, 0x3af3u, 0x3aebu, 0x4190u, 0x418fu, 0x419eu,
      0x41aeu, 0x41e1u, 0x9001u, 0x9003u, 0x9000u, 0x9002u, 0x9005u, 0x9580u,
      0x9006u, 0x9007u, 0x9008u, 0x9009u, 0x900au, 0x900bu,
   };
   for (size_t i = 0; i < sizeof(kPlaneCopyRegs) / sizeof(kPlaneCopyRegs[0]); i++)
      fprintf(f, "w %x %x REG_%04x\n", kPlaneCopyRegs[i], rd(kPlaneCopyRegs[i]), kPlaneCopyRegs[i]);
   fprintf(f, "w 41d7 0 DSCL0_DSCL_MEM_PWR_CTRL\n");
   fprintf(f, "w 41cc 0 DSCL0_DSCL_AUTOCAL\n");
   fprintf(f, "w 41bd 0 DSCL0_DSCL_CONTROL\n");
   fprintf(f, "w 41d1 0 DSCL0_RECOUT_START\n");
   fprintf(f, "w 41d2 %x DSCL0_RECOUT_SIZE\n", vp_dim);
   fprintf(f, "w 41d3 %x DSCL0_MPC_SIZE\n", vp_dim);
   fprintf(f, "w 41bb 0 DSCL0_SCL_MODE\n");
   fprintf(f, "w 41be %x DSCL0_DSCL_2TAP_CONTROL\n", rd(0x41beu));
   fprintf(f, "w 41c0 1000000 DSCL0_SCL_HORZ_FILTER_SCALE_RATIO\n");
   fprintf(f, "w 41c1 0 DSCL0_SCL_HORZ_FILTER_INIT\n");
   fprintf(f, "w 41c4 1000000 DSCL0_SCL_VERT_FILTER_SCALE_RATIO\n");
   fprintf(f, "w 41c5 0 DSCL0_SCL_VERT_FILTER_INIT\n");
   fprintf(f, "w 41cf %x DSCL0_OTG_H_BLANK\n", rd(0x4febu));
   fprintf(f, "w 41d0 %x DSCL0_OTG_V_BLANK\n", rd(0x4ff6u));
   fprintf(f, "w 41d4 0 DSCL0_LB_DATA_FORMAT\n");
   fprintf(f, "w 41d5 %x DSCL0_LB_MEMORY_CTRL\n", rd(0x41d5u));
   fprintf(f, "w 3aaa %x HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION\n", vp_dim);
   fprintf(f, "w 3aa9 0 HUBP0_DCSURF_PRI_VIEWPORT_START\n");
   fprintf(f, "w 3aae %x HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION\n", vp_dim);
   fprintf(f, "w 3aad 0 HUBP0_DCSURF_SEC_VIEWPORT_START\n");
   fprintf(f, "w 3aac %x HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION_C\n", vp_dim);
   fprintf(f, "w 3aab 0 HUBP0_DCSURF_PRI_VIEWPORT_START_C\n");
   fprintf(f, "w 3ab0 %x HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION_C\n", vp_dim);
   fprintf(f, "w 3aaf 0 HUBP0_DCSURF_SEC_VIEWPORT_START_C\n");
   fprintf(f, "w 41ee 0 CM0_CM_GAMUT_REMAP_CONTROL\n");
   fprintf(f, "w 914b 0 MPCC_OGAM0_MPCC_GAMUT_REMAP_MODE\n");
   fprintf(f, "w 900c 110 MPCC0_MPCC_MEM_PWR_CTRL\n");
   fprintf(f, "w 95a1 0 MPC_OUT0_CSC_MODE\n");
   fprintf(f, "w 3ada 0 HUBPREQ0_DCSURF_SURFACE_CONTROL\n");
   fprintf(f, "w 3aa6 0 HUBP0_DCSURF_ADDR_CONFIG\n");
   fprintf(f, "w 3aa7 %x HUBP0_DCSURF_TILING_CONFIG\n", rd(0x3aa7u));
   fprintf(f, "w 3ac7 %x HUBPREQ0_DCSURF_SURFACE_PITCH\n", pitch - 1u);
   fprintf(f, "w 3aa5 8 HUBP0_DCSURF_SURFACE_CONFIG\n");
   fprintf(f, "w 3adb 4100000 HUBPREQ0_DCSURF_FLIP_CONTROL\n");
   fprintf(f, "w 3ac9 0 HUBPREQ0_VMID_SETTINGS_0\n");
   fprintf(f, "w 3acb %x HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH\n", fb_mc_hi);
   fprintf(f, "w 3acf %x HUBPREQ0_DCSURF_SECONDARY_SURFACE_ADDRESS_HIGH\n", fb_mc_hi);
   fprintf(f, "w 3aca 0 HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS\n");
   fprintf(f, "w 3ab3 f1002 HUBP0_DCHUBP_CNTL\n");
   fprintf(f, "w 4291 1f000 CM0_CM_HDR_MULT_COEF\n");
   fprintf(f, "w 41ad 0 CNVC_CFG0_PRE_DEGAM\n");
   fprintf(f, "w 41e0 1 CM0_CM_CONTROL\n");
   fprintf(f, "w 41fd 0 CM0_CM_GAMCOR_CONTROL\n");
   fprintf(f, "w 4247 0 CM0_CM_BLNDGAM_CONTROL\n");
   fprintf(f, "w 4297 0 CM0_CM_SHAPER_CONTROL\n");
   fprintf(f, "w 42d0 0 CM0_CM_3DLUT_MODE\n");
   fprintf(f, "w 9100 0 MPCC_OGAM0_MPCC_OGAM_CONTROL\n");
   fprintf(f, "w 4cff %x FMT0_FMT_DYNAMIC_EXP_CNTL\n", rd(0x4cffu));
   fprintf(f, "w 4d01 %x FMT0_FMT_BIT_DEPTH_CONTROL\n", rd(0x4d01u));
   fprintf(f, "w 4d00 %x FMT0_FMT_CONTROL\n", rd(0x4d00u));
   fprintf(f, "w 4d02 %x FMT0_FMT_DITHER_RAND_R_SEED\n", rd(0x4d02u));
   fprintf(f, "w 4d03 %x FMT0_FMT_DITHER_RAND_G_SEED\n", rd(0x4d03u));
   fprintf(f, "w 4d04 %x FMT0_FMT_DITHER_RAND_B_SEED\n", rd(0x4d04u));
   fprintf(f, "w 4d05 %x FMT0_FMT_CLAMP_CNTL\n", rd(0x4d05u));
   fprintf(f, "w 504a 0 OTG0_OTG_MASTER_UPDATE_LOCK\n");
   if (atomic_write_finish(f, tmp, dst)) return 1;

   say("edpcapture: captured host eDP plans in %s (%ux%u pitch=%u, %u lanes @ %u0 kHz, pwm_period=0x%08x, vrr_ok=%u range=%u..%uHz)",
       disp_dir, w, h, pitch, lanes, sym_10khz, rd(0x63dbu), vrr_ok, vrr_min_hz, vrr_max_hz);
   return 0;
}

static int edp_warmup(void) {
   // Cold-calibrate UNIPHY_A PHY PLL from VDD=0 (40-poll AtomBIOS init) so SYMCLKA is alive BEFORE DCCG + OTG0/DIG0 latch!
   EdpHostLinkCfg cfg;
   load_edp_host_link_cfg(NULL, &cfg);
   edp_tx_cmd(0, 0, 0, 0);
   usleep(10000);
   wr(0x55cbu, cfg.lanes - 1u, "DP0_DP_CONFIG");
   wr(0x55deu, 0x0101ff10u, "DP0_DP_DPHY_SCRAM_CNTL");
   edp_tx_cmd(1, 0, cfg.lanes, cfg.sym_10khz);
   usleep(10000);
   say("edpwarmup: UNIPHY_A cold calibration complete (%u lanes @ %u0 kHz, SYMCLKA=0x%08x XBAR=0x%08x)",
       cfg.lanes, cfg.sym_10khz, rd(0x00160u), rd(0x05d2eu));
   return 0;
}

static int edp_train(void) {
   uint8_t caps[32];
   if (edp_panel_vdd_on()) say("edp: warning: HPD0 still low, attempting AUX0 anyway");
   int ok_caps = -1;
   for (int t = 0; t < 20; t++) {
      if ((ok_caps = dpcd0_rd(0x000, caps, 32)) == 0) break;
      usleep(5000);
   }
   if (ok_caps) { say("edp: failed to read DPCD 0x000..0x01f"); return 1; }
   EdpHostLinkCfg hcfg;
   load_edp_host_link_cfg(NULL, &hcfg);
   int max_lanes = caps[2] & 0x1f;
   int lanes = (int)hcfg.lanes;
   if (lanes != 1 && lanes != 2 && lanes != 4) lanes = (max_lanes >= 4) ? 4 : ((max_lanes >= 2) ? 2 : 1);
   if (max_lanes > 0 && lanes > max_lanes) lanes = (max_lanes >= 2) ? 2 : 1;
   const int assr = caps[0x0d] & 1;
   const int tps3 = (caps[2] >> 6) & 1;
   // Prefer host-captured rate (or eDP 1.4 SUPPORTED_LINK_RATES matching sym_10khz)
   int rate_idx = -1;
   unsigned sym_10khz = hcfg.sym_10khz;
   uint8_t bw_byte = hcfg.bw_byte;
   if (hcfg.rate_idx >= 0 && hcfg.rate_idx < 8) {
      uint16_t val = (uint16_t)caps[16 + hcfg.rate_idx * 2] | ((uint16_t)caps[16 + hcfg.rate_idx * 2 + 1] << 8);
      if (val > 0u) {
         rate_idx = hcfg.rate_idx;
         sym_10khz = (unsigned)val * 2u;
      }
   } else {
      const uint16_t want200 = (uint16_t)(sym_10khz / 2u);
      for (int idx = 0; idx < 8; idx++) {
         uint16_t val = (uint16_t)caps[16 + idx * 2] | ((uint16_t)caps[16 + idx * 2 + 1] << 8);
         if (val == want200) { rate_idx = idx; break; }
      }
   }
   say("edp DPCD rev %x.%x, lanes=%d, assr=%d, tps3=%d, rate_idx=%d (sym=%u, bw=0x%02x)",
       caps[0] >> 4, caps[0] & 15, lanes, assr, tps3, rate_idx, sym_10khz, bw_byte);

   edp_tx_cmd(0, 0, 0, 0);
   usleep(15000);
   wr(0x55cb, (uint32_t)(lanes - 1), "DP0_DP_CONFIG");
   wr(0x55de, 0x0101ff10u, "DP0_DP_DPHY_SCRAM_CNTL");
   if (edp_tx_cmd(1, 0, (unsigned)lanes, sym_10khz)) return 2;
   if ((rd(0x5572) & 0x101u) != 0x101u)
      wr(0x5572, 0x00000101u, "DIG0_DIG_BE_EN_CNTL");

   int ok = -1;
   for (int t = 0; t < 15 && (ok = dpcd0_wr1(0x600, 1)); t++) usleep(2000);
   if (ok) return 1;
   dpcd0_wr1(0x102, 0);
   if (assr) dpcd0_wr1(0x10a, 1); // EDP_CONFIGURATION_SET: ASSR enable!
   dpcd0_wr1(0x108, 1);
   dpcd0_wr1(0x107, 0x10);
   dpcd0_wr1(0x101, (uint8_t)(0x80u | (unsigned)lanes)); // ENHANCED_FRAME_EN | lanes
   if (rate_idx >= 0) {
      dpcd0_wr1(0x100, 0x00);     // eDP 1.4 intermediate rate mode
      dpcd0_wr1(0x115, (uint8_t)rate_idx);
   } else {
      dpcd0_wr1(0x100, bw_byte ? bw_byte : 0x14u); // DP 1.2/1.4 standard rate fallback
   }

   int vs = 0, pe = 0, pass = 0;
   uint8_t st[6];
   // Phase 1: Clock Recovery (TPS1)
   wr(0x55d8, 0, "DP0_DP_DPHY_TRAINING_PATTERN_SEL");
   wr(0x55c8, 0, "DP0_DP_LINK_CNTL");
   wr(0x55d7, 0, "DP0_DP_DPHY_CNTL");
   wr(0x55dd, 0x7fffff00u, "DP0_DP_DPHY_PRBS_CNTL");
   for (int it = 0, same = 0; it < 10 && !pass; it++) {
      const uint8_t ls = (uint8_t)(vs | (vs == 3 ? 4 : 0) | pe << 3 | (pe == 3 ? 0x20 : 0));
      for (int l = 0; l < lanes; l++) edp_tx_cmd(11, (unsigned)(vs | pe << 3), (unsigned)lanes, sym_10khz);
      uint8_t t[5] = { 0x21, ls, ls, ls, ls };
      if (dpcd0_wr(0x102, t, 1 + lanes)) return 1;
      usleep(1000);
      if (dpcd0_rd(0x202, st, 6)) return 1;
      say("  eDP CR VS %d PE %d: status %02x %02x %02x, adjust %02x %02x", vs, pe, st[0], st[1], st[2], st[4], st[5]);
      const int cr_ok = (lanes == 4) ? ((st[0] & 0x11) == 0x11 && (st[1] & 0x11) == 0x11)
                      : (lanes == 2) ? ((st[0] & 0x11) == 0x11)
                                     : ((st[0] & 0x01) == 0x01);
      if (cr_ok) { pass = 1; break; }
      int nvs = 0, npe = 0;
      for (int l = 0; l < lanes; l++) {
         const int a = (st[4 + l / 2] >> (l % 2 * 4)) & 15;
         if ((a & 3) > nvs) nvs = a & 3;
         if ((a >> 2) > npe) npe = a >> 2;
      }
      if (nvs + npe > 3) npe = 3 - nvs;
      same = (nvs == vs) ? same + 1 : 0;
      if (same >= 5 || (vs == 3 && nvs == 3)) break;
      vs = nvs; pe = npe;
   }
   // Phase 2: Channel Equalization (TPS3)
   if (pass) {
      pass = 0;
      wr(0x55d8, tps3 ? 2u : 1u, "DP0_DP_DPHY_TRAINING_PATTERN_SEL");
      wr(0x55c8, 0, "DP0_DP_LINK_CNTL");
      wr(0x55d7, 0, "DP0_DP_DPHY_CNTL");
      wr(0x55dd, 0x7fffff00u, "DP0_DP_DPHY_PRBS_CNTL");
      const int rd_us = (caps[14] & 0x7f) ? (caps[14] & 0x7f) * 4000 : 1000;
      for (int it = 0; it < 6 && !pass; it++) {
         const uint8_t ls = (uint8_t)(vs | (vs == 3 ? 4 : 0) | pe << 3 | (pe == 3 ? 0x20 : 0));
         for (int l = 0; l < lanes; l++) edp_tx_cmd(11, (unsigned)(vs | pe << 3), (unsigned)lanes, sym_10khz);
         uint8_t t[5] = { (uint8_t)(tps3 ? 0x23 : 0x22), ls, ls, ls, ls };
         if (dpcd0_wr(0x102, t, 1 + lanes)) return 1;
         usleep(rd_us);
         if (dpcd0_rd(0x202, st, 6)) return 1;
         say("  eDP EQ VS %d PE %d: status %02x %02x %02x, adjust %02x %02x", vs, pe, st[0], st[1], st[2], st[4], st[5]);
         const int eq_ok = (lanes == 4) ? (st[0] == 0x77 && st[1] == 0x77 && (st[2] & 1))
                         : (lanes == 2) ? (st[0] == 0x77 && (st[2] & 1))
                                        : ((st[0] & 0x07) == 0x07 && (st[2] & 1));
         const int cr_still = (lanes == 4) ? ((st[0] & 0x11) == 0x11 && (st[1] & 0x11) == 0x11)
                            : (lanes == 2) ? ((st[0] & 0x11) == 0x11)
                                           : ((st[0] & 0x01) == 0x01);
         if (eq_ok) { pass = 1; break; }
         if (!cr_still) break;
         int nvs = 0, npe = 0;
         for (int l = 0; l < lanes; l++) {
            const int a = (st[4 + l / 2] >> (l % 2 * 4)) & 15;
            if ((a & 3) > nvs) nvs = a & 3;
            if ((a >> 2) > npe) npe = a >> 2;
         }
         if (nvs + npe > 3) npe = 3 - nvs;
         vs = nvs; pe = npe;
      }
   }
   dpcd0_wr1(0x102, 0);
   if (pass) {
      wr(0x55cf, assr ? 1u : 0u, "DP0_DP_DPHY_INTERNAL_CTRL");
      wr(0x55d3, 0x10102000u, "DP0_DP_LINK_FRAMING_CNTL");
      wr(0x55de, 0x0101ff10u, "DP0_DP_DPHY_SCRAM_CNTL");
      wr(0x55c8, 0x00000110u, "DP0_DP_LINK_CNTL");
      wr(0x55d7, 0, "DP0_DP_DPHY_CNTL");
      wr(0x55dd, 0x7fffff00u, "DP0_DP_DPHY_PRBS_CNTL");
      dpcd0_rd(0x200, st, 6);
      say("eDP LINK UP: %d lanes @ %u0 kHz (ASSR=%d), sink %02x %02x %02x %02x", lanes, sym_10khz, assr, st[0], st[1], st[2], st[3]);
      return 0;
   }
   say("eDP link training FAILED");
   return 3;
}

static int edp_pwm_init(uint32_t duty) {
   if (!duty) duty = 0xc0008ca0u;
   EdpHostLinkCfg cfg;
   load_edp_host_link_cfg(NULL, &cfg);
   // Restore Golden PWRSEQ0 ref dividers and program BL0/BL1 PWM while keeping BLON=0
   // so NinpiaAMDFramebuffer::setHardwareBrightness() never turns BLON=1 on with PWM disabled (100% flash).
   wr(0x63d8, cfg.pwm_ref1, "PWRSEQ0_REF_DIV1");
   wr(0x63dd, cfg.pwm_ref2, "PWRSEQ0_REF_DIV2");
   wr(0x63dc, 0x80000001u, "BL0_PWM_LOCK=1");
   wr(0x63db, cfg.pwm_period, "BL0_PWM_PERIOD");
   wr(0x63d9, duty,        "BL0_PWM_CNTL");
   wr(0x63dc, 0x80000000u, "BL0_PWM_LOCK=0");
   wr(0x6440, 0x00030000u, "PANEL_PWRSEQ1_CNTL");
   wr(0x6448, 0x80000001u, "BL1_PWM_LOCK=1");
   wr(0x6447, cfg.pwm_period, "BL1_PWM_PERIOD");
   wr(0x6445, duty,        "BL1_PWM_CNTL");
   wr(0x6448, 0x80000000u, "BL1_PWM_LOCK=0");
   usleep(15000);
   return 0;
}

static int edp_bl_on(uint32_t duty) {
   if (!duty) duty = 0xc0008ca0u;
   EdpHostLinkCfg cfg;
   load_edp_host_link_cfg(NULL, &cfg);
   const uint32_t per = rd(0x63db);
   const uint32_t cur = rd(0x63d9);
   if (per != cfg.pwm_period || !(cur & 0x80000000u) || (cur & 0xFFFFu) < 0x0100u) {
      edp_pwm_init(duty);
   }
   if (rd(0x04d14u) & 1u) {
      wr(0x04d14u, 0x00000000u, "DPG0_DPG_CONTROL=OFF (unveil)");
      usleep(12000);
   }
   if ((rd(0x63d4) & 0x00030011u) != 0x00030011u) {
      const uint32_t fc0 = rd(0x0500cu);
      for (int i = 0; i < 40 && rd(0x0500cu) == fc0; i++) usleep(500);
      wr(0x63d4, 0x00030011u, "PANEL_PWRSEQ0_CNTL DIGON+BLON");
   }
   return 0;
}

// bars <vram off> <width> <height> <pitch px>: horizontal colour bands (white, red, green, blue, grey), 32 lines of each
// repeated, written through the VRAM aperture: a quick way to see a second scan-out buffer on the monitor
static int bars(uint64_t off, int w, int h, int pitch) {
   static const uint32_t c[5] = {0xffffffff, 0xffff0000, 0xff00ff00, 0xff0000ff, 0xff808080};
   for (int y = 0; y < h; y++) {
      uint32_t v = c[(y / 32) % 5];
      if ((y / 32) % 2 == 1 && y % 32 > 3) continue;                // only every other band is filled completely
      for (int x = 0; x < w; x++) vw(off + ((uint64_t)y * pitch + x) * 4, v);
   }
   say("bars written at vram 0x%llx (%dx%d pitch %d)", (unsigned long long)off, w, h, pitch); return 0;
}

int main(int argc, char **argv) {
   if (argc < 2) { fprintf(stderr, "usage: ninpiadmub status | start <vbios.bin> | cmd <w0> <w1> ...\n"); return 2; }
   { const char *dp = getenv("DP_PORT"); if (dp && !strcmp(dp, "3")) g_dp_port = 3; }
   logsync = getenv("DMUBBOOT_SYNC") != NULL;
   { struct stat st; if (!lstat("/Users/Shared/ninpia/ninpiadmub.log", &st) && S_ISREG(st.st_mode) && st.st_size > 2 * 1024 * 1024) rename("/Users/Shared/ninpia/ninpiadmub.log", "/Users/Shared/ninpia/ninpiadmub.log.old"); }   // keep the last couple of megabytes
   logfd = open("/Users/Shared/ninpia/ninpiadmub.log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
   if (open_kext()) return 1;
   if (!strcmp(argv[1], "status")) { status(); return 0; }
   if (!strcmp(argv[1], "start") && argc >= 3) return start(argv[2]);
   if (!strcmp(argv[1], "cmd") && argc >= 4) return cmd(argc - 2, argv + 2);
   if (!strcmp(argv[1], "run") && argc >= 3) return run(argv[2]);
   if (!strcmp(argv[1], "aux") && argc >= 3) {
      aux_init();
      if (!strcmp(argv[2], "hpd")) { const uint32_t hr = dp_hpd_reg(); say("HPD 0x%04x = 0x%08x (%s)", hr, rd(hr), (rd(hr) & 0x10) ? "DP sink present" : "nothing"); return (rd(hr) & 0x10) ? 0 : 1; }
      if (!strcmp(argv[2], "edid")) return aux_edid(argc > 3 ? argv[3] : NULL);
      if (!strcmp(argv[2], "vcp") && argc >= 4) return aux_vcp((unsigned)strtoul(argv[3], 0, 0), argc > 4, argc > 4 ? (unsigned)strtoul(argv[4], 0, 0) : 0);
      if (!strcmp(argv[2], "rd") && argc >= 5) {
         uint8_t b[64]; int n = atoi(argv[4]); if (n > 64) n = 64;
         if (dpcd_rd((uint32_t)strtoul(argv[3], 0, 0), b, n)) return 1;
         for (int i = 0; i < n; i++) printf("%02x ", b[i]); printf("\n"); return 0;
      }
      if (!strcmp(argv[2], "wr") && argc >= 5) {
         uint8_t b[16]; int n = 0; for (int i = 4; i < argc && n < 16; i++) b[n++] = (uint8_t)strtoul(argv[i], 0, 16);
         return dpcd_wr((uint32_t)strtoul(argv[3], 0, 0), b, n) ? 1 : 0;
      }
   }
   if (!strcmp(argv[1], "dptrain")) return dp_train(argc > 2 ? atoi(argv[2]) : 0, argc > 3 ? (int)strtoul(argv[3], 0, 0) : 0);
   if (!strcmp(argv[1], "dpoff")) { aux_init(); if (rd(dp_hpd_reg()) & 0x10) dpcd_wr1(0x600, 2); return tx_cmd(0, 0, 0, 0); }
   if (!strcmp(argv[1], "edpclks")) return edp_clks();
   if (!strcmp(argv[1], "dcfrelax")) return dcf_relax();
   if (!strcmp(argv[1], "hdmipclk") && argc >= 3) return hdmi_pclk((uint32_t)strtoul(argv[2], NULL, 0));
   if (!strcmp(argv[1], "edpsave") && argc >= 3) return edp_save(argv[2]);
   if (!strcmp(argv[1], "edpcapture")) return edp_capture_plans(argc > 2 ? argv[2] : "/Users/Shared/ninpia/display");
   if (!strcmp(argv[1], "edpglobals")) return edp_globals(argc > 2 ? argv[2] : "/Users/Shared/ninpia/display/edp_globals.txt");
   if (!strcmp(argv[1], "edpdccg")) return edp_dccg(argc > 2 ? argv[2] : "/Users/Shared/ninpia/display/edp_globals.txt");
   if (!strcmp(argv[1], "edppostplane")) return edp_postplane(argc > 2 ? argv[2] : "/Users/Shared/ninpia/display/edp_globals.txt");
   if (!strcmp(argv[1], "edpclear")) return edp_clear();
   if (!strcmp(argv[1], "edpkick")) return edp_kick();
   if (!strcmp(argv[1], "edpblack")) return edp_black();
   if (!strcmp(argv[1], "edpvm0")) return edp_vm0();
   if (!strcmp(argv[1], "edpvdd")) return edp_panel_vdd_on();
   if (!strcmp(argv[1], "edpwarmup")) return edp_warmup();
   if (!strcmp(argv[1], "edptrain")) return edp_train();
   if (!strcmp(argv[1], "edppwm")) return edp_pwm_init(argc > 2 ? (uint32_t)strtoul(argv[2], 0, 0) : 0);
   if (!strcmp(argv[1], "edpbl")) return edp_bl_on(argc > 2 ? (uint32_t)strtoul(argv[2], 0, 0) : 0);
   if (!strcmp(argv[1], "edpdiag")) return edp_diag();
   if (!strcmp(argv[1], "psrprobe")) return edp_psr_probe(argc > 2 ? argv[2] : NULL);
   if (!strcmp(argv[1], "psrstatus")) return edp_psr_status();
   if (!strcmp(argv[1], "psrinit")) return edp_psr_init();
   if (!strcmp(argv[1], "psren")) return edp_psr_toggle(1);
   if (!strcmp(argv[1], "psrdis")) return edp_psr_toggle(0);
   if (!strcmp(argv[1], "edpbar")) return edp_bar();
   if (!strcmp(argv[1], "dpgtest")) return dpg_test(argc > 2 ? atoi(argv[2]) : 1500, argc > 3 ? atoi(argv[3]) : 1500);
   if (!strcmp(argv[1], "edpdump") && argc >= 3) return edp_dump(argv[2]);
   if (!strcmp(argv[1], "edpoff")) return edp_off();
   if (!strcmp(argv[1], "edpsuspend")) return edp_suspend();
   if (!strcmp(argv[1], "bars") && argc >= 6) return bars(strtoull(argv[2], NULL, 0), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
   return 2;
}
