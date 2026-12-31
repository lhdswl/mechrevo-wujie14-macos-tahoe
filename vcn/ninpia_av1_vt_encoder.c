/*
 * ninpia_av1_vt_encoder.c — Native macOS VideoToolbox VTVideoEncoder plugin for AV1 ('av01')
 * backed by AMD Radeon 780M VCN 4.0.2 hardware (ninpia_vcn_av1_enc.h).
 *
 * Installed under /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/NinpiaGPU/VideoPlugIns/
 * and symlinked into /Library/Video/Plug-Ins/NinpiaAV1VideoEncoder.bundle (plus auto-registered
 * in non-WindowServer processes via NinpiaMTLDevice.mm) with zero SSV modifications:
 *   - VTCopyVideoEncoderList lists "Radeon 780M VCN AV1 HW Encoder" ('av01', IsHardwareAccelerated=YES)
 *   - VTCompressionSessionCreate('av01') selects VCN 4.0.2 HW encode (8-bit NV12 & 10-bit P010)
 *     with UsingHardwareAcceleratedVideoEncoder == YES and ISO BMFF av1C CMVideoFormatDescription.
 *
 * Kill-switches (checked at CreateInstance & BeginSession):
 *   - /Library/GPUBundles/ninpiava-off
 *   - /Library/GPUBundles/ninpiava-no-enc
 *   - /Library/GPUBundles/ninpiaav1-off
 *   - /Users/Shared/ninpia/av1-hw-off
 *   - NINPIA_AV1_HW_OFF=1 / NINPIA_AV1_ENC_OFF=1
 */

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>
#include <os/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ninpia_vcn_av1_enc.h"

/* -------------------------------------------------------------------------- */
/* CoreMedia / VideoToolbox Private Encoder Plugin SPI (Verified Tahoe 25G342)*/
/* -------------------------------------------------------------------------- */

typedef struct OpaqueCMBaseObject     *NinpiaCMBaseObjectRef;
typedef struct OpaqueVTVideoEncoder   *NinpiaVTVideoEncoderRef;
typedef struct OpaqueVTEncoderSession *NinpiaVTEncoderSessionRef;
typedef void                          *NinpiaVTEncodeFrameToken;
typedef const void                    *NinpiaCMClassID;

#pragma pack(push, 4)
typedef struct NinpiaCMBaseVTable {
    uint32_t version;            /* +0x00: 1 */
    size_t   derivedStorageSize; /* +0x04: sizeof(NinpiaAV1VTEncStorage) */
    void    *reserved1;          /* +0x0c: NULL */
    void    *reserved2;          /* +0x14: NULL */
    void (*Finalize)(NinpiaCMBaseObjectRef obj);                                                            /* +0x1c */
    CFStringRef (*CopyDebugDescription)(NinpiaCMBaseObjectRef obj);                                         /* +0x24 */
    OSStatus (*CopyProperty)(NinpiaCMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *out);  /* +0x2c */
    OSStatus (*SetProperty)(NinpiaCMBaseObjectRef obj, CFStringRef key, CFTypeRef value);                   /* +0x34 */
} NinpiaCMBaseVTable;

/* Verified directly against VideoToolbox (macOS Tahoe 26.7.3 / 25G342) */
typedef struct NinpiaVTVideoEncoderVTable {
    uint32_t version; /* +0x00: 2 */
    OSStatus (*BeginSession)(NinpiaVTVideoEncoderRef enc,
                             NinpiaVTEncoderSessionRef session,
                             CMVideoDimensions dimensions,
                             CFAllocatorRef allocator);                                                  /* +0x04 */
    OSStatus (*EncodeFrame)(NinpiaVTVideoEncoderRef enc,
                            NinpiaVTEncodeFrameToken frameToken,
                            CVImageBufferRef imageBuffer,
                            CMTime presentationTimeStamp,
                            CMTime duration,
                            CFDictionaryRef frameProperties,
                            VTEncodeInfoFlags *infoFlagsOut);                                            /* +0x0c */
    OSStatus (*CompleteFrames)(NinpiaVTVideoEncoderRef enc,
                               CMTime completeUntilPresentationTimeStamp);                               /* +0x14 */
    OSStatus (*CopySupportedPropertyDictionary)(NinpiaVTVideoEncoderRef enc,
                                                CFDictionaryRef *supportedPropsOut);                     /* +0x1c */
    void *SetProperties;                                                                                 /* +0x24 */
    void *CopySerializableProperties;                                                                    /* +0x2c */
    OSStatus (*PrepareToEncodeFrames)(NinpiaVTVideoEncoderRef enc);                                         /* +0x34 */
    void *BeginPass;                                                                                     /* +0x3c */
    void *EndPass;                                                                                       /* +0x44 */
} NinpiaVTVideoEncoderVTable;
#pragma pack(pop)

typedef struct NinpiaCMBaseClass {
    uint64_t                       version;    /* +0x00: 0 */
    const NinpiaCMBaseVTable         *baseVTable; /* +0x08 */
    const NinpiaVTVideoEncoderVTable *subVTable;  /* +0x10 */
} NinpiaCMBaseClass;

_Static_assert(offsetof(NinpiaCMBaseVTable, derivedStorageSize) == 0x04, "CMBaseVTable derivedStorageSize");
_Static_assert(offsetof(NinpiaCMBaseVTable, Finalize) == 0x1c, "CMBaseVTable Finalize");
_Static_assert(offsetof(NinpiaCMBaseVTable, CopyDebugDescription) == 0x24, "CMBaseVTable CopyDebugDescription");
_Static_assert(offsetof(NinpiaCMBaseVTable, CopyProperty) == 0x2c, "CMBaseVTable CopyProperty");
_Static_assert(offsetof(NinpiaCMBaseVTable, SetProperty) == 0x34, "CMBaseVTable SetProperty");

