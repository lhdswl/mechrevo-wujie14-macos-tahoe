/*
 * ninpiactl.c — Clean-room unified GPU control, telemetry, MMIO/SMU, and PSP firmware loader CLI.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include "ninpia/NinpiaKmdAbi.h"

static io_connect_t open_kmd(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(NINPIA_SERVICE_NAME));
    if (!svc) {
        fprintf(stderr, "ninpiactl: %s service not found\n", NINPIA_SERVICE_NAME);
        return MACH_PORT_NULL;
    }
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), NINPIA_UC_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ninpiactl: IOServiceOpen failed (0x%x)\n", kr);
        return MACH_PORT_NULL;
    }
    return conn;
}

static uint64_t parse_u64(const char *s) {
    return strtoull(s, NULL, 0);
}

static int cmd_info(io_connect_t conn) {
    uint64_t hs[4] = {};
    uint32_t hsCnt = 4;
    kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_HANDSHAKE, NULL, 0, hs, &hsCnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "handshake failed: 0x%x\n", kr);
        return 1;
    }
    struct NinpiaDeviceInfo inf;
    size_t infSz = sizeof(inf);
    memset(&inf, 0, sizeof(inf));
    kr = IOConnectCallStructMethod(conn, NINPIA_SEL_DEVICE_INFO, NULL, 0, &inf, &infSz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "device_info failed: 0x%x\n", kr);
        return 1;
    }
    struct NinpiaTopologyInfo topo;
    size_t topoSz = sizeof(topo);
    memset(&topo, 0, sizeof(topo));
    (void)IOConnectCallStructMethod(conn, NINPIA_SEL_TOPOLOGY, NULL, 0, &topo, &topoSz);

    printf("NinpiaKMD ABI=%u.%u build=%u max_ibs=%u vmid=%u pci=1002:%04x rev=0x%02x flags=0x%x\n",
           (unsigned)(hs[0] & 0xFFFFu), (unsigned)(hs[0] >> 16), (unsigned)hs[1],
           (unsigned)hs[2], (unsigned)hs[3], inf.pci_device_id, inf.pci_revision_id, inf.flags);
    printf("  Topology v%u SE=%u SA/SE=%u CU/SH=%u CUs=%u RBs=%u (mask=0x%x) subsys=%04x:%04x\n",
           topo.version, topo.num_shader_engines, topo.num_shader_arrays_per_engine,
           topo.num_cu_per_sh, topo.cu_active_number, topo.num_rb_pipes,
           topo.enabled_rb_pipes_mask, topo.subvendor, topo.subdevice);
    printf("  BAR0=%llu MiB GTT used=%llu/%llu MiB PT=%llu/%llu seq=%llu/%llu\n",
           (unsigned long long)(inf.vram_vis_total >> 20),
           (unsigned long long)(inf.gtt_used >> 20), (unsigned long long)(inf.gtt_cap >> 20),
           (unsigned long long)inf.pt_used, (unsigned long long)inf.pt_cap,
           (unsigned long long)inf.seq_retired, (unsigned long long)inf.seq_emitted);
    return 0;
}

static int cmd_regs(io_connect_t conn, int argc, char **argv) {
    if (argc < 1) { fprintf(stderr, "usage: ninpiactl regs <dw_addr> [count]\n"); return 2; }
    uint64_t in[2] = { parse_u64(argv[0]), (argc >= 2) ? parse_u64(argv[1]) : 1ull };
    if (in[1] == 0 || in[1] > 256) in[1] = 1;
    uint32_t out[256] = {};
    size_t outSz = (size_t)in[1] * sizeof(uint32_t);
    kern_return_t kr = IOConnectCallMethod(conn, NINPIA_SEL_READ_REGS, in, 2, NULL, 0, NULL, NULL, out, &outSz);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "read_regs failed: 0x%x\n", kr); return 1; }
    for (uint64_t i = 0; i < in[1]; i++)
        printf("0x%05llx 0x%08x\n", (unsigned long long)(in[0] + i), out[i]);
    return 0;
}

static int cmd_wreg(io_connect_t conn, int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ninpiactl wreg <dw_addr> <val> [no_readback]\n"); return 2; }
    uint64_t in[3] = { parse_u64(argv[0]), parse_u64(argv[1]), (argc >= 3) ? parse_u64(argv[2]) : 0ull };
    uint64_t out[1] = {};
    uint32_t outCnt = 1;
    kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_WRITE_REG, in, 3, out, &outCnt);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "wreg failed: 0x%x\n", kr); return 1; }
    printf("0x%05llx <- 0x%08llx (rb=0x%08llx)\n",
           (unsigned long long)in[0], (unsigned long long)in[1], (unsigned long long)out[0]);
    return 0;
}

static int cmd_smu(io_connect_t conn, int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ninpiactl smu <msg_id> <arg>\n"); return 2; }
    uint64_t in[2] = { parse_u64(argv[0]), parse_u64(argv[1]) };
    uint64_t out[2] = {};
    uint32_t outCnt = 2;
    kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_SMU_MSG, in, 2, out, &outCnt);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "smu failed: 0x%x\n", kr); return 1; }
    printf("smu msg=0x%llx arg=0x%llx -> resp=0x%llx after=0x%llx\n",
           (unsigned long long)in[0], (unsigned long long)in[1],
           (unsigned long long)out[0], (unsigned long long)out[1]);
    return (out[0] == 1ull) ? 0 : 1;
}

static int cmd_psp_load(io_connect_t conn, int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ninpiactl psp-load <fw_type> <bin_path> [skip_hdr_bytes]\n"); return 2; }
    uint64_t fwType = parse_u64(argv[0]);
    size_t skip = (argc >= 3) ? (size_t)parse_u64(argv[2]) : 0;
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) { fprintf(stderr, "cannot open %s: %s\n", argv[1], strerror(errno)); return 1; }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    if (fsz <= (long)skip) { fclose(fp); fprintf(stderr, "firmware too small\n"); return 1; }
    size_t payload = (size_t)(fsz - (long)skip);
    fseek(fp, (long)skip, SEEK_SET);
    uint8_t chunk[4096];
    uint64_t off = 0;
    while (off < payload) {
        size_t n = payload - (size_t)off;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        if (fread(chunk, 1, n, fp) != n) { fclose(fp); fprintf(stderr, "short read\n"); return 1; }
        uint64_t sin[1] = { off };
        kern_return_t kr = IOConnectCallMethod(conn, NINPIA_SEL_PRIV_FW_STAGE, sin, 1, chunk, n, NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) { fclose(fp); fprintf(stderr, "fw_stage failed at 0x%llx: 0x%x\n", (unsigned long long)off, kr); return 1; }
        off += n;
    }
    fclose(fp);
    /* Ensure PSP KM ring is alive (re-create at 0x02010000, clear of [0..32 MiB) Head 0 FB) */
    uint64_t stIn[2] = { 3ull, 0ull }, stOut[4] = {};
    uint32_t stCnt = 4;
    if (IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, stIn, 2, stOut, &stCnt) == KERN_SUCCESS && stOut[1] == 0ull) {
        uint64_t crIn[2] = { 1ull, 0x02010000ull }, crOut[4] = {};
        uint32_t crCnt = 4;
        (void)IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, crIn, 2, crOut, &crCnt);
    }

    uint64_t pin[4] = { 4ull, fwType, 0ull, (uint64_t)payload };
    uint64_t pout[4] = {};
    uint32_t poutCnt = 4;
    kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, pin, 4, pout, &poutCnt);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "psp_load failed: 0x%x\n", kr); return 1; }
    printf("psp-load type=%llu bytes=%zu status=0x%llx us=%llu\n",
           (unsigned long long)fwType, payload, (unsigned long long)pout[0], (unsigned long long)pout[1]);
    return (pout[0] == 0ull) ? 0 : 1;
}

