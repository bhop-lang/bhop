/*
 * Native macOS Metal + Cocoa window backend for pkg/gfx3d.
 * Features:
 * - Hardware VSync via CAMetalLayer (60 Hz / 120 Hz ProMotion)
 * - 4x MSAA color + depth rendering with automatic resolve
 * - 2048x2048 directional shadow map pass (regular + instanced meshes)
 * - GPU-resident mesh buffer cache & RGBA8 texture cache (zero per-frame uploads)
 * - Persistent reusable instance buffers for 10k-100k+ GPU-simulated objects
 * - Smooth trackpad/mouse orbit, Shift/right-drag pan, and proportional zoom
 */

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dispatch/dispatch.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "backend.h"

#define BHOP_MSAA_SAMPLES 4
#define BHOP_SHADOW_SIZE 2048
#define BHOP_IN_FLIGHT 3

#define BHOP_EVENT_CAP 128

@interface BhopGpuMesh : NSObject
@property (nonatomic, strong) id<MTLBuffer> vbuf;
@property (nonatomic, strong) id<MTLBuffer> ibuf;
@property (nonatomic, assign) uint32_t indexCount;
@end

@implementation BhopGpuMesh
@end

@interface BhopHudItem : NSObject
@property (nonatomic, assign) int32_t kind; /* 0 = rect, 1 = text */
@property (nonatomic, assign) float x;
@property (nonatomic, assign) float y;
@property (nonatomic, assign) float w;
@property (nonatomic, assign) float h;
@property (nonatomic, assign) float r;
@property (nonatomic, assign) float g;
@property (nonatomic, assign) float b;
@property (nonatomic, assign) float a;
@property (nonatomic, assign) float fontSize;
@property (nonatomic, copy) NSString *text;
@end

@implementation BhopHudItem
@end

@interface BhopTextGlyphTex : NSObject
@property (nonatomic, strong) id<MTLTexture> tex;
@property (nonatomic, assign) float logicalW;
@property (nonatomic, assign) float logicalH;
@end

@implementation BhopTextGlyphTex
@end

typedef struct {
    float x, y;
    float u, v;
    float r, g, b, a;
} BhopHudVertex;

static const char *HUD_MSL_SRC =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct HudVertIn { float2 pos; float2 uv; float4 color; };\n"
    "struct HudVertOut { float4 pos [[position]]; float2 uv; float4 color; };\n"
    "vertex HudVertOut hud_vertex(const device HudVertIn *verts [[buffer(0)]],\n"
    "                             constant float2 &screen_size [[buffer(1)]],\n"
    "                             uint vid [[vertex_id]]) {\n"
    "    HudVertIn v = verts[vid];\n"
    "    HudVertOut out;\n"
    "    float nx = (v.pos.x / max(screen_size.x, 1.0f)) * 2.0f - 1.0f;\n"
    "    float ny = 1.0f - (v.pos.y / max(screen_size.y, 1.0f)) * 2.0f;\n"
    "    out.pos = float4(nx, ny, 0.0f, 1.0f);\n"
    "    out.uv = v.uv;\n"
    "    out.color = v.color;\n"
    "    return out;\n"
    "}\n"
    "fragment float4 hud_fragment(HudVertOut in [[stage_in]],\n"
    "                             texture2d<float> tex [[texture(0)]]) {\n"
    "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
    "    float4 t = tex.sample(s, in.uv);\n"
    "    return float4(in.color.rgb, in.color.a * t.a);\n"
    "}\n";

@interface BhopMetalWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, assign) BOOL shouldClose;
@property (nonatomic, assign) BOOL didResize;
@end

@implementation BhopMetalWindowDelegate
- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    self.shouldClose = YES;
    return NO;
}
- (void)windowDidResize:(NSNotification *)notification {
    (void)notification;
    self.didResize = YES;
}
@end

@interface BhopMetalWin : NSObject {
@public
    BhopGfx3dEvent events[BHOP_EVENT_CAP];
    int32_t ev_head;
    int32_t ev_count;
    BOOL dragging;
    BOOL panning;
    uint32_t rt_w;
    uint32_t rt_h;
    uint32_t inst_cap;
    uint32_t frame_slot;
    BOOL sem_acquired;
    BOOL use_ext_inst;
    dispatch_semaphore_t in_flight_sem;
    uint8_t key_held[256];
}
@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) BhopMetalWindowDelegate *delegate;
@property (nonatomic, strong) CAMetalLayer *layer;
@property (nonatomic, strong) id<MTLDevice> device;
@property (nonatomic, strong) id<MTLCommandQueue> queue;
@property (nonatomic, strong) id<MTLRenderPipelineState> pipeline;
@property (nonatomic, strong) id<MTLRenderPipelineState> instancedPipeline;
@property (nonatomic, strong) id<MTLRenderPipelineState> shadowPipeline;
@property (nonatomic, strong) id<MTLRenderPipelineState> shadowInstancedPipeline;
@property (nonatomic, strong) id<MTLRenderPipelineState> hudPipeline;
@property (nonatomic, strong) id<MTLDepthStencilState> depthState;
@property (nonatomic, strong) id<MTLTexture> msaaColorTex;
@property (nonatomic, strong) id<MTLTexture> depthTex;
@property (nonatomic, strong) id<MTLTexture> shadowTex;
@property (nonatomic, strong) id<MTLTexture> whiteTex;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, BhopGpuMesh *> *meshCache;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, id<MTLTexture>> *texCache;
@property (nonatomic, strong) NSMutableDictionary<NSString *, BhopTextGlyphTex *> *textCache;
@property (nonatomic, strong) NSMutableArray<BhopHudItem *> *hudItems;
@property (nonatomic, strong) NSMutableArray<id<MTLBuffer>> *instPosBufs;
@property (nonatomic, strong) NSMutableArray<id<MTLBuffer>> *instColBufs;
@property (nonatomic, strong) id<MTLBuffer> lodIDs;
@property (nonatomic) uint32_t nearCount, farCount;
@property (nonatomic) BOOL proxyShadow;
@property (nonatomic, strong) id<MTLBuffer> extPosBuf;
@property (nonatomic, strong) id<MTLBuffer> extColBuf;
@property (nonatomic, strong) id<CAMetalDrawable> drawable;
@property (nonatomic, strong) id<MTLCommandBuffer> cmdBuf;
@property (nonatomic, strong) id<MTLRenderCommandEncoder> encoder;
@property (nonatomic, strong) id<MTLRenderCommandEncoder> shadowEncoder;
@end

