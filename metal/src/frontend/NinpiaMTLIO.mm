/*
 * NinpiaMTLIO.mm — Clean-room Metal 3 MTLIOFileHandle, MTLIOCommandQueue, and
 * MTLIOCommandBuffer implementation for NinpiaMetal (Milestone 16 / v64).
 *
 * Features:
 *   - POSIX O_RDONLY + thread-safe pread() file handle (raw uncompressed files)
 *   - Serial and Concurrent GCD IO command queues with QoS priority mapping,
 *     enqueueBarrier, and optional maxCommandsInFlight concurrency limiting
 *   - Direct zero-staging pread() into Shared/Managed MTLBuffer.contents,
 *     plus staging + real GPU MTLBlitCommandEncoder uploads for Private
 *     MTLBuffers and all MTLTextures (Shared/Private/Tiled/2D/3D/Array/Mip/BC)
 *   - Custom MTLIOScratchBufferAllocator support (honoring nil-return cancellation)
 *   - Full MTLSharedEvent waitForEvent:value: (zero-poll condvar + cancel wakeup)
 *     and signalEvent:value:, copyStatusToBuffer:offset:, addBarrier, tryCancel,
 *     and addCompletedHandler:
 */
#import "NinpiaMTLInternal.h"
#include "ninpia_metal/ninpia_io_policy.h"

#include <compression.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static bool ninpia_io_map_compression_algo(MTLIOCompressionMethod method, compression_algorithm *outAlgo)
{
    if (!outAlgo) return false;
    switch (method) {
    case MTLIOCompressionMethodZlib:
        *outAlgo = COMPRESSION_ZLIB;
        return true;
    case MTLIOCompressionMethodLZFSE:
        *outAlgo = COMPRESSION_LZFSE;
        return true;
    case MTLIOCompressionMethodLZ4:
        *outAlgo = COMPRESSION_LZ4_RAW;
        return true;
    case MTLIOCompressionMethodLZBitmap:
        *outAlgo = COMPRESSION_LZBITMAP;
        return true;
    default:
        return false;
    }
}

static NSError *ninpia_io_make_error(MTLIOError code, NSString *msg)
{
    NSDictionary *info = @{NSLocalizedDescriptionKey : msg ?: @"Metal IO error"};
    return [NSError errorWithDomain:MTLIOErrorDomain code:code userInfo:info];
}

static inline bool ninpia_io_pixel_format_is_bc(MTLPixelFormat fmt)
{
    switch (fmt) {
    case MTLPixelFormatBC1_RGBA:
    case MTLPixelFormatBC1_RGBA_sRGB:
    case MTLPixelFormatBC2_RGBA:
    case MTLPixelFormatBC2_RGBA_sRGB:
    case MTLPixelFormatBC3_RGBA:
    case MTLPixelFormatBC3_RGBA_sRGB:
    case MTLPixelFormatBC4_RUnorm:
    case MTLPixelFormatBC4_RSnorm:
    case MTLPixelFormatBC5_RGUnorm:
    case MTLPixelFormatBC5_RGSnorm:
    case MTLPixelFormatBC6H_RGBFloat:
    case MTLPixelFormatBC6H_RGBUfloat:
    case MTLPixelFormatBC7_RGBAUnorm:
    case MTLPixelFormatBC7_RGBAUnorm_sRGB:
        return true;
    default:
        return false;
    }
}

/* ==========================================================================
 * NinpiaMTLIOFileHandle
 * ========================================================================== */
@implementation NinpiaMTLIOFileHandle

- (instancetype)initWithURL:(NSURL *)url
                      error:(NSError *__autoreleasing *)error
{
    self = [super init];
    if (!self) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"failed to allocate NinpiaMTLIOFileHandle");
        return nil;
    }
    _fd = -1;
    _fileSize = 0ull;

    if (!url || ![url isFileURL] || !url.path || url.path.length == 0u) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorURLInvalid, @"URL must be a valid local file URL");
        return nil;
    }

    const char *fsPath = [url fileSystemRepresentation];
    if (!fsPath || fsPath[0] == '\0') {
        if (error) *error = ninpia_io_make_error(MTLIOErrorURLInvalid, @"invalid file system path");
        return nil;
    }

    int fd = open(fsPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (error) {
            NSString *msg = [NSString stringWithFormat:@"failed to open '%@': %s", url.path, strerror(errno)];
            *error = ninpia_io_make_error(MTLIOErrorURLInvalid, msg);
        }
        return nil;
    }

    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        const int savedErr = errno;
        close(fd);
        if (error) {
            NSString *msg = [NSString stringWithFormat:@"path '%@' is not a readable regular file (errno=%d)",
                                                       url.path, savedErr];
            *error = ninpia_io_make_error(MTLIOErrorURLInvalid, msg);
        }
        return nil;
    }

    _fd = fd;
    _fileSize = static_cast<uint64_t>(st.st_size);
    _rawFileSize = _fileSize;
    _compressed = false;
    _compressionAlgo = 0;
    _chunkSize = 0ull;
    _numChunks = 0ull;
    _chunks = nullptr;
    _url = [url copy];
    if (error) *error = nil;
    return self;
}