_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, BeginSession) == 0x04, "VTVideoEncoderVTable BeginSession");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, EncodeFrame) == 0x0c, "VTVideoEncoderVTable EncodeFrame");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, CompleteFrames) == 0x14, "VTVideoEncoderVTable CompleteFrames");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, CopySupportedPropertyDictionary) == 0x1c, "VTVideoEncoderVTable CopySupportedPropertyDictionary");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, SetProperties) == 0x24, "VTVideoEncoderVTable SetProperties");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, CopySerializableProperties) == 0x2c, "VTVideoEncoderVTable CopySerializableProperties");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, PrepareToEncodeFrames) == 0x34, "VTVideoEncoderVTable PrepareToEncodeFrames");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, BeginPass) == 0x3c, "VTVideoEncoderVTable BeginPass");
_Static_assert(offsetof(NinpiaVTVideoEncoderVTable, EndPass) == 0x44, "VTVideoEncoderVTable EndPass");

typedef OSStatus (*fn_CMDerivedObjectCreate)(CFAllocatorRef alloc,
                                             const NinpiaCMBaseClass *cls,
                                             NinpiaCMClassID baseClassID,
                                             NinpiaVTVideoEncoderRef *outObj);
typedef void *(*fn_CMBaseObjectGetDerivedStorage)(NinpiaCMBaseObjectRef obj);
typedef NinpiaCMClassID (*fn_VTVideoEncoderGetClassID)(void);
typedef NinpiaCMBaseObjectRef (*fn_VTVideoEncoderGetCMBaseObject)(NinpiaVTVideoEncoderRef enc);
typedef OSStatus (*fn_VTEncoderSessionSetPixelBufferAttributes)(NinpiaVTEncoderSessionRef session,
                                                                CFDictionaryRef pbAttrs);
typedef OSStatus (*fn_VTEncoderSessionCreateVideoFormatDescription)(NinpiaVTEncoderSessionRef session,
                                                                    CMVideoCodecType codecType,
                                                                    int32_t width,
                                                                    int32_t height,
                                                                    CFDictionaryRef extensions,
                                                                    CMVideoFormatDescriptionRef *formatDescOut);
typedef OSStatus (*fn_VTEncoderSessionCreateCMBlockBuffer)(NinpiaVTEncoderSessionRef session,
                                                           size_t size,
                                                           CMBlockBufferRef *blockBufOut);
typedef OSStatus (*fn_VTEncoderSessionEmitEncodedFrame)(NinpiaVTEncoderSessionRef session,
                                                        NinpiaVTEncodeFrameToken frameToken,
                                                        OSStatus status,
                                                        VTEncodeInfoFlags infoFlags,
                                                        CMSampleBufferRef sampleBuffer);

static struct {
    pthread_once_t once;
    int            ready;
    uint64_t       gpu_registry_id;
    fn_CMDerivedObjectCreate                        CMDerivedObjectCreate;
    fn_CMBaseObjectGetDerivedStorage                CMBaseObjectGetDerivedStorage;
    fn_VTVideoEncoderGetClassID                     VTVideoEncoderGetClassID;
    fn_VTVideoEncoderGetCMBaseObject                VTVideoEncoderGetCMBaseObject;
    fn_VTEncoderSessionSetPixelBufferAttributes     VTEncoderSessionSetPixelBufferAttributes;
    fn_VTEncoderSessionCreateVideoFormatDescription VTEncoderSessionCreateVideoFormatDescription;
    fn_VTEncoderSessionCreateCMBlockBuffer          VTEncoderSessionCreateCMBlockBuffer;
    fn_VTEncoderSessionEmitEncodedFrame             VTEncoderSessionEmitEncodedFrame;
} g_spi = { .once = PTHREAD_ONCE_INIT };

static os_log_t g_av1e_log = NULL;
static pthread_once_t g_av1e_log_once = PTHREAD_ONCE_INIT;

static void ninpia_av1e_log_init(void) {
    g_av1e_log = os_log_create("com.ninpia.av1", "vtencoder");
}

static os_log_t ninpia_av1e_log(void) {
    pthread_once(&g_av1e_log_once, ninpia_av1e_log_init);
    return g_av1e_log;
}

static uint64_t ninpia_query_gpu_registry_id(void) {
    uint64_t reg_id = 0;
    io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaAccelerator"));
    if (!acc) {
        acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    }
    if (acc) {
        (void)IORegistryEntryGetRegistryEntryID(acc, &reg_id);
        IOObjectRelease(acc);
    }
    return reg_id;
}

static void ninpia_spi_init_once(void) {
    g_spi.CMDerivedObjectCreate =
        (fn_CMDerivedObjectCreate)dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
    g_spi.CMBaseObjectGetDerivedStorage =
        (fn_CMBaseObjectGetDerivedStorage)dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
    g_spi.VTVideoEncoderGetClassID =
        (fn_VTVideoEncoderGetClassID)dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
    g_spi.VTVideoEncoderGetCMBaseObject =
        (fn_VTVideoEncoderGetCMBaseObject)dlsym(RTLD_DEFAULT, "VTVideoEncoderGetCMBaseObject");
    g_spi.VTEncoderSessionSetPixelBufferAttributes =
        (fn_VTEncoderSessionSetPixelBufferAttributes)dlsym(RTLD_DEFAULT, "VTEncoderSessionSetPixelBufferAttributes");
    g_spi.VTEncoderSessionCreateVideoFormatDescription =
        (fn_VTEncoderSessionCreateVideoFormatDescription)dlsym(RTLD_DEFAULT, "VTEncoderSessionCreateVideoFormatDescription");
    g_spi.VTEncoderSessionCreateCMBlockBuffer =
        (fn_VTEncoderSessionCreateCMBlockBuffer)dlsym(RTLD_DEFAULT, "VTEncoderSessionCreateCMBlockBuffer");
    g_spi.VTEncoderSessionEmitEncodedFrame =
        (fn_VTEncoderSessionEmitEncodedFrame)dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");

    g_spi.gpu_registry_id = ninpia_query_gpu_registry_id();

    g_spi.ready = (g_spi.CMDerivedObjectCreate &&
                   g_spi.CMBaseObjectGetDerivedStorage &&
                   g_spi.VTVideoEncoderGetClassID &&
                   g_spi.VTVideoEncoderGetCMBaseObject &&
                   g_spi.VTEncoderSessionSetPixelBufferAttributes &&
                   g_spi.VTEncoderSessionCreateVideoFormatDescription &&
                   g_spi.VTEncoderSessionCreateCMBlockBuffer &&
                   g_spi.VTEncoderSessionEmitEncodedFrame) ? 1 : 0;

    if (!g_spi.ready) {
        os_log_error(ninpia_av1e_log(), "[NinpiaAV1-VTEnc] SPI init incomplete");
    }
}

