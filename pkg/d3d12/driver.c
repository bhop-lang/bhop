/* Synchronous physical u32 map dispatch. All COM objects used after preparation
 * are owned by the pipeline or its individual dispatch. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RELEASE(p) do { if (p) IUnknown_Release((IUnknown *)(p)); } while (0)
#define CHECK(expr) do { hr = (expr); if (FAILED(hr)) goto done; } while (0)

#include "bhop_kernel_table.h"
extern const BhopKernelEntry *bhop_kernel_table(size_t *);
/* A host can enumerate capabilities before selecting any device kernels. */
const BhopKernelEntry *bhop_dx_empty_table(size_t *n) { *n = 0; return NULL; }
#pragma comment(linker, "/alternatename:bhop_kernel_table=bhop_dx_empty_table")

typedef struct {
    ID3D12Device *dev;
    ID3D12RootSignature *root;
    ID3D12PipelineState *state;
    UINT threads, bindings, scalars;
} Pipeline;

static HRESULT device_info(ID3D12Device *dev, UINT info[6])
{
    HRESULT hr;
    D3D12_FEATURE_DATA_SHADER_MODEL sm;
    for (int version = D3D_HIGHEST_SHADER_MODEL; version >= D3D_SHADER_MODEL_6_0; version--) {
        sm.HighestShaderModel = (D3D_SHADER_MODEL)version;
        hr = ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm);
        if (SUCCEEDED(hr)) break;
    }
    if (FAILED(hr)) return hr;
    if (sm.HighestShaderModel < D3D_SHADER_MODEL_6_0) return DXGI_ERROR_UNSUPPORTED;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves = {0};
    CHECK(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof waves));
    info[0] = sm.HighestShaderModel;
    info[1] = waves.WaveOps;
    info[2] = waves.WaveLaneCountMin;
    info[3] = waves.WaveLaneCountMax;
    D3D12_FEATURE_DATA_D3D12_OPTIONS4 opt4 = {0};
    info[4] = SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS4, &opt4, sizeof opt4)) &&
              opt4.Native16BitShaderOpsSupported;
    info[5] = waves.Int64ShaderOps;
    return S_OK;
done:
    return hr;
}

int bhop_dx_attach(ID3D12Device *dev, UINT info[6])
{
    HRESULT hr = device_info(dev, info);
    if (SUCCEEDED(hr)) ID3D12Device_AddRef(dev);
    return hr;
}

int bhop_dx_open(UINT index, ID3D12Device **out, UINT info[6])
{
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    ID3D12Device *dev = NULL;
    HRESULT hr;
    CHECK(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory));
    for (UINT i = 0;; i++) {
        DXGI_ADAPTER_DESC1 desc;
        CHECK(IDXGIFactory1_EnumAdapters1(factory, i, &adapter));
        CHECK(IDXGIAdapter1_GetDesc1(adapter, &desc));
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && index-- == 0) break;
        RELEASE(adapter);
        adapter = NULL;
    }
    CHECK(D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));
    CHECK(device_info(dev, info));
    *out = dev;
    dev = NULL;
done:
    RELEASE(dev); RELEASE(adapter); RELEASE(factory);
    return hr;
}

void bhop_dx_close(ID3D12Device *dev) { RELEASE(dev); }

void bhop_dx_release(Pipeline *p)
{
    RELEASE(p->state); RELEASE(p->root); RELEASE(p->dev);
    free(p);
}

/* C ABI prefix of IDxcCompiler3 and IDxcResult. The Windows SDK dxcapi.h
 * declares only C++ interfaces. IDxcBlob shares the ID3DBlob method ABI. */