- (BOOL)ninpiaPreadExact:(void *)dst
                 size:(size_t)size
               offset:(uint64_t)offset
                error:(NSError *__autoreleasing *)outError
{
    if (size == 0u) return YES;
    if (!dst || _fd < 0) {
        if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"invalid destination or closed IO file handle");
        return NO;
    }
    uint64_t endOff = 0u;
    if (ninpia_io_add_overflow_u64(offset, static_cast<uint64_t>(size), &endOff) || endOff > _rawFileSize) {
        if (outError) {
            *outError = ninpia_io_make_error(
                MTLIOErrorInternal,
                [NSString stringWithFormat:@"IO raw read [%llu..%llu) exceeds file size %llu",
                                           static_cast<unsigned long long>(offset),
                                           static_cast<unsigned long long>(endOff),
                                           static_cast<unsigned long long>(_rawFileSize)]);
        }
        return NO;
    }
    uint8_t *ptr = static_cast<uint8_t *>(dst);
    size_t remaining = size;
    uint64_t curOff = offset;
    while (remaining > 0u) {
        const ssize_t n = pread(_fd, ptr, remaining, static_cast<off_t>(curOff));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (outError) {
                *outError = ninpia_io_make_error(
                    MTLIOErrorInternal,
                    [NSString stringWithFormat:@"pread failed at offset %llu: %s",
                                               static_cast<unsigned long long>(curOff),
                                               strerror(errno)]);
            }
            return NO;
        }
        if (n == 0) {
            if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"unexpected EOF during pread");
            return NO;
        }
        ptr += static_cast<size_t>(n);
        curOff += static_cast<uint64_t>(n);
        remaining -= static_cast<size_t>(n);
    }
    return YES;
}

- (BOOL)ninpiaDecodeChunkIndex:(uint64_t)chunkIdx
                    intoBuf:(uint8_t *)dstBuf
                    bufSize:(size_t)bufSize
                 outDecoded:(size_t *)outDecoded
                      error:(NSError *__autoreleasing *)outError
{
    if (!dstBuf || !outDecoded || !_chunks || chunkIdx >= _numChunks || bufSize < _chunkSize) {
        if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"invalid compressed chunk request");
        return NO;
    }
    const NinpiaMtlioCompChunk &ch = static_cast<const NinpiaMtlioCompChunk *>(_chunks)[chunkIdx];
    if (ch.stored_size == 0u) {
        *outDecoded = 0u;
        return YES;
    }
    if (ch.is_compressed == 0u) {
        if (ch.stored_size > bufSize) {
            if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"raw chunk exceeds chunk_size");
            return NO;
        }
        if (![self ninpiaPreadExact:dstBuf size:static_cast<size_t>(ch.stored_size) offset:ch.file_offset error:outError]) {
            return NO;
        }
        *outDecoded = static_cast<size_t>(ch.stored_size);
        return YES;
    }
    std::vector<uint8_t> compBuf(static_cast<size_t>(ch.stored_size));
    if (![self ninpiaPreadExact:compBuf.data() size:compBuf.size() offset:ch.file_offset error:outError]) {
        return NO;
    }
    const size_t dec = compression_decode_buffer(
        dstBuf, static_cast<size_t>(_chunkSize),
        compBuf.data(), compBuf.size(),
        nullptr,
        static_cast<compression_algorithm>(_compressionAlgo));
    if (dec == 0u || dec > _chunkSize) {
        if (outError) {
            *outError = ninpia_io_make_error(
                MTLIOErrorInternal,
                [NSString stringWithFormat:@"failed to decompress chunk %llu (stored=%llu)",
                                           static_cast<unsigned long long>(chunkIdx),
                                           static_cast<unsigned long long>(ch.stored_size)]);
        }
        return NO;
    }
    *outDecoded = dec;
    return YES;
}

