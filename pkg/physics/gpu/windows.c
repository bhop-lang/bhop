#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <d3d12.h>
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define DROP(p)                                                                \
  do {                                                                         \
    if (p)                                                                     \
      IUnknown_Release((IUnknown *)(p));                                       \
  } while (0)
#define CHECK(expr)                                                            \
  do {                                                                         \
    hr = (expr);                                                               \
    if (FAILED(hr))                                                            \
      goto fail;                                                               \
  } while (0)
enum {
  PREP,
  SORT,
  FIND,
  SIZE_CONTACTS,
  COLOR,
  SIZE_COLORS,
  SCATTER,
  VELOCITY,
  POSITION,
  INTEGRATE,
  PASSES
};
enum { COLORS = 8, ARG_BUFFER = 6 };
static const wchar_t *entries[PASSES] = {
    L"prepare",        L"sort_bounds", L"find_contacts", L"size_contacts",
    L"color_contacts", L"size_colors", L"scatter",       L"velocity",
    L"position",       L"integrate"};
typedef struct Slot {
  struct Slot *next;
  ID3D12CommandAllocator *alloc;
  ID3D12GraphicsCommandList *list;
  UINT64 serial;
} Slot;
typedef struct {
  ID3D12Device *dev;
  ID3D12CommandQueue *queue;
  ID3D12RootSignature *root;
  ID3D12CommandSignature *indirect;
  ID3D12PipelineState *pass[PASSES];
  ID3D12Resource *buffers[8], *result, *checkpoint;
  ID3D12Fence *fence;
  Slot *slots;
  UINT64 serial;
  BOOL stepped;
  HRESULT failure;
  UINT n, worlds, stride, capacity, iterations, threads;
} Solver;

static HRESULT resource(Solver *s, UINT64 bytes, BOOL readback,
                        ID3D12Resource **out) {
  D3D12_HEAP_PROPERTIES heap = {.Type = readback ? D3D12_HEAP_TYPE_READBACK
                                                 : D3D12_HEAP_TYPE_DEFAULT,
                                .CreationNodeMask = 1,
                                .VisibleNodeMask = 1};
  D3D12_RESOURCE_DESC desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
      .Width = bytes,
      .Height = 1,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .SampleDesc.Count = 1,
      .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
      .Flags = readback ? 0 : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  return ID3D12Device_CreateCommittedResource(
      s->dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
      readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON,
      NULL, &IID_ID3D12Resource, (void **)out);
}

void bhop_physics_close(Solver *s) {
  if (!s)
    return;
  if (s->serial)
    ID3D12Fence_SetEventOnCompletion(s->fence, s->serial, NULL);
  while (s->slots) {
    Slot *b = s->slots;
    s->slots = b->next;
    DROP(b->list);
    DROP(b->alloc);
    free(b);
  }
  for (int i = 0; i < 8; i++) {
    DROP(s->buffers[i]);
  }
  for (int i = 0; i < PASSES; i++) {
    DROP(s->pass[i]);
  }
  DROP(s->checkpoint);
  DROP(s->result);
  DROP(s->indirect);
  DROP(s->root);
  DROP(s->fence);
  DROP(s->queue);
  DROP(s->dev);
  free(s);
}

HRESULT bhop_dx_compute_pso(ID3D12Device *, ID3D12RootSignature *, const char *,
                           const void *, size_t, LPCWSTR, const UINT[3], UINT,
                           ID3D12PipelineState **);

