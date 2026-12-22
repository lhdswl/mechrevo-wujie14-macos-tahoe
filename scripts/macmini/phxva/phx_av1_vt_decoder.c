/*
 * phx_av1_vt_decoder.c — Native macOS VideoToolbox VTVideoDecoder plugin for AV1 ('av01')
 * backed by AMD Radeon 780M VCN 4.0.2 hardware (phx_vcn_av1_dec.h).
 *
 * Installed under /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/VideoPlugIns/
 * and symlinked into /Library/Video/Plug-Ins/PhxAV1VideoDecoder.bundle so macOS VideoToolbox
 * natively registers hardware-accelerated 'av01' decode with zero SSV modifications:
 *   - VTIsHardwareDecodeSupported('av01') == YES
 *   - VTCopyAV1DecoderCapabilitiesDictionary() != NULL
 *   - VTDecompressionSessionCreate('av01') selects VCN 4.0.2 HW decode automatically
 *     with UsingHardwareAcceleratedVideoDecoder == YES.
 *
 * Kill-switches (checked at CreateInstance & BeginSession):
 *   - /Library/GPUBundles/phxva-off
 *   - /Users/Shared/gpu/av1-hw-off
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

#include "phx_vcn_av1_dec.h"

/* -------------------------------------------------------------------------- */
/* CoreMedia / VideoToolbox Private Plugin SPI (Verified on Tahoe 25G342)     */
/* -------------------------------------------------------------------------- */

typedef struct OpaqueCMBaseObject    *PhxCMBaseObjectRef;
typedef struct OpaqueVTVideoDecoder  *PhxVTVideoDecoderRef;
typedef struct OpaqueVTDecoderSession *PhxVTDecoderSessionRef;
typedef void                         *PhxVTDecodeFrameToken;
typedef const void                   *PhxCMClassID;

#pragma pack(push, 4)
typedef struct PhxCMBaseVTable {
    uint32_t version;            /* +0x00: 1 */
    size_t   derivedStorageSize; /* +0x04: sizeof(PhxAV1VTStorage) */
    void    *reserved1;          /* +0x0c: NULL */
    void    *reserved2;          /* +0x14: NULL */
    void (*Finalize)(PhxCMBaseObjectRef obj);                                                            /* +0x1c */
    CFStringRef (*CopyDebugDescription)(PhxCMBaseObjectRef obj);                                         /* +0x24 */
    OSStatus (*CopyProperty)(PhxCMBaseObjectRef obj, CFStringRef key, CFAllocatorRef alloc, void *out);  /* +0x2c */
    OSStatus (*SetProperty)(PhxCMBaseObjectRef obj, CFStringRef key, CFTypeRef value);                   /* +0x34 */
} PhxCMBaseVTable;

typedef struct PhxVTVideoDecoderVTable {
    uint32_t version; /* +0x00: 3 */
    OSStatus (*BeginSession)(PhxVTVideoDecoderRef dec,
                             PhxVTDecoderSessionRef session,
                             CMVideoFormatDescriptionRef formatDesc);                                     /* +0x04 */
    OSStatus (*DecodeFrame)(PhxVTVideoDecoderRef dec,
                            PhxVTDecodeFrameToken frameToken,
                            CMSampleBufferRef sampleBuffer,
                            VTDecodeFrameFlags decodeFlags,
                            VTDecodeInfoFlags *infoFlagsOut);                                             /* +0x0c */
    OSStatus (*CopySupportedPropertyDictionary)(PhxVTVideoDecoderRef dec,
                                                CFDictionaryRef *supportedPropsOut);                      /* +0x14 */
    void *SetProperties;                                                                                  /* +0x1c */
    void *CopySerializableProperties;                                                                     /* +0x24 */
    Boolean (*CanAcceptFormatDescription)(PhxVTVideoDecoderRef dec,
                                          CMVideoFormatDescriptionRef newFormatDesc);                     /* +0x2c */
    OSStatus (*FinishDelayedFrames)(PhxVTVideoDecoderRef dec);                                            /* +0x34 */
    void *BeginTileSession;                                                                               /* +0x3c */
    void *DecodeTile;                                                                                     /* +0x44 */
    void *EndTileSession;                                                                                 /* +0x4c */
} PhxVTVideoDecoderVTable;
#pragma pack(pop)

typedef struct PhxCMBaseClass {
    uint64_t                       version;    /* +0x00: 0 */
    const PhxCMBaseVTable         *baseVTable; /* +0x08 */
    const PhxVTVideoDecoderVTable *subVTable;  /* +0x10 */
} PhxCMBaseClass;

_Static_assert(offsetof(PhxCMBaseVTable, derivedStorageSize) == 0x04, "CMBaseVTable derivedStorageSize offset");
_Static_assert(offsetof(PhxCMBaseVTable, Finalize) == 0x1c, "CMBaseVTable Finalize offset");
_Static_assert(offsetof(PhxCMBaseVTable, CopyDebugDescription) == 0x24, "CMBaseVTable CopyDebugDescription offset");
_Static_assert(offsetof(PhxCMBaseVTable, CopyProperty) == 0x2c, "CMBaseVTable CopyProperty offset");
_Static_assert(offsetof(PhxCMBaseVTable, SetProperty) == 0x34, "CMBaseVTable SetProperty offset");

_Static_assert(offsetof(PhxVTVideoDecoderVTable, BeginSession) == 0x04, "VTVideoDecoderVTable BeginSession offset");
_Static_assert(offsetof(PhxVTVideoDecoderVTable, DecodeFrame) == 0x0c, "VTVideoDecoderVTable DecodeFrame offset");
_Static_assert(offsetof(PhxVTVideoDecoderVTable, CopySupportedPropertyDictionary) == 0x14, "VTVideoDecoderVTable CopySupportedPropertyDictionary offset");
_Static_assert(offsetof(PhxVTVideoDecoderVTable, CanAcceptFormatDescription) == 0x2c, "VTVideoDecoderVTable CanAcceptFormatDescription offset");
_Static_assert(offsetof(PhxVTVideoDecoderVTable, FinishDelayedFrames) == 0x34, "VTVideoDecoderVTable FinishDelayedFrames offset");

/* SPI function pointers resolved dynamically from loaded CoreMedia & VideoToolbox */
typedef OSStatus (*fn_CMDerivedObjectCreate)(CFAllocatorRef alloc,
                                             const PhxCMBaseClass *cls,
                                             PhxCMClassID baseClassID,
                                             PhxVTVideoDecoderRef *outObj);
