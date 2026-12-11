#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <sched.h>

#include "bhop_kernel_table.h"

/* Weak default when compiled without `--kernel-target=metal`. */
__attribute__((weak))
const BhopKernelEntry *bhop_kernel_table(size_t *out_count)
{
    if (out_count) *out_count = 0;
    return NULL;
}

size_t bhop_metal_kernel_count(void)
{
    size_t n = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&n);
    if (!tbl) return 0;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "metal") == 0) m++;
    }
    return m;
}

@interface BhopMetalDevice : NSObject {
@public
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *pipeCache;
    NSMutableDictionary<NSNumber *, id<MTLBuffer>> *workspaces;
}
@end
@implementation BhopMetalDevice
@end

@interface BhopMetalBatch : NSObject {
@public
    id<MTLCommandBuffer> cmdBuf;
    id<MTLComputeCommandEncoder> encoder;
    id<MTLBuffer> statusBuf;
    void *lastPipe;
    int committed;
}
- (void)ensureEncoder;
- (void)endEncoder;
@end

@implementation BhopMetalBatch
- (void)ensureEncoder
{
    if (!encoder && cmdBuf && !committed) {
        encoder = [cmdBuf computeCommandEncoder];
        lastPipe = NULL;
    }
}
- (void)endEncoder
{
    if (encoder) {
        [encoder endEncoding];
        encoder = nil;
        lastPipe = NULL;
    }
}
- (void)dealloc
{
    [self endEncoder];
}
@end

static void copy_nsstring_utf8(NSString *s, uint8_t *out, size_t cap, size_t *out_len)
{
    if (!out_len) return;
    if (!s || !out || cap == 0) {
        *out_len = 0;
        return;
    }
    const char *utf8 = [s UTF8String];
    if (!utf8) {
        *out_len = 0;
        return;
    }
    size_t n = strlen(utf8);
    if (n > cap) n = cap;
    memcpy(out, utf8, n);
    *out_len = n;
}

// ---- Device -------------------------------------------------------------------

void *bhop_metal_device_default(void)
{
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return NULL;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return NULL;
        BhopMetalDevice *wrap = [[BhopMetalDevice alloc] init];
        wrap->device = dev;
        wrap->queue = q;
        wrap->pipeCache = [[NSMutableDictionary alloc] init];
        wrap->workspaces = [[NSMutableDictionary alloc] init];
        return (__bridge_retained void *)wrap;
    }
}

void bhop_metal_device_free(void *dev_ptr)
{
    if (!dev_ptr) return;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge_transfer BhopMetalDevice *)dev_ptr;
        (void)wrap;
    }
}

size_t bhop_metal_device_name(void *dev_ptr, uint8_t *out, size_t cap)
{
    if (!dev_ptr || !out || cap == 0) return 0;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        size_t n = 0;
        copy_nsstring_utf8(wrap->device.name, out, cap, &n);
        return n;
    }
}

int32_t bhop_metal_device_has_unified_memory(void *dev_ptr)
{
    if (!dev_ptr) return 0;
    BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
    return wrap->device.hasUnifiedMemory ? 1 : 0;
}

uint64_t bhop_metal_device_max_buffer_length(void *dev_ptr)
{
    if (!dev_ptr) return 0;
    BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
    return (uint64_t)wrap->device.maxBufferLength;
}

uint64_t bhop_metal_device_recommended_working_set(void *dev_ptr)
{
    if (!dev_ptr) return 0;
    BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
    return (uint64_t)wrap->device.recommendedMaxWorkingSetSize;
}

uint64_t bhop_metal_device_max_threads_per_threadgroup(void *dev_ptr)
{
    if (!dev_ptr) return 0;
    BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
    return (uint64_t)wrap->device.maxThreadsPerThreadgroup.width;
}

