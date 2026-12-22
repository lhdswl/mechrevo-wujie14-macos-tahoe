/*
 * phx_av1 — AMD VCN 4.0.2 (Radeon 780M / Phoenix) Hardware AV1 CLI Tool
 * Supports:
 *   phx_av1 decode   <in.ivf> [--out <out.yuv>] [--md5 <ref.md5>]
 *   phx_av1 encode   <in.yuv(nv12|p010)> <out.ivf> <w> <h> [--10bit] [--qp N] [--bitrate BPS] [--fps N] [--keyint N]
 *   phx_av1 selftest
 *   phx_av1 me-test  <in.ivf>   (verifies PhxAV1Decoder.appex MediaExtension via VideoToolbox)
 */
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <mach/mach_time.h>

#include "phx_vcn_client.h"
#include "phx_vcn_av1_dec.h"
#include "phx_vcn_av1_enc.h"

static double now_ms(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF); p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)(v >> 24); }

static CVPixelBufferRef make_surf_pb(uint32_t w, uint32_t h, uint32_t bd) {
    OSType pf = (bd > 8u) ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                          : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *attr = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(pf),
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, pf, (__bridge CFDictionaryRef)attr, &pb) != kCVReturnSuccess) return NULL;
    return pb;
}

static void compute_surf_i420_md5(IOSurfaceRef surf, uint32_t w, uint32_t h, uint32_t bd, char out_hex[33]) {
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *y  = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
    const uint8_t *uv = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
    size_t ys  = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
    size_t uvs = IOSurfaceGetBytesPerRowOfPlane(surf, 1);

    CC_MD5_CTX ctx;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_MD5_Init(&ctx);
    uint32_t cw = (w + 1u) / 2u, ch = (h + 1u) / 2u;
    if (bd <= 8u) {
        for (uint32_t r = 0; r < h; r++) CC_MD5_Update(&ctx, y + (size_t)r * ys, w);
        uint8_t *row = (uint8_t *)malloc(cw);
        for (uint32_t r = 0; r < ch; r++) {
            const uint8_t *p = uv + (size_t)r * uvs;
            for (uint32_t x = 0; x < cw; x++) row[x] = p[x * 2u];
            CC_MD5_Update(&ctx, row, cw);
        }
        for (uint32_t r = 0; r < ch; r++) {
            const uint8_t *p = uv + (size_t)r * uvs;
            for (uint32_t x = 0; x < cw; x++) row[x] = p[x * 2u + 1u];
            CC_MD5_Update(&ctx, row, cw);
        }
        free(row);
    } else {
        uint16_t *row = (uint16_t *)malloc((size_t)w * 2u);
        for (uint32_t r = 0; r < h; r++) {
            const uint16_t *p = (const uint16_t *)(y + (size_t)r * ys);
            for (uint32_t x = 0; x < w; x++) row[x] = (uint16_t)(p[x] >> 6);
            CC_MD5_Update(&ctx, row, w * 2u);
        }
        for (uint32_t r = 0; r < ch; r++) {
            const uint16_t *p = (const uint16_t *)(uv + (size_t)r * uvs);
            for (uint32_t x = 0; x < cw; x++) row[x] = (uint16_t)(p[x * 2u] >> 6);
            CC_MD5_Update(&ctx, row, cw * 2u);
        }
        for (uint32_t r = 0; r < ch; r++) {
            const uint16_t *p = (const uint16_t *)(uv + (size_t)r * uvs);
            for (uint32_t x = 0; x < cw; x++) row[x] = (uint16_t)(p[x * 2u + 1u] >> 6);
            CC_MD5_Update(&ctx, row, cw * 2u);
        }
        free(row);
    }
    unsigned char d[CC_MD5_DIGEST_LENGTH];
    CC_MD5_Final(d, &ctx);
#pragma clang diagnostic pop
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    for (int i = 0; i < CC_MD5_DIGEST_LENGTH; i++) snprintf(out_hex + i * 2, 3, "%02x", d[i]);
    out_hex[32] = '\0';
}