int bhop_physics_open(ID3D12Resource *state, const char *src, size_t len, UINT n,
                     UINT worlds, UINT cap, UINT iterations, UINT threads,
                     const char *dll, Solver **out) {
  if (!state || !n || !worlds || !cap || !threads || threads > 1024 ||
      n > UINT_MAX / 2)
    return E_INVALIDARG;
  Solver *s = calloc(1, sizeof *s);
  if (!s)
    return E_OUTOFMEMORY;
  HRESULT hr = S_OK;
  ID3DBlob *blob = NULL;
  s->n = n;
  s->worlds = worlds;
  s->capacity = cap;
  s->iterations = iterations;
  s->threads = threads;
  s->stride = 1;
  while (s->stride < n)
    s->stride *= 2;
  if ((UINT64)s->stride * worlds > INT_MAX || cap > INT_MAX ||
      (UINT64)cap * 48 > UINT_MAX) {
    hr = E_INVALIDARG;
    goto fail;
  }
  CHECK(ID3D12Resource_GetDevice(state, &IID_ID3D12Device, (void **)&s->dev));
  ID3D12Resource_AddRef(state);
  s->buffers[0] = state;
  UINT64 sizes[] = {0,
                    (UINT64)cap * 48,
                    (UINT64)s->stride * worlds * 32,
                    (UINT64)n * worlds * 4,
                    (3 + 2 * COLORS) * 4,
                    (UINT64)cap * 4,
                    (2 + COLORS) * 12,
                    (UINT64)worlds * 4};
  for (int i = 1; i < 8; i++)
    CHECK(resource(s, sizes[i], FALSE, &s->buffers[i]));
  CHECK(resource(s, 4, TRUE, &s->result));
  D3D12_COMMAND_QUEUE_DESC q = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(ID3D12Device_CreateCommandQueue(s->dev, &q, &IID_ID3D12CommandQueue,
                                        (void **)&s->queue));
  CHECK(ID3D12Device_CreateFence(s->dev, 0, D3D12_FENCE_FLAG_NONE,
                                 &IID_ID3D12Fence, (void **)&s->fence));
  D3D12_ROOT_PARAMETER params[9] = {0};
  for (UINT i = 0; i < 8; i++) {
    params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[i].Descriptor.ShaderRegister = i;
  }
  params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[8].Constants.Num32BitValues = 8;
  D3D12_ROOT_SIGNATURE_DESC root = {.NumParameters = 9, .pParameters = params};
  CHECK(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob,
                                    NULL));
  CHECK(ID3D12Device_CreateRootSignature(
      s->dev, 0, ID3D10Blob_GetBufferPointer(blob),
      ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature,
      (void **)&s->root));
  DROP(blob);
  blob = NULL;
  D3D12_INDIRECT_ARGUMENT_DESC arg = {
      .Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
  D3D12_COMMAND_SIGNATURE_DESC sig = {
      .ByteStride = 12, .NumArgumentDescs = 1, .pArgumentDescs = &arg};
  CHECK(ID3D12Device_CreateCommandSignature(
      s->dev, &sig, NULL, &IID_ID3D12CommandSignature, (void **)&s->indirect));
  UINT shape[3] = {threads, 1, 1};
  for (int i = 0; i < PASSES; i++)
    CHECK(bhop_dx_compute_pso(s->dev, s->root, dll, src, len, entries[i], shape,
                             0, &s->pass[i]));
  *out = s;
  return S_OK;
fail:
  DROP(blob);
  bhop_physics_close(s);
  return hr;
}