@implementation BhopMetalWin
@end

static void push_event(BhopMetalWin *w, BhopGfx3dEvent ev) {
    if ((ev.kind == 2 || ev.kind == 3 || ev.kind == 5) && w->ev_count > 0) {
        int32_t last = (w->ev_head + w->ev_count - 1) % BHOP_EVENT_CAP;
        if (w->events[last].kind == ev.kind) {
            w->events[last].dx += ev.dx;
            w->events[last].dy += ev.dy;
            return;
        }
    }
    if (w->ev_count >= BHOP_EVENT_CAP) return;
    int32_t idx = (w->ev_head + w->ev_count) % BHOP_EVENT_CAP;
    w->events[idx] = ev;
    w->ev_count++;
}

static int compile_pipeline(BhopMetalWin *w, const char *msl_src, int32_t len) {
    @autoreleasepool {
        NSString *src = [[NSString alloc] initWithBytes:msl_src length:(NSUInteger)len encoding:NSUTF8StringEncoding];
        if (!src) return -1;
        NSError *err = nil;
        id<MTLLibrary> lib = [w.device newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            if (err) NSLog(@"pkg/gfx3d Metal shader compile error: %@", err);
            return -2;
        }
        id<MTLFunction> vfn = [lib newFunctionWithName:@"pbr_vertex"];
        id<MTLFunction> ffn = [lib newFunctionWithName:@"pbr_fragment"];
        if (!vfn || !ffn) return -3;

        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = vfn;
        desc.fragmentFunction = ffn;
        desc.rasterSampleCount = BHOP_MSAA_SAMPLES;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

        id<MTLRenderPipelineState> pso = [w.device newRenderPipelineStateWithDescriptor:desc error:&err];
        if (!pso) {
            if (err) NSLog(@"pkg/gfx3d Metal pipeline error: %@", err);
            return -4;
        }
        w.pipeline = pso;

        id<MTLFunction> ivfn = [lib newFunctionWithName:@"pbr_instanced_vertex"];
        if (ivfn) {
            MTLRenderPipelineDescriptor *idesc = [[MTLRenderPipelineDescriptor alloc] init];
            idesc.vertexFunction = ivfn;
            idesc.fragmentFunction = ffn;
            idesc.rasterSampleCount = BHOP_MSAA_SAMPLES;
            idesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            idesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            w.instancedPipeline = [w.device newRenderPipelineStateWithDescriptor:idesc error:nil];
        } else {
            w.instancedPipeline = nil;
        }

        id<MTLFunction> svfn = [lib newFunctionWithName:@"shadow_vertex"];
        if (svfn) {
            MTLRenderPipelineDescriptor *sdesc = [[MTLRenderPipelineDescriptor alloc] init];
            sdesc.vertexFunction = svfn;
            sdesc.fragmentFunction = nil;
            sdesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            w.shadowPipeline = [w.device newRenderPipelineStateWithDescriptor:sdesc error:nil];
        } else {
            w.shadowPipeline = nil;
        }

        id<MTLFunction> sivfn = [lib newFunctionWithName:@"shadow_instanced_vertex"];
        if (sivfn) {
            MTLRenderPipelineDescriptor *sidesc = [[MTLRenderPipelineDescriptor alloc] init];
            sidesc.vertexFunction = sivfn;
            sidesc.fragmentFunction = nil;
            sidesc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            w.shadowInstancedPipeline = [w.device newRenderPipelineStateWithDescriptor:sidesc error:nil];
        } else {
            w.shadowInstancedPipeline = nil;
        }
        return 0;
    }
}

static void ensure_render_targets(BhopMetalWin *w, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return;
    if (w.msaaColorTex && w.depthTex && w->rt_w == width && w->rt_h == height) return;

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:width
                                                                                 height:height
                                                                              mipmapped:NO];
    cd.textureType = MTLTextureType2DMultisample;
    cd.sampleCount = BHOP_MSAA_SAMPLES;
    cd.usage = MTLTextureUsageRenderTarget;
    cd.storageMode = MTLStorageModePrivate;
    w.msaaColorTex = [w.device newTextureWithDescriptor:cd];

    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:width
                                                                                 height:height
                                                                              mipmapped:NO];
    dd.textureType = MTLTextureType2DMultisample;
    dd.sampleCount = BHOP_MSAA_SAMPLES;
    dd.usage = MTLTextureUsageRenderTarget;
    dd.storageMode = MTLStorageModePrivate;
    w.depthTex = [w.device newTextureWithDescriptor:dd];

    w->rt_w = width;
    w->rt_h = height;
}

static void ensure_inst_buffers(BhopMetalWin *w, uint32_t count) {
    if (count <= w->inst_cap && w.instPosBufs.count == BHOP_IN_FLIGHT && w.instColBufs.count == BHOP_IN_FLIGHT) return;
    uint32_t new_cap = w->inst_cap ? w->inst_cap : 1024;
    while (new_cap < count) new_cap *= 2;
    NSUInteger bytes = (NSUInteger)new_cap * 4 * sizeof(float);
    NSMutableArray<id<MTLBuffer>> *pbufs = [NSMutableArray arrayWithCapacity:BHOP_IN_FLIGHT];
    NSMutableArray<id<MTLBuffer>> *cbufs = [NSMutableArray arrayWithCapacity:BHOP_IN_FLIGHT];
    for (int i = 0; i < BHOP_IN_FLIGHT; i++) {
        [pbufs addObject:[w.device newBufferWithLength:bytes options:MTLResourceStorageModeShared]];
        [cbufs addObject:[w.device newBufferWithLength:bytes options:MTLResourceStorageModeShared]];
    }
    w.instPosBufs = pbufs;
    w.instColBufs = cbufs;
    w->inst_cap = new_cap;
}