static int cmd_decode(int argc, const char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: phx_av1 decode <in.ivf> [--out <out.yuv>] [--md5 <ref.md5>]\n");
        return 1;
    }
    const char *in_path = argv[2];
    const char *out_path = NULL;
    const char *md5_path = NULL;
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--md5") == 0 && i + 1 < argc) md5_path = argv[++i];
    }

    FILE *fp = fopen(in_path, "rb");
    if (!fp) { perror(in_path); return 1; }
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, fp) != 32 || memcmp(hdr, "DKIF", 4) != 0) {
        fprintf(stderr, "Not a valid IVF file: %s\n", in_path);
        fclose(fp); return 1;
    }
    uint32_t ivf_w = rd16(hdr + 12), ivf_h = rd16(hdr + 14);
    FILE *out_fp = out_path ? fopen(out_path, "wb") : NULL;
    FILE *md5_fp = md5_path ? fopen(md5_path, "r") : NULL;

    PhxVcnClient cli;
    memset(&cli, 0, sizeof(cli));
    if (phx_vcn_open(&cli) != 0) {
        fprintf(stderr, "Failed to open VCN 4.0.2 hardware (is debug.phxvcn=1?)\n");
        fclose(fp); if (out_fp) fclose(out_fp); if (md5_fp) fclose(md5_fp);
        return 2;
    }

    PhxVcnAv1Session dec;
    memset(&dec, 0, sizeof(dec));
    CVPixelBufferRef pb = NULL;
    uint32_t pb_w = 0, pb_h = 0, pb_bd = 0;
    uint32_t frames = 0, md5_ok = 0, md5_tot = 0, errs = 0;
    double t0 = now_ms();

    uint8_t fhdr[12];
    while (fread(fhdr, 1, 12, fp) == 12) {
        uint32_t fsz = rd32(fhdr);
        uint8_t *buf = (uint8_t *)malloc(fsz ? fsz : 1u);
        if (fread(buf, 1, fsz, fp) != fsz) { free(buf); break; }

        /* Peek seq header if not yet initialized to create matching 8/10-bit IOSurface */
        if (!pb) {
            /* Parse seq header from TU if present */
            uint32_t guess_bd = 8u;
            size_t p = 0;
            while (p < fsz) {
                uint8_t hb = buf[p++];
                uint8_t ot = (hb >> 3) & 0x0Fu;
                uint8_t ext = (hb >> 2) & 1u, hs = (hb >> 1) & 1u;
                if (ext && p < fsz) p++;
                uint64_t osz = 0;
                if (hs) { size_t ln = 0; if (phx_av1_read_leb128(buf + p, fsz - p, &osz, &ln) != 0) break; p += ln; }
                else osz = fsz - p;
                if (p + osz > fsz) break;
                if (ot == 1u) {
                    PhxAv1SeqHdr sh;
                    if (phx_av1_parse_seq_hdr(buf + p, (size_t)osz, &sh) == 0) {
                        guess_bd = sh.bit_depth;
                        if (sh.max_frame_width) ivf_w = sh.max_frame_width;
                        if (sh.max_frame_height) ivf_h = sh.max_frame_height;
                    }
                    break;
                }
                p += (size_t)osz;
            }
            pb_w = ivf_w; pb_h = ivf_h; pb_bd = guess_bd;
            pb = make_surf_pb(pb_w, pb_h, pb_bd);
        }

        IOSurfaceRef surf = pb ? CVPixelBufferGetIOSurface(pb) : NULL;
        int show_out = 0;
        int rc = phx_vcn_av1_decode_tu(&cli, &dec, buf, fsz, surf, &show_out);
        free(buf);
        if (rc != 0) { errs++; fprintf(stderr, "frame %u decode err=%d\n", frames, rc); continue; }
        if (!show_out || !surf) continue;

        uint32_t w = dec.seq.valid ? dec.seq.max_frame_width : pb_w;
        uint32_t h = dec.seq.valid ? dec.seq.max_frame_height : pb_h;
        uint32_t bd = dec.bit_depth ? dec.bit_depth : pb_bd;

        if (md5_fp) {
            char line[256], ref[33] = {0}, got[33] = {0};
            if (fgets(line, sizeof(line), md5_fp)) {
                sscanf(line, "%32s", ref);
                compute_surf_i420_md5(surf, w, h, bd, got);
                md5_tot++;
                if (strcasecmp(ref, got) == 0) md5_ok++;
                else fprintf(stderr, "frame %u MD5 mismatch: ref=%s got=%s\n", frames, ref, got);
            }
        }
        if (out_fp) {
            IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
            const uint8_t *yp = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
            const uint8_t *uvp = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
            size_t ys = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
            size_t uvs = IOSurfaceGetBytesPerRowOfPlane(surf, 1);
            uint32_t bpp = (bd > 8u) ? 2u : 1u;
            for (uint32_t r = 0; r < h; r++) fwrite(yp + (size_t)r * ys, 1, (size_t)w * bpp, out_fp);
            for (uint32_t r = 0; r < (h + 1u) / 2u; r++) fwrite(uvp + (size_t)r * uvs, 1, (size_t)w * bpp, out_fp);
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        }
        frames++;
    }
    double ms = now_ms() - t0;
    printf("DECODE %s: %u frames (%ux%u %u-bit) in %.1f ms (%.1f fps), errs=%u",
           in_path, frames, dec.max_w, dec.max_h, dec.bit_depth, ms,
           frames > 0 ? frames * 1000.0 / ms : 0.0, errs);
    if (md5_fp) printf(", MD5 %u/%u", md5_ok, md5_tot);
    printf("\n");

    if (pb) CVPixelBufferRelease(pb);
    phx_vcn_av1_destroy(&cli, &dec);
    phx_vcn_close(&cli);
    fclose(fp); if (out_fp) fclose(out_fp); if (md5_fp) fclose(md5_fp);
    return (errs == 0 && (!md5_fp || (md5_tot > 0 && md5_ok == md5_tot))) ? 0 : 3;
}