- (instancetype)initWithURL:(NSURL *)url
          compressionMethod:(MTLIOCompressionMethod)compressionMethod
                      error:(NSError *__autoreleasing *)error
{
    compression_algorithm algo = COMPRESSION_ZLIB;
    if (!ninpia_io_map_compression_algo(compressionMethod, &algo)) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"unsupported MTLIOCompressionMethod");
        return nil;
    }
    self = [self initWithURL:url error:error];
    if (!self) return nil;

    uint8_t hdrBytes[NINPIA_MTLIO_COMP_HEADER_BYTES];
    if (_rawFileSize < NINPIA_MTLIO_COMP_HEADER_BYTES ||
        ![self ninpiaPreadExact:hdrBytes size:sizeof(hdrBytes) offset:0ull error:error]) {
        if (error && !*error) {
            *error = ninpia_io_make_error(MTLIOErrorInternal, @"compressed MTLIO file header truncated");
        }
        return nil;
    }
    const NinpiaMtlioCompHeader hdr = ninpia_io_parse_comp_header(hdrBytes, sizeof(hdrBytes), _rawFileSize);
    if (!hdr.valid) {
        if (error) {
            *error = ninpia_io_make_error(MTLIOErrorInternal, @"invalid compressed MTLIO container header");
        }
        return nil;
    }

    _compressed = true;
    _compressionAlgo = static_cast<int>(algo);
    _chunkSize = hdr.chunk_size;
    _numChunks = hdr.num_chunks;

    if (hdr.num_chunks == 0u) {
        _fileSize = 0ull;
        if (error) *error = nil;
        return self;
    }

    const size_t rawTblBytes = static_cast<size_t>(hdr.num_chunks * NINPIA_MTLIO_COMP_ENTRY_BYTES);
    std::vector<uint8_t> rawTbl(rawTblBytes);
    if (![self ninpiaPreadExact:rawTbl.data() size:rawTblBytes offset:NINPIA_MTLIO_COMP_HEADER_BYTES error:error]) {
        return nil;
    }

    NinpiaMtlioCompChunk *chunks = static_cast<NinpiaMtlioCompChunk *>(
        calloc(static_cast<size_t>(hdr.num_chunks), sizeof(NinpiaMtlioCompChunk)));
    if (!chunks) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"out of memory allocating compressed chunk table");
        return nil;
    }
    for (uint64_t i = 0u; i < hdr.num_chunks; ++i) {
        const uint8_t *p = rawTbl.data() + static_cast<size_t>(i * NINPIA_MTLIO_COMP_ENTRY_BYTES);
        chunks[i].is_compressed = ninpia_io_rd_u64_le(p + 0u);
        chunks[i].file_offset   = ninpia_io_rd_u64_le(p + 8u);
        chunks[i].stored_size   = ninpia_io_rd_u64_le(p + 16u);
        if (!ninpia_io_validate_comp_chunk(&chunks[i], hdr.table_end, _rawFileSize, hdr.chunk_size)) {
            free(chunks);
            if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"corrupt compressed MTLIO chunk entry");
            return nil;
        }
    }
    _chunks = chunks;

    /* Determine exact uncompressed length by probing only the final chunk. */
    size_t lastDecoded = 0u;
    std::vector<uint8_t> probeBuf(static_cast<size_t>(_chunkSize));
    if (![self ninpiaDecodeChunkIndex:(hdr.num_chunks - 1u)
                           intoBuf:probeBuf.data()
                           bufSize:probeBuf.size()
                        outDecoded:&lastDecoded
                             error:error]) {
        return nil;
    }
    uint64_t leadBytes = 0u, totalUncomp = 0u;
    if (ninpia_io_mul_overflow_u64(hdr.num_chunks - 1u, hdr.chunk_size, &leadBytes) ||
        ninpia_io_add_overflow_u64(leadBytes, static_cast<uint64_t>(lastDecoded), &totalUncomp)) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"compressed MTLIO uncompressed size overflow");
        return nil;
    }
    _fileSize = totalUncomp;
    if (error) *error = nil;
    return self;
}

- (void)dealloc
{
    if (_chunks) {
        free(_chunks);
        _chunks = nullptr;
    }
    if (_fd >= 0) {
        close(_fd);
        _fd = -1;
    }
}

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    NSString *copy = [label copy];
    @synchronized(self) {
        _label = copy;
    }
}

- (BOOL)ninpiaReadBytes:(void *)dst
                size:(size_t)size
              offset:(uint64_t)offset
               error:(NSError *__autoreleasing *)outError
{
    if (size == 0u) {
        return YES;
    }
    if (!dst || _fd < 0) {
        if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"invalid destination or closed IO file handle");
        return NO;
    }
    uint64_t endOff = 0u;
    if (ninpia_io_add_overflow_u64(offset, static_cast<uint64_t>(size), &endOff) || endOff > _fileSize) {
        if (outError) {
            *outError = ninpia_io_make_error(
                MTLIOErrorInternal,
                [NSString stringWithFormat:@"IO read [%llu..%llu) exceeds file size %llu",
                                           static_cast<unsigned long long>(offset),
                                           static_cast<unsigned long long>(endOff),
                                           static_cast<unsigned long long>(_fileSize)]);
        }
        return NO;
    }

    if (!_compressed) {
        return [self ninpiaPreadExact:dst size:size offset:offset error:outError];
    }

    if (_chunkSize == 0u || _numChunks == 0u || !_chunks) {
        if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"compressed IO handle has no chunk table");
        return NO;
    }

    const uint64_t firstChunk = offset / _chunkSize;
    const uint64_t lastChunk  = (endOff - 1u) / _chunkSize;
    if (lastChunk >= _numChunks) {
        if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"compressed chunk index out of range");
        return NO;
    }

    std::vector<uint8_t> decBuf(static_cast<size_t>(_chunkSize));
    uint8_t *dstBytes = static_cast<uint8_t *>(dst);
    for (uint64_t c = firstChunk; c <= lastChunk; ++c) {
        size_t decLen = 0u;
        if (![self ninpiaDecodeChunkIndex:c
                               intoBuf:decBuf.data()
                               bufSize:decBuf.size()
                            outDecoded:&decLen
                                 error:outError]) {
            return NO;
        }
        const NinpiaMtlioChunkSlice sl = ninpia_io_comp_chunk_slice(
            c, _chunkSize, static_cast<uint64_t>(decLen), offset, static_cast<uint64_t>(size));
        if (!sl.valid || sl.src_off + sl.copy_len > decLen || sl.dst_off + sl.copy_len > size) {
            if (outError) *outError = ninpia_io_make_error(MTLIOErrorInternal, @"compressed chunk slice mismatch");
            return NO;
        }
        memcpy(dstBytes + static_cast<size_t>(sl.dst_off),
               decBuf.data() + static_cast<size_t>(sl.src_off),
               static_cast<size_t>(sl.copy_len));
    }
    return YES;
}