void bhop_metal_device_limits(void *dev_ptr, uint32_t out[6])
{
    if (!out) return;
    if (!dev_ptr) {
        for (int i = 0; i < 6; i++) out[i] = 0;
        return;
    }
    BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
    MTLSize size = wrap->device.maxThreadsPerThreadgroup;
    out[0] = (uint32_t)size.width;
    out[1] = (uint32_t)size.height;
    out[2] = (uint32_t)size.depth;
    out[3] = (uint32_t)wrap->device.maxThreadgroupMemoryLength;
    out[4] = 32u;
    out[5] = [wrap->device supportsFamily:MTLGPUFamilyApple1] ? 32u : 64u;
}

uint32_t bhop_metal_kernel_max_invocations(const uint8_t *name, size_t len)
{
    if (!name || len == 0) return 0;
    size_t count = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&count);
    if (!tbl) return 0;
    for (size_t i = 0; i < count; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "metal") == 0 &&
            tbl[i].name && strlen(tbl[i].name) == len &&
            memcmp(tbl[i].name, name, len) == 0) {
            return tbl[i].max_group_invocations;
        }
    }
    return 0;
}

int32_t bhop_metal_is_available(void)
{
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        return dev != nil ? 1 : 0;
    }
}

int32_t bhop_metal_has_kernel(const uint8_t *name, size_t len)
{
    if (!name || len == 0) return 0;
    size_t count = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&count);
    if (!tbl) return 0;
    for (size_t i = 0; i < count; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "metal") == 0 &&
            tbl[i].name && strlen(tbl[i].name) == len &&
            memcmp(tbl[i].name, name, len) == 0) {
            return 1;
        }
    }
    return 0;
}

void *bhop_metal_load_kernel(void *dev_ptr, const uint8_t *name, size_t len,
                            uint8_t *err_buf, size_t err_cap, size_t *err_len);

void *bhop_metal_device_get_cached_pipeline(void *dev_ptr, const uint8_t *name, size_t len,
                                           uint32_t *out_max_inv,
                                           uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (err_len) *err_len = 0;
    if (out_max_inv) *out_max_inv = 0;
    if (!dev_ptr || !name || len == 0) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        NSString *key = [[NSString alloc] initWithBytes:name length:len encoding:NSUTF8StringEncoding];
        if (!key) return NULL;
        if (out_max_inv) *out_max_inv = bhop_metal_kernel_max_invocations(name, len);
        id<MTLComputePipelineState> cached = wrap->pipeCache[key];
        if (cached) return (__bridge void *)cached;
        void *owned = bhop_metal_load_kernel(dev_ptr, name, len, err_buf, err_cap, err_len);
        if (!owned) return NULL;
        id<MTLComputePipelineState> pipe = (__bridge_transfer id<MTLComputePipelineState>)owned;
        wrap->pipeCache[key] = pipe;
        return (__bridge void *)pipe;
    }
}

void *bhop_metal_device_ensure_workspace(void *dev_ptr, size_t wid, size_t min_bytes)
{
    if (!dev_ptr) return NULL;
    size_t want = min_bytes == 0 ? 16 : min_bytes;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        NSNumber *key = @(wid);
        id<MTLBuffer> existing = wrap->workspaces[key];
        if (existing && existing.length >= want) {
            return (__bridge void *)existing;
        }
        id<MTLBuffer> buf = [wrap->device newBufferWithLength:want options:MTLResourceStorageModeShared];
        if (!buf) return NULL;
        memset(buf.contents, 0, want);
        wrap->workspaces[key] = buf;
        return (__bridge void *)buf;
    }
}

// ---- Buffer -------------------------------------------------------------------

void *bhop_metal_buffer_alloc(void *dev_ptr, size_t byte_len)
{
    if (!dev_ptr || byte_len == 0) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLBuffer> buf = [wrap->device newBufferWithLength:byte_len
                                                      options:MTLResourceStorageModeShared];
        if (!buf) return NULL;
        memset(buf.contents, 0, byte_len);
        return (__bridge_retained void *)buf;
    }
}