static int ninpia_av1e_killswitch_active(void) {
    const char *env = getenv("NINPIA_AV1_HW_OFF");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) return 1;
    const char *eenc = getenv("NINPIA_AV1_ENC_OFF");
    if (eenc && eenc[0] != '\0' && strcmp(eenc, "0") != 0) return 1;
    return (access("/Library/GPUBundles/ninpiava-off", F_OK) == 0 ||
            access("/Library/GPUBundles/ninpiava-no-enc", F_OK) == 0 ||
            access("/Library/GPUBundles/ninpiaav1-off", F_OK) == 0 ||
            access("/Users/Shared/ninpia/av1-hw-off", F_OK) == 0);
}

/* -------------------------------------------------------------------------- */
/* Per-Instance Encoder Storage                                               */
/* -------------------------------------------------------------------------- */

typedef struct NinpiaAV1VTEncStorage {
    pthread_mutex_t             lock;
    int                         lock_init;

    NinpiaVTEncoderSessionRef      session;
    CFAllocatorRef              allocator;
    CMVideoFormatDescriptionRef out_format_desc;

    NinpiaVcnClient                vcn;
    NinpiaVcnAv1EncSession         enc;
    int                         vcn_open;
    int                         prepared;

    uint32_t                    width;
    uint32_t                    height;
    uint32_t                    bit_depth;         /* 8 or 10 */
    uint32_t                    qp;                /* 1..255 */
    uint32_t                    bitrate;           /* 0 = CQP, >0 = VBR bps */
    uint32_t                    peak_bitrate;      /* 0 = auto 1.5x target (from DataRateLimits) */
    uint32_t                    fps;               /* default 30 */
    uint32_t                    max_key_interval;  /* default 60 */
    float                       quality;           /* 0.0..1.0, default 0.72 */
    int                         real_time;
    int                         rc_dirty;          /* 1 = RC/VBV property updated after init */
    int                         allow_reordering;
    int                         is_10bit_profile;

    CFStringRef                 color_primaries;
    CFStringRef                 transfer_function;
    CFStringRef                 ycbcr_matrix;

    uint64_t                    frames_encoded;
    uint64_t                    encode_errors;
} NinpiaAV1VTEncStorage;

static inline NinpiaAV1VTEncStorage *ninpia_enc_from_base(NinpiaCMBaseObjectRef obj) {
    return (NinpiaAV1VTEncStorage *)g_spi.CMBaseObjectGetDerivedStorage(obj);
}

static inline NinpiaAV1VTEncStorage *ninpia_enc_from_ref(NinpiaVTVideoEncoderRef enc) {
    return ninpia_enc_from_base(g_spi.VTVideoEncoderGetCMBaseObject(enc));
}

static uint32_t ninpia_quality_to_av1_qp(float q) {
    if (q < 0.0f) q = 0.0f;
    if (q > 1.0f) q = 1.0f;
    /* Map VT quality [0.0 .. 1.0] -> VCN AV1 QP [150 .. 28] */
    int qp = (int)(150.0f - q * 122.0f + 0.5f);
    if (qp < 20) qp = 20;
    if (qp > 220) qp = 220;
    return (uint32_t)qp;
}

static OSStatus ninpia_configure_src_pb_attrs(NinpiaAV1VTEncStorage *st) {
    const OSType fmts[4] = {
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
        kCVPixelFormatType_420YpCbCr10BiPlanarFullRange,
    };
    CFNumberRef fmtNums[4];
    for (int i = 0; i < 4; i++) {
        SInt32 v = (SInt32)fmts[i];
        fmtNums[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    }
    CFArrayRef fmtArr = CFArrayCreate(kCFAllocatorDefault, (const void **)fmtNums, 4, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 4; i++) CFRelease(fmtNums[i]);

    /* Do NOT force PlaneAlignment/BytesPerRowAlignment on caller-owned input surfaces:
     * forcing 256B input attrs makes VideoToolbox insert an async VTPixelTransferSession
     * copy for standard y_off=32 / 1080p callers. ninpia_vcn_av1_enc_encode_surf() already
     * auto-selects 8-slot LRU zero-copy whenever the caller's IOSurface is 256B-aligned
     * (e.g. transcode from NinpiaAV1VideoDecoder) and AVX2-NT fallback otherwise. */
    SInt32 w = (SInt32)st->width;
    SInt32 h = (SInt32)st->height;
    CFNumberRef wNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w);
    CFNumberRef hNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h);
    CFDictionaryRef ioEmpty = CFDictionaryCreate(kCFAllocatorDefault, NULL, NULL, 0,
                                                 &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    const void *keys[4] = {
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferWidthKey,
        kCVPixelBufferHeightKey,
        kCVPixelBufferIOSurfacePropertiesKey,
    };
    const void *vals[4] = { fmtArr, wNum, hNum, ioEmpty };
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 4,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus err = g_spi.VTEncoderSessionSetPixelBufferAttributes(st->session, attrs);

    CFRelease(attrs);
    CFRelease(ioEmpty);
    CFRelease(hNum);
    CFRelease(wNum);
    CFRelease(fmtArr);
    return err;
}