@end

/* ==========================================================================
 * NinpiaMTLIOCommand (internal encoded operation record)
 * ========================================================================== */
enum class NinpiaMTLIOOpKind : uint8_t {
    LoadBytes = 0,
    LoadBuffer = 1,
    LoadTexture = 2,
    CopyStatus = 3,
    WaitEvent = 4,
    SignalEvent = 5,
    Barrier = 6,
};

@interface NinpiaMTLIOCommand : NSObject {
  @public
    NinpiaMTLIOOpKind _kind;
    void *_dstPointer;
    id<MTLBuffer> _dstBuffer;
    id<MTLTexture> _dstTexture;
    NinpiaMTLIOFileHandle *_srcHandle;
    id<MTLSharedEvent> _event;
    NSUInteger _dstOffset;
    NSUInteger _size;
    NSUInteger _srcOffset;
    NSUInteger _slice;
    NSUInteger _level;
    NSUInteger _srcBytesPerRow;
    NSUInteger _srcBytesPerImage;
    MTLSize _texSize;
    MTLOrigin _texOrigin;
    uint64_t _eventValue;
}
@end

@implementation NinpiaMTLIOCommand
@end

/* ==========================================================================
 * NinpiaMTLIOCommandQueue
 * ========================================================================== */
@implementation NinpiaMTLIOCommandQueue

- (instancetype)initWithDevice:(NinpiaMTLDevice *)device
                    descriptor:(MTLIOCommandQueueDescriptor *)descriptor
                         error:(NSError *__autoreleasing *)error
{
    self = [super init];
    if (!self) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"failed to allocate NinpiaMTLIOCommandQueue");
        return nil;
    }
    if (!device || !descriptor) {
        if (error) *error = ninpia_io_make_error(MTLIOErrorInternal, @"descriptor must not be nil");
        return nil;
    }

    _device = device;
    _type = descriptor.type;
    _priority = descriptor.priority;
    _maxCommandBufferCount = descriptor.maxCommandBufferCount ? descriptor.maxCommandBufferCount : 64u;
    _maxCommandsInFlight = descriptor.maxCommandsInFlight;
    _scratchAllocator = descriptor.scratchBufferAllocator;

    dispatch_qos_class_t qos = QOS_CLASS_USER_INITIATED;
    if (_priority == MTLIOPriorityHigh) qos = QOS_CLASS_USER_INTERACTIVE;
    else if (_priority == MTLIOPriorityLow) qos = QOS_CLASS_UTILITY;

    dispatch_queue_attr_t baseAttr = (_type == MTLIOCommandQueueTypeConcurrent)
                                         ? DISPATCH_QUEUE_CONCURRENT
                                         : DISPATCH_QUEUE_SERIAL;
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(baseAttr, qos, 0);
    _ioQueue = dispatch_queue_create("com.ninpia.metal.mtlio", attr);
    if (_maxCommandsInFlight > 0u) {
        _inFlightSem = dispatch_semaphore_create(static_cast<intptr_t>(_maxCommandsInFlight));
    }

    if (error) *error = nil;
    return self;
}

- (NSString *)label
{
    @synchronized(self) {
        return _label;
    }
}

- (void)setLabel:(NSString *)label
{
    NSString *copy = [label copy];
    @synchronized(self) {
        _label = copy;
    }
}

- (NinpiaMTLCommandQueue *)ninpiaEnsureGpuBlitQueue
{
    @synchronized(self) {
        if (!_gpuBlitQueue && _device) {
            _gpuBlitQueue = [[NinpiaMTLCommandQueue alloc] initWithDevice:_device];
            _gpuBlitQueue.label = @"NinpiaMTLIO.InternalBlitQueue";
        }
        return _gpuBlitQueue;
    }
}

- (void)enqueueBarrier
{
    if (!_ioQueue) return;
    if (_type == MTLIOCommandQueueTypeConcurrent) {
        dispatch_barrier_async(_ioQueue, ^{});
    }
}

- (id<MTLIOCommandBuffer>)commandBuffer
{
    return [[NinpiaMTLIOCommandBuffer alloc] initWithQueue:self retainedReferences:YES];
}

- (id<MTLIOCommandBuffer>)commandBufferWithUnretainedReferences
{
    return [[NinpiaMTLIOCommandBuffer alloc] initWithQueue:self retainedReferences:NO];
}

@end

/* ==========================================================================
 * NinpiaMTLIOCommandBuffer
 * ========================================================================== */
@implementation NinpiaMTLIOCommandBuffer

