#include <stdint.h>
#include <stddef.h>

int32_t bhop_ane_is_available(void) { return 0; }
size_t bhop_ane_kernel_count(void) { return 0; }

void *bhop_ane_compile_ir(const uint8_t *ir, size_t ir_len,
                         const int64_t *shapes, uint32_t n_inputs,
                         int32_t compute_units,
                         uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)ir; (void)ir_len; (void)shapes; (void)n_inputs;
    (void)compute_units; (void)err_buf; (void)err_cap;
    if (err_len) *err_len = 0;
    return NULL;
}
size_t bhop_ane_kernel_ir(const uint8_t *name, size_t name_len, uint8_t *out, size_t cap)
{
    (void)name; (void)name_len; (void)out; (void)cap;
    return 0;
}
void *bhop_ane_load_kernel(const uint8_t *name, size_t name_len,
                          const int64_t *shapes, uint32_t n_inputs,
                          int32_t compute_units,
                          uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)name; (void)name_len; (void)shapes; (void)n_inputs;
    (void)compute_units; (void)err_buf; (void)err_cap;
    if (err_len) *err_len = 0;
    return NULL;
}
void bhop_ane_model_free(void *model) { (void)model; }
void bhop_ane_model_out_shape(void *model, int64_t *out_dims)
{
    (void)model;
    if (out_dims) { out_dims[0] = 0; out_dims[1] = 0; out_dims[2] = 0; }
}

void *bhop_ane_array_alloc_f16(int64_t d0, int64_t d1, int64_t d2)
{
    (void)d0; (void)d1; (void)d2;
    return NULL;
}
void bhop_ane_array_free(void *arr) { (void)arr; }
void *bhop_ane_array_data_f16(void *arr) { (void)arr; return NULL; }
size_t bhop_ane_array_count(void *arr) { (void)arr; return 0; }

int32_t bhop_ane_run(void *model, void *const *inputs, uint32_t n_inputs,
                    void *out_arr, double *out_ns,
                    uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    (void)model; (void)inputs; (void)n_inputs; (void)out_arr;
    if (out_ns) *out_ns = 0.0;
    (void)err_buf; (void)err_cap;
    if (err_len) *err_len = 0;
    return -1;
}