void *bhop_gfx3d_backend_open(
    const uint8_t *title,
    int32_t title_len,
    uint32_t width,
    uint32_t height,
    int32_t default_shader_lang,
    const uint8_t *default_shader_src,
    int32_t default_shader_len
) {
    if (default_shader_lang != BHOP_GFX3D_SHADER_MSL || !default_shader_src || default_shader_len <= 0) {
        return NULL;
    }
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return NULL;

        BhopMetalWin *w = [[BhopMetalWin alloc] init];
        if (!w) return NULL;
        w.device = dev;
        w.queue = [dev newCommandQueue];
        w.meshCache = [NSMutableDictionary dictionary];
        w.texCache = [NSMutableDictionary dictionary];
        w.textCache = [NSMutableDictionary dictionary];
        w.hudItems = [NSMutableArray array];
        w->in_flight_sem = dispatch_semaphore_create(BHOP_IN_FLIGHT);
        w->frame_slot = 0;
        w->sem_acquired = NO;

        if (compile_pipeline(w, (const char *)default_shader_src, default_shader_len) != 0) {
            return NULL;
        }

        /* Compile 2D HUD overlay pipeline (alpha-blended, post-resolve on drawable) */
        {
            NSError *herr = nil;
            NSString *hsrc = [NSString stringWithUTF8String:HUD_MSL_SRC];
            id<MTLLibrary> hlib = [dev newLibraryWithSource:hsrc options:nil error:&herr];
            if (hlib) {
                id<MTLFunction> hv = [hlib newFunctionWithName:@"hud_vertex"];
                id<MTLFunction> hf = [hlib newFunctionWithName:@"hud_fragment"];
                if (hv && hf) {
                    MTLRenderPipelineDescriptor *hd = [[MTLRenderPipelineDescriptor alloc] init];
                    hd.vertexFunction = hv;
                    hd.fragmentFunction = hf;
                    hd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                    hd.colorAttachments[0].blendingEnabled = YES;
                    hd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                    hd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                    hd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    hd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
                    hd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                    hd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    w.hudPipeline = [dev newRenderPipelineStateWithDescriptor:hd error:nil];
                }
            }
        }

        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        w.depthState = [dev newDepthStencilStateWithDescriptor:dsd];

        /* 2048x2048 directional shadow depth map */
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                      width:BHOP_SHADOW_SIZE
                                                                                     height:BHOP_SHADOW_SIZE
                                                                                  mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        sd.storageMode = MTLStorageModePrivate;
        w.shadowTex = [dev newTextureWithDescriptor:sd];

        /* 1x1 opaque white fallback texture for untextured materials */
        MTLTextureDescriptor *wd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:1
                                                                                     height:1
                                                                                  mipmapped:NO];
        wd.usage = MTLTextureUsageShaderRead;
        w.whiteTex = [dev newTextureWithDescriptor:wd];
        uint8_t white_px[4] = { 255, 255, 255, 255 };
        [w.whiteTex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:white_px bytesPerRow:4];

        NSRect frame = NSMakeRect(100, 100, (CGFloat)width, (CGFloat)height);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        NSWindow *win = [[NSWindow alloc] initWithContentRect:frame
                                                    styleMask:style
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        [win setReleasedWhenClosed:NO];
        NSString *nsTitle = [[NSString alloc] initWithBytes:title length:(NSUInteger)title_len encoding:NSUTF8StringEncoding];
        [win setTitle:(nsTitle ? nsTitle : @"BunnyHopper 3D")];

        BhopMetalWindowDelegate *del = [[BhopMetalWindowDelegate alloc] init];
        [win setDelegate:del];

        NSView *view = [win contentView];
        [view setWantsLayer:YES];
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = dev;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        layer.displaySyncEnabled = YES;
        CGFloat scale = [win backingScaleFactor];
        layer.contentsScale = scale;
        layer.drawableSize = CGSizeMake(width * scale, height * scale);
        [view setLayer:layer];

        [win makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        w.window = win;
        w.delegate = del;
        w.layer = layer;
        return (void *)CFBridgingRetain(w);
    }
}

void bhop_gfx3d_backend_device_info(
    void *handle,
    int32_t *backend_out,
    uint8_t *name_buf,
    int32_t name_cap,
    int32_t *name_len_out,
    uint8_t *vendor_buf,
    int32_t vendor_cap,
    int32_t *vendor_len_out
) {
    if (backend_out) *backend_out = BHOP_GFX3D_BACKEND_METAL;
    if (name_len_out) *name_len_out = 0;
    if (vendor_len_out) *vendor_len_out = 0;
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        const char *dev_name = (w.device && [w.device name]) ? [[w.device name] UTF8String] : "Apple Metal GPU";
        if (dev_name && name_buf && name_cap > 0) {
            int32_t n = (int32_t)strlen(dev_name);
            if (n > name_cap) n = name_cap;
            memcpy(name_buf, dev_name, (size_t)n);
            if (name_len_out) *name_len_out = n;
        }
        const char *vendor = "Apple";
        if (vendor_buf && vendor_cap > 0) {
            int32_t vn = (int32_t)strlen(vendor);
            if (vn > vendor_cap) vn = vendor_cap;
            memcpy(vendor_buf, vendor, (size_t)vn);
            if (vendor_len_out) *vendor_len_out = vn;
        }
    }
}

/* ---- GPU mesh & texture cache uploads ---------------------------------- */