typedef struct { const void *ptr; SIZE_T size; UINT encoding; } Source;
typedef struct Compiler Compiler;
typedef struct Result Result;
typedef struct {
    HRESULT (WINAPI *query)(Compiler *, REFIID, void **);
    ULONG (WINAPI *addref)(Compiler *);
    ULONG (WINAPI *release)(Compiler *);
    HRESULT (WINAPI *compile)(Compiler *, const Source *, LPCWSTR *, UINT, void *, REFIID, void **);
} CompilerMethods;
struct Compiler { const CompilerMethods *v; };
typedef struct {
    HRESULT (WINAPI *query)(Result *, REFIID, void **);
    ULONG (WINAPI *addref)(Result *);
    ULONG (WINAPI *release)(Result *);
    HRESULT (WINAPI *status)(Result *, HRESULT *);
    HRESULT (WINAPI *object)(Result *, ID3DBlob **);
    HRESULT (WINAPI *errors)(Result *, ID3DBlob **);
} ResultMethods;
struct Result { const ResultMethods *v; };
static const GUID dxc_class = {0x73e22d93,0xe6ce,0x47f3,{0xb5,0xbf,0xf0,0x66,0x4f,0x39,0xc1,0xb0}};
static const GUID compiler_id = {0x228b4687,0x5a6a,0x4730,{0x90,0x0c,0x97,0x02,0xb2,0x20,0x3f,0x54}};
static const GUID result_id = {0x58346cda,0xdde7,0x4497,{0x94,0x61,0x6f,0x87,0xaf,0x5e,0x06,0x59}};

// Compile one native compute entry while its DXC library and result blob are alive.
HRESULT bhop_dx_compute_pso(ID3D12Device *dev, ID3D12RootSignature *root, const char *path,
                           const void *source, size_t len, LPCWSTR entrypoint, const UINT shape[3],
                           UINT width, ID3D12PipelineState **out)
{
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    WCHAR *wide = chars ? calloc((size_t)chars, sizeof *wide) : NULL;
    if (!wide) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, chars);
    HMODULE dll = LoadLibraryExW(wide, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    free(wide);
    if (!dll) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    HRESULT (WINAPI *create)(REFCLSID, REFIID, void **) =
        (HRESULT (WINAPI *)(REFCLSID, REFIID, void **))GetProcAddress(dll, "DxcCreateInstance");
    HRESULT hr = E_NOINTERFACE;
    Compiler *compiler = NULL;
    Result *result = NULL;
    ID3DBlob *object = NULL;
    if (!create) goto done;
    CHECK(create(&dxc_class, &compiler_id, (void **)&compiler));
    WCHAR defs[4][24];
    for (UINT i = 0; i < 3; i++) swprintf(defs[i], 24, L"-DT%lc=%u", L"XYZ"[i], shape[i]);
    swprintf(defs[3], 24, L"-DWIDTH=%u", width);
    LPCWSTR args[] = {L"-E", entrypoint, L"-T", width ? L"cs_6_6" : L"cs_6_0",
                      L"-O3", defs[0], defs[1], defs[2], defs[3]};
    Source src = {source, len, CP_UTF8};
    CHECK(compiler->v->compile(compiler, &src, args, width ? 9 : 8, NULL, &result_id, (void **)&result));
    HRESULT status;
    CHECK(result->v->status(result, &status));
    if (FAILED(status)) {
        ID3DBlob *errors = NULL;
        if (SUCCEEDED(result->v->errors(result, &errors)) && errors) {
            fwrite(ID3D10Blob_GetBufferPointer(errors), 1, ID3D10Blob_GetBufferSize(errors), stderr);
            RELEASE(errors);
        }
        hr = status;
        goto done;
    }
    CHECK(result->v->object(result, &object));
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {.pRootSignature = root};
    desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(object);
    desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(object);
    CHECK(ID3D12Device_CreateComputePipelineState(dev, &desc, &IID_ID3D12PipelineState, (void **)out));
done:
    RELEASE(object);
    if (result) result->v->release(result);
    if (compiler) compiler->v->release(compiler);
    FreeLibrary(dll);
    return hr;
}