static int cmd_encode(int argc, const char **argv) {
    if (argc < 6) {
        fprintf(stderr, "Usage: phx_av1 encode <in.yuv(nv12|p010)> <out.ivf> <w> <h> [--10bit] [--qp N] [--bitrate BPS] [--fps N] [--keyint N]\n");
        return 1;
    }
    const char *in_path = argv[2], *out_path = argv[3];
    uint32_t w = (uint32_t)atoi(argv[4]), h = (uint32_t)atoi(argv[5]);
    uint32_t bd = 8u, qp = 55u, bitrate = 0u, fps = 30u, keyint = 60u;
    for (int i = 6; i < argc; i++) {
        if (strcmp(argv[i], "--10bit") == 0) bd = 10u;
        else if (strcmp(argv[i], "--qp") == 0 && i + 1 < argc) qp = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) bitrate = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) fps = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--keyint") == 0 && i + 1 < argc) keyint = (uint32_t)atoi(argv[++i]);
    }
    FILE *in_fp = fopen(in_path, "rb");
    if (!in_fp) { perror(in_path); return 1; }
    FILE *out_fp = fopen(out_path, "wb");
    if (!out_fp) { perror(out_path); fclose(in_fp); return 1; }

    PhxVcnClient cli;
    memset(&cli, 0, sizeof(cli));
    if (phx_vcn_open(&cli) != 0) {
        fprintf(stderr, "Failed to open VCN 4.0.2 hardware\n");
        fclose(in_fp); fclose(out_fp); return 2;
    }

    PhxVcnAv1EncSession enc;
    memset(&enc, 0, sizeof(enc));
    if (phx_vcn_av1_enc_init(&cli, &enc, w, h, bd, qp, bitrate, fps) != 0) {
        fprintf(stderr, "phx_vcn_av1_enc_init failed\n");
        phx_vcn_close(&cli); fclose(in_fp); fclose(out_fp); return 3;
    }

    uint8_t ivf_hdr[32];
    memset(ivf_hdr, 0, sizeof(ivf_hdr));
    memcpy(ivf_hdr, "DKIF", 4);
    wr16(ivf_hdr + 4, 0);
    wr16(ivf_hdr + 6, 32);
    memcpy(ivf_hdr + 8, "AV01", 4);
    wr16(ivf_hdr + 12, (uint16_t)w);
    wr16(ivf_hdr + 14, (uint16_t)h);
    wr32(ivf_hdr + 16, fps);
    wr32(ivf_hdr + 20, 1);
    fwrite(ivf_hdr, 1, 32, out_fp);

    uint32_t bpp = (bd > 8u) ? 2u : 1u;
    size_t y_sz = (size_t)w * h * bpp;
    size_t uv_sz = (size_t)w * ((h + 1u) / 2u) * bpp;
    uint8_t *y_buf = (uint8_t *)malloc(y_sz);
    uint8_t *uv_buf = (uint8_t *)malloc(uv_sz);
    uint8_t *bs = (uint8_t *)malloc(2u * 1024u * 1024u);

    uint32_t frames = 0, errs = 0;
    size_t total_bytes = 0;
    double t0 = now_ms();
    while (fread(y_buf, 1, y_sz, in_fp) == y_sz && fread(uv_buf, 1, uv_sz, in_fp) == uv_sz) {
        int key = (frames == 0u || (keyint > 0u && (frames % keyint) == 0u)) ? 1 : 0;
        uint32_t bsz = 0, fbst = 0;
        int rc = phx_vcn_av1_enc_encode(&cli, &enc, y_buf, (size_t)w * bpp, uv_buf, (size_t)w * bpp,
                                        key, bs, 2u * 1024u * 1024u, &bsz, &fbst);
        if (rc != 0) { errs++; fprintf(stderr, "frame %u encode err=%d fbst=0x%x\n", frames, rc, fbst); break; }
        uint8_t fh[12] = {0};
        wr32(fh, bsz);
        wr32(fh + 4, frames);
        fwrite(fh, 1, 12, out_fp);
        fwrite(bs, 1, bsz, out_fp);
        total_bytes += bsz;
        frames++;
    }
    double ms = now_ms() - t0;
    wr32(ivf_hdr + 24, frames);
    fseek(out_fp, 0, SEEK_SET);
    fwrite(ivf_hdr, 1, 32, out_fp);

    printf("ENCODE %s -> %s: %u frames (%ux%u %u-bit, qp=%u) %zu B in %.1f ms (%.1f fps), errs=%u\n",
           in_path, out_path, frames, w, h, bd, qp, total_bytes, ms,
           frames > 0 ? frames * 1000.0 / ms : 0.0, errs);

    free(y_buf); free(uv_buf); free(bs);
    phx_vcn_av1_enc_destroy(&cli, &enc);
    phx_vcn_close(&cli);
    fclose(in_fp); fclose(out_fp);
    return errs == 0 ? 0 : 4;
}