typedef void *(*fn_CMBaseObjectGetDerivedStorage)(PhxCMBaseObjectRef obj);
typedef PhxCMClassID (*fn_VTVideoDecoderGetClassID)(void);
typedef PhxCMBaseObjectRef (*fn_VTVideoDecoderGetCMBaseObject)(PhxVTVideoDecoderRef dec);
typedef OSStatus (*fn_VTDecoderSessionSetPixelBufferAttributes)(PhxVTDecoderSessionRef session,
                                                                CFDictionaryRef pbAttrs);
typedef CVPixelBufferPoolRef (*fn_VTDecoderSessionGetPixelBufferPool)(PhxVTDecoderSessionRef session);
typedef OSStatus (*fn_VTDecoderSessionEmitDecodedFrame)(PhxVTDecoderSessionRef session,
                                                        PhxVTDecodeFrameToken frameToken,
                                                        OSStatus status,
                                                        VTDecodeInfoFlags infoFlags,
                                                        CVImageBufferRef imageBuffer);

static struct {
    pthread_once_t once;
    int            ready;
    uint64_t       gpu_registry_id;
    fn_CMDerivedObjectCreate                  CMDerivedObjectCreate;
    fn_CMBaseObjectGetDerivedStorage          CMBaseObjectGetDerivedStorage;
    fn_VTVideoDecoderGetClassID               VTVideoDecoderGetClassID;
    fn_VTVideoDecoderGetCMBaseObject          VTVideoDecoderGetCMBaseObject;
    fn_VTDecoderSessionSetPixelBufferAttributes VTDecoderSessionSetPixelBufferAttributes;
    fn_VTDecoderSessionGetPixelBufferPool     VTDecoderSessionGetPixelBufferPool;
    fn_VTDecoderSessionEmitDecodedFrame       VTDecoderSessionEmitDecodedFrame;
} g_spi = { .once = PTHREAD_ONCE_INIT };

static os_log_t phx_av1_log(void) {
    static os_log_t l = NULL;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (!l) {
        (void)once;
        l = os_log_create("com.wujie14.phxav1", "vtdecoder");
    }
    return l;
}

static uint64_t phx_query_gpu_registry_id(void) {
    uint64_t reg_id = 0;
    io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    if (!acc) {
        acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    }
    if (acc) {
        (void)IORegistryEntryGetRegistryEntryID(acc, &reg_id);
        IOObjectRelease(acc);
    }
    return reg_id;
}

static void phx_spi_init_once(void) {
    g_spi.CMDerivedObjectCreate =
        (fn_CMDerivedObjectCreate)dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
    g_spi.CMBaseObjectGetDerivedStorage =
        (fn_CMBaseObjectGetDerivedStorage)dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
    g_spi.VTVideoDecoderGetClassID =
        (fn_VTVideoDecoderGetClassID)dlsym(RTLD_DEFAULT, "VTVideoDecoderGetClassID");
    g_spi.VTVideoDecoderGetCMBaseObject =
        (fn_VTVideoDecoderGetCMBaseObject)dlsym(RTLD_DEFAULT, "VTVideoDecoderGetCMBaseObject");
    g_spi.VTDecoderSessionSetPixelBufferAttributes =
        (fn_VTDecoderSessionSetPixelBufferAttributes)dlsym(RTLD_DEFAULT, "VTDecoderSessionSetPixelBufferAttributes");
    g_spi.VTDecoderSessionGetPixelBufferPool =
        (fn_VTDecoderSessionGetPixelBufferPool)dlsym(RTLD_DEFAULT, "VTDecoderSessionGetPixelBufferPool");
    g_spi.VTDecoderSessionEmitDecodedFrame =
        (fn_VTDecoderSessionEmitDecodedFrame)dlsym(RTLD_DEFAULT, "VTDecoderSessionEmitDecodedFrame");

    g_spi.gpu_registry_id = phx_query_gpu_registry_id();

    g_spi.ready = (g_spi.CMDerivedObjectCreate &&
                   g_spi.CMBaseObjectGetDerivedStorage &&
                   g_spi.VTVideoDecoderGetClassID &&
                   g_spi.VTVideoDecoderGetCMBaseObject &&
                   g_spi.VTDecoderSessionSetPixelBufferAttributes &&
                   g_spi.VTDecoderSessionGetPixelBufferPool &&
                   g_spi.VTDecoderSessionEmitDecodedFrame) ? 1 : 0;

    if (!g_spi.ready) {
        os_log_error(phx_av1_log(), "[PhxAV1-VT] SPI init incomplete");
    }
}

static int phx_av1_killswitch_active(void) {
    const char *env = getenv("PHX_AV1_HW_OFF");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) return 1;
    return (access("/Library/GPUBundles/phxva-off", F_OK) == 0 ||
            access("/Library/GPUBundles/phxav1-off", F_OK) == 0 ||
            access("/Users/Shared/gpu/av1-hw-off", F_OK) == 0);
}

/* -------------------------------------------------------------------------- */
/* Per-Instance Decoder Storage                                               */
/* -------------------------------------------------------------------------- */

enum {
    PHX_ONLY_ALL_FRAMES     = 0,
    PHX_ONLY_NON_DROPPABLE  = 1,
    PHX_ONLY_I_FRAMES       = 2,
    PHX_ONLY_KEY_FRAMES     = 3
};

typedef struct PhxAV1VTStorage {
    pthread_mutex_t             lock;
    int                         lock_init;

    PhxVTDecoderSessionRef      session;
    CMVideoFormatDescriptionRef format_desc;

    PhxVcnClient                vcn;
    PhxVcnAv1Session            av1;
    int                         vcn_open;

    uint32_t                    width;
    uint32_t                    height;
    int                         is_10bit;
    int                         is_full_range;

    uint32_t                    pool_width;
    uint32_t                    pool_height;
    int                         pool_10bit;
    int                         pool_full_range;
    int                         pool_configured;

    /* Reusable contiguous scratch buffer for fragmented CMBlockBuffers */
    uint8_t                    *scratch_buf;
    size_t                      scratch_cap;

    /* Properties */
    int                         only_these_frames;
    int                         real_time;
    int                         throttle_bg;
    int32_t                     priority;
    int32_t                     usage;
    uint64_t                    frames_decoded;
    uint64_t                    frames_dropped;
    uint64_t                    decode_errors;
} PhxAV1VTStorage;