void *bhop_metal_buffer_from_bytes(void *dev_ptr, const void *src, size_t byte_len)
{
    if (!dev_ptr || !src || byte_len == 0) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLBuffer> buf = [wrap->device newBufferWithBytes:src
                                                      length:byte_len
                                                     options:MTLResourceStorageModeShared];
        if (!buf) return NULL;
        return (__bridge_retained void *)buf;
    }
}

void *bhop_metal_buffer_wrap_nocopy(void *dev_ptr, const void *ptr, size_t byte_len)
{
    if (!dev_ptr || !ptr || byte_len == 0) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLBuffer> buf = [wrap->device newBufferWithBytesNoCopy:(void *)ptr
                                                            length:byte_len
                                                           options:MTLResourceStorageModeShared
                                                       deallocator:nil];
        if (!buf) return NULL;
        return (__bridge_retained void *)buf;
    }
}

void bhop_metal_buffer_free(void *buf_ptr)
{
    if (!buf_ptr) return;
    @autoreleasepool {
        id<MTLBuffer> buf = (__bridge_transfer id<MTLBuffer>)buf_ptr;
        (void)buf;
    }
}

void *bhop_metal_buffer_contents(void *buf_ptr)
{
    if (!buf_ptr) return NULL;
    id<MTLBuffer> buf = (__bridge id<MTLBuffer>)buf_ptr;
    return buf.contents;
}

size_t bhop_metal_buffer_length(void *buf_ptr)
{
    if (!buf_ptr) return 0;
    id<MTLBuffer> buf = (__bridge id<MTLBuffer>)buf_ptr;
    return (size_t)buf.length;
}

// ---- Library & Pipeline -------------------------------------------------------

void *bhop_metal_library_compile(void *dev_ptr, const uint8_t *src, size_t len,
                                uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (err_len) *err_len = 0;
    if (!dev_ptr || !src || len == 0) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        NSString *code = [[NSString alloc] initWithBytes:src
                                                  length:len
                                                encoding:NSUTF8StringEncoding];
        if (!code) return NULL;
        MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
        opts.mathMode = MTLMathModeFast;
        NSError *err = nil;
        id<MTLLibrary> lib = [wrap->device newLibraryWithSource:code options:opts error:&err];
        if (!lib) {
            if (err) copy_nsstring_utf8(err.localizedDescription, err_buf, err_cap, err_len);
            return NULL;
        }
        return (__bridge_retained void *)lib;
    }
}

void bhop_metal_library_free(void *lib_ptr)
{
    if (!lib_ptr) return;
    @autoreleasepool {
        id<MTLLibrary> lib = (__bridge_transfer id<MTLLibrary>)lib_ptr;
        (void)lib;
    }
}

void *bhop_metal_pipeline_new(void *dev_ptr, void *lib_ptr, const uint8_t *fn_name, size_t fn_len,
                             uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (err_len) *err_len = 0;
    if (!dev_ptr || !lib_ptr || !fn_name || fn_len == 0) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLLibrary> lib = (__bridge id<MTLLibrary>)lib_ptr;
        NSString *name = [[NSString alloc] initWithBytes:fn_name
                                                  length:fn_len
                                                encoding:NSUTF8StringEncoding];
        if (!name) return NULL;
        id<MTLFunction> fn = [lib newFunctionWithName:name];
        if (!fn) {
            copy_nsstring_utf8([NSString stringWithFormat:@"kernel function '%@' not found", name],
                               err_buf, err_cap, err_len);
            return NULL;
        }
        NSError *err = nil;
        id<MTLComputePipelineState> pipe = [wrap->device newComputePipelineStateWithFunction:fn error:&err];
        if (!pipe) {
            if (err) copy_nsstring_utf8(err.localizedDescription, err_buf, err_cap, err_len);
            return NULL;
        }
        return (__bridge_retained void *)pipe;
    }
}