int bhop_dx_prepare(ID3D12Device *dev, const char *name, size_t len, const UINT shape[3],
                   UINT width, const char *path, UINT fp, Pipeline **out)
{
    size_t count = 0;
    const BhopKernelEntry *entries = bhop_kernel_table(&count), *entry = NULL;
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(entries[i].target, "d3d12") && strlen(entries[i].name) == len &&
            !memcmp(entries[i].name, name, len)) { entry = &entries[i]; break; }
    }
    if (!entry) return 1;
    int sliced = fp == 2;
    if (entry->map_scalar != (sliced ? BHOP_SLICE_F32 : fp ? BHOP_MAP_F32 : BHOP_MAP_U32)) return E_INVALIDARG;
    Pipeline *p;
    HRESULT hr;
    ID3DBlob *sig = NULL;
    p = calloc(1, sizeof *p);
    if (!p) { hr = E_OUTOFMEMORY; goto done; }
    p->bindings = entry->num_buffers;
    p->scalars = entry->args_size / 8;
    UINT uavs = p->bindings + (sliced ? 1 : 0);
    if (!p->bindings || p->bindings > 8 || p->scalars > 12) { hr = E_INVALIDARG; goto done; }
    D3D12_ROOT_PARAMETER params[10] = {0};
    for (UINT i = 0; i < uavs; i++) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[i].Descriptor.ShaderRegister = i;
    }
    params[uavs].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[uavs].Constants.Num32BitValues = sliced ? 36 : 2;
    D3D12_ROOT_SIGNATURE_DESC layout = {.NumParameters = uavs + 1, .pParameters = params};
    CHECK(D3D12SerializeRootSignature(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &sig, NULL));
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig),
                                          &IID_ID3D12RootSignature, (void **)&p->root));
    hr = bhop_dx_compute_pso(dev, p->root, path, entry->source, entry->source_len, L"main", shape, width, &p->state);
    if (hr == HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND)) { hr = 2; goto done; }
    if (FAILED(hr)) goto done;
    ID3D12Device_AddRef(dev);
    p->dev = dev;
    p->threads = shape[0] * shape[1] * shape[2];
    *out = p;
    p = NULL;
done:
    if (p) bhop_dx_release(p);
    RELEASE(sig);
    return hr;
}

static HRESULT buffer(ID3D12Device *dev, size_t bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                      ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES heap = {.Type = type, .CreationNodeMask = 1, .VisibleNodeMask = 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes,
        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1},
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    if (type == D3D12_HEAP_TYPE_DEFAULT) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return ID3D12Device_CreateCommittedResource(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
                                                &IID_ID3D12Resource, (void **)out);
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *r, D3D12_RESOURCE_STATES from,
                       D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

typedef struct {
    ID3D12Device *dev;
    ID3D12Resource *gpu;
    ID3D12Resource *upload, *readback;
    ID3D12Resource *zero, *status, *result;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    UINT64 serial;
    size_t len;
    HRESULT failure;
} Resident;

ID3D12Resource *bhop_dx_buffer_resource(Resident *buffer) { return buffer->gpu; }

void bhop_dx_free_buffer(Resident *b)
{
    RELEASE(b->list); RELEASE(b->alloc); RELEASE(b->queue); RELEASE(b->fence);
    RELEASE(b->upload); RELEASE(b->readback);
    RELEASE(b->zero); RELEASE(b->status); RELEASE(b->result);
    RELEASE(b->gpu); RELEASE(b->dev);
    free(b);
}

/* Each mutably borrowed buffer owns one reusable synchronous command stream.
 * A submission error invalidates it: the allocator can only be reset after
 * the previous submission is known to have completed. */
static HRESULT submit(Resident *b)
{
    HRESULT hr;
    CHECK(ID3D12GraphicsCommandList_Close(b->list));
    ID3D12CommandList *cmd = (ID3D12CommandList *)b->list;
    ID3D12CommandQueue_ExecuteCommandLists(b->queue, 1, &cmd);
    ++b->serial;
    CHECK(ID3D12CommandQueue_Signal(b->queue, b->fence, b->serial));
    CHECK(ID3D12Fence_SetEventOnCompletion(b->fence, b->serial, NULL));
    CHECK(ID3D12Device_GetDeviceRemovedReason(b->dev));
done:
    b->failure = hr;
    return hr;
}

static HRESULT begin(Resident *b, ID3D12PipelineState *state)
{
    if (FAILED(b->failure)) return b->failure;
    HRESULT hr = ID3D12CommandAllocator_Reset(b->alloc);
    if (SUCCEEDED(hr)) hr = ID3D12GraphicsCommandList_Reset(b->list, b->alloc, state);
    b->failure = hr;
    return hr;
}

int bhop_dx_upload(ID3D12Device *dev, const void *data, size_t len, Resident **out)
{
    if (!len || len > UINT32_MAX || len > SIZE_MAX / 4) return E_INVALIDARG;
    Resident *b = calloc(1, sizeof *b);
    if (!b) return E_OUTOFMEMORY;
    ID3D12Device_AddRef(dev);
    b->dev = dev;
    b->len = len;
    size_t bytes = len * 4;
    ID3D12Resource *up = NULL;
    HRESULT hr;
    D3D12_COMMAND_QUEUE_DESC q = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(dev, &q, &IID_ID3D12CommandQueue, (void **)&b->queue));
    CHECK(ID3D12Device_CreateCommandAllocator(dev, q.Type, &IID_ID3D12CommandAllocator, (void **)&b->alloc));
    CHECK(ID3D12Device_CreateCommandList(dev, 0, q.Type, b->alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&b->list));
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&b->fence));
    if (!data) {
        CHECK(buffer(dev, bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &b->gpu));
        CHECK(ID3D12GraphicsCommandList_Close(b->list));
        *out = b;
        return S_OK;
    }
    CHECK(buffer(dev, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, &up));
    CHECK(buffer(dev, bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &b->gpu));
    void *ptr;
    D3D12_RANGE empty = {0, 0};
    CHECK(ID3D12Resource_Map(up, 0, &empty, &ptr));
    memcpy(ptr, data, bytes);
    ID3D12Resource_Unmap(up, 0, NULL);
    ID3D12GraphicsCommandList_CopyResource(b->list, b->gpu, up);
    CHECK(submit(b));
    *out = b;
    b = NULL;
