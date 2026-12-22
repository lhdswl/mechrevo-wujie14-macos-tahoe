// phx_av1_me_decoder.m — Native macOS MediaExtension (MEVideoDecoder) for AV1 (8-bit & 10-bit)
// backed by AMD Radeon 780M VCN 4.0.2 hardware (phx_vcn_av1_dec.h).

#import <Foundation/Foundation.h>
#import <MediaExtension/MediaExtension.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <os/log.h>
#include <pthread.h>

#include "phx_vcn_av1_dec.h"

extern int EXExtensionMain(int argc, const char **argv);

static os_log_t phx_me_log(void) {
    static os_log_t l = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ l = os_log_create("com.wujie14.phxav1", "decoder"); });
    return l;
}

@interface PhxAV1VideoDecoder : NSObject <MEVideoDecoder>
- (nullable instancetype)initWithFormatDescription:(CMVideoFormatDescriptionRef)formatDescription
                                pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager
                                             error:(NSError *__autoreleasing _Nullable * _Nullable)error;
@end

@implementation PhxAV1VideoDecoder {
    MEVideoDecoderPixelBufferManager *_pbMgr;
    PhxVcnClient     _vcn;
    PhxVcnAv1Session _av1;
    int              _vcnOpen;
    int              _width;
    int              _height;
    int              _is10bit;
    pthread_mutex_t  _lock;
}

- (nullable instancetype)initWithFormatDescription:(CMVideoFormatDescriptionRef)formatDescription
                                pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager
                                             error:(NSError *__autoreleasing _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    pthread_mutex_init(&_lock, NULL);
    _pbMgr = pixelBufferManager;
    memset(&_vcn, 0, sizeof(_vcn));
    memset(&_av1, 0, sizeof(_av1));

    if (access("/Library/GPUBundles/phxva-off", R_OK) == 0) {
        if (error) *error = [NSError errorWithDomain:MediaExtensionErrorDomain code:MEErrorUnsupportedFeature userInfo:nil];
        return nil;
    }

    if (phx_vcn_open(&_vcn) != 0 || !(_vcn.info_flags & PHXN_INFO_VCN)) {
        if (_vcn.conn) phx_vcn_close(&_vcn);
        os_log_error(phx_me_log(), "[PhxAV1-ME] phx_vcn_open failed or VCN not ready");
        if (error) *error = [NSError errorWithDomain:MediaExtensionErrorDomain code:MEErrorUnsupportedFeature userInfo:nil];
        return nil;
    }
    _vcnOpen = 1;

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    _width  = dims.width;
    _height = dims.height;

    NSDictionary *ext = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(formatDescription);
    NSDictionary *atoms = ext[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    NSData *av1c = atoms[@"av1C"];
    if (av1c && av1c.length >= 4) {
        const uint8_t *b = (const uint8_t *)av1c.bytes;
        if (b[2] & 0x40u) _is10bit = 1;
        phx_vcn_av1_parse_av1c(&_av1, b, av1c.length);
        if (_av1.seq.valid && _av1.seq.bit_depth > 8u) _is10bit = 1;
    }

    OSType pf = _is10bit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                         : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    _pbMgr.pixelBufferAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pf),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(_width > 0 ? _width : 1920),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(_height > 0 ? _height : 1080),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };

    os_log(phx_me_log(), "[PhxAV1-ME] Init OK: %dx%d %d-bit (VCN 4.0.2 HW)", _width, _height, _is10bit ? 10 : 8);
    return self;
}

- (void)dealloc {
    pthread_mutex_lock(&_lock);
    if (_vcnOpen) {
        phx_vcn_av1_destroy(&_vcn, &_av1);
        phx_vcn_close(&_vcn);
        _vcnOpen = 0;
    }
    pthread_mutex_unlock(&_lock);
    pthread_mutex_destroy(&_lock);
}

- (BOOL)isReadyForMoreMediaData {
    return YES;
}

- (BOOL)contentHasInterframeDependencies {
    return YES;
}