void bhop_gfx3d_backend_upload_mesh(
    void *handle,
    int32_t mesh_id,
    const float *vertex_floats,
    uint32_t vertex_count,
    const uint32_t *indices,
    uint32_t index_count
) {
    if (!handle || !vertex_floats || vertex_count == 0 || !indices || index_count == 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        BhopGpuMesh *gm = [[BhopGpuMesh alloc] init];
        gm.vbuf = [w.device newBufferWithBytes:vertex_floats
                                        length:(NSUInteger)vertex_count * 11 * sizeof(float)
                                       options:MTLResourceStorageModeShared];
        gm.ibuf = [w.device newBufferWithBytes:indices
                                        length:(NSUInteger)index_count * sizeof(uint32_t)
                                       options:MTLResourceStorageModeShared];
        gm.indexCount = index_count;
        w.meshCache[@(mesh_id)] = gm;
    }
}

int32_t bhop_gfx3d_backend_has_mesh(void *handle, int32_t mesh_id) {
    if (!handle) return 0;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    return w.meshCache[@(mesh_id)] != nil ? 1 : 0;
}

void bhop_gfx3d_backend_free_mesh(void *handle, int32_t mesh_id) {
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    [w.meshCache removeObjectForKey:@(mesh_id)];
}

void bhop_gfx3d_backend_upload_texture(
    void *handle,
    int32_t tex_id,
    const uint8_t *rgb_bytes,
    uint32_t width,
    uint32_t height
) {
    if (!handle || !rgb_bytes || width == 0 || height == 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        size_t count = (size_t)width * (size_t)height;
        uint8_t *rgba = (uint8_t *)malloc(count * 4);
        if (!rgba) return;
        for (size_t i = 0; i < count; i++) {
            rgba[i * 4 + 0] = rgb_bytes[i * 3 + 0];
            rgba[i * 4 + 1] = rgb_bytes[i * 3 + 1];
            rgba[i * 4 + 2] = rgb_bytes[i * 3 + 2];
            rgba[i * 4 + 3] = 255;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [w.device newTextureWithDescriptor:td];
        [tex replaceRegion:MTLRegionMake2D(0, 0, width, height)
               mipmapLevel:0
                 withBytes:rgba
               bytesPerRow:(NSUInteger)width * 4];
        free(rgba);
        w.texCache[@(tex_id)] = tex;
    }
}

int32_t bhop_gfx3d_backend_has_texture(void *handle, int32_t tex_id) {
    if (!handle) return 0;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    return w.texCache[@(tex_id)] != nil ? 1 : 0;
}

void bhop_gfx3d_backend_free_texture(void *handle, int32_t tex_id) {
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    [w.texCache removeObjectForKey:@(tex_id)];
}

void bhop_gfx3d_backend_upload_instances(
    void *handle,
    const float *inst_pos_scale,
    const float *inst_color,
    uint32_t instance_count
) {
    if (!handle || !inst_pos_scale || !inst_color || instance_count == 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    w->use_ext_inst = NO;
    w.extPosBuf = nil;
    w.extColBuf = nil;
    ensure_inst_buffers(w, instance_count);
    uint32_t slot = w->frame_slot % BHOP_IN_FLIGHT;
    size_t bytes = (size_t)instance_count * 4 * sizeof(float);
    memcpy([w.instPosBufs[slot] contents], inst_pos_scale, bytes);
    memcpy([w.instColBufs[slot] contents], inst_color, bytes);
}

int32_t bhop_gfx3d_backend_upload_instances_external(
    void *handle,
    void *pos_gpu_handle,
    void *col_gpu_handle,
    uint32_t instance_count
) {
    if (!handle || !pos_gpu_handle || !col_gpu_handle || instance_count == 0) return -1;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    id<MTLBuffer> pbuf = (__bridge id<MTLBuffer>)pos_gpu_handle;
    id<MTLBuffer> cbuf = (__bridge id<MTLBuffer>)col_gpu_handle;
    size_t need = (size_t)instance_count * 4 * sizeof(float);
    if ([pbuf length] < need || [cbuf length] < need) return -1;
    w.extPosBuf = pbuf;
    w.extColBuf = cbuf;
    w->use_ext_inst = YES;
    return 0;
}

int32_t bhop_gfx3d_backend_set_shader(void *handle, int32_t shader_lang, const uint8_t *src, int32_t src_len) {
    if (!handle || shader_lang != BHOP_GFX3D_SHADER_MSL || !src || src_len <= 0) return -1;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    return compile_pipeline(w, (const char *)src, src_len);
}

static int32_t map_event_key(NSEvent *ev) {
    NSString *chars = [ev charactersIgnoringModifiers];
    if (!chars || [chars length] == 0) return 0;
    unichar u = [chars characterAtIndex:0];
    if (u == NSLeftArrowFunctionKey) return BHOP_GFX3D_KEY_LEFT;
    if (u == NSRightArrowFunctionKey) return BHOP_GFX3D_KEY_RIGHT;
    if (u == NSUpArrowFunctionKey) return BHOP_GFX3D_KEY_UP;
    if (u == NSDownArrowFunctionKey) return BHOP_GFX3D_KEY_DOWN;
    int32_t ch = (int32_t)u;
    if (ch >= 'A' && ch <= 'Z') ch = ch - 'A' + 'a';
    return ch;
}

int32_t bhop_gfx3d_backend_is_key_down(void *handle, int32_t ascii_key) {
    if (!handle || ascii_key < 0 || ascii_key >= 256) return 0;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    return w->key_held[ascii_key] ? 1 : 0;
}

void bhop_gfx3d_backend_set_title(void *handle, const uint8_t *title, int32_t title_len) {
    if (!handle || !title || title_len <= 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        NSString *nsTitle = [[NSString alloc] initWithBytes:title length:(NSUInteger)title_len encoding:NSUTF8StringEncoding];
        if (nsTitle && w.window) {
            [w.window setTitle:nsTitle];
        }
    }
}

int32_t bhop_gfx3d_backend_poll(void *handle, int32_t *kind_out, int32_t *key_out, float *dx_out, float *dy_out) {
    if (!handle) return 0;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        NSEvent *ev = nil;
        while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                        untilDate:[NSDate distantPast]
                                           inMode:NSDefaultRunLoopMode
                                          dequeue:YES]) != nil) {
            NSEventType t = [ev type];
            if (t == NSEventTypeKeyDown) {
                int32_t ch = map_event_key(ev);
                if (ch >= 0 && ch < 256) w->key_held[ch] = 1;
                if (![ev isARepeat]) {
                    BhopGfx3dEvent ke = { 1, ch, 0.0f, 0.0f };
                    push_event(w, ke);
                }
                continue;
            } else if (t == NSEventTypeKeyUp) {
                int32_t ch = map_event_key(ev);
                if (ch >= 0 && ch < 256) w->key_held[ch] = 0;
                continue;
            } else if (t == NSEventTypeLeftMouseDown) {
                if ([ev modifierFlags] & NSEventModifierFlagShift) {
                    w->panning = YES;
                } else {
                    w->dragging = YES;
                }
            } else if (t == NSEventTypeLeftMouseUp) {
                w->dragging = NO;
                w->panning = NO;
            } else if (t == NSEventTypeRightMouseDown) {
                w->panning = YES;
            } else if (t == NSEventTypeRightMouseUp) {
                w->panning = NO;
            } else if (t == NSEventTypeLeftMouseDragged) {
                if (w->panning) {
                    BhopGfx3dEvent pe = { 5, 0, (float)[ev deltaX], (float)[ev deltaY] };
                    push_event(w, pe);
                } else if (w->dragging) {
                    BhopGfx3dEvent me = { 2, 0, (float)[ev deltaX], (float)[ev deltaY] };
                    push_event(w, me);
                }
            } else if (t == NSEventTypeRightMouseDragged && w->panning) {
                BhopGfx3dEvent pe = { 5, 0, (float)[ev deltaX], (float)[ev deltaY] };
                push_event(w, pe);
            } else if (t == NSEventTypeScrollWheel) {
                float scale = [ev hasPreciseScrollingDeltas] ? 0.04f : 0.45f;
                BhopGfx3dEvent se = { 3, 0, (float)[ev scrollingDeltaX] * scale, (float)[ev scrollingDeltaY] * scale };
                push_event(w, se);
            }
            [NSApp sendEvent:ev];
        }
        if (w.delegate.didResize) {
            w.delegate.didResize = NO;
            uint32_t pw = 1, ph = 1;
            bhop_gfx3d_backend_size(handle, &pw, &ph);
            BhopGfx3dEvent re = { BHOP_GFX3D_EVENT_RESIZED, 0, (float)pw, (float)ph };
            push_event(w, re);
        }
        if (w.delegate.shouldClose) {
            BhopGfx3dEvent ce = { BHOP_GFX3D_EVENT_CLOSE, 0, 0.0f, 0.0f };
            push_event(w, ce);
            w.delegate.shouldClose = NO;
        }
    }
    if (w->ev_count == 0) return 0;
    BhopGfx3dEvent out = w->events[w->ev_head];
    w->ev_head = (w->ev_head + 1) % BHOP_EVENT_CAP;
    w->ev_count--;
    if (kind_out) *kind_out = out.kind;
    if (key_out) *key_out = out.key_code;
    if (dx_out) *dx_out = out.dx;
    if (dy_out) *dy_out = out.dy;
    return 1;
}