done:
    if (b) bhop_dx_free_buffer(b);
    RELEASE(up);
    return hr;
}

int bhop_dx_update(Resident *b, const void *data, size_t len)
{
    if (len != b->len) return 1;
    if (FAILED(b->failure)) return b->failure;
    HRESULT hr;
    if (!b->upload) CHECK(buffer(b->dev, len * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, &b->upload));
    void *ptr;
    D3D12_RANGE empty = {0, 0};
    CHECK(ID3D12Resource_Map(b->upload, 0, &empty, &ptr));
    memcpy(ptr, data, len * 4);
    ID3D12Resource_Unmap(b->upload, 0, NULL);
    CHECK(begin(b, NULL));
    ID3D12GraphicsCommandList_CopyResource(b->list, b->gpu, b->upload);
    CHECK(submit(b));
done:
    return hr;
}

int bhop_dx_download(Resident *b, void *data, size_t len)
{
    if (len != b->len) return 1;

    HRESULT hr;
    if (!b->readback) CHECK(buffer(b->dev, len * 4, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, &b->readback));
    CHECK(begin(b, NULL));
    ID3D12GraphicsCommandList_CopyResource(b->list, b->readback, b->gpu);
    CHECK(submit(b));
    void *ptr;
    D3D12_RANGE empty = {0, 0};
    CHECK(ID3D12Resource_Map(b->readback, 0, NULL, &ptr));
    memcpy(data, ptr, len * 4);
    ID3D12Resource_Unmap(b->readback, 0, &empty);
done:
    return hr;
}