void bhop_metal_pipeline_free(void *pipe_ptr)
{
    if (!pipe_ptr) return;
    @autoreleasepool {
        id<MTLComputePipelineState> pipe = (__bridge_transfer id<MTLComputePipelineState>)pipe_ptr;
        (void)pipe;
    }
}

void bhop_metal_pipeline_limits(void *ptr, uint32_t out[4])
{
    if (!out) return;
    if (!ptr) {
        for (int i = 0; i < 4; i++) out[i] = 0;
        return;
    }
    id<MTLComputePipelineState> pipe = (__bridge id<MTLComputePipelineState>)ptr;
    MTLSize size = pipe.device.maxThreadsPerThreadgroup;
    out[0] = (uint32_t)size.width;
    out[1] = (uint32_t)size.height;
    out[2] = (uint32_t)size.depth;
    out[3] = (uint32_t)pipe.device.maxThreadgroupMemoryLength;
}

uint64_t bhop_metal_pipeline_max_threads(void *pipe_ptr)
{
    if (!pipe_ptr) return 0;
    id<MTLComputePipelineState> pipe = (__bridge id<MTLComputePipelineState>)pipe_ptr;
    return (uint64_t)pipe.maxTotalThreadsPerThreadgroup;
}

uint64_t bhop_metal_pipeline_simd_width(void *pipe_ptr)
{
    if (!pipe_ptr) return 0;
    id<MTLComputePipelineState> pipe = (__bridge id<MTLComputePipelineState>)pipe_ptr;
    return (uint64_t)pipe.threadExecutionWidth;
}

void *bhop_metal_load_kernel(void *dev_ptr, const uint8_t *name, size_t len,
                            uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (err_len) *err_len = 0;
    if (!dev_ptr || !name || len == 0) return NULL;
    size_t count = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&count);
    const BhopKernelEntry *found = NULL;
    for (size_t i = 0; i < count; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "metal") == 0 &&
            tbl[i].name && strlen(tbl[i].name) == len &&
            memcmp(tbl[i].name, name, len) == 0) {
            found = &tbl[i];
            break;
        }
    }
    if (!found) {
        @autoreleasepool {
            NSString *nm = [[NSString alloc] initWithBytes:name length:len encoding:NSUTF8StringEncoding];
            copy_nsstring_utf8([NSString stringWithFormat:@"compiled metal kernel '%@' not found (build with --kernel-target=metal)", nm ? nm : @""],
                               err_buf, err_cap, err_len);
        }
        return NULL;
    }
    void *lib = bhop_metal_library_compile(dev_ptr, (const uint8_t *)found->source, found->source_len,
                                          err_buf, err_cap, err_len);
    if (!lib) return NULL;
    void *pipe = bhop_metal_pipeline_new(dev_ptr, lib, name, len, err_buf, err_cap, err_len);
    bhop_metal_library_free(lib);
    return pipe;
}

// ---- Command Batch ------------------------------------------------------------

void *bhop_metal_batch_new(void *dev_ptr)
{
    if (!dev_ptr) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLCommandBuffer> cb = [wrap->queue commandBuffer];
        if (!cb) return NULL;
        BhopMetalBatch *batch = [[BhopMetalBatch alloc] init];
        batch->cmdBuf = cb;
        batch->encoder = nil;
        batch->statusBuf = [wrap->device newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (!batch->statusBuf) return NULL;
        *(uint32_t *)[batch->statusBuf contents] = 0u;
        batch->committed = 0;
        return (__bridge_retained void *)batch;
    }
}

void bhop_metal_batch_free(void *batch_ptr)
{
    if (!batch_ptr) return;
    @autoreleasepool {
        BhopMetalBatch *batch = (__bridge_transfer BhopMetalBatch *)batch_ptr;
        [batch endEncoder];
        (void)batch;
    }
}