static OSStatus ninpia_create_av1_format_desc(NinpiaAV1VTEncStorage *st) {
    if (st->out_format_desc) {
        CFRelease(st->out_format_desc);
        st->out_format_desc = NULL;
    }

    /* Build spec-compliant ISO BMFF av1C box: 4-byte header + Sequence Header OBU */
    NinpiaAv1EncBS seq_bs;
    memset(&seq_bs, 0, sizeof(seq_bs));
    ninpia_av1e_write_seq_hdr_obu(&seq_bs, &st->enc);
    uint32_t seq_bytes = seq_bs.bitpos >> 3;

    uint8_t av1c_raw[4 + 512];
    uint32_t level_idc = (st->enc.aligned_w > 1920u || st->enc.aligned_h > 1080u) ? 13u : 8u;
    av1c_raw[0] = 0x81u; /* marker=1, version=1 */
    av1c_raw[1] = (uint8_t)(level_idc & 0x1Fu); /* seq_profile=0 (Main), seq_level_idx_0 */
    av1c_raw[2] = (uint8_t)(((st->bit_depth > 8u) ? 0x40u : 0x00u) | 0x0Cu); /* 4:2:0 subsampling x=1,y=1 */
    av1c_raw[3] = 0x00u;
    memcpy(av1c_raw + 4, seq_bs.buf, seq_bytes);

    CFDataRef av1cData = CFDataCreate(kCFAllocatorDefault, av1c_raw, (CFIndex)(4u + seq_bytes));
    const void *atomKey = CFSTR("av1C");
    const void *atomVal = av1cData;
    CFDictionaryRef atoms = CFDictionaryCreate(kCFAllocatorDefault, &atomKey, &atomVal, 1,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFMutableDictionaryRef exts = CFDictionaryCreateMutable(kCFAllocatorDefault, 8,
                                                            &kCFTypeDictionaryKeyCallBacks,
                                                            &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(exts, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
    CFDictionarySetValue(exts, kCMFormatDescriptionExtension_FormatName, CFSTR("AV1"));
    SInt32 depthVal = (st->bit_depth > 8u) ? 30 : 24;
    CFNumberRef depthNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &depthVal);
    CFDictionarySetValue(exts, kCMFormatDescriptionExtension_Depth, depthNum);
    CFRelease(depthNum);
    CFDictionarySetValue(exts, kCMFormatDescriptionExtension_ColorPrimaries,
                         st->color_primaries ? st->color_primaries : kCMFormatDescriptionColorPrimaries_ITU_R_709_2);
    CFDictionarySetValue(exts, kCMFormatDescriptionExtension_TransferFunction,
                         st->transfer_function ? st->transfer_function : kCMFormatDescriptionTransferFunction_ITU_R_709_2);
    CFDictionarySetValue(exts, kCMFormatDescriptionExtension_YCbCrMatrix,
                         st->ycbcr_matrix ? st->ycbcr_matrix : kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2);

    OSStatus err = g_spi.VTEncoderSessionCreateVideoFormatDescription(
        st->session,
        kCMVideoCodecType_AV1,
        (int32_t)st->width,
        (int32_t)st->height,
        exts,
        &st->out_format_desc);

    CFRelease(exts);
    CFRelease(atoms);
    CFRelease(av1cData);
    return err;
}

static OSStatus ninpia_ensure_hw_encoder(NinpiaAV1VTEncStorage *st, uint32_t want_bd) {
    if (want_bd != 8u && want_bd != 10u) want_bd = 8u;
    if (st->enc.initialized && st->bit_depth == want_bd &&
        st->out_format_desc != NULL && !st->rc_dirty) {
        return noErr;
    }

    if (st->enc.initialized) {
        ninpia_vcn_av1_enc_destroy(&st->vcn, &st->enc);
    }

    if (!st->vcn_open) {
        int orc = ninpia_vcn_open(&st->vcn);
        if (orc != 0 || !(st->vcn.info_flags & NINPIAN_INFO_VCN)) {
            os_log_error(ninpia_av1e_log(), "[NinpiaAV1-VTEnc] ninpia_vcn_open failed rc=%d flags=0x%x",
                         orc, st->vcn.info_flags);
            if (st->vcn.conn) ninpia_vcn_close(&st->vcn);
            return kVTVideoEncoderNotAvailableNowErr;
        }
        st->vcn_open = 1;
    }

    st->bit_depth = want_bd;
    uint32_t qp = st->qp ? st->qp : ninpia_quality_to_av1_qp(st->quality);
    uint32_t fps = st->fps ? st->fps : 30u;
    int irc = ninpia_vcn_av1_enc_init_ex(&st->vcn, &st->enc, st->width, st->height,
                                      st->bit_depth, qp, st->bitrate, st->peak_bitrate,
                                      fps, st->real_time);
    if (irc != 0) {
        os_log_error(ninpia_av1e_log(), "[NinpiaAV1-VTEnc] ninpia_vcn_av1_enc_init(%ux%u %u-bit) failed rc=%d",
                     st->width, st->height, st->bit_depth, irc);
        return kVTVideoEncoderMalfunctionErr;
    }
    st->rc_dirty = 0;

    OSStatus ferr = ninpia_create_av1_format_desc(st);
    if (ferr != noErr) {
        os_log_error(ninpia_av1e_log(), "[NinpiaAV1-VTEnc] CreateVideoFormatDescription failed err=%d", (int)ferr);
        return ferr;
    }

    os_log(ninpia_av1e_log(), "[NinpiaAV1-VTEnc] HW session ready: %ux%u %u-bit qp=%u bitrate=%u peak=%u fps=%u rt=%d",
           st->width, st->height, st->bit_depth, qp, st->bitrate, st->peak_bitrate, fps, st->real_time);
    return noErr;
}

/* -------------------------------------------------------------------------- */
/* CMBaseVTable Callbacks                                                     */
/* -------------------------------------------------------------------------- */

static void NinpiaAV1E_Finalize(NinpiaCMBaseObjectRef obj) {
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_base(obj);
    if (!st) return;

    if (st->lock_init) pthread_mutex_lock(&st->lock);
    if (st->enc.initialized && st->vcn_open) {
        ninpia_vcn_av1_enc_destroy(&st->vcn, &st->enc);
    }
    if (st->vcn_open) {
        ninpia_vcn_close(&st->vcn);
        st->vcn_open = 0;
    }
    if (st->out_format_desc) { CFRelease(st->out_format_desc); st->out_format_desc = NULL; }
    if (st->color_primaries) { CFRelease(st->color_primaries); st->color_primaries = NULL; }
    if (st->transfer_function) { CFRelease(st->transfer_function); st->transfer_function = NULL; }
    if (st->ycbcr_matrix) { CFRelease(st->ycbcr_matrix); st->ycbcr_matrix = NULL; }
    st->session = NULL;
    if (st->lock_init) {
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_destroy(&st->lock);
        st->lock_init = 0;
    }
}

static CFStringRef NinpiaAV1E_CopyDebugDescription(NinpiaCMBaseObjectRef obj) {
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_base(obj);
    if (!st) return CFSTR("NinpiaAV1VTEncoder");
    return CFStringCreateWithFormat(kCFAllocatorDefault, NULL,
                                    CFSTR("<NinpiaAV1VTEncoder %p %ux%u %u-bit frames=%llu errs=%llu>"),
                                    (void *)st, st->width, st->height, st->bit_depth,
                                    (unsigned long long)st->frames_encoded,
                                    (unsigned long long)st->encode_errors);
}

static OSStatus NinpiaAV1E_CopyProperty(NinpiaCMBaseObjectRef obj,
                                     CFStringRef key,
                                     CFAllocatorRef alloc,
                                     void *valueOut) {
    if (!key || !valueOut) return kVTParameterErr;
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_base(obj);
    if (!st) return kVTInvalidSessionErr;
    CFAllocatorRef a = alloc ? alloc : kCFAllocatorDefault;

    if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
        *(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_UsingGPURegistryID)) {
        uint64_t rid = g_spi.gpu_registry_id;
        *(CFTypeRef *)valueOut = CFNumberCreate(a, kCFNumberSInt64Type, &rid);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_NumberOfPendingFrames)) {
        SInt32 z = 0;
        *(CFTypeRef *)valueOut = CFNumberCreate(a, kCFNumberSInt32Type, &z);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        SInt32 br = (SInt32)st->bitrate;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = CFNumberCreate(a, kCFNumberSInt32Type, &br);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_Quality)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        float q = st->quality;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = CFNumberCreate(a, kCFNumberFloat32Type, &q);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        double fps = (double)(st->fps ? st->fps : 30u);
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = CFNumberCreate(a, kCFNumberFloat64Type, &fps);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        SInt32 ki = (SInt32)st->max_key_interval;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = CFNumberCreate(a, kCFNumberSInt32Type, &ki);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        int rt = st->real_time;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = CFRetain(rt ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        *(CFTypeRef *)valueOut = CFRetain(kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        CFTypeRef v = CFRetain(st->color_primaries ? st->color_primaries : kCMFormatDescriptionColorPrimaries_ITU_R_709_2);
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = v;
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        CFTypeRef v = CFRetain(st->transfer_function ? st->transfer_function : kCMFormatDescriptionTransferFunction_ITU_R_709_2);
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = v;
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        CFTypeRef v = CFRetain(st->ycbcr_matrix ? st->ycbcr_matrix : kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2);
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        *(CFTypeRef *)valueOut = v;
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static OSStatus NinpiaAV1E_SetProperty(NinpiaCMBaseObjectRef obj,
                                    CFStringRef key,
                                    CFTypeRef value) {
    if (!key) return kVTParameterErr;
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_base(obj);
    if (!st) return kVTInvalidSessionErr;

    if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder) ||
        CFEqual(key, kVTCompressionPropertyKey_UsingGPURegistryID) ||
        CFEqual(key, kVTCompressionPropertyKey_NumberOfPendingFrames)) {
        return kVTPropertyReadOnlyErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
        SInt64 br = 0;
        if (value) {
            if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
            CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &br);
            if (br < 0) br = 0;
            if (br > 200000000LL) br = 200000000LL;
        }
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        if (st->bitrate != (uint32_t)br) {
            st->bitrate = (uint32_t)br;
            if (st->enc.initialized) st->rc_dirty = 1;
        }
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_Quality)) {
        float q = 0.72f;
        if (value) {
            if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
            CFNumberGetValue((CFNumberRef)value, kCFNumberFloat32Type, &q);
        }
        uint32_t qp = ninpia_quality_to_av1_qp(q);
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        st->quality = q;
        st->qp = qp;
        if (st->enc.initialized) st->enc.qp = qp;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        double fps = 30.0;
        if (value) {
            if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
            CFNumberGetValue((CFNumberRef)value, kCFNumberFloat64Type, &fps);
            if (fps < 1.0) fps = 1.0;
            if (fps > 240.0) fps = 240.0;
        }
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        uint32_t new_fps = (uint32_t)(fps + 0.5);
        if (st->fps != new_fps) {
            st->fps = new_fps;
            if (st->enc.initialized) st->rc_dirty = 1;
        }
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
        SInt32 ki = 60;
        if (value) {
            if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
            CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &ki);
        }
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        st->max_key_interval = (ki > 0) ? (uint32_t)ki : 0u;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        int rt = (value && CFGetTypeID(value) == CFBooleanGetTypeID() &&
                  CFBooleanGetValue((CFBooleanRef)value)) ? 1 : 0;
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        if (st->real_time != rt) {
            st->real_time = rt;
            if (st->enc.initialized) st->rc_dirty = 1;
        }
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        st->allow_reordering = 0; /* Low-latency I+P; accept cleanly without failing callers */
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (value && CFGetTypeID(value) == CFStringGetTypeID()) {
            CFRange r10 = CFStringFind((CFStringRef)value, CFSTR("10"), 0);
            if (st->lock_init) pthread_mutex_lock(&st->lock);
            st->is_10bit_profile = (r10.location != kCFNotFound) ? 1 : 0;
            if (st->lock_init) pthread_mutex_unlock(&st->lock);
        }
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        CFStringRef next = (value && CFGetTypeID(value) == CFStringGetTypeID()) ? (CFStringRef)CFRetain(value) : NULL;
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        CFStringRef old = st->color_primaries;
        st->color_primaries = next;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        if (old) CFRelease(old);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        CFStringRef next = (value && CFGetTypeID(value) == CFStringGetTypeID()) ? (CFStringRef)CFRetain(value) : NULL;
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        CFStringRef old = st->transfer_function;
        st->transfer_function = next;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        if (old) CFRelease(old);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        CFStringRef next = (value && CFGetTypeID(value) == CFStringGetTypeID()) ? (CFStringRef)CFRetain(value) : NULL;
        if (st->lock_init) pthread_mutex_lock(&st->lock);
        CFStringRef old = st->ycbcr_matrix;
        st->ycbcr_matrix = next;
        if (st->lock_init) pthread_mutex_unlock(&st->lock);
        if (old) CFRelease(old);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        /* VideoToolbox DataRateLimits = CFArray[bytes, seconds] -> derive VCN peak_bitrate in bps */
        if (value && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount((CFArrayRef)value) >= 2) {
            CFTypeRef bRef = CFArrayGetValueAtIndex((CFArrayRef)value, 0);
            CFTypeRef sRef = CFArrayGetValueAtIndex((CFArrayRef)value, 1);
            if (bRef && sRef &&
                CFGetTypeID(bRef) == CFNumberGetTypeID() &&
                CFGetTypeID(sRef) == CFNumberGetTypeID()) {
                double bytes = 0.0, secs = 0.0;
                CFNumberGetValue((CFNumberRef)bRef, kCFNumberFloat64Type, &bytes);
                CFNumberGetValue((CFNumberRef)sRef, kCFNumberFloat64Type, &secs);
                if (bytes > 0.0 && secs > 0.0) {
                    double bps = (bytes * 8.0) / secs;
                    if (bps < 100000.0)    bps = 100000.0;
                    if (bps > 240000000.0) bps = 240000000.0;
                    uint32_t peak = (uint32_t)(bps + 0.5);
                    if (st->lock_init) pthread_mutex_lock(&st->lock);
                    if (st->peak_bitrate != peak) {
                        st->peak_bitrate = peak;
                        if (st->enc.initialized) st->rc_dirty = 1;
                    }
                    if (st->lock_init) pthread_mutex_unlock(&st->lock);
                }
            }
        }
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) {
        if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
            double dur = 0.0;
            CFNumberGetValue((CFNumberRef)value, kCFNumberFloat64Type, &dur);
            if (dur > 0.0) {
                if (st->lock_init) pthread_mutex_lock(&st->lock);
                uint32_t fps = st->fps ? st->fps : 30u;
                double kf = dur * (double)fps;
                if (kf < 1.0) kf = 1.0;
                if (kf > 600.0) kf = 600.0;
                st->max_key_interval = (uint32_t)(kf + 0.5);
                if (st->lock_init) pthread_mutex_unlock(&st->lock);
            }
        }
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount) ||
        CFEqual(key, CFSTR("Priority")) ||
        CFEqual(key, CFSTR("ThrottleForBackground"))) {
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

/* -------------------------------------------------------------------------- */
/* VTVideoEncoderVTable Callbacks                                             */
/* -------------------------------------------------------------------------- */

static OSStatus NinpiaAV1E_BeginSession(NinpiaVTVideoEncoderRef enc,
                                     NinpiaVTEncoderSessionRef session,
                                     CMVideoDimensions dimensions,
                                     CFAllocatorRef allocator) {
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_ref(enc);
    if (!st || !session) return kVTParameterErr;
    if (ninpia_av1e_killswitch_active()) return kVTVideoEncoderNotAvailableNowErr;
    if (dimensions.width < 64 || dimensions.height < 64 ||
        dimensions.width > 4096 || dimensions.height > 2304) {
        return kVTParameterErr;
    }

    pthread_mutex_lock(&st->lock);
    st->session = session;
    st->allocator = allocator ? allocator : kCFAllocatorDefault;
    st->width = (uint32_t)dimensions.width;
    st->height = (uint32_t)dimensions.height;
    st->bit_depth = st->is_10bit_profile ? 10u : 8u;
    if (st->quality <= 0.0f) st->quality = 0.72f;
    if (st->qp == 0u) st->qp = ninpia_quality_to_av1_qp(st->quality);
    if (st->fps == 0u) st->fps = 30u;
    if (st->max_key_interval == 0u) st->max_key_interval = 60u;

    OSStatus err = ninpia_configure_src_pb_attrs(st);
    pthread_mutex_unlock(&st->lock);
    return err;
}

static OSStatus NinpiaAV1E_PrepareToEncodeFrames(NinpiaVTVideoEncoderRef enc) {
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_ref(enc);
    if (!st || !st->session) return kVTInvalidSessionErr;
    pthread_mutex_lock(&st->lock);
    OSStatus err = ninpia_ensure_hw_encoder(st, st->is_10bit_profile ? 10u : 8u);
    if (err == noErr) st->prepared = 1;
    pthread_mutex_unlock(&st->lock);
    return err;
}

static OSStatus NinpiaAV1E_CopySupportedPropertyDictionary(NinpiaVTVideoEncoderRef enc,
                                                        CFDictionaryRef *supportedPropsOut) {
    (void)enc;
    if (!supportedPropsOut) return kVTParameterErr;
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 16,
                                                            &kCFTypeDictionaryKeyCallBacks,
                                                            &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef ro = CFDictionaryCreate(kCFAllocatorDefault,
                                            (const void *[]){ kVTPropertyReadWriteStatusKey },
                                            (const void *[]){ kVTPropertyReadWriteStatus_ReadOnly }, 1,
                                            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef rw = CFDictionaryCreate(kCFAllocatorDefault,
                                            (const void *[]){ kVTPropertyReadWriteStatusKey },
                                            (const void *[]){ kVTPropertyReadWriteStatus_ReadWrite }, 1,
                                            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFDictionarySetValue(dict, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, ro);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_UsingGPURegistryID, ro);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_NumberOfPendingFrames, ro);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_AverageBitRate, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_Quality, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_ExpectedFrameRate, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_MaxKeyFrameInterval, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_RealTime, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_AllowFrameReordering, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_ProfileLevel, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_ColorPrimaries, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_TransferFunction, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_YCbCrMatrix, rw);
    CFDictionarySetValue(dict, kVTCompressionPropertyKey_DataRateLimits, rw);

    CFRelease(ro);
    CFRelease(rw);
    *supportedPropsOut = dict;
    return noErr;
}