static int run_rt_case(PhxVcnClient *cli, const char *name, uint32_t w, uint32_t h,
                       uint32_t bd, uint32_t qp, uint32_t nframes) {
    PhxVcnAv1EncSession enc;
    PhxVcnAv1Session dec;
    memset(&enc, 0, sizeof(enc));
    memset(&dec, 0, sizeof(dec));
    if (phx_vcn_av1_enc_init(cli, &enc, w, h, bd, qp, 0u, 30u) != 0) {
        fprintf(stderr, "[%s] enc_init failed\n", name);
        return -1;
    }
    CVPixelBufferRef pb = make_surf_pb(w, h, bd);
    IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);

    uint32_t bpp = (bd > 8u) ? 2u : 1u;
    size_t ys = (size_t)w * bpp;
    uint8_t *src_y = (uint8_t *)malloc(ys * h);
    uint8_t *src_uv = (uint8_t *)malloc(ys * (h / 2u));
    uint8_t *bs = (uint8_t *)malloc(2u * 1024u * 1024u);

    double enc_ms = 0, dec_ms = 0, min_y_psnr = 999.0, min_uv_psnr = 999.0;
    double peak = (bd > 8u) ? 1023.0 : 255.0;
    uint32_t ok = 0, errs = 0;
    size_t tot_bs = 0;

    for (uint32_t f = 0; f < nframes; f++) {
        if (bd <= 8u) {
            for (uint32_t r = 0; r < h; r++) {
                uint8_t *p = src_y + (size_t)r * ys;
                for (uint32_t x = 0; x < w; x++) p[x] = (uint8_t)(24u + (((x + f * 4u) * 180u) / w) + ((r * 30u) / h));
            }
            for (uint32_t r = 0; r < h / 2u; r++) {
                uint8_t *p = src_uv + (size_t)r * ys;
                for (uint32_t x = 0; x < w / 2u; x++) {
                    p[x * 2u + 0u] = (uint8_t)(80u + (((x + f * 2u) * 80u) / (w / 2u)));
                    p[x * 2u + 1u] = (uint8_t)(160u - ((r * 60u) / (h / 2u)));
                }
            }
        } else {
            for (uint32_t r = 0; r < h; r++) {
                uint16_t *p = (uint16_t *)(src_y + (size_t)r * ys);
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t v = 96u + (((x + f * 4u) * 720u) / w) + ((r * 120u) / h);
                    p[x] = (uint16_t)(v << 6);
                }
            }
            for (uint32_t r = 0; r < h / 2u; r++) {
                uint16_t *p = (uint16_t *)(src_uv + (size_t)r * ys);
                for (uint32_t x = 0; x < w / 2u; x++) {
                    uint32_t u = 320u + (((x + f * 2u) * 320u) / (w / 2u));
                    uint32_t v = 640u - ((r * 240u) / (h / 2u));
                    p[x * 2u + 0u] = (uint16_t)(u << 6);
                    p[x * 2u + 1u] = (uint16_t)(v << 6);
                }
            }
        }

        uint32_t bsz = 0, fbst = 0;
        double t0 = now_ms();
        int rc = phx_vcn_av1_enc_encode(cli, &enc, src_y, ys, src_uv, ys, (f == 0u), bs, 2u * 1024u * 1024u, &bsz, &fbst);
        enc_ms += now_ms() - t0;
        if (rc != 0) { errs++; break; }
        tot_bs += bsz;

        int show_out = 0;
        t0 = now_ms();
        rc = phx_vcn_av1_decode_tu(cli, &dec, bs, bsz, surf, &show_out);
        dec_ms += now_ms() - t0;
        if (rc != 0 || !show_out) { errs++; break; }

        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
        const uint8_t *dy = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
        const uint8_t *duv = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
        size_t dp = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
        size_t duvp = IOSurfaceGetBytesPerRowOfPlane(surf, 1);
        double y_sq = 0, uv_sq = 0;
        if (bd <= 8u) {
            for (uint32_t r = 0; r < h; r++) {
                const uint8_t *s = src_y + (size_t)r * ys, *d = dy + (size_t)r * dp;
                for (uint32_t x = 0; x < w; x++) { double e = (double)s[x] - (double)d[x]; y_sq += e * e; }
            }
            for (uint32_t r = 0; r < h / 2u; r++) {
                const uint8_t *s = src_uv + (size_t)r * ys, *d = duv + (size_t)r * duvp;
                for (uint32_t x = 0; x < w; x++) { double e = (double)s[x] - (double)d[x]; uv_sq += e * e; }
            }
        } else {
            for (uint32_t r = 0; r < h; r++) {
                const uint16_t *s = (const uint16_t *)(src_y + (size_t)r * ys);
                const uint16_t *d = (const uint16_t *)(dy + (size_t)r * dp);
                for (uint32_t x = 0; x < w; x++) { double e = (double)(s[x] >> 6) - (double)(d[x] >> 6); y_sq += e * e; }
            }
            for (uint32_t r = 0; r < h / 2u; r++) {
                const uint16_t *s = (const uint16_t *)(src_uv + (size_t)r * ys);
                const uint16_t *d = (const uint16_t *)(duv + (size_t)r * duvp);
                for (uint32_t x = 0; x < w; x++) { double e = (double)(s[x] >> 6) - (double)(d[x] >> 6); uv_sq += e * e; }
            }
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);

        double ym = y_sq / ((double)w * h), uvm = uv_sq / ((double)w * (h / 2u));
        double yp = ym > 0 ? 10.0 * log10(peak * peak / ym) : 99.0;
        double uvp = uvm > 0 ? 10.0 * log10(peak * peak / uvm) : 99.0;
        if (yp < min_y_psnr) min_y_psnr = yp;
        if (uvp < min_uv_psnr) min_uv_psnr = uvp;
        ok++;
    }

    printf("  %-18s: %u/%u OK (errs=%u) %7zu B | ENC %5.1f fps | DEC %5.1f fps | min PSNR Y=%.1f dB UV=%.1f dB\n",
           name, ok, nframes, errs, tot_bs,
           ok ? ok * 1000.0 / enc_ms : 0.0,
           ok ? ok * 1000.0 / dec_ms : 0.0,
           min_y_psnr, min_uv_psnr);

    CVPixelBufferRelease(pb);
    free(src_y); free(src_uv); free(bs);
    phx_vcn_av1_destroy(cli, &dec);
    phx_vcn_av1_enc_destroy(cli, &enc);
    return (errs == 0 && ok == nframes && min_y_psnr >= 45.0) ? 0 : -2;
}

