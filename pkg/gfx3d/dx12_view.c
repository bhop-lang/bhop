/* Win32/D3D12 implementation of the gfx3d frame and resource ABI. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"

#define DROP(p)                                                                                              \
    do {                                                                                                     \
        if (p) {                                                                                             \
            IUnknown_Release((IUnknown *)(p));                                                               \
            (p) = NULL;                                                                                      \
        }                                                                                                    \
    } while (0)
#define CHECK(call)                                                                                          \
    do {                                                                                                     \
        HRESULT hr_ = (call);                                                                                \
        if (FAILED(hr_)) {                                                                                   \
            fprintf(stderr, "gfx3d: %s failed (0x%08lx)\n", #call, (unsigned long)hr_);                      \
            goto fail;                                                                                       \
        }                                                                                                    \
    } while (0)
#define COLOR DXGI_FORMAT_B8G8R8A8_UNORM
#define DEPTH DXGI_FORMAT_D32_FLOAT
enum { SHADOW_SIZE = 2048, UNIFORM_STRIDE = 512, UNIFORMS_PER_PAGE = 128 };

typedef struct Mesh {
    struct Mesh *next;
    int id;
    ID3D12Resource *vertices, *indices;
    UINT count;
    D3D12_VERTEX_BUFFER_VIEW vb;
    D3D12_INDEX_BUFFER_VIEW ib;
} Mesh;
typedef struct Texture {
    struct Texture *next;
    int id;
    ID3D12Resource *resource;
    ID3D12DescriptorHeap *views;
} Texture;
typedef struct Page {
    struct Page *next;
    ID3D12Resource *buffer;
    BYTE *data;
} Page;
typedef struct {
    HWND hwnd;
    BhopGfx3dEvent event;
    POINT mouse;
    IDXGISwapChain3 *swap;
    DXGI_ADAPTER_DESC adapter;
    ID3D12Device *dev;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    HANDLE ready;
    UINT64 serial;
    ID3D12DescriptorHeap *rtvs, *dsvs;
    ID3D12Resource *back[2], *color, *depth, *shadow;
    UINT width, height, samples, index;
    ID3D12RootSignature *root;
    ID3D12PipelineState *pso[2][3]; /* regular/instanced; solid/wire/shadow */
    ID3D12Resource *visible;
    UINT *visible_data;
    UINT visible_capacity, near_count, far_count;
    BOOL indexed_instances, proxy_shadow;
    Mesh *meshes;
    Texture *textures;
    ID3D12Resource *positions, *colors;
    UINT instances;
    Page *pages;
    UINT uniforms;
    BOOL failed, main_pass, reported_failure;
} Window;

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Window *w = (Window *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        w = ((CREATESTRUCTW *)lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)w);
    }
    if (!w)
        return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_CLOSE:
        w->event.kind = BHOP_GFX3D_EVENT_CLOSE;
        return 0;
    case WM_SIZE:
        w->event = (BhopGfx3dEvent){BHOP_GFX3D_EVENT_RESIZED, 0, LOWORD(lp), HIWORD(lp)};
        return 0;
    case WM_KEYDOWN:
        w->event = (BhopGfx3dEvent){BHOP_GFX3D_EVENT_KEYDOWN, (int)(wp >= 'A' && wp <= 'Z' ? wp + 32 : wp)};
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
        SetCapture(hwnd);
        w->mouse = (POINT){GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        return 0;
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
        ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE: {
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (wp & (MK_LBUTTON | MK_RBUTTON))
            w->event = (BhopGfx3dEvent){wp & MK_RBUTTON ? BHOP_GFX3D_EVENT_PAN : BHOP_GFX3D_EVENT_MOUSE_DRAG, 0,
                                       p.x - w->mouse.x, p.y - w->mouse.y};
        w->mouse = p;
        return 0;
    }
    case WM_MOUSEWHEEL:
        w->event =
            (BhopGfx3dEvent){BHOP_GFX3D_EVENT_SCROLL, 0, 0, (float)GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA};
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu(Window *w, ID3D12DescriptorHeap *heap, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                       UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &h);
    h.ptr += (SIZE_T)i * ID3D12Device_GetDescriptorHandleIncrementSize(w->dev, type);
    return h;
}
static ID3D12DescriptorHeap *heap(Window *w, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, BOOL visible) {
    D3D12_DESCRIPTOR_HEAP_DESC desc = {.Type = type,
                                       .NumDescriptors = count,
                                       .Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0};
    ID3D12DescriptorHeap *h = NULL;
    CHECK(ID3D12Device_CreateDescriptorHeap(w->dev, &desc, &IID_ID3D12DescriptorHeap, (void **)&(h)));
fail:
    return h;
}
static void barrier(Window *w, ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    b.Transition =
        (D3D12_RESOURCE_TRANSITION_BARRIER){r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    ID3D12GraphicsCommandList_ResourceBarrier(w->list, 1, &b);
}
static BOOL submit(Window *w) {
    CHECK(ID3D12GraphicsCommandList_Close(w->list));
    ID3D12CommandList *cmd = (ID3D12CommandList *)w->list;
    ID3D12CommandQueue_ExecuteCommandLists(w->queue, 1, &cmd);
    CHECK(ID3D12CommandQueue_Signal(w->queue, w->fence, ++w->serial));
    CHECK(ID3D12Fence_SetEventOnCompletion(w->fence, w->serial, w->ready));
    if (WaitForSingleObject(w->ready, INFINITE) != WAIT_OBJECT_0)
        goto fail;
    CHECK(ID3D12Device_GetDeviceRemovedReason(w->dev));
    return TRUE;
fail:
    w->failed = TRUE;
    return FALSE;
}
static BOOL begin(Window *w) {
    CHECK(ID3D12CommandAllocator_Reset(w->alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(w->list, w->alloc, NULL));
    return TRUE;
fail:
    w->failed = TRUE;
    return FALSE;
}
static ID3D12Resource *resource(Window *w, D3D12_HEAP_TYPE type, D3D12_RESOURCE_DESC desc,
                                D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear) {
    D3D12_HEAP_PROPERTIES props = {.Type = type, .CreationNodeMask = 1, .VisibleNodeMask = 1};
    ID3D12Resource *r = NULL;
    CHECK(ID3D12Device_CreateCommittedResource(w->dev, &props, 0, &desc, state, clear, &IID_ID3D12Resource,
                                               (void **)&(r)));
fail:
    return r;
}
static ID3D12Resource *upload(Window *w, SIZE_T size, const void *data, BYTE **mapped) {
    D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                             .Width = size,
                             .Height = 1,
                             .DepthOrArraySize = 1,
                             .MipLevels = 1,
                             .SampleDesc = {1, 0},
                             .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *r = resource(w, D3D12_HEAP_TYPE_UPLOAD, d, D3D12_RESOURCE_STATE_GENERIC_READ, NULL);
    if (!r)
        return NULL;
    BYTE *p;
    D3D12_RANGE empty = {0, 0};
    CHECK(ID3D12Resource_Map(r, 0, &empty, (void **)&p));
    if (data)
        memcpy(p, data, size);
    if (mapped)
        *mapped = p;
    else
        ID3D12Resource_Unmap(r, 0, NULL);
    return r;
fail:
    DROP(r);
    return NULL;
}
static ID3D12Resource *image(Window *w, UINT width, UINT height, UINT samples, DXGI_FORMAT fmt,
                             D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                             .Width = width,
                             .Height = height,
                             .DepthOrArraySize = 1,
                             .MipLevels = 1,
                             .Format = fmt,
                             .SampleDesc = {samples, 0},
                             .Flags = flags};
    D3D12_CLEAR_VALUE clear = {.Format = DEPTH, .DepthStencil = {1, 0}};
    return resource(w, D3D12_HEAP_TYPE_DEFAULT, d, state,
                    flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL ? &clear : NULL);
}
static void free_targets(Window *w) {
    DROP(w->back[0]);
    DROP(w->back[1]);
    DROP(w->color);
    DROP(w->depth);
}
static BOOL targets(Window *w, UINT width, UINT height) {
    if (w->width == width && w->height == height)
        return TRUE;
    free_targets(w);
    CHECK(IDXGISwapChain3_ResizeBuffers(w->swap, 2, width, height, COLOR, 0));
    for (UINT i = 0; i < 2; i++) {
        CHECK(IDXGISwapChain3_GetBuffer(w->swap, i, &IID_ID3D12Resource, (void **)&(w->back[i])));
        ID3D12Device_CreateRenderTargetView(w->dev, w->back[i], NULL,
                                            cpu(w, w->rtvs, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, i));
    }
    if (w->samples > 1) {
        w->color = image(w, width, height, w->samples, COLOR, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!w->color)
            goto fail;
        ID3D12Device_CreateRenderTargetView(w->dev, w->color, NULL,
                                            cpu(w, w->rtvs, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2));
    }
    w->depth = image(w, width, height, w->samples, DEPTH, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                     D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (!w->depth)
        goto fail;
    ID3D12Device_CreateDepthStencilView(w->dev, w->depth, NULL,
                                        cpu(w, w->dsvs, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 0));
    w->width = width;
    w->height = height;
    return TRUE;
fail:
    w->failed = TRUE;
    return FALSE;
}

static BOOL root_signature(Window *w) {
    D3D12_DESCRIPTOR_RANGE range = {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, .NumDescriptors = 2};
    D3D12_ROOT_PARAMETER p[6] = {0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = (D3D12_ROOT_DESCRIPTOR_TABLE){1, &range};
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    for (UINT i = 2; i < 5; i++) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[i].Descriptor.ShaderRegister = i;
        p[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[5].Constants.ShaderRegister = 1;
    p[5].Constants.Num32BitValues = 1;
    p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_STATIC_SAMPLER_DESC s[3] = {0};
    for (UINT i = 0; i < 2; i++) {
        s[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        s[i].AddressU = s[i].AddressV = s[i].AddressW =
            i ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s[i].MaxAnisotropy = 1;
        s[i].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        s[i].MaxLOD = D3D12_FLOAT32_MAX;
        s[i].ShaderRegister = i;
        s[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    s[2] = s[0];
    s[2].ShaderRegister = 2;
    s[2].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    s[2].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    D3D12_ROOT_SIGNATURE_DESC d = {6, p, 3, s, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ID3DBlob *b = NULL;
    CHECK(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &b, NULL));
    HRESULT hr = ID3D12Device_CreateRootSignature(w->dev, 0, ID3D10Blob_GetBufferPointer(b),
                                                  ID3D10Blob_GetBufferSize(b), &IID_ID3D12RootSignature,
                                                  (void **)&(w->root));
    DROP(b);
    CHECK(hr);
    return TRUE;
fail:
    return FALSE;
}
static ID3DBlob *compile(const BYTE *src, int len, const char *entry, const char *profile, BOOL inst,
                         BOOL shadow) {
    D3D_SHADER_MACRO defs[3] = {0};
    UINT n = 0;
    if (inst)
        defs[n++] = (D3D_SHADER_MACRO){"INSTANCED", "1"};
    if (shadow)
        defs[n++] = (D3D_SHADER_MACRO){"SHADOW", "1"};
    ID3DBlob *code = NULL, *errors = NULL;
    HRESULT hr = D3DCompile(src, len, "gfx3d", defs, NULL, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            &code, &errors);
    if (errors) {
        fwrite(ID3D10Blob_GetBufferPointer(errors), 1, ID3D10Blob_GetBufferSize(errors), stderr);
        DROP(errors);
    }
    return SUCCEEDED(hr) ? code : NULL;
}
static D3D12_SHADER_BYTECODE bytecode(ID3DBlob *b) {
    return (D3D12_SHADER_BYTECODE){ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b)};
}
int32_t bhop_gfx3d_backend_set_shader(void *handle, int32_t lang, const uint8_t *src, int32_t len) {
    Window *w = handle;
    if (lang != BHOP_GFX3D_SHADER_HLSL || len <= 0)
        return -1;
    ID3D12PipelineState *next[2][3] = {0};
    ID3DBlob *ps = compile(src, len, "pixel_main", "ps_5_1", FALSE, FALSE), *vs = NULL;
    if (!ps)
        return -1;
    D3D12_INPUT_ELEMENT_DESC elems[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0},
                                        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12},
                                        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24},
                                        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32}};
    for (UINT inst = 0; inst < 2; inst++)
        for (UINT pass = 0; pass < 3; pass++) {
            BOOL shadow = pass == 2;
            vs = compile(src, len, "vertex_main", "vs_5_1", inst, shadow);
            if (!vs)
                goto fail;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {0};
            d.pRootSignature = w->root;
            d.VS = bytecode(vs);
            if (!shadow) {
                d.PS = bytecode(ps);
                d.NumRenderTargets = 1;
                d.RTVFormats[0] = COLOR;
            }
            d.InputLayout = (D3D12_INPUT_LAYOUT_DESC){elems, 4};
            d.SampleMask = UINT_MAX;
            d.SampleDesc.Count = shadow ? 1 : w->samples;
            d.RasterizerState.FillMode = pass == 1 ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
            d.RasterizerState.FrontCounterClockwise = TRUE;
            d.RasterizerState.DepthClipEnable = TRUE;
            d.RasterizerState.MultisampleEnable = d.SampleDesc.Count > 1;
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.DepthStencilState.DepthEnable = TRUE;
            d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            d.DSVFormat = DEPTH;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            CHECK(ID3D12Device_CreateGraphicsPipelineState(w->dev, &d, &IID_ID3D12PipelineState,
                                                           (void **)&(next[inst][pass])));
            DROP(vs);
        }
    DROP(ps);
    for (UINT i = 0; i < 2; i++)
        for (UINT j = 0; j < 3; j++) {
            DROP(w->pso[i][j]);
            w->pso[i][j] = next[i][j];
        }
    return 0;
fail:
    DROP(ps);
    DROP(vs);
    for (UINT i = 0; i < 2; i++)
        for (UINT j = 0; j < 3; j++)
            DROP(next[i][j]);
    return -1;
}
static Mesh **mesh_slot(Window *w, int id) {
    Mesh **p = &w->meshes;
    while (*p && (*p)->id != id)
        p = &(*p)->next;
    return p;
}
int32_t bhop_gfx3d_backend_has_mesh(void *h, int32_t id) { return *mesh_slot(h, id) != NULL; }
void bhop_gfx3d_backend_free_mesh(void *h, int32_t id) {
    Mesh **slot = mesh_slot(h, id), *m = *slot;
    if (m) {
        *slot = m->next;
        DROP(m->vertices);
        DROP(m->indices);
        free(m);
    }
}
void bhop_gfx3d_backend_upload_mesh(void *h, int32_t id, const float *v, uint32_t nv, const uint32_t *idx,
                                   uint32_t ni) {
    Window *w = h;
    if (!nv || !ni || nv > UINT_MAX / 44 || ni > UINT_MAX / 4)
        return;
    bhop_gfx3d_backend_free_mesh(w, id);
    Mesh *m = calloc(1, sizeof *m);
    if (!m)
        goto fail;
    m->vertices = upload(w, nv * 44, v, NULL);
    m->indices = upload(w, ni * 4, idx, NULL);
    if (!m->vertices || !m->indices)
        goto fail;
    m->vb = (D3D12_VERTEX_BUFFER_VIEW){ID3D12Resource_GetGPUVirtualAddress(m->vertices), nv * 44, 44};
    m->ib = (D3D12_INDEX_BUFFER_VIEW){ID3D12Resource_GetGPUVirtualAddress(m->indices), ni * 4,
                                      DXGI_FORMAT_R32_UINT};
    m->id = id;
    m->count = ni;
    m->next = w->meshes;
    w->meshes = m;
    return;
fail:
    if (m) {
        DROP(m->vertices);
        DROP(m->indices);
        free(m);
    }
    w->failed = TRUE;
}
static Texture **texture_slot(Window *w, int id) {
    Texture **p = &w->textures;
    while (*p && (*p)->id != id)
        p = &(*p)->next;
    return p;
}
int32_t bhop_gfx3d_backend_has_texture(void *h, int32_t id) { return *texture_slot(h, id) != NULL; }
void bhop_gfx3d_backend_free_texture(void *h, int32_t id) {
    Texture **slot = texture_slot(h, id), *t = *slot;
    if (t) {
        *slot = t->next;
        DROP(t->views);
        DROP(t->resource);
        free(t);
    }
}
void bhop_gfx3d_backend_upload_texture(void *h, int32_t id, const uint8_t *rgb, uint32_t width,
                                      uint32_t height) {
    Window *w = h;
    if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return;
    bhop_gfx3d_backend_free_texture(w, id);
    Texture *t = calloc(1, sizeof *t);
    ID3D12Resource *staging = NULL;
    if (!t)
        goto fail;
    t->resource = image(w, width, height, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D12_RESOURCE_STATE_COPY_DEST);
    t->views = heap(w, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, TRUE);
    if (!t->resource || !t->views)
        goto fail;
    UINT pitch = (width * 4 + 255) & ~255u;
    BYTE *data;
    staging = upload(w, (SIZE_T)pitch * height, NULL, &data);
    if (!staging)
        goto fail;
    for (UINT y = 0; y < height; y++)
        for (UINT x = 0; x < width; x++) {
            BYTE *pixel = data + (SIZE_T)y * pitch + x * 4;
            memcpy(pixel, rgb + ((SIZE_T)y * width + x) * 3, 3);
            pixel[3] = 255;
        }
    ID3D12Resource_Unmap(staging, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION src = {
        .pResource = staging,
        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = {.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, pitch}}};
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = t->resource,
                                       .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    if (!begin(w))
        goto fail;
    ID3D12GraphicsCommandList_CopyTextureRegion(w->list, &dst, 0, 0, 0, &src, NULL);
    barrier(w, t->resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!submit(w))
        goto fail;
    DROP(staging);
    D3D12_SHADER_RESOURCE_VIEW_DESC v = {.Format = DXGI_FORMAT_R32_FLOAT,
                                         .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
                                         .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                         .Texture2D = {.MipLevels = 1}};
    ID3D12Device_CreateShaderResourceView(w->dev, w->shadow, &v,
                                          cpu(w, t->views, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0));
    ID3D12Device_CreateShaderResourceView(w->dev, t->resource, NULL,
                                          cpu(w, t->views, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1));
    t->id = id;
    t->next = w->textures;
    w->textures = t;
    return;
fail:
    DROP(staging);
    if (t) {
        DROP(t->views);
        DROP(t->resource);
        free(t);
    }
    w->failed = TRUE;
}
void bhop_gfx3d_backend_upload_instances(void *h, const float *pos, const float *col, uint32_t n) {
    Window *w = h;
    DROP(w->positions);
    DROP(w->colors);
    w->positions = upload(w, (SIZE_T)n * 16, pos, NULL);
    w->colors = upload(w, (SIZE_T)n * 16, col, NULL);
    w->instances = w->positions && w->colors ? n : 0;
}
void *bhop_gfx3d_dx12_device(void *handle) { return ((Window *)handle)->dev; }

static BOOL instance_resource(Window *w, ID3D12Resource *buffer, uint32_t count) {
    if (!buffer)
        return FALSE;
    ID3D12Device *owner = NULL;
    if (FAILED(ID3D12Resource_GetDevice(buffer, &IID_ID3D12Device, (void **)&owner)))
        return FALSE;
    BOOL same = owner == w->dev;
    DROP(owner);
    D3D12_RESOURCE_DESC desc;
    buffer->lpVtbl->GetDesc(buffer, &desc);
    return same && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
           !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && desc.Width >= (UINT64)count * 16;
}

int32_t bhop_gfx3d_backend_upload_instances_external(void *h, void *pos, void *col, uint32_t n) {
    Window *w = h;
    ID3D12Resource *positions = pos, *colors = col;
    if (!instance_resource(w, positions, n) || !instance_resource(w, colors, n))
        return -1;
    /* Completed compute submissions leave buffers in COMMON (D3D12 buffer decay).
     * Vertex SRV reads promote them implicitly. Frame submission fences these reads. */
    ID3D12Resource_AddRef(positions);
    ID3D12Resource_AddRef(colors);
    DROP(w->positions);
    DROP(w->colors);
    w->positions = positions;
    w->colors = colors;
    w->instances = n;
    return 0;
}

// The previous frame is fenced before this upload allocation is reused.
int32_t bhop_gfx3d_backend_instance_lists(void *handle, const uint32_t *near_ids, UINT near_count,
                                      const uint32_t *far_ids, UINT far_count, UINT count, int32_t proxy_shadow) {
    Window *w = handle;
    if (!*mesh_slot(w, -2) || near_count > count || far_count > count - near_count)
        return -1;
    UINT total = near_count + far_count;
    // Root buffer SRVs must start at an aligned GPU address. Bind the base
    // for both draws and pass the list offset as a shader constant.
    if (total > w->visible_capacity) {
        BYTE *mapped = NULL;
        ID3D12Resource *buf = upload(w, (SIZE_T)count * sizeof(UINT), NULL, &mapped);
        if (!buf)
            return -1;
        DROP(w->visible);
        w->visible = buf;
        w->visible_data = (UINT *)mapped;
        w->visible_capacity = count;
    }
    if (near_count)
        memcpy(w->visible_data, near_ids, (SIZE_T)near_count * sizeof(UINT));
    if (far_count)
        memcpy(w->visible_data + near_count, far_ids, (SIZE_T)far_count * sizeof(UINT));
    w->near_count = near_count;
    w->far_count = far_count;
    w->proxy_shadow = proxy_shadow != 0;
    w->indexed_instances = TRUE;
    return 0;
}
void bhop_gfx3d_backend_end_lod(void *handle) { ((Window *)handle)->indexed_instances = FALSE; }

static void viewport(Window *w, UINT width, UINT height) {
    D3D12_VIEWPORT vp = {0, 0, (FLOAT)width, (FLOAT)height, 0, 1};
    D3D12_RECT rect = {0, 0, (LONG)width, (LONG)height};
    ID3D12GraphicsCommandList_RSSetViewports(w->list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(w->list, 1, &rect);
}
int32_t bhop_gfx3d_backend_begin_shadow(void *h) {
    Window *w = h;
    RECT rect;
    GetClientRect(w->hwnd, &rect);
    if (!rect.right || !rect.bottom || IsIconic(w->hwnd)) {
        MsgWaitForMultipleObjects(0, NULL, FALSE, 16, QS_ALLINPUT);
        return 1;
    }
    if (w->failed || !targets(w, rect.right, rect.bottom) || !begin(w))
        return -1;
    w->uniforms = 0;
    w->main_pass = FALSE;
    barrier(w, w->shadow, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(w->list, w->root);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(w->list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    viewport(w, SHADOW_SIZE, SHADOW_SIZE);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = cpu(w, w->dsvs, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);
    ID3D12GraphicsCommandList_OMSetRenderTargets(w->list, 0, NULL, FALSE, &dsv);
    ID3D12GraphicsCommandList_ClearDepthStencilView(w->list, dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, NULL);
    return 0;
}
int32_t bhop_gfx3d_backend_begin_frame(void *h, float r, float g, float b) {
    Window *w = h;
    barrier(w, w->shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    w->index = IDXGISwapChain3_GetCurrentBackBufferIndex(w->swap);
    if (w->samples == 1)
        barrier(w, w->back[w->index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv =
        cpu(w, w->rtvs, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, w->samples > 1 ? 2 : w->index);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = cpu(w, w->dsvs, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 0);
    viewport(w, w->width, w->height);
    ID3D12GraphicsCommandList_OMSetRenderTargets(w->list, 1, &rtv, FALSE, &dsv);
    FLOAT clear[] = {r, g, b, 1};
    ID3D12GraphicsCommandList_ClearRenderTargetView(w->list, rtv, clear, 0, NULL);
    ID3D12GraphicsCommandList_ClearDepthStencilView(w->list, dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, NULL);
    w->main_pass = TRUE;
    return 0;
}
static D3D12_GPU_VIRTUAL_ADDRESS uniforms(Window *w, const float *data) {
    UINT slot = w->uniforms++;
    Page **p = &w->pages;
    for (UINT i = 0; i < slot / UNIFORMS_PER_PAGE; i++)
        p = &(*p)->next;
    if (!*p) {
        Page *page = calloc(1, sizeof *page);
        if (!page)
            return 0;
        page->buffer = upload(w, UNIFORMS_PER_PAGE * UNIFORM_STRIDE, NULL, &page->data);
        if (!page->buffer) {
            free(page);
            return 0;
        }
        *p = page;
    }
    SIZE_T offset = (slot % UNIFORMS_PER_PAGE) * UNIFORM_STRIDE;
    memcpy((*p)->data + offset, data, sizeof(BhopGfx3dDrawUniforms));
    return ID3D12Resource_GetGPUVirtualAddress((*p)->buffer) + offset;
}
static void draw(Window *w, int id, const float *u, int tex, UINT count, BOOL inst, UINT pass, int lod) {
    Mesh *m = *mesh_slot(w, id);
    if (w->failed || !m || (inst && count > w->instances))
        return;
    D3D12_GPU_VIRTUAL_ADDRESS addr = uniforms(w, u);
    if (!addr) {
        w->failed = TRUE;
        return;
    }
    ID3D12GraphicsCommandList_SetPipelineState(w->list, w->pso[inst][pass]);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(w->list, 0, addr);
    if (pass != 2) {
        Texture *t = *texture_slot(w, tex);
        if (!t)
            t = *texture_slot(w, -1);
        D3D12_GPU_DESCRIPTOR_HANDLE table;
        t->views->lpVtbl->GetGPUDescriptorHandleForHeapStart(t->views, &table);
        ID3D12GraphicsCommandList_SetDescriptorHeaps(w->list, 1, &t->views);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(w->list, 1, table);
    }
    if (inst) {
        ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(
            w->list, 2, ID3D12Resource_GetGPUVirtualAddress(w->positions));
        ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(
            w->list, 3, ID3D12Resource_GetGPUVirtualAddress(w->colors));
    }
    ID3D12GraphicsCommandList_IASetVertexBuffers(w->list, 0, 1, &m->vb);
    ID3D12GraphicsCommandList_IASetIndexBuffer(w->list, &m->ib);
    if (inst) {
        UINT base = lod < 0 ? UINT_MAX : lod == 0 ? 0 : w->near_count;
        ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstant(w->list, 5, base, 0);
        ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(
            w->list, 4, ID3D12Resource_GetGPUVirtualAddress(lod < 0 ? w->positions : w->visible));
    }
    ID3D12GraphicsCommandList_DrawIndexedInstanced(w->list, m->count, count, 0, 0, 0);
}
static void draw_instances(Window *w, int id, const float *u, int tex, UINT n, UINT pass) {
    if (!w->indexed_instances) {
        draw(w, id, u, tex, n, TRUE, pass, -1);
        return;
    }
    if (pass == 2) {
        draw(w, w->proxy_shadow ? -2 : id, u, tex, n, TRUE, pass, -1);
        return;
    }
    if (w->near_count)
        draw(w, id, u, tex, w->near_count, TRUE, pass, 0);
    if (w->far_count)
        draw(w, -2, u, tex, w->far_count, TRUE, pass, 1);
}
void bhop_gfx3d_backend_draw_shadow_cached(void *h, int32_t id, const float *u) {
    draw(h, id, u, 0, 1, FALSE, 2, -1);
}
void bhop_gfx3d_backend_draw_shadow_instanced_cached(void *h, int32_t id, const float *u, uint32_t n) {
    draw_instances(h, id, u, 0, n, 2);
}
void bhop_gfx3d_backend_draw_cached(void *h, int32_t id, const float *u, int32_t tex, int32_t wire) {
    draw(h, id, u, tex, 1, FALSE, wire != 0, -1);
}
void bhop_gfx3d_backend_draw_instanced_cached(void *h, int32_t id, const float *u, int32_t tex, uint32_t n,
                                             int32_t wire) {
    draw_instances(h, id, u, tex, n, wire != 0);
}
void bhop_gfx3d_backend_end_frame(void *h) {
    Window *w = h;
    if (!w->main_pass) {
        barrier(w, w->shadow, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        submit(w);
        return;
    }
    ID3D12Resource *back = w->back[w->index];
    if (w->samples > 1) {
        barrier(w, w->color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        barrier(w, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        ID3D12GraphicsCommandList_ResolveSubresource(w->list, back, 0, w->color, 0, COLOR);
        barrier(w, w->color, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        barrier(w, back, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_PRESENT);
    } else
        barrier(w, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (submit(w)) {
        CHECK(IDXGISwapChain3_Present(w->swap, 1, 0));
    }
    return;
fail:
    w->failed = TRUE;
}
void bhop_gfx3d_backend_size(void *h, uint32_t *x, uint32_t *y) {
    Window *w = h;
    *x = w->width;
    *y = w->height;
}
int32_t bhop_gfx3d_backend_poll(void *h, int32_t *kind, int32_t *key, float *dx, float *dy) {
    Window *w = h;
    MSG msg;
    if (w->failed && !w->reported_failure) {
        w->reported_failure = TRUE;
        w->event.kind = BHOP_GFX3D_EVENT_CLOSE;
    }
    while (!w->event.kind && PeekMessageW(&msg, w->hwnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (!w->event.kind)
        return 0;
    *kind = w->event.kind;
    *key = w->event.key_code;
    *dx = w->event.dx;
    *dy = w->event.dy;
    w->event = (BhopGfx3dEvent){0};
    return 1;
}
int32_t bhop_gfx3d_backend_is_key_down(void *h, int32_t key) {
    Window *w = h;
    if (key < 0 || key >= 128 || GetFocus() != w->hwnd)
        return 0;
    return (GetKeyState(key >= 'a' && key <= 'z' ? key - 32 : key) & 0x8000) != 0;
}
void bhop_gfx3d_backend_set_title(void *h, const uint8_t *title, int32_t len) {
    Window *w = h;
    if (len <= 0) {
        SetWindowTextW(w->hwnd, L"");
        return;
    }
    WCHAR *s = calloc((SIZE_T)len + 1, sizeof *s);
    if (s) {
        MultiByteToWideChar(CP_UTF8, 0, (const char *)title, len, s, len);
        SetWindowTextW(w->hwnd, s);
        free(s);
    }
}
void bhop_gfx3d_backend_device_info(void *h, int32_t *backend, uint8_t *name, int32_t nc, int32_t *nl,
                                   uint8_t *vendor, int32_t vc, int32_t *vl) {
    Window *w = h;
    char utf8[512] = {0};
    WideCharToMultiByte(CP_UTF8, 0, w->adapter.Description, -1, utf8, sizeof utf8, NULL, NULL);
    const char *v;
    switch (w->adapter.VendorId) {
    case 0x5143:
    case 0x4d4f4351:
        v = "Qualcomm";
        break;
    case 0x1002:
        v = "AMD";
        break;
    case 0x10de:
        v = "NVIDIA";
        break;
    case 0x8086:
        v = "Intel";
        break;
    default:
        v = "Unknown";
        break;
    }
    *backend = BHOP_GFX3D_BACKEND_D3D12;
    *nl = min(nc, (int)strlen(utf8));
    memcpy(name, utf8, *nl);
    *vl = min(vc, (int)strlen(v));
    memcpy(vendor, v, *vl);
}
void bhop_gfx3d_backend_close(void *h) {
    Window *w = h;
    while (w->meshes)
        bhop_gfx3d_backend_free_mesh(w, w->meshes->id);
    while (w->textures)
        bhop_gfx3d_backend_free_texture(w, w->textures->id);
    while (w->pages) {
        Page *p = w->pages;
        w->pages = p->next;
        DROP(p->buffer);
        free(p);
    }
    DROP(w->positions);
    DROP(w->colors);
    for (UINT i = 0; i < 2; i++)
        for (UINT j = 0; j < 3; j++)
            DROP(w->pso[i][j]);
    DROP(w->visible);
    free_targets(w);
    DROP(w->shadow);
    DROP(w->rtvs);
    DROP(w->dsvs);
    DROP(w->root);
    DROP(w->list);
    DROP(w->alloc);
    DROP(w->fence);
    DROP(w->swap);
    DROP(w->queue);
    DROP(w->dev);
    if (w->ready)
        CloseHandle(w->ready);
    if (w->hwnd)
        DestroyWindow(w->hwnd);
    free(w);
}
void *bhop_gfx3d_backend_open(const uint8_t *title, int32_t len, uint32_t width, uint32_t height, int32_t lang,
                             const uint8_t *src, int32_t src_len) {
    Window *w = calloc(1, sizeof *w);
    if (!w)
        return NULL;
    IDXGIFactory2 *factory = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGISwapChain1 *swap = NULL;
    HINSTANCE module = GetModuleHandleW(NULL);
    WNDCLASSW cls = {.lpfnWndProc = window_proc,
                     .hInstance = module,
                     .hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)),
                     .lpszClassName = L"BhopGfx3d"};
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        goto fail;
    RECT rect = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    w->hwnd = CreateWindowExW(0, cls.lpszClassName, L"", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                              rect.right - rect.left, rect.bottom - rect.top, NULL, NULL, module, w);
    if (!w->hwnd)
        goto fail;
    bhop_gfx3d_backend_set_title(w, title, len);
    CHECK(CreateDXGIFactory2(0, &IID_IDXGIFactory2, (void **)&(factory)));
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&(w->dev)));
    LUID luid;
    w->dev->lpVtbl->GetAdapterLuid(w->dev, &luid);
    for (UINT i = 0;; i++) {
        CHECK(IDXGIFactory2_EnumAdapters(factory, i, &adapter));
        CHECK(IDXGIAdapter_GetDesc(adapter, &w->adapter));
        DROP(adapter);
        if (!memcmp(&luid, &w->adapter.AdapterLuid, sizeof luid))
            break;
    }
    D3D12_COMMAND_QUEUE_DESC q = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(w->dev, &q, &IID_ID3D12CommandQueue, (void **)&(w->queue)));
    DXGI_SWAP_CHAIN_DESC1 sd = {.Width = width,
                                .Height = height,
                                .Format = COLOR,
                                .SampleDesc = {1, 0},
                                .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
                                .BufferCount = 2,
                                .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD};
    CHECK(
        IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)w->queue, w->hwnd, &sd, NULL, NULL, &swap));
    CHECK(IDXGISwapChain1_QueryInterface(swap, &IID_IDXGISwapChain3, (void **)&(w->swap)));
    IDXGIFactory2_MakeWindowAssociation(factory, w->hwnd, DXGI_MWA_NO_ALT_ENTER);
    CHECK(ID3D12Device_CreateCommandAllocator(w->dev, q.Type, &IID_ID3D12CommandAllocator,
                                              (void **)&(w->alloc)));
    CHECK(ID3D12Device_CreateCommandList(w->dev, 0, q.Type, w->alloc, NULL, &IID_ID3D12GraphicsCommandList,
                                         (void **)&(w->list)));
    CHECK(ID3D12GraphicsCommandList_Close(w->list));
    CHECK(ID3D12Device_CreateFence(w->dev, 0, 0, &IID_ID3D12Fence, (void **)&(w->fence)));
    w->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    w->rtvs = heap(w, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, FALSE);
    w->dsvs = heap(w, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, FALSE);
    if (!w->ready || !w->rtvs || !w->dsvs || !root_signature(w))
        goto fail;
    w->samples = 4;
    DXGI_FORMAT formats[] = {COLOR, DEPTH};
    for (UINT i = 0; i < 2; i++) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS level = {.Format = formats[i], .SampleCount = 4};
        if (FAILED(ID3D12Device_CheckFeatureSupport(w->dev, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &level,
                                                    sizeof level)) ||
            !level.NumQualityLevels)
            w->samples = 1;
    }
    if (!targets(w, width, height))
        goto fail;
    w->shadow = image(w, SHADOW_SIZE, SHADOW_SIZE, 1, DXGI_FORMAT_R32_TYPELESS,
                      D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!w->shadow)
        goto fail;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {.Format = DEPTH, .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D};
    ID3D12Device_CreateDepthStencilView(w->dev, w->shadow, &dsv,
                                        cpu(w, w->dsvs, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1));
    if (bhop_gfx3d_backend_set_shader(w, lang, src, src_len))
        goto fail;
    BYTE white[] = {255, 255, 255};
    bhop_gfx3d_backend_upload_texture(w, -1, white, 1, 1);
    if (w->failed)
        goto fail;
    DROP(factory);
    DROP(swap);
    ShowWindow(w->hwnd, SW_SHOW);
    return w;
fail:
    DROP(adapter);
    DROP(factory);
    DROP(swap);
    bhop_gfx3d_backend_close(w);
    return NULL;
}

void bhop_gfx3d_backend_logical_size(void *handle, float *w_out, float *h_out) {
    uint32_t pw = 1, ph = 1;
    bhop_gfx3d_backend_size(handle, &pw, &ph);
    if (w_out) *w_out = (float)pw;
    if (h_out) *h_out = (float)ph;
}

void bhop_gfx3d_backend_hud_rect(
    void *handle, float x, float y, float w, float h, float r, float g, float b, float a
) {
    (void)handle; (void)x; (void)y; (void)w; (void)h; (void)r; (void)g; (void)b; (void)a;
}

void bhop_gfx3d_backend_hud_text(
    void *handle, float x, float y, float size, float r, float g, float b, float a,
    const uint8_t *text, int32_t text_len
) {
    (void)handle; (void)x; (void)y; (void)size; (void)r; (void)g; (void)b; (void)a;
    (void)text; (void)text_len;
}