static int cmd_loadfw(io_connect_t conn, int argc, char **argv) {
    /* loadfw <file> <skip_bytes> <size_bytes> <fw_type> <fwbuf_off>
     * Stages into NinpiaKMD's dedicated 16 MiB FW staging window (kVramFwBufOff = 0x04000000 + fwbuf_off),
     * completely clear of Head 0's live 32 MiB framebuffer [0..0x02000000), then submits PSP LOAD_IP_FW. */
    if (argc < 5) {
        fprintf(stderr, "usage: ninpiactl loadfw <file> <skip> <size> <fw_type> <fwbuf_off>\n");
        return 2;
    }
    const char *path = argv[0];
    size_t skip = (size_t)parse_u64(argv[1]);
    size_t sz   = (size_t)parse_u64(argv[2]);
    uint32_t fwType = (uint32_t)parse_u64(argv[3]);
    uint64_t fwBufOff = parse_u64(argv[4]);
    static const uint64_t kFwBufBase = 0x04000000ull;
    static const uint64_t kFwBufSize = 0x01000000ull;
    if (fwBufOff >= kFwBufBase && fwBufOff < kFwBufBase + kFwBufSize)
        fwBufOff -= kFwBufBase;
    if (sz == 0 || (sz & 3u) != 0 || (fwBufOff & 3ull) != 0 || fwBufOff + sz > kFwBufSize) {
        fprintf(stderr, "ninpiactl loadfw: invalid size=0x%zx or fwbuf_off=0x%llx (window 16 MiB)\n",
                sz, (unsigned long long)fwBufOff);
        return 2;
    }

    /* Read FB MC base from MMHUB_MC_VM_FB_LOCATION_BASE (0x1A8EC) for diagnostics */
    uint64_t rin[2] = { 0x1A8ECull, 1ull };
    uint32_t fbBaseReg = 0;
    size_t rsz = sizeof(fbBaseReg);
    uint64_t fbMcBase = 0x8000000000ull;
    if (IOConnectCallMethod(conn, NINPIA_SEL_READ_REGS, rin, 2, NULL, 0, NULL, NULL, &fbBaseReg, &rsz) == KERN_SUCCESS) {
        uint64_t parsed = (uint64_t)(fbBaseReg & 0x00FFFFFFu) << 24;
        if (parsed != 0) fbMcBase = parsed;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno)); return 1; }
    if (fseek(fp, (long)skip, SEEK_SET) != 0) { fclose(fp); fprintf(stderr, "fseek failed\n"); return 1; }

    /* Stage payload into kVramFwBufOff + fwBufOff via NINPIA_SEL_PRIV_FW_STAGE (HDP-flushed) */
    uint8_t chunk[4096];
    size_t off = 0;
    while (off < sz) {
        size_t n = sz - off;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        if (fread(chunk, 1, n, fp) != n) { fclose(fp); fprintf(stderr, "short read on %s\n", path); return 1; }
        uint64_t sin[1] = { fwBufOff + off };
        kern_return_t kr = IOConnectCallMethod(conn, NINPIA_SEL_PRIV_FW_STAGE, sin, 1, chunk, n, NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) {
            fclose(fp);
            fprintf(stderr, "fw_stage failed at 0x%llx: 0x%x\n", (unsigned long long)(fwBufOff + off), kr);
            return 1;
        }
        off += n;
    }
    fclose(fp);

    /* Ensure PSP KM ring is alive (re-create at 0x02010000, clear of [0..32 MiB) Head 0 FB) */
    uint64_t stIn[2] = { 3ull, 0ull }, stOut[4] = {};
    uint32_t stCnt = 4;
    if (IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, stIn, 2, stOut, &stCnt) == KERN_SUCCESS && stOut[1] == 0ull) {
        uint64_t crIn[2] = { 1ull, 0x02010000ull }, crOut[4] = {};
        uint32_t crCnt = 4;
        (void)IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, crIn, 2, crOut, &crCnt);
    }

    /* Submit PSP_GFX_CMD_ID_LOAD_IP_FW via op=4 (uses fbMcBase + kVramFwBufOff + fwBufOff) */
    uint64_t mc = fbMcBase + kFwBufBase + fwBufOff;
    uint64_t pin[4] = { 4ull, (uint64_t)fwType, fwBufOff, (uint64_t)sz };
    uint64_t pout[4] = {};
    uint32_t poutCnt = 4;
    kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, pin, 4, pout, &poutCnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "loadfw PSP cmd failed: 0x%x\n", kr);
        return 1;
    }
    printf("loadfw type=%u bytes=%zu mc=0x%llx status=0x%llx us=%llu\n",
           fwType, sz, (unsigned long long)mc, (unsigned long long)pout[0], (unsigned long long)pout[1]);
    return (pout[0] == 0ull) ? 0 : 1;
}