// An allocator may be reset only after its fence. Grow to the number of
// outstanding submissions.
static HRESULT begin(Solver *s, Slot **out) {
  if (FAILED(s->failure))
    return s->failure;
  HRESULT hr;
  UINT64 completed = ID3D12Fence_GetCompletedValue(s->fence);
  if (completed == UINT64_MAX)
    return ID3D12Device_GetDeviceRemovedReason(s->dev);
  for (Slot *b = s->slots; b; b = b->next)
    if (b->serial <= completed) {
      CHECK(ID3D12CommandAllocator_Reset(b->alloc));
      CHECK(ID3D12GraphicsCommandList_Reset(b->list, b->alloc, NULL));
      *out = b;
      return S_OK;
    }
  Slot *b = calloc(1, sizeof *b);
  if (!b)
    return E_OUTOFMEMORY;
  b->next = s->slots;
  s->slots = b;
  CHECK(ID3D12Device_CreateCommandAllocator(
      s->dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
      (void **)&b->alloc));
  CHECK(ID3D12Device_CreateCommandList(
      s->dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, b->alloc, NULL,
      &IID_ID3D12GraphicsCommandList, (void **)&b->list));
  *out = b;
  return S_OK;
fail:
  s->failure = hr;
  return hr;
}
static HRESULT submit(Solver *s, Slot *b) {
  HRESULT hr;
  CHECK(ID3D12GraphicsCommandList_Close(b->list));
  ID3D12CommandList *list = (ID3D12CommandList *)b->list;
  ID3D12CommandQueue_ExecuteCommandLists(s->queue, 1, &list);
  CHECK(ID3D12CommandQueue_Signal(s->queue, s->fence, s->serial + 1));
  b->serial = ++s->serial;
  return S_OK;
fail:
  s->failure = hr;
  return hr;
}
static void barrier(ID3D12GraphicsCommandList *l) {
  D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
  ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
}
static void transition(ID3D12GraphicsCommandList *l, ID3D12Resource *r,
                       D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b = {
      .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
      .Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to}};
  ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
}
static void dispatch(Solver *s, ID3D12GraphicsCommandList *l, int pass,
                     UINT groups) {
  ID3D12GraphicsCommandList_SetPipelineState(l, s->pass[pass]);
  ID3D12GraphicsCommandList_Dispatch(l, groups < 65535 ? groups : 65535,
                                     1 + (groups - 1) / 65535, 1);
  barrier(l);
}
static void indirect(Solver *s, ID3D12GraphicsCommandList *l, int pass,
                     UINT slot) {
  ID3D12GraphicsCommandList_SetPipelineState(l, s->pass[pass]);
  ID3D12GraphicsCommandList_ExecuteIndirect(
      l, s->indirect, 1, s->buffers[ARG_BUFFER], 12 * slot, NULL, 0);
  barrier(l);
}
static void sweep(Solver *s, ID3D12GraphicsCommandList *l, int pass) {
  for (UINT c = 0; c <= COLORS; c++) {
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(l, 8, c, 7);
    indirect(s, l, pass, c + 1);
  }
}
int bhop_physics_step(Solver *s, float dt, UINT ticks) {
  if (!ticks || !(dt > 0))
    return S_OK;
  Slot *b = NULL;
  HRESULT hr = begin(s, &b);
  if (FAILED(hr))
    return hr;
  ID3D12GraphicsCommandList *l = b->list;
  ID3D12GraphicsCommandList_SetComputeRootSignature(l, s->root);
  for (UINT i = 0; i < 8; i++)
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(
        l, i, ID3D12Resource_GetGPUVirtualAddress(s->buffers[i]));
  struct {
    UINT n, w, stride, cap;
    float dt;
    UINT k, j, color;
  } cfg = {s->n, s->worlds, s->stride, s->capacity, dt, 0, 0, 0};
  ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(l, 8, 8, &cfg, 0);
  UINT slots = s->worlds * s->stride, groups = 1 + (slots - 1) / s->threads;
  UINT setup = 1 + ((slots > COLORS ? slots : COLORS + 1) - 1) / s->threads;
  for (UINT tick = 0; tick < ticks; tick++) {
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(
        l, 8, !s->stepped && !tick, 6);
    dispatch(s, l, PREP, setup);
    for (UINT k = 2; k <= s->stride; k *= 2) {
      ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(l, 8, k, 5);
      for (UINT j = k / 2; j; j /= 2) {
        ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(l, 8, j, 6);
        dispatch(s, l, SORT, groups);
      }
    }
    dispatch(s, l, FIND, groups);
    dispatch(s, l, SIZE_CONTACTS, 1);
    transition(l, s->buffers[6], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    indirect(s, l, COLOR, 0);
    transition(l, s->buffers[6], D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch(s, l, SIZE_COLORS, 1);
    transition(l, s->buffers[6], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    indirect(s, l, SCATTER, 0);
    for (UINT iter = 0; iter < s->iterations; iter++)
      sweep(s, l, VELOCITY);
    dispatch(s, l, INTEGRATE, 1 + (s->n * s->worlds - 1) / s->threads);
    sweep(s, l, POSITION);
    transition(l, s->buffers[6], D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  s->stepped = TRUE;
  return submit(s, b);
}
int bhop_physics_wait(Solver *s) {
  if (FAILED(s->failure) || !s->serial)
    return s->failure;
  if (!s->stepped) {
    HRESULT hr = ID3D12Fence_SetEventOnCompletion(s->fence, s->serial, NULL);
    return FAILED(hr) ? hr : ID3D12Device_GetDeviceRemovedReason(s->dev);
  }
  Slot *b;
  HRESULT hr = begin(s, &b);
  if (FAILED(hr))
    return hr;
  ID3D12GraphicsCommandList_CopyBufferRegion(b->list, s->result, 0,
                                             s->buffers[4], 4, 4);
  CHECK(submit(s, b));
  CHECK(ID3D12Fence_SetEventOnCompletion(s->fence, s->serial, NULL));
  CHECK(ID3D12Device_GetDeviceRemovedReason(s->dev));
  UINT *ptr;
  D3D12_RANGE read = {0, 4}, empty = {0, 0};
  CHECK(ID3D12Resource_Map(s->result, 0, &read, (void **)&ptr));
  UINT fault = *ptr;
  ID3D12Resource_Unmap(s->result, 0, &empty);
  if (fault)
    return 1;
  return S_OK;
fail:
  s->failure = hr;
  return hr;
}

// External compute submits to this same queue. Mark completion so observation
// and drop also cover a policy or reset command submitted after the most recent
// physics tick.
void *bhop_physics_queue(Solver *s) { return s->queue; }
int bhop_physics_mark(Solver *s) {
  if (FAILED(s->failure))
    return s->failure;
  HRESULT hr = ID3D12CommandQueue_Signal(s->queue, s->fence, s->serial + 1);
  if (SUCCEEDED(hr))
    ++s->serial;
  else
    s->failure = hr;
  return hr;
}

int bhop_physics_checkpoint(Solver *s, BOOL save, UINT first, UINT count) {
  UINT64 world_bytes = (UINT64)s->n * 36 * sizeof(float);
  if (!save &&
      (!s->checkpoint || first > s->worlds || count > s->worlds - first))
    return 1;
  HRESULT hr;
  if (save && !s->checkpoint) {
    hr = resource(s, world_bytes * s->worlds, FALSE, &s->checkpoint);
    if (FAILED(hr))
      return hr;
  }
  if (!save && !count)
    return S_OK;
  Slot *slot;
  hr = begin(s, &slot);
  if (FAILED(hr))
    return hr;
  if (save)
    ID3D12GraphicsCommandList_CopyResource(slot->list, s->checkpoint,
                                           s->buffers[0]);
  else
    ID3D12GraphicsCommandList_CopyBufferRegion(
        slot->list, s->buffers[0], world_bytes * first, s->checkpoint,
        world_bytes * first, world_bytes * count);
  return submit(s, slot);
}