void bhop_gfx3d_backend_size(void *handle, uint32_t *w_out, uint32_t *h_out) {
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        NSRect b = [[w.window contentView] bounds];
        CGFloat scale = [w.window backingScaleFactor];
        uint32_t pw = (uint32_t)(b.size.width * scale);
        uint32_t ph = (uint32_t)(b.size.height * scale);
        if (pw == 0) pw = 1;
        if (ph == 0) ph = 1;
        w.layer.drawableSize = CGSizeMake(pw, ph);
        if (w_out) *w_out = pw;
        if (h_out) *h_out = ph;
    }
}

void bhop_gfx3d_backend_logical_size(void *handle, float *w_out, float *h_out) {
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        NSRect b = [[w.window contentView] bounds];
        float lw = (float)b.size.width;
        float lh = (float)b.size.height;
        if (lw < 1.0f) lw = 1.0f;
        if (lh < 1.0f) lh = 1.0f;
        if (w_out) *w_out = lw;
        if (h_out) *h_out = lh;
    }
}

void bhop_gfx3d_backend_hud_rect(
    void *handle,
    float x, float y, float width, float height,
    float r, float g, float b, float a
) {
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        BhopHudItem *item = [[BhopHudItem alloc] init];
        item.kind = 0;
        item.x = x; item.y = y; item.w = width; item.h = height;
        item.r = r; item.g = g; item.b = b; item.a = a;
        [w.hudItems addObject:item];
    }
}

void bhop_gfx3d_backend_hud_text(
    void *handle,
    float x, float y, float size,
    float r, float g, float b, float a,
    const uint8_t *text,
    int32_t text_len
) {
    if (!handle || !text || text_len <= 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        NSString *ns = [[NSString alloc] initWithBytes:text length:(NSUInteger)text_len encoding:NSUTF8StringEncoding];
        if (!ns || ns.length == 0) return;
        BhopHudItem *item = [[BhopHudItem alloc] init];
        item.kind = 1;
        item.x = x; item.y = y; item.fontSize = size;
        item.r = r; item.g = g; item.b = b; item.a = a;
        item.text = ns;
        [w.hudItems addObject:item];
    }
}