static int32_t batch_encode_common(void *batch_ptr, void *pipe_ptr,
                                   void *const *bufs, const uint64_t *offsets, const uint64_t *sizes, uint32_t nbufs,
                                   const void *bytes_data, size_t bytes_len, uint32_t bytes_index,
                                   uint64_t gx, uint64_t gy, uint64_t gz,
                                   uint64_t tx, uint64_t ty, uint64_t tz,
                                   int by_groups)
{
    if (!batch_ptr || !pipe_ptr || gx == 0 || gy == 0 || gz == 0 || tx == 0 || ty == 0 || tz == 0) {
        return -1;
    }
    BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
    if (batch->committed) return -1;
    if (!batch->encoder) {
        @autoreleasepool {
            [batch ensureEncoder];
        }
        if (!batch->encoder) return -1;
    }
    if (batch->lastPipe != pipe_ptr) {
        id<MTLComputePipelineState> pipe = (__bridge id<MTLComputePipelineState>)pipe_ptr;
        [batch->encoder setComputePipelineState:pipe];
        batch->lastPipe = pipe_ptr;
    }
    uint64_t lens[32];
    uint32_t nlens = nbufs < 32 ? nbufs : 32;
    for (uint32_t i = 0; i < nbufs; i++) {
        id<MTLBuffer> b = (__bridge id<MTLBuffer>)bufs[i];
        [batch->encoder setBuffer:b offset:(NSUInteger)offsets[i] atIndex:(NSUInteger)i];
        if (i < nlens) {
            uint64_t blen = (uint64_t)[b length];
            uint64_t avail = blen > offsets[i] ? (blen - offsets[i]) : 0u;
            lens[i] = sizes ? (sizes[i] <= avail ? sizes[i] : avail) : avail;
        }
    }
    if (bytes_data && bytes_len > 0) {
        [batch->encoder setBytes:bytes_data length:bytes_len atIndex:(NSUInteger)bytes_index];
    }
    if (nlens > 0) {
        [batch->encoder setBytes:lens length:(NSUInteger)(nlens * sizeof(uint64_t)) atIndex:29];
    }
    if (batch->statusBuf) {
        [batch->encoder setBuffer:batch->statusBuf offset:0 atIndex:30];
    }
    MTLSize tg = MTLSizeMake((NSUInteger)tx, (NSUInteger)ty, (NSUInteger)tz);
    if (by_groups) {
        MTLSize groups = MTLSizeMake((NSUInteger)gx, (NSUInteger)gy, (NSUInteger)gz);
        [batch->encoder dispatchThreadgroups:groups threadsPerThreadgroup:tg];
    } else {
        MTLSize threads = MTLSizeMake((NSUInteger)gx, (NSUInteger)gy, (NSUInteger)gz);
        [batch->encoder dispatchThreads:threads threadsPerThreadgroup:tg];
    }
    return 0;
}

typedef struct BhopMetalDispatchDesc {
    void *const *bufs;
    const uint64_t *offsets;
    const uint64_t *sizes;
    const void *bytes_data;
    size_t bytes_len;
    uint64_t gx, gy, gz;
    uint64_t tx, ty, tz;
    uint32_t nbufs;
    uint32_t bytes_index;
    int32_t by_groups;
    int32_t pad;
} BhopMetalDispatchDesc;

int32_t bhop_metal_batch_dispatch(void *batch_ptr, void *pipe_ptr, const BhopMetalDispatchDesc *d)
{
    if (!d) return -1;
    return batch_encode_common(batch_ptr, pipe_ptr, d->bufs, d->offsets, d->sizes, d->nbufs,
                               d->bytes_data, d->bytes_len, d->bytes_index,
                               d->gx, d->gy, d->gz, d->tx, d->ty, d->tz, d->by_groups);
}

typedef struct BhopMetalGemmDesc {
    void *buf_a;
    void *buf_b;
    void *buf_c;
    uint64_t off_a, row_bytes_a;
    uint64_t off_b, row_bytes_b;
    uint64_t off_c, row_bytes_c;
    uint64_t m, n, k;
    double alpha, beta;
    int32_t dtype;
    int32_t trans_a;
    int32_t trans_b;
    int32_t pad;
} BhopMetalGemmDesc;