static void build_vcn_dec_ib(uint32_t *ib, uint64_t msg_va) {
    const uint32_t pack = 39u; /* 33 + 4 + 2 dwords */
    ib[0] = 0x10u;
    ib[1] = 0x30000002u; /* single queue checksum */
    ib[2] = 0u;
    ib[3] = pack;
    ib[4] = 0x10u;
    ib[5] = 0x30000001u; /* engine info */
    ib[6] = 0x3u;        /* decode engine */
    ib[7] = pack * 4u;
    ib[8] = 33u * 4u + 8u;
    ib[9] = 0x1u;        /* AMDGPU_VCN_IB_FLAG_DECODE_BUFFER */
    memset(&ib[10], 0, 33u * sizeof(uint32_t));
    ib[10] = 0x1u;       /* AMDGPU_VCN_CMD_FLAG_MSG_BUFFER */
    ib[11] = (uint32_t)(msg_va >> 32);
    ib[12] = (uint32_t)(msg_va & 0xFFFFFFFFu);
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < pack; i++) sum += ib[4u + i];
    ib[2] = sum;
}

static int vcn_submit_wait(io_connect_t conn, uint32_t ctx_id, uint64_t ib_va, uint32_t ib_bytes, uint64_t *seq_out) {
    struct {
        struct NinpiaSubmitIn hdr;
        struct NinpiaIbDesc   ib;
    } pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.abi_version = NINPIA_ABI_MAJOR;
    pkt.hdr.ctx_id      = ctx_id;
    pkt.hdr.num_ibs     = 1u;
    pkt.ib.va_start     = ib_va;
    pkt.ib.ib_bytes     = ib_bytes;
    pkt.ib.ip_type      = NINPIA_IP_VCN_UNIFIED;
    uint64_t seq = 0ull;
    uint32_t nseq = 1u;
    kern_return_t kr = IOConnectCallMethod(conn, NINPIA_SEL_SUBMIT, NULL, 0, &pkt, sizeof(pkt), &seq, &nseq, NULL, NULL);
    if (kr != KERN_SUCCESS) return 1;
    if (seq_out) *seq_out = seq;
    uint64_t win[2] = { seq, 2000000000ull };
    uint64_t wout[3] = {};
    uint32_t nwout = 3u;
    kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_WAIT_SEQ, win, 2, wout, &nwout);
    return (kr == KERN_SUCCESS && nwout >= 1u && wout[0] == 0ull) ? 0 : 1;
}