static inline PhxAV1VTStorage *phx_storage_from_base(PhxCMBaseObjectRef obj) {
    return (PhxAV1VTStorage *)g_spi.CMBaseObjectGetDerivedStorage(obj);
}

static inline PhxAV1VTStorage *phx_storage_from_dec(PhxVTVideoDecoderRef dec) {
    return phx_storage_from_base(g_spi.VTVideoDecoderGetCMBaseObject(dec));
}

/* -------------------------------------------------------------------------- */
/* Helpers: av1C parsing, pixel buffer attributes, CICP color attachments     */
/* -------------------------------------------------------------------------- */

static CFDataRef phx_get_av1c_data(CMVideoFormatDescriptionRef fmt) {
    if (!fmt) return NULL;
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return NULL;
    CFTypeRef val = CFDictionaryGetValue(atoms, CFSTR("av1C"));
    if (!val || CFGetTypeID(val) != CFDataGetTypeID()) return NULL;
    return (CFDataRef)val;
}

static int phx_format_is_full_range(CMVideoFormatDescriptionRef fmt, const PhxAv1SeqHdr *seq) {
    if (fmt) {
        CFTypeRef fr = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_FullRangeVideo);
        if (fr && CFGetTypeID(fr) == CFBooleanGetTypeID()) {
            return CFBooleanGetValue((CFBooleanRef)fr) ? 1 : 0;
        }
    }
    if (seq && seq->valid) {
        return seq->color_range ? 1 : 0;
    }
    return 0;
}

static int phx_check_supported_av1c(const uint8_t *b, size_t len, int *is_10bit_out) {
    if (!b || len < 4) return 0; /* No av1C or short: defer to OBU_SEQUENCE_HEADER */
    uint8_t marker_ver = b[0];
    if ((marker_ver & 0x80u) == 0u) return 0; /* Non-standard; let OBU parser decide */
    uint8_t seq_profile   = (b[1] >> 5) & 0x07u;
    uint8_t high_bitdepth = (b[2] >> 6) & 0x01u;
    uint8_t twelve_bit    = (b[2] >> 5) & 0x01u;
    uint8_t monochrome    = (b[2] >> 4) & 0x01u;
    uint8_t sub_x         = (b[2] >> 3) & 0x01u;
    uint8_t sub_y         = (b[2] >> 2) & 0x01u;

    /* VCN 4.0.2 HW AV1 supports 8-bit & 10-bit 4:2:0 (Profile 0) and monochrome; reject 4:4:4/4:2:2/12-bit */
    if (twelve_bit) return -1;
    if (seq_profile == 1u) return -1; /* 4:4:4 High profile */
    if (seq_profile == 2u && !monochrome) return -1; /* 4:2:2 / 12-bit Professional profile */
    if (!monochrome && !(sub_x == 1u && sub_y == 1u)) return -1;

    if (is_10bit_out) *is_10bit_out = high_bitdepth ? 1 : 0;
    return 0;
}

static int phx_check_supported_seq(const PhxAv1SeqHdr *seq) {
    if (!seq || !seq->valid) return 0;
    if (seq->bit_depth > 10u) return -1;
    if (seq->seq_profile == 1u) return -1;
    if (!seq->mono_chrome && !(seq->subsampling_x == 1u && seq->subsampling_y == 1u)) return -1;
    if (seq->max_frame_width > 8192u || seq->max_frame_height > 4320u) return -1;
    return 0;
}

static CFArrayRef phx_create_pixel_format_array(int is_10bit, int is_full_range) {
    OSType fmts[4];
    CFIndex count = 0;
    if (is_10bit) {
        if (is_full_range) {
            fmts[count++] = kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        } else {
            fmts[count++] = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        }
    } else {
        if (is_full_range) {
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        } else {
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            fmts[count++] = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        }
    }
    CFMutableArrayRef arr = CFArrayCreateMutable(kCFAllocatorDefault, count, &kCFTypeArrayCallBacks);
    if (!arr) return NULL;
    for (CFIndex i = 0; i < count; i++) {
        SInt32 v = (SInt32)fmts[i];
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
        if (n) {
            CFArrayAppendValue(arr, n);
            CFRelease(n);
        }
    }
    return arr;
}

static OSStatus phx_configure_pixel_buffer_attrs(PhxAV1VTStorage *st,
                                                 uint32_t w, uint32_t h,
                                                 int is_10bit, int is_full_range) {
    if (!st->session) return kVTInvalidSessionErr;
    if (w < 16u) w = 16u;
    if (h < 16u) h = 16u;
    if (st->pool_configured &&
        st->pool_width == w &&
        st->pool_height == h &&
        st->pool_10bit == is_10bit &&
        st->pool_full_range == is_full_range) {
        return noErr;
    }

    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 8, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!attrs) return kVTAllocationFailedErr;

    CFArrayRef pfArr = phx_create_pixel_format_array(is_10bit, is_full_range);
    if (pfArr) {
        CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, pfArr);
        CFRelease(pfArr);
    }

    SInt32 wi = (SInt32)w, hi = (SInt32)h;
    CFNumberRef wn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &wi);
    CFNumberRef hn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &hi);
    if (wn) { CFDictionarySetValue(attrs, kCVPixelBufferWidthKey, wn); CFRelease(wn); }
    if (hn) { CFDictionarySetValue(attrs, kCVPixelBufferHeightKey, hn); CFRelease(hn); }

    /* Align extended right/bottom to 16 px like AppleGVA when needed; IOSurface-backed for zero-copy Metal/CALayer */
    CFDictionaryRef emptyDict = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (emptyDict) {
        CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, emptyDict);
        CFRelease(emptyDict);
    }
    CFDictionarySetValue(attrs, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);

    OSStatus err = g_spi.VTDecoderSessionSetPixelBufferAttributes(st->session, attrs);
    CFRelease(attrs);
    if (err == noErr) {
        st->pool_width      = w;
        st->pool_height     = h;
        st->pool_10bit      = is_10bit;
        st->pool_full_range = is_full_range;
        st->pool_configured = 1;
    }
    return err;
}