static BhopTextGlyphTex *get_or_rasterize_text(BhopMetalWin *w, NSString *text, float logical_size, CGFloat scale) {
    int px_size = (int)(logical_size * (float)scale + 0.5f);
    if (px_size < 8) px_size = 8;
    NSString *key = [NSString stringWithFormat:@"%d:%@", px_size, text];
    BhopTextGlyphTex *cached = w.textCache[key];
    if (cached) return cached;

    if (w.textCache.count > 256) {
        [w.textCache removeAllObjects];
    }

    CTFontRef font = CTFontCreateWithName(CFSTR("Menlo-Bold"), (CGFloat)px_size, NULL);
    if (!font) {
        font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)px_size, NULL);
    }
    if (!font) return nil;

    CGColorRef whiteColor = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 1.0);
    NSDictionary *attrs = @{
        (__bridge NSString *)kCTFontAttributeName: (__bridge id)font,
        (__bridge NSString *)kCTForegroundColorAttributeName: (__bridge id)whiteColor,
    };
    NSAttributedString *attrStr = [[NSAttributedString alloc] initWithString:text attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attrStr);
    CGFloat ascent = 0, descent = 0, leading = 0;
    double typWidth = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);

    int pad = 2;
    size_t bw = (size_t)ceil(typWidth) + (size_t)(pad * 2);
    size_t bh = (size_t)ceil(ascent + descent) + (size_t)(pad * 2);
    if (bw < 2) bw = 2;
    if (bh < 2) bh = 2;

    uint8_t *buf = (uint8_t *)calloc(bw * bh, 4);
    if (!buf) {
        CFRelease(line);
        CGColorRelease(whiteColor);
        CFRelease(font);
        return nil;
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        buf, bw, bh, 8, bw * 4, cs,
        (CGBitmapInfo)(kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big)
    );
    CGContextSetAllowsAntialiasing(ctx, true);
    CGContextSetShouldAntialias(ctx, true);
    CGContextSetTextPosition(ctx, (CGFloat)pad, descent + (CGFloat)pad);
    CTLineDraw(line, ctx);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:bw
                                                                                 height:bh
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [w.device newTextureWithDescriptor:td];
    [tex replaceRegion:MTLRegionMake2D(0, 0, bw, bh) mipmapLevel:0 withBytes:buf bytesPerRow:bw * 4];

    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(buf);
    CFRelease(line);
    CGColorRelease(whiteColor);
    CFRelease(font);

    BhopTextGlyphTex *entry = [[BhopTextGlyphTex alloc] init];
    entry.tex = tex;
    entry.logicalW = (float)bw / (float)scale;
    entry.logicalH = (float)bh / (float)scale;
    w.textCache[key] = entry;
    return entry;
}

/* ---- Shadow pass (uses cached GPU meshes & persistent instance buffers) - */

int32_t bhop_gfx3d_backend_begin_shadow(void *handle) {
    if (!handle) return -1;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        dispatch_semaphore_wait(w->in_flight_sem, DISPATCH_TIME_FOREVER);
        w->sem_acquired = YES;

        uint32_t pw = 1, ph = 1;
        bhop_gfx3d_backend_size(handle, &pw, &ph);
        ensure_render_targets(w, pw, ph);

        id<CAMetalDrawable> drawable = [w.layer nextDrawable];
        if (!drawable) {
            w->sem_acquired = NO;
            dispatch_semaphore_signal(w->in_flight_sem);
            return -2;
        }

        id<MTLCommandBuffer> cb = [w.queue commandBuffer];
        w.drawable = drawable;
        w.cmdBuf = cb;

        MTLRenderPassDescriptor *srpd = [MTLRenderPassDescriptor renderPassDescriptor];
        srpd.depthAttachment.texture = w.shadowTex;
        srpd.depthAttachment.loadAction = MTLLoadActionClear;
        srpd.depthAttachment.storeAction = MTLStoreActionStore;
        srpd.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> senc = [cb renderCommandEncoderWithDescriptor:srpd];
        [senc setDepthStencilState:w.depthState];
        [senc setCullMode:MTLCullModeBack];
        [senc setFrontFacingWinding:MTLWindingCounterClockwise];
        [senc setDepthBias:2.0f slopeScale:2.0f clamp:0.0f];
        w.shadowEncoder = senc;
        return 0;
    }
}

void bhop_gfx3d_backend_draw_shadow_cached(void *handle, int32_t mesh_id, const float *uniforms_floats) {
    if (!handle || !uniforms_floats) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    if (!w.shadowEncoder || !w.shadowPipeline) return;
    BhopGpuMesh *gm = w.meshCache[@(mesh_id)];
    if (!gm) return;
    [w.shadowEncoder setRenderPipelineState:w.shadowPipeline];
    [w.shadowEncoder setVertexBuffer:gm.vbuf offset:0 atIndex:0];
    [w.shadowEncoder setVertexBytes:uniforms_floats length:sizeof(BhopGfx3dDrawUniforms) atIndex:1];
    [w.shadowEncoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                indexCount:(NSUInteger)gm.indexCount
                                 indexType:MTLIndexTypeUInt32
                               indexBuffer:gm.ibuf
                         indexBufferOffset:0];
}

// Keep the original instance indices for animation and the shared GPU streams.
int32_t bhop_gfx3d_backend_instance_lists(void *handle, const uint32_t *near_ids, uint32_t n,
    const uint32_t *far_ids, uint32_t f, uint32_t count, int32_t proxy_shadow) {
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    if (!w || n > count || f > count - n) return -1;
    id<MTLBuffer> ids = [w.device newBufferWithLength:MAX(1u, n + f) * sizeof(uint32_t)
                                          options:MTLResourceStorageModeShared];
    if (!ids) return -1;
    uint32_t *dst = ids.contents;
    if (n) memcpy(dst, near_ids, n * sizeof(uint32_t));
    if (f) memcpy(dst + n, far_ids, f * sizeof(uint32_t));
    w.nearCount = n;
    w.farCount = f;
    w.proxyShadow = proxy_shadow != 0;
    w.lodIDs = ids;
    return 0;
}

void bhop_gfx3d_backend_end_lod(void *handle) {
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    w.lodIDs = nil;
}