- (instancetype)initWithQueue:(NinpiaMTLIOCommandQueue *)queue
           retainedReferences:(BOOL)retained
{
    self = [super init];
    if (!self) return nil;
    if (pthread_mutex_init(&_stateLock, nullptr) != 0) return nil;
    if (pthread_cond_init(&_doneCond, nullptr) != 0) {
        pthread_mutex_destroy(&_stateLock);
        return nil;
    }
    _syncInit = true;
    _queue = queue;
    _device = queue ? queue->_device : nil;
    _retainedReferences = retained;
    _commands = [NSMutableArray array];
    _statusBuffers = [NSMutableArray array];
    _completedHandlers = nil;
    _status = MTLIOStatusPending;
    _error = nil;
    _committed = NO;
    _cancelRequested = false;
    _done = false;
    return self;
}

- (void)dealloc
{
    if (_syncInit) {
        pthread_cond_destroy(&_doneCond);
        pthread_mutex_destroy(&_stateLock);
        _syncInit = false;
    }
}

- (NSString *)label
{
    pthread_mutex_lock(&_stateLock);
    NSString *lbl = _label;
    pthread_mutex_unlock(&_stateLock);
    return lbl;
}

- (void)setLabel:(NSString *)label
{
    NSString *copy = [label copy];
    pthread_mutex_lock(&_stateLock);
    _label = copy;
    pthread_mutex_unlock(&_stateLock);
}

- (MTLIOStatus)status
{
    pthread_mutex_lock(&_stateLock);
    const MTLIOStatus st = _status;
    pthread_mutex_unlock(&_stateLock);
    return st;
}

- (NSError *)error
{
    pthread_mutex_lock(&_stateLock);
    NSError *err = _error;
    pthread_mutex_unlock(&_stateLock);
    return err;
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)enqueue {}

- (void)addCompletedHandler:(MTLIOCommandBufferHandler)block
{
    if (!block) return;
    MTLIOCommandBufferHandler cb = [block copy];
    bool alreadyDone = false;
    pthread_mutex_lock(&_stateLock);
    if (_done) {
        alreadyDone = true;
    } else {
        if (!_completedHandlers) _completedHandlers = [NSMutableArray array];
        [_completedHandlers addObject:cb];
    }
    pthread_mutex_unlock(&_stateLock);
    if (alreadyDone) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb(self);
        });
    }
}

- (void)ninpiaAppendCmd:(NinpiaMTLIOCommand *)cmd
{
    pthread_mutex_lock(&_stateLock);
    if (!_committed && cmd) {
        [_commands addObject:cmd];
    }
    pthread_mutex_unlock(&_stateLock);
}

- (void)loadBytes:(void *)pointer
             size:(NSUInteger)size
     sourceHandle:(id<MTLIOFileHandle>)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset
{
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::LoadBytes;
    cmd->_dstPointer = pointer;
    cmd->_size = size;
    cmd->_srcHandle = [sourceHandle isKindOfClass:[NinpiaMTLIOFileHandle class]]
                          ? static_cast<NinpiaMTLIOFileHandle *>(sourceHandle)
                          : nil;
    cmd->_srcOffset = sourceHandleOffset;
    [self ninpiaAppendCmd:cmd];
}

- (void)loadBuffer:(id<MTLBuffer>)buffer
            offset:(NSUInteger)offset
              size:(NSUInteger)size
      sourceHandle:(id<MTLIOFileHandle>)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset
{
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::LoadBuffer;
    cmd->_dstBuffer = buffer;
    cmd->_dstOffset = offset;
    cmd->_size = size;
    cmd->_srcHandle = [sourceHandle isKindOfClass:[NinpiaMTLIOFileHandle class]]
                          ? static_cast<NinpiaMTLIOFileHandle *>(sourceHandle)
                          : nil;
    cmd->_srcOffset = sourceHandleOffset;
    [self ninpiaAppendCmd:cmd];
}

- (void)loadTexture:(id<MTLTexture>)texture
              slice:(NSUInteger)slice
              level:(NSUInteger)level
               size:(MTLSize)size
  sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
  destinationOrigin:(MTLOrigin)destinationOrigin
       sourceHandle:(id<MTLIOFileHandle>)sourceHandle
 sourceHandleOffset:(NSUInteger)sourceHandleOffset
{
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::LoadTexture;
    cmd->_dstTexture = texture;
    cmd->_slice = slice;
    cmd->_level = level;
    cmd->_texSize = size;
    cmd->_srcBytesPerRow = sourceBytesPerRow;
    cmd->_srcBytesPerImage = sourceBytesPerImage;
    cmd->_texOrigin = destinationOrigin;
    cmd->_srcHandle = [sourceHandle isKindOfClass:[NinpiaMTLIOFileHandle class]]
                          ? static_cast<NinpiaMTLIOFileHandle *>(sourceHandle)
                          : nil;
    cmd->_srcOffset = sourceHandleOffset;
    [self ninpiaAppendCmd:cmd];
}