static int cmd_selftest(void) {
    PhxVcnClient cli;
    memset(&cli, 0, sizeof(cli));
    if (phx_vcn_open(&cli) != 0) { fprintf(stderr, "Failed to open VCN\n"); return 2; }
    printf("=== phx_av1 VCN 4.0.2 AV1 HW Encode -> Decode Selftest ===\n");
    int rc = 0;
    rc |= run_rt_case(&cli, "AV1 8-bit  1080p", 1920, 1080,  8, 50, 30);
    rc |= run_rt_case(&cli, "AV1 10-bit 1080p", 1920, 1080, 10, 50, 30);
    rc |= run_rt_case(&cli, "AV1 8-bit  4K",    3840, 2160,  8, 60, 15);
    rc |= run_rt_case(&cli, "AV1 10-bit 4K",    3840, 2160, 10, 60, 15);
    phx_vcn_close(&cli);
    return rc == 0 ? 0 : 3;
}

static int cmd_me_test(const char *ivf_path) {
    VTRegisterProfessionalVideoWorkflowVideoDecoders();
    FILE *fp = fopen(ivf_path, "rb");
    if (!fp) { perror(ivf_path); return 1; }
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, fp) != 32 || memcmp(hdr, "DKIF", 4) != 0) { fclose(fp); return 1; }
    uint32_t w = rd16(hdr + 12), h = rd16(hdr + 14);

    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 'pAv1', (int32_t)w, (int32_t)h, NULL, &fmt);
    if (st != noErr) { fprintf(stderr, "CMVideoFormatDescriptionCreate err=%d\n", (int)st); fclose(fp); return 2; }

    NSDictionary *pbAttr = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
    VTDecompressionSessionRef sess = NULL;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, NULL, (__bridge CFDictionaryRef)pbAttr, NULL, &sess);
    if (st != noErr) {
        fprintf(stderr, "VTDecompressionSessionCreate('pAv1') err=%d\n", (int)st);
        CFRelease(fmt); fclose(fp); return 3;
    }

    __block int got_frames = 0;
    uint8_t fhdr[12];
    uint32_t sent = 0;
    while (fread(fhdr, 1, 12, fp) == 12) {
        uint32_t fsz = rd32(fhdr);
        uint8_t *buf = (uint8_t *)malloc(fsz ? fsz : 1u);
        if (fread(buf, 1, fsz, fp) != fsz) { free(buf); break; }
        CMBlockBufferRef bb = NULL;
        CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, buf, fsz, kCFAllocatorMalloc, NULL, 0, fsz, 0, &bb);
        CMSampleTimingInfo ti = { .duration = CMTimeMake(1, 30), .presentationTimeStamp = CMTimeMake(sent, 30), .decodeTimeStamp = kCMTimeInvalid };
        size_t ssz = fsz;
        CMSampleBufferRef sb = NULL;
        CMSampleBufferCreateReady(kCFAllocatorDefault, bb, fmt, 1, 1, &ti, 1, &ssz, &sb);
        VTDecompressionSessionDecodeFrameWithOutputHandler(sess, sb, 0, NULL,
            ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef img, CMTime pts, CMTime dur) {
                (void)flags; (void)pts; (void)dur;
                if (status == noErr && img) got_frames++;
            });
        CFRelease(sb); CFRelease(bb);
        sent++;
    }
    VTDecompressionSessionWaitForAsynchronousFrames(sess);
    VTDecompressionSessionInvalidate(sess);
    CFRelease(sess); CFRelease(fmt); fclose(fp);

    printf("MEDIAEXTENSION [PhxAV1Decoder.appex]: sent=%u decoded=%d (%ux%u)\n", sent, got_frames, w, h);
    return (got_frames > 0) ? 0 : 4;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "phx_av1 — Radeon 780M (VCN 4.0.2) AV1 Hardware Codec Tool\n"
                            "Commands:\n"
                            "  phx_av1 selftest\n"
                            "  phx_av1 decode  <in.ivf> [--out <out.yuv>] [--md5 <ref.md5>]\n"
                            "  phx_av1 encode  <in.yuv> <out.ivf> <w> <h> [--10bit] [--qp N] [--bitrate BPS] [--fps N]\n"
                            "  phx_av1 me-test <in.ivf>\n");
            return 1;
        }
        if (strcmp(argv[1], "selftest") == 0) return cmd_selftest();
        if (strcmp(argv[1], "decode") == 0)   return cmd_decode(argc, argv);
        if (strcmp(argv[1], "encode") == 0)   return cmd_encode(argc, argv);
        if (strcmp(argv[1], "me-test") == 0 && argc >= 3) return cmd_me_test(argv[2]);
        fprintf(stderr, "Unknown command: %s\n", argv[1]);
        return 1;
    }
}