static void phx_attach_cicp_if_missing(CVPixelBufferRef pb, const PhxAv1SeqHdr *seq) {
    if (!pb || !seq || !seq->valid || !seq->color_desc_present) return;

    if (!CVBufferHasAttachment(pb, kCVImageBufferColorPrimariesKey)) {
        CFStringRef cp = NULL;
        switch (seq->color_primaries) {
            case 1:  cp = kCVImageBufferColorPrimaries_ITU_R_709_2; break;
            case 6:  cp = kCVImageBufferColorPrimaries_SMPTE_C; break;
            case 9:  cp = kCVImageBufferColorPrimaries_ITU_R_2020; break;
            case 12: cp = kCVImageBufferColorPrimaries_P3_D65; break;
            default: break;
        }
        if (cp) CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, cp, kCVAttachmentMode_ShouldPropagate);
    }
    if (!CVBufferHasAttachment(pb, kCVImageBufferTransferFunctionKey)) {
        CFStringRef tf = NULL;
        switch (seq->transfer_characteristics) {
            case 1:
            case 6:
            case 14:
            case 15: tf = kCVImageBufferTransferFunction_ITU_R_709_2; break;
            case 8:  tf = kCVImageBufferTransferFunction_Linear; break;
            case 13: tf = kCVImageBufferTransferFunction_sRGB; break;
            case 16: tf = kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ; break;
            case 18: tf = kCVImageBufferTransferFunction_ITU_R_2100_HLG; break;
            default: break;
        }
        if (tf) CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, tf, kCVAttachmentMode_ShouldPropagate);
    }
    if (!CVBufferHasAttachment(pb, kCVImageBufferYCbCrMatrixKey)) {
        CFStringRef mc = NULL;
        switch (seq->matrix_coefficients) {
            case 1:  mc = kCVImageBufferYCbCrMatrix_ITU_R_709_2; break;
            case 5:
            case 6:  mc = kCVImageBufferYCbCrMatrix_ITU_R_601_4; break;
            case 9:
            case 10: mc = kCVImageBufferYCbCrMatrix_ITU_R_2020; break;
            default: break;
        }
        if (mc) CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, mc, kCVAttachmentMode_ShouldPropagate);
    }
}

/* Quick OBU scan before CVPixelBuffer allocation so mid-stream OBU_SEQUENCE_HEADER
 * (or streams lacking av1C) configure exact bit depth & dimensions before pool checkout. */
static int phx_peek_tu_seq_hdr(const uint8_t *tu, size_t tu_size, PhxAv1SeqHdr *seq_out) {
    size_t pos = 0;
    int found = 0;
    while (pos < tu_size) {
        uint8_t hb = tu[pos++];
        if (hb & 0x80u) break;
        uint8_t obu_type = (hb >> 3) & 0x0Fu;
        uint8_t has_ext  = (hb >> 2) & 0x01u;
        uint8_t has_size = (hb >> 1) & 0x01u;
        if (has_ext) {
            if (pos >= tu_size) break;
            pos++;
        }
        uint64_t obu_sz = 0;
        if (has_size) {
            size_t leb_n = 0;
            if (phx_av1_read_leb128(tu + pos, tu_size - pos, &obu_sz, &leb_n) != 0) break;
            pos += leb_n;
        } else {
            obu_sz = tu_size - pos;
        }
        if (pos + obu_sz > tu_size) break;
        if (obu_type == 1u) {
            PhxAv1SeqHdr tmp;
            memset(&tmp, 0, sizeof(tmp));
            if (phx_av1_parse_seq_hdr(tu + pos, (size_t)obu_sz, &tmp) == 0) {
                *seq_out = tmp;
                found = 1;
            }
        }
        pos += (size_t)obu_sz;
    }
    return found;
}

/* -------------------------------------------------------------------------- */
/* CMBaseVTable Callbacks                                                     */
/* -------------------------------------------------------------------------- */

static void PhxAV1_Finalize(PhxCMBaseObjectRef obj) {
    PhxAV1VTStorage *st = phx_storage_from_base(obj);
    if (!st) return;

    if (st->lock_init) pthread_mutex_lock(&st->lock);

    if (st->vcn_open) {
        if (st->frames_decoded > 0 || st->decode_errors > 0) {
            os_log(phx_av1_log(),
                   "[PhxAV1-VT] Finalize: %ux%u %d-bit decoded=%llu dropped=%llu errs=%llu",
                   st->width, st->height, st->is_10bit ? 10 : 8,
                   (unsigned long long)st->frames_decoded,
                   (unsigned long long)st->frames_dropped,
                   (unsigned long long)st->decode_errors);
        }
        phx_vcn_av1_destroy(&st->vcn, &st->av1);
        phx_vcn_close(&st->vcn);
        st->vcn_open = 0;
    }
    if (st->format_desc) {
        CFRelease(st->format_desc);
        st->format_desc = NULL;
    }
    if (st->scratch_buf) {
        free(st->scratch_buf);
        st->scratch_buf = NULL;
        st->scratch_cap = 0;
    }
    st->session = NULL;

    if (st->lock_init) {
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_destroy(&st->lock);
        st->lock_init = 0;
    }
}

static CFStringRef PhxAV1_CopyDebugDescription(PhxCMBaseObjectRef obj) {
    PhxAV1VTStorage *st = phx_storage_from_base(obj);
    return CFStringCreateWithFormat(
        kCFAllocatorDefault, NULL,
        CFSTR("<PhxAV1VideoDecoder %p %ux%u %dbit VCN4.0.2>"),
        (const void *)obj,
        st ? st->width : 0u,
        st ? st->height : 0u,
        (st && st->is_10bit) ? 10 : 8);
}