void bhop_gfx3d_backend_draw_shadow_instanced_cached(
    void *handle,
    int32_t mesh_id,
    const float *uniforms_floats,
    uint32_t instance_count
) {
    if (!handle || !uniforms_floats || instance_count == 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    if (!w.shadowEncoder || !w.shadowInstancedPipeline) return;
    id<MTLBuffer> pbuf = nil;
    id<MTLBuffer> cbuf = nil;
    if (w->use_ext_inst && w.extPosBuf && w.extColBuf) {
        pbuf = w.extPosBuf;
        cbuf = w.extColBuf;
    } else {
        uint32_t slot = w->frame_slot % BHOP_IN_FLIGHT;
        if (w.instPosBufs.count <= slot || w.instColBufs.count <= slot) return;
        pbuf = w.instPosBufs[slot];
        cbuf = w.instColBufs[slot];
    }
    if (w.lodIDs && w.proxyShadow) mesh_id = -2;
    BhopGpuMesh *gm = w.meshCache[@(mesh_id)];
    if (!gm) return;
    [w.shadowEncoder setRenderPipelineState:w.shadowInstancedPipeline];
    [w.shadowEncoder setVertexBuffer:gm.vbuf offset:0 atIndex:0];
    [w.shadowEncoder setVertexBytes:uniforms_floats length:sizeof(BhopGfx3dDrawUniforms) atIndex:1];
    [w.shadowEncoder setVertexBuffer:pbuf offset:0 atIndex:2];
    [w.shadowEncoder setVertexBuffer:cbuf offset:0 atIndex:3];
    [w.shadowEncoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                indexCount:(NSUInteger)gm.indexCount
                                 indexType:MTLIndexTypeUInt32
                               indexBuffer:gm.ibuf
                         indexBufferOffset:0
                             instanceCount:(NSUInteger)instance_count];
}

/* ---- Main 4x MSAA PBR pass --------------------------------------------- */

int32_t bhop_gfx3d_backend_begin_frame(void *handle, float r, float g, float b) {
    if (!handle) return -1;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    @autoreleasepool {
        if (w.shadowEncoder) {
            [w.shadowEncoder endEncoding];
            w.shadowEncoder = nil;
        }
        if (!w.cmdBuf || !w.drawable) {
            uint32_t pw = 1, ph = 1;
            bhop_gfx3d_backend_size(handle, &pw, &ph);
            ensure_render_targets(w, pw, ph);
            id<CAMetalDrawable> drawable = [w.layer nextDrawable];
            if (!drawable) return -2;
            w.drawable = drawable;
            w.cmdBuf = [w.queue commandBuffer];
        }

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = w.msaaColorTex;
        rpd.colorAttachments[0].resolveTexture = w.drawable.texture;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
        rpd.depthAttachment.texture = w.depthTex;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [w.cmdBuf renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:w.pipeline];
        [enc setDepthStencilState:w.depthState];
        [enc setCullMode:MTLCullModeBack];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setFragmentTexture:w.shadowTex atIndex:0];
        [enc setFragmentTexture:w.whiteTex atIndex:1];
        w.encoder = enc;
        return 0;
    }
}

void bhop_gfx3d_backend_draw_cached(
    void *handle,
    int32_t mesh_id,
    const float *uniforms_floats,
    int32_t tex_id,
    int32_t wireframe
) {
    if (!handle || !uniforms_floats) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    if (!w.encoder) return;
    BhopGpuMesh *gm = w.meshCache[@(mesh_id)];
    if (!gm) return;
    id<MTLTexture> tex = (tex_id >= 0 && w.texCache[@(tex_id)]) ? w.texCache[@(tex_id)] : w.whiteTex;
    [w.encoder setRenderPipelineState:w.pipeline];
    [w.encoder setTriangleFillMode:(wireframe ? MTLTriangleFillModeLines : MTLTriangleFillModeFill)];
    [w.encoder setVertexBuffer:gm.vbuf offset:0 atIndex:0];
    [w.encoder setVertexBytes:uniforms_floats length:sizeof(BhopGfx3dDrawUniforms) atIndex:1];
    [w.encoder setFragmentBytes:uniforms_floats length:sizeof(BhopGfx3dDrawUniforms) atIndex:1];
    [w.encoder setFragmentTexture:tex atIndex:1];
    [w.encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                          indexCount:(NSUInteger)gm.indexCount
                           indexType:MTLIndexTypeUInt32
                         indexBuffer:gm.ibuf
                   indexBufferOffset:0];
}

void bhop_gfx3d_backend_draw_instanced_cached(
    void *handle,
    int32_t mesh_id,
    const float *uniforms_floats,
    int32_t tex_id,
    uint32_t instance_count,
    int32_t wireframe
) {
    if (!handle || !uniforms_floats || instance_count == 0) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    if (!w.encoder || !w.instancedPipeline) return;
    id<MTLBuffer> pbuf = nil;
    id<MTLBuffer> cbuf = nil;
    if (w->use_ext_inst && w.extPosBuf && w.extColBuf) {
        pbuf = w.extPosBuf;
        cbuf = w.extColBuf;
    } else {
        uint32_t slot = w->frame_slot % BHOP_IN_FLIGHT;
        if (w.instPosBufs.count <= slot || w.instColBufs.count <= slot) return;
        pbuf = w.instPosBufs[slot];
        cbuf = w.instColBufs[slot];
    }
    BhopGpuMesh *gm = w.meshCache[@(mesh_id)];
    if (!gm) return;
    id<MTLTexture> tex = (tex_id >= 0 && w.texCache[@(tex_id)]) ? w.texCache[@(tex_id)] : w.whiteTex;
    [w.encoder setRenderPipelineState:w.instancedPipeline];
    [w.encoder setTriangleFillMode:(wireframe ? MTLTriangleFillModeLines : MTLTriangleFillModeFill)];
    [w.encoder setVertexBytes:uniforms_floats length:sizeof(BhopGfx3dDrawUniforms) atIndex:1];
    [w.encoder setVertexBuffer:pbuf offset:0 atIndex:2];
    [w.encoder setVertexBuffer:cbuf offset:0 atIndex:3];
    [w.encoder setFragmentBytes:uniforms_floats length:sizeof(BhopGfx3dDrawUniforms) atIndex:1];
    [w.encoder setFragmentTexture:tex atIndex:1];
    uint32_t indexed = w.lodIDs != nil;
    [w.encoder setVertexBytes:&indexed length:sizeof(indexed) atIndex:5];
    for (int pass = 0; pass < (indexed ? 2 : 1); ++pass) {
        uint32_t n = indexed ? (pass ? w.farCount : w.nearCount) : instance_count;
        if (!n) continue;
        if (pass) gm = w.meshCache[@(-2)];
        if (!gm) continue;
        [w.encoder setVertexBuffer:gm.vbuf offset:0 atIndex:0];
        [w.encoder setVertexBuffer:(indexed ? w.lodIDs : pbuf)
                            offset:(pass ? w.nearCount * sizeof(uint32_t) : 0) atIndex:4];
        [w.encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                              indexCount:gm.indexCount indexType:MTLIndexTypeUInt32
                             indexBuffer:gm.ibuf indexBufferOffset:0 instanceCount:n];
    }
}