static OSStatus NinpiaAV1E_CompleteFrames(NinpiaVTVideoEncoderRef enc,
                                       CMTime completeUntilPresentationTimeStamp) {
    (void)enc;
    (void)completeUntilPresentationTimeStamp;
    /* Synchronous per-frame VCN 4.0.2 encode (zero reorder queue) -> always complete */
    return noErr;
}

static OSStatus NinpiaAV1E_EncodeFrame(NinpiaVTVideoEncoderRef enc,
                                    NinpiaVTEncodeFrameToken frameToken,
                                    CVImageBufferRef imageBuffer,
                                    CMTime presentationTimeStamp,
                                    CMTime duration,
                                    CFDictionaryRef frameProperties,
                                    VTEncodeInfoFlags *infoFlagsOut) {
    NinpiaAV1VTEncStorage *st = ninpia_enc_from_ref(enc);
    if (!st || !st->session || !imageBuffer) return kVTParameterErr;
    if (infoFlagsOut) *infoFlagsOut = 0;

    OSType pf = CVPixelBufferGetPixelFormatType(imageBuffer);
    uint32_t want_bd = 8u;
    if (pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
        pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
        want_bd = 10u;
    } else if (pf != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
               pf != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        g_spi.VTEncoderSessionEmitEncodedFrame(st->session, frameToken, kVTPixelTransferNotSupportedErr, 0, NULL);
        return kVTPixelTransferNotSupportedErr;
    }

    int force_key = 0;
    if (frameProperties) {
        CFTypeRef fk = CFDictionaryGetValue(frameProperties, kVTEncodeFrameOptionKey_ForceKeyFrame);
        if (fk == kCFBooleanTrue) force_key = 1;
    }

    pthread_mutex_lock(&st->lock);

    OSStatus initErr = ninpia_ensure_hw_encoder(st, want_bd);
    if (initErr != noErr) {
        st->encode_errors++;
        NinpiaVTEncoderSessionRef sess = st->session;
        pthread_mutex_unlock(&st->lock);
        g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, initErr, 0, NULL);
        return initErr;
    }

    if (st->enc.frame_idx == 0u ||
        (st->max_key_interval > 0u && (st->enc.frame_idx % st->max_key_interval) == 0u)) {
        force_key = 1;
    }

    uint32_t bs_sz = 0, fb_st = 0;
    int rc = -1;
    IOSurfaceRef surf = CVPixelBufferGetIOSurface(imageBuffer);
    if (surf) {
        rc = ninpia_vcn_av1_enc_encode_surf(&st->vcn, &st->enc, surf,
                                         force_key, NULL, NINPIA_AV1_ENC_WORK_BS_CAP, &bs_sz, &fb_st);
    } else {
        CVReturn lkr = CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
        if (lkr != kCVReturnSuccess) {
            st->encode_errors++;
            NinpiaVTEncoderSessionRef sess = st->session;
            pthread_mutex_unlock(&st->lock);
            g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, kVTVideoEncoderMalfunctionErr, 0, NULL);
            return kVTVideoEncoderMalfunctionErr;
        }
        const uint8_t *yp  = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
        const uint8_t *uvp = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 1);
        size_t ys  = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
        size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1);
        size_t yh  = CVPixelBufferGetHeightOfPlane(imageBuffer, 0);
        size_t uvh = CVPixelBufferGetHeightOfPlane(imageBuffer, 1);
        uint32_t need_uvh = (st->height + 1u) / 2u;
        if (yp && uvp && yh >= st->height && uvh >= need_uvh) {
            rc = ninpia_vcn_av1_enc_encode(&st->vcn, &st->enc, yp, ys, uvp, uvs,
                                        force_key, NULL, NINPIA_AV1_ENC_WORK_BS_CAP, &bs_sz, &fb_st);
        }
        CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
    }

    const uint8_t *bs_ptr = ninpia_vcn_av1_enc_bitstream_ptr(&st->enc);
    if (rc != 0 || bs_sz == 0u || !bs_ptr) {
        st->encode_errors++;
        os_log_error(ninpia_av1e_log(), "[NinpiaAV1-VTEnc] encode failed rc=%d fb_st=0x%x bsz=%u",
                     rc, fb_st, bs_sz);
        NinpiaVTEncoderSessionRef sess = st->session;
        pthread_mutex_unlock(&st->lock);
        g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, kVTVideoEncoderMalfunctionErr, 0, NULL);
        return kVTVideoEncoderMalfunctionErr;
    }

    CMBlockBufferRef bb = NULL;
    OSStatus berr = g_spi.VTEncoderSessionCreateCMBlockBuffer(st->session, (size_t)bs_sz, &bb);
    if (berr != noErr || !bb) {
        st->encode_errors++;
        NinpiaVTEncoderSessionRef sess = st->session;
        pthread_mutex_unlock(&st->lock);
        g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, kVTAllocationFailedErr, 0, NULL);
        return kVTAllocationFailedErr;
    }

    /* Direct copy from VCN work_bo bitstream slice into CMBlockBuffer (eliminates 16 MiB staging copy) */
    OSStatus rerr = CMBlockBufferReplaceDataBytes(bs_ptr, bb, 0, (size_t)bs_sz);
    if (rerr != kCMBlockBufferNoErr) {
        CFRelease(bb);
        st->encode_errors++;
        NinpiaVTEncoderSessionRef sess = st->session;
        pthread_mutex_unlock(&st->lock);
        g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, kVTVideoEncoderMalfunctionErr, 0, NULL);
        return kVTVideoEncoderMalfunctionErr;
    }

    CMSampleTimingInfo timing;
    timing.duration = duration;
    timing.presentationTimeStamp = presentationTimeStamp;
    timing.decodeTimeStamp = presentationTimeStamp; /* I+P zero reorder */
    size_t sampleSize = (size_t)bs_sz;

    CMSampleBufferRef sbuf = NULL;
    OSStatus serr = CMSampleBufferCreateReady(kCFAllocatorDefault,
                                              bb,
                                              st->out_format_desc,
                                              1,
                                              1, &timing,
                                              1, &sampleSize,
                                              &sbuf);
    CFRelease(bb);
    if (serr != noErr || !sbuf) {
        st->encode_errors++;
        NinpiaVTEncoderSessionRef sess = st->session;
        pthread_mutex_unlock(&st->lock);
        g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, serr ? serr : kVTAllocationFailedErr, 0, NULL);
        return serr ? serr : kVTAllocationFailedErr;
    }

    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sbuf, true);
    if (atts && CFArrayGetCount(atts) > 0) {
        CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
        if (d) {
            CFDictionarySetValue(d, kCMSampleAttachmentKey_NotSync,
                                 force_key ? kCFBooleanFalse : kCFBooleanTrue);
            CFDictionarySetValue(d, kCMSampleAttachmentKey_DependsOnOthers,
                                 force_key ? kCFBooleanFalse : kCFBooleanTrue);
        }
    }

    st->frames_encoded++;
    NinpiaVTEncoderSessionRef sess = st->session;
    pthread_mutex_unlock(&st->lock);

    OSStatus emitErr = g_spi.VTEncoderSessionEmitEncodedFrame(sess, frameToken, noErr, 0, sbuf);
    CFRelease(sbuf);
    return emitErr;
}