static OSStatus PhxAV1_CopyProperty(PhxCMBaseObjectRef obj,
                                    CFStringRef key,
                                    CFAllocatorRef allocator,
                                    void *valueOut) {
    if (!key || !valueOut) return kVTParameterErr;
    PhxAV1VTStorage *st = phx_storage_from_base(obj);
    if (!st) return kVTInvalidSessionErr;

    CFAllocatorRef alloc = allocator ? allocator : kCFAllocatorDefault;

    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, CFSTR("EnableVideoToolboxQoS"))) {
        *(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_UsingGPURegistryID) ||
        CFEqual(key, CFSTR("MetalRegistryID"))) {
        int64_t rid = (int64_t)g_spi.gpu_registry_id;
        *(CFTypeRef *)valueOut = CFNumberCreate(alloc, kCFNumberSInt64Type, &rid);
        return *(CFTypeRef *)valueOut ? noErr : kVTAllocationFailedErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_OnlyTheseFrames)) {
        CFStringRef s = kVTDecompressionProperty_OnlyTheseFrames_AllFrames;
        if (st->only_these_frames == PHX_ONLY_NON_DROPPABLE) s = kVTDecompressionProperty_OnlyTheseFrames_NonDroppableFrames;
        else if (st->only_these_frames == PHX_ONLY_I_FRAMES) s = kVTDecompressionProperty_OnlyTheseFrames_IFrames;
        else if (st->only_these_frames == PHX_ONLY_KEY_FRAMES) s = kVTDecompressionProperty_OnlyTheseFrames_KeyFrames;
        *(CFTypeRef *)valueOut = CFRetain(s);
        return noErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
        *(CFTypeRef *)valueOut = CFRetain(st->real_time ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, CFSTR("ThrottleForBackground"))) {
        *(CFTypeRef *)valueOut = CFRetain(st->throttle_bg ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, CFSTR("Priority"))) {
        *(CFTypeRef *)valueOut = CFNumberCreate(alloc, kCFNumberSInt32Type, &st->priority);
        return *(CFTypeRef *)valueOut ? noErr : kVTAllocationFailedErr;
    }
    if (CFEqual(key, CFSTR("Usage"))) {
        *(CFTypeRef *)valueOut = CFNumberCreate(alloc, kCFNumberSInt32Type, &st->usage);
        return *(CFTypeRef *)valueOut ? noErr : kVTAllocationFailedErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_SupportedPixelFormatsOrderedByQuality)) {
        *(CFTypeRef *)valueOut = phx_create_pixel_format_array(st->is_10bit, st->is_full_range);
        return *(CFTypeRef *)valueOut ? noErr : kVTAllocationFailedErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_NumberOfFramesBeingDecoded)) {
        SInt32 zero = 0;
        *(CFTypeRef *)valueOut = CFNumberCreate(alloc, kCFNumberSInt32Type, &zero);
        return *(CFTypeRef *)valueOut ? noErr : kVTAllocationFailedErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_ContentHasInterframeDependencies)) {
        *(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static OSStatus PhxAV1_SetProperty(PhxCMBaseObjectRef obj,
                                   CFStringRef key,
                                   CFTypeRef value) {
    if (!key) return kVTParameterErr;
    PhxAV1VTStorage *st = phx_storage_from_base(obj);
    if (!st) return kVTInvalidSessionErr;

    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder) ||
        CFEqual(key, kVTDecompressionPropertyKey_UsingGPURegistryID) ||
        CFEqual(key, CFSTR("EnableVideoToolboxQoS"))) {
        return kVTPropertyReadOnlyErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_OnlyTheseFrames)) {
        if (!value) {
            st->only_these_frames = PHX_ONLY_ALL_FRAMES;
            return noErr;
        }
        if (CFGetTypeID(value) != CFStringGetTypeID()) return kVTParameterErr;
        if (CFEqual(value, kVTDecompressionProperty_OnlyTheseFrames_AllFrames)) st->only_these_frames = PHX_ONLY_ALL_FRAMES;
        else if (CFEqual(value, kVTDecompressionProperty_OnlyTheseFrames_NonDroppableFrames)) st->only_these_frames = PHX_ONLY_NON_DROPPABLE;
        else if (CFEqual(value, kVTDecompressionProperty_OnlyTheseFrames_IFrames)) st->only_these_frames = PHX_ONLY_I_FRAMES;
        else if (CFEqual(value, kVTDecompressionProperty_OnlyTheseFrames_KeyFrames)) st->only_these_frames = PHX_ONLY_KEY_FRAMES;
        else return kVTParameterErr;
        return noErr;
    }
    if (CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
        if (!value) { st->real_time = 0; return noErr; }
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
        st->real_time = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0;
        return noErr;
    }
    if (CFEqual(key, CFSTR("ThrottleForBackground"))) {
        if (!value) { st->throttle_bg = 0; return noErr; }
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
        st->throttle_bg = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0;
        return noErr;
    }
    if (CFEqual(key, CFSTR("Priority"))) {
        if (!value) { st->priority = 0; return noErr; }
        if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
        CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &st->priority);
        return noErr;
    }
    if (CFEqual(key, CFSTR("Usage"))) {
        if (!value) { st->usage = 0; return noErr; }
        if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
        CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &st->usage);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

/* -------------------------------------------------------------------------- */
/* VTVideoDecoderVTable Callbacks                                             */
/* -------------------------------------------------------------------------- */