int bhop_dx_dispatch(Pipeline *p, Resident *b, const UINT groups[3])
{
    if (p->dev != b->dev) return E_INVALIDARG;
    size_t elements = p->threads;
    for (int i = 0; i < 3; i++) {
        if (!groups[i] || groups[i] > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            elements > UINT32_MAX / groups[i]) return 1;
        elements *= groups[i];
    }
    if (elements != b->len) return 1;
    HRESULT hr = begin(b, p->state);
    if (FAILED(hr)) return hr;
    ID3D12GraphicsCommandList_SetComputeRootSignature(b->list, p->root);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(b->list, 0, ID3D12Resource_GetGPUVirtualAddress(b->gpu));
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(b->list, 1, 2, groups, 0);
    ID3D12GraphicsCommandList_Dispatch(b->list, groups[0], groups[1], groups[2]);
    D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
    barrier.UAV.pResource = b->gpu;
    ID3D12GraphicsCommandList_ResourceBarrier(b->list, 1, &barrier);
    return submit(b);
}

/* Each stage binds distinct resident buffers in declaration order. The
 * command list and fence are reused from the first buffer in the bank. */
typedef struct {
    UINT bindings[8], nbindings, count;
    uint64_t scalars[12];
    UINT nscalars, reserved;
} SliceStage;

int bhop_dx_stages(Pipeline *p, Resident *const *bank, size_t nbuf, const SliceStage *stages, size_t nstage)
{
    if (!nstage || !nbuf) return 1;
    for (size_t i = 0; i < nbuf; i++)
        if (!bank[i] || bank[i]->dev != p->dev) return E_INVALIDARG;
    for (size_t j = 0; j < nstage; j++) {
        const SliceStage *s = &stages[j];
        if (!s->count || s->nbindings != p->bindings || s->nscalars != p->scalars) return 1;
        UINT ng = 1 + (s->count - 1) / p->threads;
        if ((uint64_t)ng > UINT64_C(65535) * 65535) return 1;
        for (UINT i = 0; i < s->nbindings; i++) {
            if (s->bindings[i] >= nbuf) return 1;
            for (UINT k = 0; k < i; k++)
                if (bank[s->bindings[k]] == bank[s->bindings[i]]) return 1;
        }
    }

    HRESULT hr;
    Resident *stream = bank[0];
    if (FAILED(stream->failure)) return stream->failure;
    UINT *code;
    D3D12_RANGE empty = {0, 0};
    if (!stream->zero) {
        ID3D12Resource *zero = NULL;
        CHECK(buffer(p->dev, 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, &zero));
        hr = ID3D12Resource_Map(zero, 0, &empty, (void **)&code);
        if (FAILED(hr)) { RELEASE(zero); return hr; }
        *code = 0;
        ID3D12Resource_Unmap(zero, 0, NULL);
        stream->zero = zero;
    }
    if (!stream->status) CHECK(buffer(p->dev, 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &stream->status));
    if (!stream->result) CHECK(buffer(p->dev, 4, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, &stream->result));
    ID3D12Resource *status = stream->status;
    ID3D12Resource *result = stream->result;
    CHECK(begin(stream, p->state));
    ID3D12GraphicsCommandList *list = stream->list;
    ID3D12GraphicsCommandList_CopyResource(list, status, stream->zero);
    transition(list, status, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, p->root);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, p->bindings, ID3D12Resource_GetGPUVirtualAddress(status));
    for (size_t j = 0; j < nstage; j++) {
        const SliceStage *s = &stages[j];
        UINT words[36] = {0};
        for (UINT i = 0; i < s->nbindings; i++) {
            Resident *b = bank[s->bindings[i]];
            words[i] = (UINT)b->len;
            ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, i, ID3D12Resource_GetGPUVirtualAddress(b->gpu));
        }
        memcpy(words + 8, s->scalars, s->nscalars * sizeof(uint64_t));
        UINT total = 1 + (s->count - 1) / p->threads;
        UINT gx = total < 65535 ? total : 65535;
        words[32] = s->count;
        words[33] = gx;
        ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, p->bindings+1, 36, words, 0);
        ID3D12GraphicsCommandList_Dispatch(list, gx, 1 + (total - 1) / gx, 1);
        D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    }
    transition(list, status, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyResource(list, result, status);
    CHECK(submit(stream));
    CHECK(ID3D12Resource_Map(result, 0, NULL, (void **)&code));
    if (*code) hr = (*code & 1) ? 3 : 4;
    ID3D12Resource_Unmap(result, 0, &empty);
done:
    return hr;
}