- (void)copyStatusToBuffer:(id<MTLBuffer>)buffer
                    offset:(NSUInteger)offset
{
    if (!buffer) return;
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::CopyStatus;
    cmd->_dstBuffer = buffer;
    cmd->_dstOffset = offset;
    pthread_mutex_lock(&_stateLock);
    if (!_committed) {
        [_statusBuffers addObject:cmd];
    }
    pthread_mutex_unlock(&_stateLock);
}

- (void)waitForEvent:(id<MTLSharedEvent>)event value:(uint64_t)value
{
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::WaitEvent;
    cmd->_event = event;
    cmd->_eventValue = value;
    [self ninpiaAppendCmd:cmd];
}

- (void)signalEvent:(id<MTLSharedEvent>)event value:(uint64_t)value
{
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::SignalEvent;
    cmd->_event = event;
    cmd->_eventValue = value;
    [self ninpiaAppendCmd:cmd];
}

- (void)addBarrier
{
    NinpiaMTLIOCommand *cmd = [[NinpiaMTLIOCommand alloc] init];
    cmd->_kind = NinpiaMTLIOOpKind::Barrier;
    [self ninpiaAppendCmd:cmd];
}

- (void)tryCancel
{
    pthread_mutex_lock(&_stateLock);
    _cancelRequested = true;
    pthread_cond_broadcast(&_doneCond);
    pthread_mutex_unlock(&_stateLock);
}

- (BOOL)ninpiaIsCancelled
{
    pthread_mutex_lock(&_stateLock);
    const bool c = _cancelRequested;
    pthread_mutex_unlock(&_stateLock);
    return c ? YES : NO;
}

- (id<MTLBuffer>)ninpiaAcquireScratchBuffer:(NSUInteger)minSize
                             scratchHolder:(id<MTLIOScratchBuffer> __autoreleasing *)outHolder
                                 cancelled:(bool *)outCancelled
{
    if (outHolder) *outHolder = nil;
    if (outCancelled) *outCancelled = false;
    if (minSize == 0u) return nil;

    id<MTLIOScratchBufferAllocator> alloc = _queue ? _queue->_scratchAllocator : nil;
    if (alloc) {
        id<MTLIOScratchBuffer> sb = [alloc newScratchBufferWithMinimumSize:minSize];
        if (!sb || !sb.buffer || sb.buffer.length < minSize) {
            /* Per Metal spec: returning nil from scratchBufferAllocator cancels the IO CB. */
            if (outCancelled) *outCancelled = true;
            return nil;
        }
        if (outHolder) *outHolder = sb;
        return sb.buffer;
    }
    return [_device newBufferWithLength:minSize options:MTLResourceStorageModeShared];
}

- (void)ninpiaWriteStatusBuffers:(NSArray<NinpiaMTLIOCommand *> *)statusCmds
                       status:(MTLIOStatus)finalStatus
{
    if (!statusCmds || statusCmds.count == 0u) return;
    const uint64_t val64 = static_cast<uint64_t>(finalStatus);
    const uint32_t val32 = static_cast<uint32_t>(finalStatus);
    for (NinpiaMTLIOCommand *sc in statusCmds) {
        id<MTLBuffer> dst = sc->_dstBuffer;
        if (!dst) continue;
        const uint32_t w = ninpia_io_status_write_bytes(sc->_dstOffset, dst.length);
        if (w == 0u) continue;
        void *mapped = dst.contents;
        if (mapped) {
            if (w == 8u) {
                memcpy(static_cast<uint8_t *>(mapped) + sc->_dstOffset, &val64, 8u);
            } else {
                memcpy(static_cast<uint8_t *>(mapped) + sc->_dstOffset, &val32, 4u);
            }
        } else {
            /* Private destination buffer: upload via internal GPU blit queue. */
            id<MTLBuffer> stg = [_device newBufferWithLength:w options:MTLResourceStorageModeShared];
            if (!stg || !stg.contents) continue;
            if (w == 8u) memcpy(stg.contents, &val64, 8u);
            else memcpy(stg.contents, &val32, 4u);
            NinpiaMTLCommandQueue *bq = [_queue ninpiaEnsureGpuBlitQueue];
            id<MTLCommandBuffer> blitCb = [bq commandBuffer];
            id<MTLBlitCommandEncoder> blit = [blitCb blitCommandEncoder];
            [blit copyFromBuffer:stg sourceOffset:0u toBuffer:dst destinationOffset:sc->_dstOffset size:w];
            [blit endEncoding];
            [blitCb commit];
            [blitCb waitUntilCompleted];
        }
    }
}