/* Prime VCN 4.0.2 firmware SMU_DPM_IF on cold boot via a 1-shot decode CREATE+DESTROY IB
 * + SMU SetHardMinVcn(0)/SetSoftMinVcn(0), releasing boot P0 (2400/2057 MHz) down to idle 800/800 MHz. */
static int cmd_vcn_prime(io_connect_t conn) {
    uint64_t hs[4] = {};
    uint32_t hsCnt = 4u;
    if (IOConnectCallScalarMethod(conn, NINPIA_SEL_HANDSHAKE, NULL, 0, hs, &hsCnt) != KERN_SUCCESS) {
        fprintf(stderr, "vcn-prime: handshake failed\n");
        return 1;
    }
    struct NinpiaDeviceInfo inf;
    size_t infSz = sizeof(inf);
    memset(&inf, 0, sizeof(inf));
    if (IOConnectCallStructMethod(conn, NINPIA_SEL_DEVICE_INFO, NULL, 0, &inf, &infSz) != KERN_SUCCESS ||
        (inf.flags & NINPIA_DEV_F_VCN_READY) == 0u) {
        fprintf(stderr, "vcn-prime: VCN not ready (flags=0x%x)\n", inf.flags);
        return 1;
    }
    struct NinpiaCtxCtl cin = { NINPIA_CTX_OP_ALLOC, 0u, 0u, 0 };
    struct NinpiaCtxCtl cout;
    size_t csz = sizeof(cout);
    memset(&cout, 0, sizeof(cout));
    if (IOConnectCallStructMethod(conn, NINPIA_SEL_CTX_CTL, &cin, sizeof(cin), &cout, &csz) != KERN_SUCCESS ||
        cout.ctx_id == 0u) {
        fprintf(stderr, "vcn-prime: ctx alloc failed\n");
        return 1;
    }
    const uint32_t ctx_id = cout.ctx_id;

    struct NinpiaBoAllocIn bin = { 16384ull, 4096ull, NINPIA_DOMAIN_GTT, NINPIA_BO_F_CPU_ACCESS };
    uint64_t bout[4] = {};
    uint32_t nbout = 4u;
    if (IOConnectCallMethod(conn, NINPIA_SEL_BO_ALLOC, NULL, 0, &bin, sizeof(bin), bout, &nbout, NULL, NULL) != KERN_SUCCESS ||
        bout[0] == 0ull) {
        fprintf(stderr, "vcn-prime: bo alloc failed\n");
        return 1;
    }
    const uint32_t bo_handle = (uint32_t)bout[0];
    mach_vm_address_t cpu_addr = 0;
    mach_vm_size_t cpu_sz = 0;
    if (IOConnectMapMemory64(conn, bo_handle, mach_task_self(), &cpu_addr, &cpu_sz, kIOMapAnywhere) != KERN_SUCCESS ||
        !cpu_addr) {
        uint64_t fin[1] = { bo_handle };
        (void)IOConnectCallScalarMethod(conn, NINPIA_SEL_BO_FREE, fin, 1, NULL, NULL);
        fprintf(stderr, "vcn-prime: cpu map failed\n");
        return 1;
    }
    const uint64_t gpu_va = 0x140000000ull; /* 40-bit MMHUB low VA */
    struct NinpiaVmMapIn vm;
    memset(&vm, 0, sizeof(vm));
    vm.handle   = bo_handle;
    vm.op       = NINPIA_VM_OP_MAP;
    vm.flags    = NINPIA_VM_F_READABLE | NINPIA_VM_F_WRITEABLE | NINPIA_VM_F_EXECUTABLE;
    vm.gpu_va   = gpu_va;
    vm.map_size = 16384ull;
    int rc = 1;
    uint64_t s1 = 0ull, s2 = 0ull;
    if (IOConnectCallStructMethod(conn, NINPIA_SEL_VM_MAP, &vm, sizeof(vm), NULL, NULL) == KERN_SUCCESS) {
        uint8_t *base = (uint8_t *)(uintptr_t)cpu_addr;
        memset(base, 0, 16384u);
        const uint32_t sh = 0x8000CAFEu;
        const uint32_t c_tpl[14] = {
            0x28u, 0x38u, 0x1u, 0x0u, sh, 0x0u, 0x1u, 0x28u, 0x10u, 0x0u, 0x7u, 0x0u, 0x780u, 0x440u
        };
        const uint32_t d_tpl[6] = { 0x28u, 0x18u, 0x0u, 0x2u, sh, 0x0u };
        memcpy(base + 0x2000u, c_tpl, sizeof(c_tpl));
        memcpy(base + 0x3000u, d_tpl, sizeof(d_tpl));
        build_vcn_dec_ib((uint32_t *)(base + 0x0000u), gpu_va + 0x2000ull);
        build_vcn_dec_ib((uint32_t *)(base + 0x1000u), gpu_va + 0x3000ull);
        __sync_synchronize();
        if (vcn_submit_wait(conn, ctx_id, gpu_va + 0x0000ull, 43u * 4u, &s1) == 0 &&
            vcn_submit_wait(conn, ctx_id, gpu_va + 0x1000ull, 43u * 4u, &s2) == 0) {
            rc = 0;
        }
        vm.op = NINPIA_VM_OP_UNMAP;
        (void)IOConnectCallStructMethod(conn, NINPIA_SEL_VM_MAP, &vm, sizeof(vm), NULL, NULL);
    }
    (void)IOConnectUnmapMemory64(conn, bo_handle, mach_task_self(), cpu_addr);
    uint64_t fin[1] = { bo_handle };
    (void)IOConnectCallScalarMethod(conn, NINPIA_SEL_BO_FREE, fin, 1, NULL, NULL);
    cin.op = NINPIA_CTX_OP_FREE;
    cin.ctx_id = ctx_id;
    csz = sizeof(cout);
    (void)IOConnectCallStructMethod(conn, NINPIA_SEL_CTX_CTL, &cin, sizeof(cin), &cout, &csz);

    /* Release VCN hard/soft min clocks (best-effort; only root succeeds, harmless otherwise) */
    uint64_t smuOut[2] = {};
    uint32_t smuCnt = 2u;
    uint64_t smu08[2] = { 0x08ull, 0ull };
    uint64_t smu15[2] = { 0x15ull, 0ull };
    (void)IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_SMU_MSG, smu08, 2, smuOut, &smuCnt);
    smuCnt = 2u;
    (void)IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_SMU_MSG, smu15, 2, smuOut, &smuCnt);
    printf("vcn-prime rc=%d seq=%llu,%llu\n", rc, (unsigned long long)s1, (unsigned long long)s2);
    return rc;
}