/* -------------------------------------------------------------------------- */
/* Class Descriptor & Exported Factory                                        */
/* -------------------------------------------------------------------------- */

#pragma pack(push, 4)
static const struct { uint32_t _align_pad; NinpiaCMBaseVTable vt; } kNinpiaAV1EBaseVTableWrap = {
    ._align_pad = 0u,
    .vt = {
        .version              = 1u,
        .derivedStorageSize   = sizeof(NinpiaAV1VTEncStorage),
        .reserved1            = NULL,
        .reserved2            = NULL,
        .Finalize             = NinpiaAV1E_Finalize,
        .CopyDebugDescription = NinpiaAV1E_CopyDebugDescription,
        .CopyProperty         = NinpiaAV1E_CopyProperty,
        .SetProperty          = NinpiaAV1E_SetProperty,
    },
};

static const struct { uint32_t _align_pad; NinpiaVTVideoEncoderVTable vt; } kNinpiaAV1EncoderVTableWrap = {
    ._align_pad = 0u,
    .vt = {
        .version                         = 2u,
        .BeginSession                    = NinpiaAV1E_BeginSession,
        .EncodeFrame                     = NinpiaAV1E_EncodeFrame,
        .CompleteFrames                  = NinpiaAV1E_CompleteFrames,
        .CopySupportedPropertyDictionary = NinpiaAV1E_CopySupportedPropertyDictionary,
        .SetProperties                   = NULL,
        .CopySerializableProperties      = NULL,
        .PrepareToEncodeFrames           = NinpiaAV1E_PrepareToEncodeFrames,
        .BeginPass                       = NULL,
        .EndPass                         = NULL,
    },
};
#pragma pack(pop)