static OSStatus PhxAV1_BeginSession(PhxVTVideoDecoderRef dec,
                                    PhxVTDecoderSessionRef session,
                                    CMVideoFormatDescriptionRef formatDesc) {
    PhxAV1VTStorage *st = phx_storage_from_dec(dec);
    if (!st || !session || !formatDesc) return kVTParameterErr;
    if (phx_av1_killswitch_active()) return kVTVideoDecoderNotAvailableNowErr;

    pthread_mutex_lock(&st->lock);

    st->session = session;
    if (st->format_desc) CFRelease(st->format_desc);
    st->format_desc = (CMVideoFormatDescriptionRef)CFRetain(formatDesc);

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDesc);
    if (dims.width < 16 || dims.height < 16 || dims.width > 8192 || dims.height > 4320) {
        pthread_mutex_unlock(&st->lock);
        return kVTVideoDecoderUnsupportedDataFormatErr;
    }
    st->width  = (uint32_t)dims.width;
    st->height = (uint32_t)dims.height;
    st->is_10bit = 0;

    CFDataRef av1c = phx_get_av1c_data(formatDesc);
    if (av1c) {
        const uint8_t *b = CFDataGetBytePtr(av1c);
        CFIndex len = CFDataGetLength(av1c);
        if (phx_check_supported_av1c(b, (size_t)len, &st->is_10bit) != 0) {
            os_log_error(phx_av1_log(), "[PhxAV1-VT] Unsupported av1C profile/chroma/bitdepth (len=%ld)", (long)len);
            pthread_mutex_unlock(&st->lock);
            return kVTVideoDecoderUnsupportedDataFormatErr;
        }
        (void)phx_vcn_av1_parse_av1c(&st->av1, b, (size_t)len);
        if (st->av1.seq.valid) {
            if (phx_check_supported_seq(&st->av1.seq) != 0) {
                pthread_mutex_unlock(&st->lock);
                return kVTVideoDecoderUnsupportedDataFormatErr;
            }
            if (st->av1.seq.bit_depth > 8u) st->is_10bit = 1;
        }
    }
    st->is_full_range = phx_format_is_full_range(formatDesc, &st->av1.seq);

    /* Open VCN 4.0.2 hardware client (tries PhxBringup, falls back to NMXAccel sandbox proxy) */
    if (!st->vcn_open) {
        int orc = phx_vcn_open(&st->vcn);
        if (orc != 0 || !(st->vcn.info_flags & PHXN_INFO_VCN)) {
            os_log_error(phx_av1_log(), "[PhxAV1-VT] phx_vcn_open failed rc=%d flags=0x%x",
                         orc, st->vcn.info_flags);
            if (st->vcn.conn) phx_vcn_close(&st->vcn);
            pthread_mutex_unlock(&st->lock);
            return kVTVideoDecoderNotAvailableNowErr;
        }
        st->vcn_open = 1;
    }

    OSStatus err = phx_configure_pixel_buffer_attrs(st, st->width, st->height, st->is_10bit, st->is_full_range);
    if (err != noErr) {
        os_log_error(phx_av1_log(), "[PhxAV1-VT] SetPixelBufferAttributes failed err=%d", (int)err);
        pthread_mutex_unlock(&st->lock);
        return err;
    }

    os_log(phx_av1_log(), "[PhxAV1-VT] BeginSession OK: %ux%u %d-bit %s (proxy=%d build=%u)",
           st->width, st->height, st->is_10bit ? 10 : 8,
           st->is_full_range ? "full" : "video",
           st->vcn.proxy ? 1 : 0, st->vcn.kext_build);

    pthread_mutex_unlock(&st->lock);
    return noErr;
}

static int phx_should_skip_by_only_these_frames(const PhxAV1VTStorage *st, CMSampleBufferRef sbuf) {
    if (st->only_these_frames == PHX_ONLY_ALL_FRAMES) return 0;
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sbuf, false);
    if (!atts || CFArrayGetCount(atts) <= 0) return 0;
    CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
    if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID()) return 0;

    if (st->only_these_frames == PHX_ONLY_NON_DROPPABLE) {
        CFTypeRef dep = CFDictionaryGetValue(d, kCMSampleAttachmentKey_IsDependedOnByOthers);
        if (dep == kCFBooleanFalse) return 1;
    } else if (st->only_these_frames == PHX_ONLY_I_FRAMES || st->only_these_frames == PHX_ONLY_KEY_FRAMES) {
        CFTypeRef notSync = CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync);
        if (notSync == kCFBooleanTrue) return 1;
    }
    return 0;
}