int32_t bhop_metal_batch_mps_gemm(void *batch_ptr, void *dev_ptr, const BhopMetalGemmDesc *d)
{
    if (!batch_ptr || !dev_ptr || !d || !d->buf_a || !d->buf_b || !d->buf_c || d->m == 0 || d->n == 0 || d->k == 0) {
        return -1;
    }
    MPSDataType mps_dt;
    if (d->dtype == 0) {
        mps_dt = MPSDataTypeFloat32;
    } else if (d->dtype == 1) {
        mps_dt = MPSDataTypeFloat16;
    } else {
        /* MPSMatrixMultiplication supports Float32 and Float16 (not BFloat16;
         * use BunnyHopper `kernel fn` with `bf16` for native Metal bfloat compute). */
        return -1;
    }
    @autoreleasepool {
        BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
        if (batch->committed) return -1;
        [batch endEncoder];
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLBuffer> ma = (__bridge id<MTLBuffer>)d->buf_a;
        id<MTLBuffer> mb = (__bridge id<MTLBuffer>)d->buf_b;
        id<MTLBuffer> mc = (__bridge id<MTLBuffer>)d->buf_c;

        NSUInteger rows_a = d->trans_a ? (NSUInteger)d->k : (NSUInteger)d->m;
        NSUInteger cols_a = d->trans_a ? (NSUInteger)d->m : (NSUInteger)d->k;
        NSUInteger rows_b = d->trans_b ? (NSUInteger)d->n : (NSUInteger)d->k;
        NSUInteger cols_b = d->trans_b ? (NSUInteger)d->k : (NSUInteger)d->n;

        MPSMatrixDescriptor *descA = [MPSMatrixDescriptor
            matrixDescriptorWithRows:rows_a columns:cols_a
                            rowBytes:(NSUInteger)d->row_bytes_a dataType:mps_dt];
        MPSMatrixDescriptor *descB = [MPSMatrixDescriptor
            matrixDescriptorWithRows:rows_b columns:cols_b
                            rowBytes:(NSUInteger)d->row_bytes_b dataType:mps_dt];
        MPSMatrixDescriptor *descC = [MPSMatrixDescriptor
            matrixDescriptorWithRows:(NSUInteger)d->m columns:(NSUInteger)d->n
                            rowBytes:(NSUInteger)d->row_bytes_c dataType:mps_dt];

        MPSMatrix *matA = [[MPSMatrix alloc] initWithBuffer:ma offset:(NSUInteger)d->off_a descriptor:descA];
        MPSMatrix *matB = [[MPSMatrix alloc] initWithBuffer:mb offset:(NSUInteger)d->off_b descriptor:descB];
        MPSMatrix *matC = [[MPSMatrix alloc] initWithBuffer:mc offset:(NSUInteger)d->off_c descriptor:descC];

        MPSMatrixMultiplication *mm = [[MPSMatrixMultiplication alloc]
            initWithDevice:wrap->device
             transposeLeft:(d->trans_a != 0)
            transposeRight:(d->trans_b != 0)
                resultRows:(NSUInteger)d->m
             resultColumns:(NSUInteger)d->n
           interiorColumns:(NSUInteger)d->k
                     alpha:d->alpha
                      beta:d->beta];
        if (!mm) return -1;
        [mm encodeToCommandBuffer:batch->cmdBuf leftMatrix:matA rightMatrix:matB resultMatrix:matC];
        return 0;
    }
}

int32_t bhop_metal_batch_commit(void *batch_ptr)
{
    if (!batch_ptr) return -1;
    @autoreleasepool {
        BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
        if (batch->committed) return -1;
        [batch endEncoder];
        batch->committed = 1;
        [batch->cmdBuf commit];
        return 0;
    }
}