- (void)ninpiaExecuteCommands:(NSArray<NinpiaMTLIOCommand *> *)cmds
                statusCmds:(NSArray<NinpiaMTLIOCommand *> *)statusCmds
{
    MTLIOStatus finalStatus = MTLIOStatusComplete;
    NSError *finalErr = nil;

    @autoreleasepool {
        dispatch_semaphore_t sem = _queue ? _queue->_inFlightSem : nil;

        for (NinpiaMTLIOCommand *cmd in cmds) {
            if ([self ninpiaIsCancelled]) {
                finalStatus = MTLIOStatusCancelled;
                break;
            }
            if (sem) dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);

            bool stepOk = true;
            bool stepCancelled = false;
            NSError *stepErr = nil;

            switch (cmd->_kind) {
            case NinpiaMTLIOOpKind::Barrier:
                /* Commands inside one CB execute in order; GPU blits wait before returning. */
                break;

            case NinpiaMTLIOOpKind::SignalEvent:
                if (cmd->_event) {
                    cmd->_event.signaledValue = cmd->_eventValue;
                }
                break;

            case NinpiaMTLIOOpKind::WaitEvent: {
                if (cmd->_event && cmd->_event.signaledValue < cmd->_eventValue) {
                    __block bool reached = false;
                    MTLSharedEventListener *listener =
                        [[MTLSharedEventListener alloc]
                            initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
                    __weak NinpiaMTLIOCommandBuffer *weakSelf = self;
                    [cmd->_event notifyListener:listener
                                        atValue:cmd->_eventValue
                                          block:^(id<MTLSharedEvent> ev, uint64_t val) {
                                              (void)ev; (void)val;
                                              NinpiaMTLIOCommandBuffer *strongSelf = weakSelf;
                                              if (!strongSelf) return;
                                              pthread_mutex_lock(&strongSelf->_stateLock);
                                              reached = true;
                                              pthread_cond_broadcast(&strongSelf->_doneCond);
                                              pthread_mutex_unlock(&strongSelf->_stateLock);
                                          }];
                    pthread_mutex_lock(&_stateLock);
                    while (!reached && !_cancelRequested &&
                           cmd->_event.signaledValue < cmd->_eventValue) {
                        pthread_cond_wait(&_doneCond, &_stateLock);
                    }
                    stepCancelled = _cancelRequested && !reached &&
                                    (cmd->_event.signaledValue < cmd->_eventValue);
                    pthread_mutex_unlock(&_stateLock);
                }
                break;
            }

            case NinpiaMTLIOOpKind::LoadBytes: {
                if (!cmd->_srcHandle) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadBytes: missing valid MTLIOFileHandle");
                    break;
                }
                stepOk = [cmd->_srcHandle ninpiaReadBytes:cmd->_dstPointer
                                                  size:cmd->_size
                                                offset:cmd->_srcOffset
                                                 error:&stepErr];
                break;
            }

            case NinpiaMTLIOOpKind::LoadBuffer: {
                if (!cmd->_srcHandle || !cmd->_dstBuffer) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadBuffer: missing buffer or file handle");
                    break;
                }
                if (!ninpia_io_validate_buffer_span(cmd->_dstOffset, cmd->_size,
                                                 cmd->_dstBuffer.length,
                                                 cmd->_srcOffset, cmd->_srcHandle->_fileSize)) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadBuffer: offset/size out of bounds");
                    break;
                }
                if (cmd->_size == 0u) break;

                void *dstPtr = cmd->_dstBuffer.contents;
                if (dstPtr) {
                    /* Zero-copy fast path directly into Shared/Managed CPU mapping. */
                    stepOk = [cmd->_srcHandle ninpiaReadBytes:static_cast<uint8_t *>(dstPtr) + cmd->_dstOffset
                                                      size:cmd->_size
                                                    offset:cmd->_srcOffset
                                                     error:&stepErr];
                } else {
                    /* Private buffer: stage via scratch/shared buffer + real GPU blit. */
                    id<MTLIOScratchBuffer> scratchHolder = nil;
                    id<MTLBuffer> stg = [self ninpiaAcquireScratchBuffer:cmd->_size
                                                        scratchHolder:&scratchHolder
                                                            cancelled:&stepCancelled];
                    if (stepCancelled) break;
                    if (!stg || !stg.contents) {
                        stepOk = false;
                        stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadBuffer: failed to allocate staging buffer");
                        break;
                    }
                    stepOk = [cmd->_srcHandle ninpiaReadBytes:stg.contents
                                                      size:cmd->_size
                                                    offset:cmd->_srcOffset
                                                     error:&stepErr];
                    if (stepOk) {
                        NinpiaMTLCommandQueue *bq = [_queue ninpiaEnsureGpuBlitQueue];
                        id<MTLCommandBuffer> blitCb = [bq commandBuffer];
                        id<MTLBlitCommandEncoder> blit = [blitCb blitCommandEncoder];
                        [blit copyFromBuffer:stg
                                sourceOffset:0u
                                    toBuffer:cmd->_dstBuffer
                           destinationOffset:cmd->_dstOffset
                                        size:cmd->_size];
                        [blit endEncoding];
                        [blitCb commit];
                        [blitCb waitUntilCompleted];
                        if (blitCb.status == MTLCommandBufferStatusError) {
                            stepOk = false;
                            stepErr = blitCb.error ?: ninpia_io_make_error(MTLIOErrorInternal, @"loadBuffer GPU blit failed");
                        }
                    }
                    scratchHolder = nil;
                }
                break;
            }

            case NinpiaMTLIOOpKind::LoadTexture: {
                if (!cmd->_srcHandle || !cmd->_dstTexture) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadTexture: missing texture or file handle");
                    break;
                }
                uint32_t bpe = 0u;
                if (!ninpia_mtl_format_info(cmd->_dstTexture.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadTexture: unsupported texture pixel format");
                    break;
                }
                const bool isBc = ninpia_io_pixel_format_is_bc(cmd->_dstTexture.pixelFormat);
                const uint32_t bw = isBc ? 4u : 1u;
                const uint32_t bh = isBc ? 4u : 1u;
                const NinpiaIoTexSpan span = ninpia_io_calc_texture_span(
                    cmd->_texSize.width, cmd->_texSize.height, cmd->_texSize.depth,
                    bpe, bw, bh,
                    cmd->_srcBytesPerRow, cmd->_srcBytesPerImage,
                    cmd->_srcOffset, cmd->_srcHandle->_fileSize);
                if (!span.valid || span.total_bytes == 0u) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadTexture: invalid region, stride, or file span");
                    break;
                }
                id<MTLIOScratchBuffer> scratchHolder = nil;
                id<MTLBuffer> stg = [self ninpiaAcquireScratchBuffer:static_cast<NSUInteger>(span.total_bytes)
                                                    scratchHolder:&scratchHolder
                                                        cancelled:&stepCancelled];
                if (stepCancelled) break;
                if (!stg || !stg.contents) {
                    stepOk = false;
                    stepErr = ninpia_io_make_error(MTLIOErrorInternal, @"loadTexture: failed to allocate staging buffer");
                    break;
                }
                stepOk = [cmd->_srcHandle ninpiaReadBytes:stg.contents
                                                  size:static_cast<size_t>(span.total_bytes)
                                                offset:cmd->_srcOffset
                                                 error:&stepErr];
                if (stepOk) {
                    NinpiaMTLCommandQueue *bq = [_queue ninpiaEnsureGpuBlitQueue];
                    id<MTLCommandBuffer> blitCb = [bq commandBuffer];
                    id<MTLBlitCommandEncoder> blit = [blitCb blitCommandEncoder];
                    [blit copyFromBuffer:stg
                            sourceOffset:0u
                       sourceBytesPerRow:static_cast<NSUInteger>(span.bytes_per_row)
                     sourceBytesPerImage:static_cast<NSUInteger>(span.bytes_per_image)
                              sourceSize:cmd->_texSize
                               toTexture:cmd->_dstTexture
                        destinationSlice:cmd->_slice
                        destinationLevel:cmd->_level
                       destinationOrigin:cmd->_texOrigin];
                    [blit endEncoding];
                    [blitCb commit];
                    [blitCb waitUntilCompleted];
                    if (blitCb.status == MTLCommandBufferStatusError) {
                        stepOk = false;
                        stepErr = blitCb.error ?: ninpia_io_make_error(MTLIOErrorInternal, @"loadTexture GPU blit failed");
                    }
                }
                scratchHolder = nil;
                break;
            }

            case NinpiaMTLIOOpKind::CopyStatus:
                break;
            }

            if (sem) dispatch_semaphore_signal(sem);

            if (stepCancelled) {
                finalStatus = MTLIOStatusCancelled;
                break;
            }
            if (!stepOk) {
                finalStatus = MTLIOStatusError;
                finalErr = stepErr ?: ninpia_io_make_error(MTLIOErrorInternal, @"IO command execution failed");
                break;
            }
        }

        [self ninpiaWriteStatusBuffers:statusCmds status:finalStatus];
    } /* @autoreleasepool */

    NSArray<MTLIOCommandBufferHandler> *handlers = nil;
    pthread_mutex_lock(&_stateLock);
    _status = finalStatus;
    _error = finalErr;
    handlers = [_completedHandlers copy];
    [_completedHandlers removeAllObjects];
    _commands = nil;
    _statusBuffers = nil;
    _done = true;
    pthread_cond_broadcast(&_doneCond);
    pthread_mutex_unlock(&_stateLock);

    for (MTLIOCommandBufferHandler h in handlers) {
        h(self);
    }
}

- (void)commit
{
    NSArray<NinpiaMTLIOCommand *> *cmds = nil;
    NSArray<NinpiaMTLIOCommand *> *statusCmds = nil;
    pthread_mutex_lock(&_stateLock);
    if (_committed) {
        pthread_mutex_unlock(&_stateLock);
        return;
    }
    _committed = YES;
    cmds = [_commands copy];
    statusCmds = [_statusBuffers copy];
    [_commands removeAllObjects];
    [_statusBuffers removeAllObjects];
    pthread_mutex_unlock(&_stateLock);

    dispatch_queue_t q = (_queue && _queue->_ioQueue)
                             ? _queue->_ioQueue
                             : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    NinpiaMTLIOCommandBuffer *cbSelf = self;
    dispatch_async(q, ^{
        [cbSelf ninpiaExecuteCommands:cmds statusCmds:statusCmds];
    });
}

- (void)waitUntilCompleted
{
    pthread_mutex_lock(&_stateLock);
    while (!_done) {
        pthread_cond_wait(&_doneCond, &_stateLock);
    }
    pthread_mutex_unlock(&_stateLock);
}

@end