static OSStatus PhxAV1_DecodeFrame(PhxVTVideoDecoderRef dec,
                                   PhxVTDecodeFrameToken frameToken,
                                   CMSampleBufferRef sampleBuffer,
                                   VTDecodeFrameFlags decodeFlags,
                                   VTDecodeInfoFlags *infoFlagsOut) {
    PhxAV1VTStorage *st = phx_storage_from_dec(dec);
    if (!st || !st->session || !sampleBuffer) return kVTParameterErr;
    if (infoFlagsOut) *infoFlagsOut = 0;

    /* Respect OnlyTheseFrames skip hint */
    if (phx_should_skip_by_only_these_frames(st, sampleBuffer)) {
        VTDecodeInfoFlags flags = kVTDecodeInfo_FrameDropped;
        if (infoFlagsOut) *infoFlagsOut = flags;
        st->frames_dropped++;
        g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, noErr, flags, NULL);
        return noErr;
    }

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!bb) {
        VTDecodeInfoFlags flags = kVTDecodeInfo_FrameDropped;
        if (infoFlagsOut) *infoFlagsOut = flags;
        st->frames_dropped++;
        g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, noErr, flags, NULL);
        return noErr;
    }

    size_t total_len = CMBlockBufferGetDataLength(bb);
    if (total_len < 2 || total_len > PHX_AV1_WORK_BS_CAP) {
        VTDecodeInfoFlags flags = kVTDecodeInfo_FrameDropped;
        if (infoFlagsOut) *infoFlagsOut = flags;
        st->frames_dropped++;
        g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, noErr, flags, NULL);
        return noErr;
    }

    pthread_mutex_lock(&st->lock);

    if (!st->vcn_open) {
        pthread_mutex_unlock(&st->lock);
        g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, kVTVideoDecoderNotAvailableNowErr, 0, NULL);
        return kVTVideoDecoderNotAvailableNowErr;
    }

    /* Obtain contiguous pointer (zero-copy fast path when CMBlockBuffer is contiguous) */
    const uint8_t *tu_ptr = NULL;
    size_t len_at_off = 0;
    char *raw_ptr = NULL;
    if (CMBlockBufferIsRangeContiguous(bb, 0, total_len) &&
        CMBlockBufferGetDataPointer(bb, 0, &len_at_off, NULL, &raw_ptr) == kCMBlockBufferNoErr &&
        raw_ptr && len_at_off >= total_len) {
        tu_ptr = (const uint8_t *)raw_ptr;
    } else {
        if (st->scratch_cap < total_len) {
            size_t new_cap = (total_len + 65535u) & ~((size_t)65535u);
            uint8_t *nb = (uint8_t *)realloc(st->scratch_buf, new_cap);
            if (!nb) {
                pthread_mutex_unlock(&st->lock);
                g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, kVTAllocationFailedErr, 0, NULL);
                return kVTAllocationFailedErr;
            }
            st->scratch_buf = nb;
            st->scratch_cap = new_cap;
        }
        OSStatus copy_st = CMBlockBufferCopyDataBytes(bb, 0, total_len, st->scratch_buf);
        if (copy_st != kCMBlockBufferNoErr) {
            pthread_mutex_unlock(&st->lock);
            g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, kVTVideoDecoderBadDataErr, 0, NULL);
            return kVTVideoDecoderBadDataErr;
        }
        tu_ptr = st->scratch_buf;
    }

    /* Handle mid-stream format description or OBU_SEQUENCE_HEADER changes (e.g. 8<->10-bit or resolution change) */
    CMVideoFormatDescriptionRef sfmt = CMSampleBufferGetFormatDescription(sampleBuffer);
    if (sfmt && sfmt != st->format_desc) {
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(sfmt);
        if (d.width >= 16 && d.height >= 16 && d.width <= 8192 && d.height <= 4320) {
            st->width  = (uint32_t)d.width;
            st->height = (uint32_t)d.height;
        }
        CFDataRef av1c = phx_get_av1c_data(sfmt);
        if (av1c) {
            (void)phx_vcn_av1_parse_av1c(&st->av1, CFDataGetBytePtr(av1c), (size_t)CFDataGetLength(av1c));
        }
        if (st->format_desc) CFRelease(st->format_desc);
        st->format_desc = (CMVideoFormatDescriptionRef)CFRetain(sfmt);
    }

    PhxAv1SeqHdr peek_seq;
    if (phx_peek_tu_seq_hdr(tu_ptr, total_len, &peek_seq)) {
        if (phx_check_supported_seq(&peek_seq) != 0) {
            st->decode_errors++;
            pthread_mutex_unlock(&st->lock);
            g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, kVTVideoDecoderUnsupportedDataFormatErr, 0, NULL);
            return kVTVideoDecoderUnsupportedDataFormatErr;
        }
        uint32_t want_w = peek_seq.max_frame_width ? peek_seq.max_frame_width : st->width;
        uint32_t want_h = peek_seq.max_frame_height ? peek_seq.max_frame_height : st->height;
        int want_10 = (peek_seq.bit_depth > 8u) ? 1 : 0;
        int want_fr = phx_format_is_full_range(st->format_desc, &peek_seq);
        if (want_w != st->pool_width || want_h != st->pool_height ||
            want_10 != st->pool_10bit || want_fr != st->pool_full_range) {
            st->width         = want_w;
            st->height        = want_h;
            st->is_10bit      = want_10;
            st->is_full_range = want_fr;
            (void)phx_configure_pixel_buffer_attrs(st, want_w, want_h, want_10, want_fr);
        }
    }

    int do_not_output = (decodeFlags & kVTDecodeFrame_DoNotOutputFrame) ? 1 : 0;
    CVPixelBufferRef pb = NULL;
    IOSurfaceRef surf = NULL;

    if (!do_not_output) {
        CVPixelBufferPoolRef pool = g_spi.VTDecoderSessionGetPixelBufferPool(st->session);
        if (!pool) {
            (void)phx_configure_pixel_buffer_attrs(st, st->width, st->height, st->is_10bit, st->is_full_range);
            pool = g_spi.VTDecoderSessionGetPixelBufferPool(st->session);
        }
        if (pool) {
            CVReturn cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
            if (cvr == kCVReturnSuccess && pb) {
                surf = CVPixelBufferGetIOSurface(pb);
            }
        }
        if (!pb || !surf) {
            if (pb) { CFRelease(pb); pb = NULL; }
            st->decode_errors++;
            os_log_error(phx_av1_log(), "[PhxAV1-VT] PixelBufferPoolCreate failed (%ux%u %d-bit)",
                         st->pool_width, st->pool_height, st->pool_10bit ? 10 : 8);
            pthread_mutex_unlock(&st->lock);
            g_spi.VTDecoderSessionEmitDecodedFrame(st->session, frameToken, kVTAllocationFailedErr, 0, NULL);
            return kVTAllocationFailedErr;
        }
    }

    int produced = 0;
    int rc = phx_vcn_av1_decode_tu(&st->vcn, &st->av1, tu_ptr, (uint32_t)total_len, surf, &produced);

    if (rc == 0 && produced && pb) {
        phx_attach_cicp_if_missing(pb, &st->av1.seq);
        st->frames_decoded++;
    } else if (rc != 0) {
        st->decode_errors++;
        if (st->decode_errors <= 8 || (st->decode_errors % 256) == 0) {
            os_log_error(phx_av1_log(), "[PhxAV1-VT] decode_tu failed rc=%d len=%zu (errs=%llu)",
                         rc, total_len, (unsigned long long)st->decode_errors);
        }
    } else {
        st->frames_dropped++;
    }

    PhxVTDecoderSessionRef sess = st->session;
    pthread_mutex_unlock(&st->lock);

    if (rc != 0) {
        if (pb) CFRelease(pb);
        OSStatus err = (rc == -11) ? kVTVideoDecoderUnsupportedDataFormatErr : kVTVideoDecoderMalfunctionErr;
        g_spi.VTDecoderSessionEmitDecodedFrame(sess, frameToken, err, 0, NULL);
        return err;
    }

    if (do_not_output || !produced || !pb) {
        if (pb) CFRelease(pb);
        VTDecodeInfoFlags flags = kVTDecodeInfo_FrameDropped;
        if (infoFlagsOut) *infoFlagsOut = flags;
        g_spi.VTDecoderSessionEmitDecodedFrame(sess, frameToken, noErr, flags, NULL);
        return noErr;
    }

    g_spi.VTDecoderSessionEmitDecodedFrame(sess, frameToken, noErr, 0, pb);
    CFRelease(pb);
    return noErr;
}

static CFDictionaryRef g_supported_props = NULL;
static pthread_once_t  g_supported_props_once = PTHREAD_ONCE_INIT;

static void phx_add_prop_info(CFMutableDictionaryRef dict, CFStringRef key, CFStringRef rwStatus) {
    CFStringRef k = kVTPropertyReadWriteStatusKey;
    CFTypeRef   v = rwStatus;
    CFDictionaryRef meta = CFDictionaryCreate(
        kCFAllocatorDefault, (const void **)&k, &v, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (meta) {
        CFDictionarySetValue(dict, key, meta);
        CFRelease(meta);
    }
}

static void phx_build_supported_props(void) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 16, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!d) return;
    phx_add_prop_info(d, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, kVTDecompressionPropertyKey_UsingGPURegistryID, kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, CFSTR("MetalRegistryID"), kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, CFSTR("EnableVideoToolboxQoS"), kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, kVTDecompressionPropertyKey_SupportedPixelFormatsOrderedByQuality, kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, kVTDecompressionPropertyKey_NumberOfFramesBeingDecoded, kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, kVTDecompressionPropertyKey_ContentHasInterframeDependencies, kVTPropertyReadWriteStatus_ReadOnly);
    phx_add_prop_info(d, kVTDecompressionPropertyKey_OnlyTheseFrames, kVTPropertyReadWriteStatus_ReadWrite);
    phx_add_prop_info(d, kVTDecompressionPropertyKey_RealTime, kVTPropertyReadWriteStatus_ReadWrite);
    phx_add_prop_info(d, CFSTR("ThrottleForBackground"), kVTPropertyReadWriteStatus_ReadWrite);
    phx_add_prop_info(d, CFSTR("Priority"), kVTPropertyReadWriteStatus_ReadWrite);
    phx_add_prop_info(d, CFSTR("Usage"), kVTPropertyReadWriteStatus_ReadWrite);
    g_supported_props = d;
}