void bhop_gfx3d_backend_end_frame(void *handle) {
    if (!handle) return;
    BhopMetalWin *w = (__bridge BhopMetalWin *)handle;
    if (!w.encoder || !w.cmdBuf || !w.drawable) return;
    @autoreleasepool {
        [w.encoder endEncoding];
        if (w.hudItems.count > 0 && w.hudPipeline) {
            NSRect b = [[w.window contentView] bounds];
            CGFloat scale = [w.window backingScaleFactor];
            if (scale < 1.0) scale = 1.0;
            float screenSize[2] = { (float)b.size.width, (float)b.size.height };
            if (screenSize[0] < 1.0f) screenSize[0] = 1.0f;
            if (screenSize[1] < 1.0f) screenSize[1] = 1.0f;

            MTLRenderPassDescriptor *hrpd = [MTLRenderPassDescriptor renderPassDescriptor];
            hrpd.colorAttachments[0].texture = w.drawable.texture;
            hrpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
            hrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> henc = [w.cmdBuf renderCommandEncoderWithDescriptor:hrpd];
            [henc setRenderPipelineState:w.hudPipeline];
            [henc setVertexBytes:screenSize length:sizeof(screenSize) atIndex:1];

            for (BhopHudItem *item in w.hudItems) {
                id<MTLTexture> tex = w.whiteTex;
                float qx = item.x;
                float qy = item.y;
                float qw = item.w;
                float qh = item.h;
                if (item.kind == 1) {
                    BhopTextGlyphTex *gt = get_or_rasterize_text(w, item.text, item.fontSize, scale);
                    if (!gt || !gt.tex) continue;
                    tex = gt.tex;
                    qw = gt.logicalW;
                    qh = gt.logicalH;
                }
                float r = item.r, g = item.g, bl = item.b, a = item.a;
                BhopHudVertex verts[6] = {
                    { qx,      qy,      0.0f, 0.0f, r, g, bl, a },
                    { qx + qw, qy,      1.0f, 0.0f, r, g, bl, a },
                    { qx,      qy + qh, 0.0f, 1.0f, r, g, bl, a },
                    { qx + qw, qy,      1.0f, 0.0f, r, g, bl, a },
                    { qx + qw, qy + qh, 1.0f, 1.0f, r, g, bl, a },
                    { qx,      qy + qh, 0.0f, 1.0f, r, g, bl, a },
                };
                [henc setVertexBytes:verts length:sizeof(verts) atIndex:0];
                [henc setFragmentTexture:tex atIndex:0];
                [henc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [henc endEncoding];
        }
        [w.hudItems removeAllObjects];
        [w.cmdBuf presentDrawable:w.drawable];
        if (w->sem_acquired) {
            dispatch_semaphore_t sem = w->in_flight_sem;
            w->sem_acquired = NO;
            [w.cmdBuf addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull cb) {
                (void)cb;
                dispatch_semaphore_signal(sem);
            }];
        }
        BOOL wait_ext = w->use_ext_inst;
        [w.cmdBuf commit];
        if (wait_ext) {
            /* Ensure external compute-owned buffers are done being read before next compute step */
            [w.cmdBuf waitUntilCompleted];
        }
        w->frame_slot = (w->frame_slot + 1) % BHOP_IN_FLIGHT;
        w->use_ext_inst = NO;
        w.extPosBuf = nil;
        w.extColBuf = nil;
        w.encoder = nil;
        w.cmdBuf = nil;
        w.drawable = nil;
    }
}

void bhop_gfx3d_backend_close(void *handle) {
    if (!handle) return;
    @autoreleasepool {
        BhopMetalWin *w = (BhopMetalWin *)CFBridgingRelease(handle);
        if (w.shadowEncoder) {
            [w.shadowEncoder endEncoding];
            w.shadowEncoder = nil;
        }
        if (w.encoder) {
            [w.encoder endEncoding];
            w.encoder = nil;
        }
        if (w->sem_acquired) {
            w->sem_acquired = NO;
            dispatch_semaphore_signal(w->in_flight_sem);
        }
        /* Wait briefly for in-flight GPU work before releasing buffers */
        for (int i = 0; i < BHOP_IN_FLIGHT; i++) {
            dispatch_semaphore_wait(w->in_flight_sem, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC));
        }
        for (int i = 0; i < BHOP_IN_FLIGHT; i++) {
            dispatch_semaphore_signal(w->in_flight_sem);
        }
        w.cmdBuf = nil;
        w.drawable = nil;
        if (w.window) {
            [w.window setDelegate:nil];
            [w.window orderOut:nil];
            w.window = nil;
        }
        w.delegate = nil;
        w.layer = nil;
        w.textCache = nil;
        w.hudItems = nil;
        w.hudPipeline = nil;
        w.meshCache = nil;
        w.texCache = nil;
        w.instPosBufs = nil;
        w.instColBufs = nil;
        w.extPosBuf = nil;
        w.extColBuf = nil;
        w.whiteTex = nil;
        w.shadowTex = nil;
        w.msaaColorTex = nil;
        w.depthTex = nil;
        w.depthState = nil;
        w.shadowInstancedPipeline = nil;
        w.shadowPipeline = nil;
        w.instancedPipeline = nil;
        w.pipeline = nil;
        w.queue = nil;
        w.device = nil;
    }
}