int32_t bhop_metal_batch_wait(void *batch_ptr, double *out_gpu_ns)
{
    if (out_gpu_ns) *out_gpu_ns = 0.0;
    if (!batch_ptr) return -1;
    @autoreleasepool {
        BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
        if (!batch->committed) return -1;
        [batch->cmdBuf waitUntilCompleted];
        if (batch->cmdBuf.status != MTLCommandBufferStatusCompleted) {
            return -1;
        }
        if (batch->statusBuf && *(const uint32_t *)[batch->statusBuf contents] != 0u) {
            return -2;
        }
        if (out_gpu_ns) {
            double dt = batch->cmdBuf.GPUEndTime - batch->cmdBuf.GPUStartTime;
            *out_gpu_ns = (dt > 0.0) ? (dt * 1e9) : 0.0;
        }
        return 0;
    }
}

// ---- Shared Event (CPU <-> GPU fine-grained sync inside a single CommandBuffer) ----

void *bhop_metal_event_new(void *dev_ptr)
{
    if (!dev_ptr) return NULL;
    @autoreleasepool {
        BhopMetalDevice *wrap = (__bridge BhopMetalDevice *)dev_ptr;
        id<MTLSharedEvent> ev = [wrap->device newSharedEvent];
        if (!ev) return NULL;
        ev.signaledValue = 0;
        return (__bridge_retained void *)ev;
    }
}

void bhop_metal_event_free(void *ev_ptr)
{
    if (!ev_ptr) return;
    @autoreleasepool {
        id<MTLSharedEvent> ev = (__bridge_transfer id<MTLSharedEvent>)ev_ptr;
        (void)ev;
    }
}

void bhop_metal_event_signal_cpu(void *ev_ptr, uint64_t val)
{
    if (!ev_ptr) return;
    id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)ev_ptr;
    ev.signaledValue = val;
}

void bhop_metal_event_wait_cpu(void *ev_ptr, uint64_t val)
{
    if (!ev_ptr) return;
    id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)ev_ptr;
    uint32_t spins = 0;
    while (ev.signaledValue < val) {
        if (spins < 4096) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
            spins++;
        } else if (spins < 8192) {
            sched_yield();
            spins++;
        } else {
            usleep(10);
        }
    }
}

int32_t bhop_metal_batch_signal_event(void *batch_ptr, void *ev_ptr, uint64_t val)
{
    if (!batch_ptr || !ev_ptr) return -1;
    BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
    if (batch->committed) return -1;
    [batch endEncoder];
    id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)ev_ptr;
    [batch->cmdBuf encodeSignalEvent:ev value:val];
    return 0;
}

int32_t bhop_metal_batch_wait_event(void *batch_ptr, void *ev_ptr, uint64_t val)
{
    if (!batch_ptr || !ev_ptr) return -1;
    BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
    if (batch->committed) return -1;
    [batch endEncoder];
    id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)ev_ptr;
    [batch->cmdBuf encodeWaitForEvent:ev value:val];
    return 0;
}

int32_t bhop_metal_batch_commit_and_wait(void *batch_ptr, double *out_gpu_ns)
{
    if (out_gpu_ns) *out_gpu_ns = 0.0;
    if (!batch_ptr) return -1;
    @autoreleasepool {
        BhopMetalBatch *batch = (__bridge BhopMetalBatch *)batch_ptr;
        if (batch->committed) return -1;
        [batch endEncoder];
        batch->committed = 1;
        [batch->cmdBuf commit];
        [batch->cmdBuf waitUntilCompleted];
        if (batch->cmdBuf.status != MTLCommandBufferStatusCompleted) {
            return -1;
        }
        if (batch->statusBuf && *(const uint32_t *)[batch->statusBuf contents] != 0u) {
            return -2;
        }
        if (out_gpu_ns) {
            double dt = batch->cmdBuf.GPUEndTime - batch->cmdBuf.GPUStartTime;
            *out_gpu_ns = (dt > 0.0) ? (dt * 1e9) : 0.0;
        }
        return 0;
    }
}