static const NinpiaCMBaseClass kNinpiaAV1EClassDesc = {
    .version    = 0ULL,
    .baseVTable = &kNinpiaAV1EBaseVTableWrap.vt,
    .subVTable  = &kNinpiaAV1EncoderVTableWrap.vt,
};

__attribute__((visibility("default")))
OSStatus NinpiaAV1_VTEncoder_CreateInstance(CMVideoCodecType codecType,
                                         CFAllocatorRef allocator,
                                         NinpiaVTVideoEncoderRef *encoderOut) {
    if (!encoderOut) return kVTParameterErr;
    *encoderOut = NULL;

    if (codecType != kCMVideoCodecType_AV1) return kVTCouldNotFindVideoEncoderErr;
    if (ninpia_av1e_killswitch_active()) return kVTVideoEncoderNotAvailableNowErr;

    pthread_once(&g_spi.once, ninpia_spi_init_once);
    if (!g_spi.ready) return kVTVideoEncoderNotAvailableNowErr;

    NinpiaVTVideoEncoderRef enc = NULL;
    OSStatus err = g_spi.CMDerivedObjectCreate(
        allocator ? allocator : kCFAllocatorDefault,
        &kNinpiaAV1EClassDesc,
        g_spi.VTVideoEncoderGetClassID(),
        &enc);
    if (err != noErr || !enc) {
        return err ? err : kVTAllocationFailedErr;
    }

    NinpiaAV1VTEncStorage *st = ninpia_enc_from_ref(enc);
    if (!st) {
        CFRelease(enc);
        return kVTAllocationFailedErr;
    }
    memset(st, 0, sizeof(*st));
    {
        /* Recursive mutex: VideoToolbox SPIs such as VTEncoderSessionCreateVideoFormatDescription
         * synchronously call back into NinpiaAV1E_CopyProperty on the same thread while st->lock
         * is held inside PrepareToEncodeFrames / EncodeFrame. */
        pthread_mutexattr_t ma;
        pthread_mutexattr_init(&ma);
        pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&st->lock, &ma);
        pthread_mutexattr_destroy(&ma);
    }
    st->lock_init = 1;
    st->quality = 0.72f;
    st->qp = ninpia_quality_to_av1_qp(st->quality);
    st->fps = 30u;
    st->max_key_interval = 60u;
    st->bit_depth = 8u;

    *encoderOut = enc;
    return noErr;
}