static int cmd_claim(io_connect_t conn, int argc, char **argv) {
    uint64_t val = (argc >= 1) ? parse_u64(argv[0]) : 1ull;
    kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_CLAIM_GPU, &val, 1, NULL, NULL);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "claim failed: 0x%x\n", kr); return 1; }
    printf("ninpia-gpu-ready=%llu\n", (unsigned long long)val);
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "ninpiactl — ninpia AMD Phoenix GPU CLI\n"
            "Commands:\n"
            "  info                                      Show NinpiaKMD device & topology info\n"
            "  regs <dw_addr> [count]                    Read MMIO registers (root)\n"
            "  wreg <dw_addr> <val> [no_rb]              Write MMIO register (root)\n"
            "  smu <msg> <arg>                           Send SMU 13.0.4 mailbox message (root)\n"
            "  psp-ring <create|destroy|status> [off]    Manage PSP 13.0.4 KM ring (root)\n"
            "  psp-tmr <size>                            Setup PSP TMR (root)\n"
            "  psp-load <fw_type> <file> [skip_bytes]    Stage & load IP firmware via PSP (root)\n"
            "  loadfw <file> <skip> <sz> <type> <off>    Stage FW to exact VRAM offset & load via PSP (root)\n"
            "  psp-autoload-rlc                          Trigger PSP AUTOLOAD_RLC (root)\n"
            "  vcn-prime                                 Prime VCN 4.0.2 DPM idle state via CREATE+DESTROY IB\n"
            "  claim <0|1>                               Publish ninpia-gpu-ready (root)\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return (argc < 2) ? 2 : 0;
    }
    io_connect_t conn = open_kmd();
    if (!conn) return 1;
    int rc = 0;
    if (strcmp(argv[1], "info") == 0) {
        rc = cmd_info(conn);
    } else if (strcmp(argv[1], "regs") == 0) {
        rc = cmd_regs(conn, argc - 2, argv + 2);
    } else if (strcmp(argv[1], "wreg") == 0) {
        rc = cmd_wreg(conn, argc - 2, argv + 2);
    } else if (strcmp(argv[1], "smu") == 0) {
        rc = cmd_smu(conn, argc - 2, argv + 2);
    } else if (strcmp(argv[1], "psp-ring") == 0 && argc >= 3) {
        uint64_t op = (strcmp(argv[2], "create") == 0) ? 1ull : ((strcmp(argv[2], "destroy") == 0) ? 2ull : 3ull);
        uint64_t off = (argc >= 4) ? parse_u64(argv[3]) : 0x02010000ull;
        uint64_t in[2] = { op, off }, out[4] = {};
        uint32_t outCnt = 4;
        kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, in, 2, out, &outCnt);
        printf("psp-ring op=%llu kr=0x%x c2p64=0x%llx mc=0x%llx wptr=%llu\n",
               (unsigned long long)op, kr, (unsigned long long)out[0],
               (unsigned long long)out[1], (unsigned long long)out[3]);
        rc = (kr == KERN_SUCCESS) ? 0 : 1;
    } else if (strcmp(argv[1], "psp-tmr") == 0 && argc >= 3) {
        uint64_t in[2] = { 5ull, parse_u64(argv[2]) }, out[4] = {};
        uint32_t outCnt = 4;
        kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, in, 2, out, &outCnt);
        printf("psp-tmr kr=0x%x status=0x%llx us=%llu\n", kr, (unsigned long long)out[0], (unsigned long long)out[1]);
        rc = (kr == KERN_SUCCESS && out[0] == 0) ? 0 : 1;
    } else if (strcmp(argv[1], "psp-load") == 0) {
        rc = cmd_psp_load(conn, argc - 2, argv + 2);
    } else if (strcmp(argv[1], "loadfw") == 0) {
        rc = cmd_loadfw(conn, argc - 2, argv + 2);
    } else if (strcmp(argv[1], "psp-autoload-rlc") == 0) {
        uint64_t in[2] = { 6ull, 0ull }, out[4] = {};
        uint32_t outCnt = 4;
        kern_return_t kr = IOConnectCallScalarMethod(conn, NINPIA_SEL_PRIV_PSP_CTL, in, 2, out, &outCnt);
        printf("psp-autoload-rlc kr=0x%x status=0x%llx us=%llu\n", kr, (unsigned long long)out[0], (unsigned long long)out[1]);
        rc = (kr == KERN_SUCCESS && out[0] == 0) ? 0 : 1;
    } else if (strcmp(argv[1], "vcn-prime") == 0) {
        rc = cmd_vcn_prime(conn);
    } else if (strcmp(argv[1], "claim") == 0) {
        rc = cmd_claim(conn, argc - 2, argv + 2);
    } else {
        usage();
        rc = 2;
    }
    IOServiceClose(conn);
    return rc;
}