- (NSArray<NSNumber *> *)supportedPixelFormatsOrderedByQuality {
    return @[
        @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    ];
}

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription {
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    if (dims.width != _width || dims.height != _height) return NO;
    int want10bit = _is10bit;
    NSDictionary *ext = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(formatDescription);
    NSDictionary *atoms = ext[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    NSData *av1c = atoms[@"av1C"];
    if (av1c && av1c.length >= 4) {
        const uint8_t *b = (const uint8_t *)av1c.bytes;
        want10bit = (b[2] & 0x40u) ? 1 : 0;
    }
    return (want10bit == _is10bit);
}

- (void)decodeFrameFromSampleBuffer:(CMSampleBufferRef)sampleBuffer
                            options:(MEDecodeFrameOptions *)options
                  completionHandler:(void (^)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable))completionHandler {
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!bb) {
        completionHandler(NULL, MEDecodeFrameFrameDropped, nil);
        return;
    }
    size_t len = CMBlockBufferGetDataLength(bb);
    if (len == 0 || len > PHX_AV1_WORK_BS_CAP) {
        completionHandler(NULL, MEDecodeFrameFrameDropped, nil);
        return;
    }

    uint8_t *buf = (uint8_t *)malloc(len);
    if (!buf) {
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          [NSError errorWithDomain:MediaExtensionErrorDomain code:MEErrorAllocationFailure userInfo:nil]);
        return;
    }
    OSStatus st = CMBlockBufferCopyDataBytes(bb, 0, len, buf);
    if (st != kCMBlockBufferNoErr) {
        free(buf);
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          [NSError errorWithDomain:MediaExtensionErrorDomain code:MEErrorParsingFailure userInfo:nil]);
        return;
    }

    pthread_mutex_lock(&_lock);
    NSError *pbErr = nil;
    CVPixelBufferRef pb = NULL;
    IOSurfaceRef surf = NULL;
    if (!options.doNotOutputFrame) {
        pb = [_pbMgr createPixelBufferAndReturnError:&pbErr];
        if (pb) surf = CVPixelBufferGetIOSurface(pb);
    }

    int produced = 0;
    int rc = phx_vcn_av1_decode_tu(&_vcn, &_av1, buf, (uint32_t)len, surf, &produced);
    pthread_mutex_unlock(&_lock);
    free(buf);

    if (rc != 0) {
        os_log_error(phx_me_log(), "[PhxAV1-ME] decode_tu failed rc=%d len=%zu", rc, len);
        if (pb) CFRelease(pb);
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          [NSError errorWithDomain:MediaExtensionErrorDomain code:MEErrorInternalFailure userInfo:nil]);
        return;
    }

    if (options.doNotOutputFrame || !produced || !pb) {
        if (pb) CFRelease(pb);
        completionHandler(NULL, MEDecodeFrameFrameDropped, nil);
        return;
    }

    completionHandler(pb, MEDecodeFrameNoStatus, nil);
    CFRelease(pb);
}

@end

@interface PhxAV1VideoDecoderExtension : NSObject <MEVideoDecoderExtension>
@end

@implementation PhxAV1VideoDecoderExtension

- (id<MEVideoDecoder> _Nullable)videoDecoderWithCodecType:(CMVideoCodecType)codecType
                                   videoFormatDescription:(CMVideoFormatDescriptionRef)videoFormatDescription
                               videoDecoderSpecifications:(NSDictionary<NSString *, id> *)videoDecoderSpecifications
                       extensionDecoderPixelBufferManager:(MEVideoDecoderPixelBufferManager *)extensionDecoderPixelBufferManager
                                                    error:(NSError *__autoreleasing _Nullable * _Nullable)error {
    (void)videoDecoderSpecifications;
    if (codecType != kCMVideoCodecType_AV1 && codecType != (CMVideoCodecType)'pAv1') {
        if (error) *error = [NSError errorWithDomain:MediaExtensionErrorDomain code:MEErrorUnsupportedFeature userInfo:nil];
        return nil;
    }
    return [[PhxAV1VideoDecoder alloc] initWithFormatDescription:videoFormatDescription
                                              pixelBufferManager:extensionDecoderPixelBufferManager
                                                           error:error];
}

@end

int main(int argc, const char **argv) {
    return EXExtensionMain(argc, argv);
}