static OSStatus PhxAV1_CopySupportedPropertyDictionary(PhxVTVideoDecoderRef dec,
                                                       CFDictionaryRef *supportedPropsOut) {
    (void)dec;
    if (!supportedPropsOut) return kVTParameterErr;
    pthread_once(&g_supported_props_once, phx_build_supported_props);
    if (!g_supported_props) return kVTAllocationFailedErr;
    *supportedPropsOut = (CFDictionaryRef)CFRetain(g_supported_props);
    return noErr;
}

static Boolean PhxAV1_CanAcceptFormatDescription(PhxVTVideoDecoderRef dec,
                                                 CMVideoFormatDescriptionRef newFormatDesc) {
    PhxAV1VTStorage *st = phx_storage_from_dec(dec);
    if (!st || !newFormatDesc || !st->format_desc) return false;
    if (CMFormatDescriptionGetMediaSubType(newFormatDesc) != kCMVideoCodecType_AV1) return false;

    CMVideoDimensions nd = CMVideoFormatDescriptionGetDimensions(newFormatDesc);
    if (nd.width != (int32_t)st->width || nd.height != (int32_t)st->height) return false;

    CFDataRef oldAv1c = phx_get_av1c_data(st->format_desc);
    CFDataRef newAv1c = phx_get_av1c_data(newFormatDesc);
    if (oldAv1c && newAv1c) {
        CFIndex olen = CFDataGetLength(oldAv1c);
        CFIndex nlen = CFDataGetLength(newAv1c);
        if (olen != nlen) return false;
        if (olen > 0 && memcmp(CFDataGetBytePtr(oldAv1c), CFDataGetBytePtr(newAv1c), (size_t)olen) != 0) {
            return false;
        }
    } else if (oldAv1c != newAv1c) {
        return false;
    }
    return true;
}

static OSStatus PhxAV1_FinishDelayedFrames(PhxVTVideoDecoderRef dec) {
    (void)dec;
    /* All frames are emitted synchronously in DecodeFrame (zero reorder buffer). */
    return noErr;
}

/* -------------------------------------------------------------------------- */
/* Static VTables & Exported Plugin Factory                                   */
/* -------------------------------------------------------------------------- */

#pragma pack(push, 4)
static const struct {
    uint32_t        align_pad; /* places vt at 8n+4 so every function pointer (+0x1c/+0x24/...) is 8-byte aligned */
    PhxCMBaseVTable vt;
} kPhxAV1BaseVTableWrap __attribute__((aligned(8))) = {
    .align_pad = 0u,
    .vt = {
        .version              = 1u,
        .derivedStorageSize   = sizeof(PhxAV1VTStorage),
        .reserved1            = NULL,
        .reserved2            = NULL,
        .Finalize             = PhxAV1_Finalize,
        .CopyDebugDescription = PhxAV1_CopyDebugDescription,
        .CopyProperty         = PhxAV1_CopyProperty,
        .SetProperty          = PhxAV1_SetProperty,
    },
};

static const struct {
    uint32_t                align_pad; /* places vt at 8n+4 so every function pointer (+0x04/+0x0c/...) is 8-byte aligned */
    PhxVTVideoDecoderVTable vt;
} kPhxAV1DecoderVTableWrap __attribute__((aligned(8))) = {
    .align_pad = 0u,
    .vt = {
        .version                         = 3u,
        .BeginSession                    = PhxAV1_BeginSession,
        .DecodeFrame                     = PhxAV1_DecodeFrame,
        .CopySupportedPropertyDictionary = PhxAV1_CopySupportedPropertyDictionary,
        .SetProperties                   = NULL,
        .CopySerializableProperties      = NULL,
        .CanAcceptFormatDescription      = PhxAV1_CanAcceptFormatDescription,
        .FinishDelayedFrames             = PhxAV1_FinishDelayedFrames,
        .BeginTileSession                = NULL,
        .DecodeTile                      = NULL,
        .EndTileSession                  = NULL,
    },
};
#pragma pack(pop)

static const PhxCMBaseClass kPhxAV1ClassDesc = {
    .version    = 0ULL,
    .baseVTable = &kPhxAV1BaseVTableWrap.vt,
    .subVTable  = &kPhxAV1DecoderVTableWrap.vt,
};

__attribute__((visibility("default")))
OSStatus PhxAV1_VTDecoder_CreateInstance(CMVideoCodecType codecType,
                                         CFAllocatorRef allocator,
                                         PhxVTVideoDecoderRef *decoderOut) {
    if (!decoderOut) return kVTParameterErr;
    *decoderOut = NULL;

    if (codecType != kCMVideoCodecType_AV1) return kVTCouldNotFindVideoDecoderErr;
    if (phx_av1_killswitch_active()) return kVTVideoDecoderNotAvailableNowErr;

    pthread_once(&g_spi.once, phx_spi_init_once);
    if (!g_spi.ready) return kVTVideoDecoderNotAvailableNowErr;

    PhxVTVideoDecoderRef dec = NULL;
    OSStatus err = g_spi.CMDerivedObjectCreate(
        allocator ? allocator : kCFAllocatorDefault,
        &kPhxAV1ClassDesc,
        g_spi.VTVideoDecoderGetClassID(),
        &dec);
    if (err != noErr || !dec) {
        return err ? err : kVTAllocationFailedErr;
    }

    PhxAV1VTStorage *st = phx_storage_from_dec(dec);
    if (!st) {
        CFRelease(dec);
        return kVTAllocationFailedErr;
    }
    memset(st, 0, sizeof(*st));
    pthread_mutex_init(&st->lock, NULL);
    st->lock_init = 1;

    *decoderOut = dec;
    return noErr;
}
