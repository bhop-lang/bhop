#include <stdint.h>
#include <stddef.h>

size_t bhop_metal_kernel_count(void) { return 0; }
void *bhop_metal_load_kernel(void *dev_ptr, const uint8_t *name, size_t len,
                            uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)dev_ptr; (void)name; (void)len; (void)err_buf; (void)err_cap;
    if (err_len) *err_len = 0;
    return NULL;
}

void *bhop_metal_device_default(void) { return NULL; }
void bhop_metal_device_free(void *dev_ptr) { (void)dev_ptr; }
size_t bhop_metal_device_name(void *dev_ptr, uint8_t *out, size_t cap) { (void)dev_ptr; (void)out; (void)cap; return 0; }
int32_t bhop_metal_device_has_unified_memory(void *dev_ptr) { (void)dev_ptr; return 0; }
uint64_t bhop_metal_device_max_buffer_length(void *dev_ptr) { (void)dev_ptr; return 0; }
uint64_t bhop_metal_device_recommended_working_set(void *dev_ptr) { (void)dev_ptr; return 0; }
uint64_t bhop_metal_device_max_threads_per_threadgroup(void *dev_ptr) { (void)dev_ptr; return 0; }
void bhop_metal_device_limits(void *dev_ptr, uint32_t out[6]) { (void)dev_ptr; if (out) { for (int i = 0; i < 6; i++) out[i] = 0; } }
uint32_t bhop_metal_kernel_max_invocations(const uint8_t *name, size_t len) { (void)name; (void)len; return 0; }
int32_t bhop_metal_is_available(void) { return 0; }
int32_t bhop_metal_has_kernel(const uint8_t *name, size_t len) { (void)name; (void)len; return 0; }
void *bhop_metal_device_get_cached_pipeline(void *dev_ptr, const uint8_t *name, size_t len,
                                           uint32_t *out_max_inv,
                                           uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)dev_ptr; (void)name; (void)len; (void)err_buf; (void)err_cap;
    if (out_max_inv) *out_max_inv = 0;
    if (err_len) *err_len = 0;
    return NULL;
}
void *bhop_metal_device_ensure_workspace(void *dev_ptr, size_t wid, size_t min_bytes)
{
    (void)dev_ptr; (void)wid; (void)min_bytes;
    return NULL;
}

void *bhop_metal_buffer_alloc(void *dev_ptr, size_t byte_len) { (void)dev_ptr; (void)byte_len; return NULL; }
void *bhop_metal_buffer_from_bytes(void *dev_ptr, const void *src, size_t byte_len) { (void)dev_ptr; (void)src; (void)byte_len; return NULL; }
void *bhop_metal_buffer_wrap_nocopy(void *dev_ptr, const void *ptr, size_t byte_len) { (void)dev_ptr; (void)ptr; (void)byte_len; return NULL; }
void bhop_metal_buffer_free(void *buf_ptr) { (void)buf_ptr; }
void *bhop_metal_buffer_contents(void *buf_ptr) { (void)buf_ptr; return NULL; }
size_t bhop_metal_buffer_length(void *buf_ptr) { (void)buf_ptr; return 0; }

void *bhop_metal_library_compile(void *dev_ptr, const uint8_t *src, size_t len,
                                uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)dev_ptr; (void)src; (void)len; (void)err_buf; (void)err_cap;
    if (err_len) *err_len = 0;
    return NULL;
}
void bhop_metal_library_free(void *lib_ptr) { (void)lib_ptr; }

void *bhop_metal_pipeline_new(void *dev_ptr, void *lib_ptr, const uint8_t *fn_name, size_t fn_len,
                             uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)dev_ptr; (void)lib_ptr; (void)fn_name; (void)fn_len; (void)err_buf; (void)err_cap;
    if (err_len) *err_len = 0;
    return NULL;
}
void bhop_metal_pipeline_free(void *pipe_ptr) { (void)pipe_ptr; }
void bhop_metal_pipeline_limits(void *ptr, uint32_t out[4]) { (void)ptr; for (int i = 0; i < 4; i++) out[i] = 0; }
uint64_t bhop_metal_pipeline_max_threads(void *pipe_ptr) { (void)pipe_ptr; return 0; }
uint64_t bhop_metal_pipeline_simd_width(void *pipe_ptr) { (void)pipe_ptr; return 0; }

void *bhop_metal_batch_new(void *dev_ptr) { (void)dev_ptr; return NULL; }
void bhop_metal_batch_free(void *batch_ptr) { (void)batch_ptr; }

int32_t bhop_metal_batch_dispatch(void *batch_ptr, void *pipe_ptr, const void *desc)
{
    (void)batch_ptr; (void)pipe_ptr; (void)desc;
    return -1;
}

int32_t bhop_metal_batch_mps_gemm(void *batch_ptr, void *dev_ptr, const void *desc)
{
    (void)batch_ptr; (void)dev_ptr; (void)desc;
    return -1;
}

int32_t bhop_metal_batch_commit(void *batch_ptr)
{
    (void)batch_ptr;
    return -1;
}

int32_t bhop_metal_batch_wait(void *batch_ptr, double *out_gpu_ns)
{
    (void)batch_ptr;
    if (out_gpu_ns) *out_gpu_ns = 0.0;
    return -1;
}

void *bhop_metal_event_new(void *dev_ptr) { (void)dev_ptr; return NULL; }
void bhop_metal_event_free(void *ev_ptr) { (void)ev_ptr; }
void bhop_metal_event_signal_cpu(void *ev_ptr, uint64_t val) { (void)ev_ptr; (void)val; }
void bhop_metal_event_wait_cpu(void *ev_ptr, uint64_t val) { (void)ev_ptr; (void)val; }
int32_t bhop_metal_batch_signal_event(void *batch_ptr, void *ev_ptr, uint64_t val) { (void)batch_ptr; (void)ev_ptr; (void)val; return -1; }
int32_t bhop_metal_batch_wait_event(void *batch_ptr, void *ev_ptr, uint64_t val) { (void)batch_ptr; (void)ev_ptr; (void)val; return -1; }

int32_t bhop_metal_batch_commit_and_wait(void *batch_ptr, double *out_gpu_ns)
{
    (void)batch_ptr;
    if (out_gpu_ns) *out_gpu_ns = 0.0;
    return -1;
}
