/*
 * Linux / non-macOS stub implementation of pkg/gfx3d/backend.h.
 *
 * Replace or extend this file in pkg/gfx3d/bhop.manifest with a native
 * Vulkan + Wayland/X11 implementation (supporting NVIDIA, AMD RADV, and
 * Intel ANV via a single driver API) or OpenGL 4.5+ fallback without
 * changing any BunnyHopper code in pkg/gfx3d/window.bhop.
 */

#include "backend.h"
#include <stddef.h>

void *bhop_gfx3d_backend_open(
    const uint8_t *title,
    int32_t title_len,
    uint32_t width,
    uint32_t height,
    int32_t default_shader_lang,
    const uint8_t *default_shader_src,
    int32_t default_shader_len
) {
    (void)title; (void)title_len; (void)width; (void)height;
    (void)default_shader_lang; (void)default_shader_src; (void)default_shader_len;
    return NULL;
}

void bhop_gfx3d_backend_close(void *handle) {
    (void)handle;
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
    (void)handle; (void)name_buf; (void)name_cap; (void)vendor_buf; (void)vendor_cap;
    if (backend_out) *backend_out = BHOP_GFX3D_BACKEND_NONE;
    if (name_len_out) *name_len_out = 0;
    if (vendor_len_out) *vendor_len_out = 0;
}

void bhop_gfx3d_backend_upload_mesh(
    void *handle, int32_t mesh_id,
    const float *vertex_floats, uint32_t vertex_count,
    const uint32_t *indices, uint32_t index_count
) {
    (void)handle; (void)mesh_id; (void)vertex_floats; (void)vertex_count; (void)indices; (void)index_count;
}
int32_t bhop_gfx3d_backend_has_mesh(void *handle, int32_t mesh_id) { (void)handle; (void)mesh_id; return 0; }
void bhop_gfx3d_backend_free_mesh(void *handle, int32_t mesh_id) { (void)handle; (void)mesh_id; }

void bhop_gfx3d_backend_upload_texture(
    void *handle, int32_t tex_id, const uint8_t *rgb_bytes, uint32_t width, uint32_t height
) {
    (void)handle; (void)tex_id; (void)rgb_bytes; (void)width; (void)height;
}
int32_t bhop_gfx3d_backend_has_texture(void *handle, int32_t tex_id) { (void)handle; (void)tex_id; return 0; }
void bhop_gfx3d_backend_free_texture(void *handle, int32_t tex_id) { (void)handle; (void)tex_id; }

void bhop_gfx3d_backend_upload_instances(
    void *handle, const float *inst_pos_scale, const float *inst_color, uint32_t instance_count
) {
    (void)handle; (void)inst_pos_scale; (void)inst_color; (void)instance_count;
}
int32_t bhop_gfx3d_backend_upload_instances_external(
    void *handle, void *pos_gpu_handle, void *col_gpu_handle, uint32_t instance_count
) {
    (void)handle; (void)pos_gpu_handle; (void)col_gpu_handle; (void)instance_count;
    return -1;
}

int32_t bhop_gfx3d_backend_set_shader(void *handle, int32_t shader_lang, const uint8_t *src, int32_t src_len) {
    (void)handle; (void)shader_lang; (void)src; (void)src_len;
    return -1;
}

int32_t bhop_gfx3d_backend_is_key_down(void *handle, int32_t ascii_key) { (void)handle; (void)ascii_key; return 0; }
void bhop_gfx3d_backend_set_title(void *handle, const uint8_t *title, int32_t title_len) {
    (void)handle; (void)title; (void)title_len;
}
int32_t bhop_gfx3d_backend_poll(void *handle, int32_t *kind_out, int32_t *key_out, float *dx_out, float *dy_out) {
    (void)handle; (void)kind_out; (void)key_out; (void)dx_out; (void)dy_out;
    return 0;
}
void bhop_gfx3d_backend_size(void *handle, uint32_t *w_out, uint32_t *h_out) {
    (void)handle;
    if (w_out) *w_out = 1;
    if (h_out) *h_out = 1;
}
void bhop_gfx3d_backend_logical_size(void *handle, float *w_out, float *h_out) {
    (void)handle;
    if (w_out) *w_out = 1.0f;
    if (h_out) *h_out = 1.0f;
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

int32_t bhop_gfx3d_backend_begin_shadow(void *handle) { (void)handle; return -1; }
void bhop_gfx3d_backend_draw_shadow_cached(void *handle, int32_t mesh_id, const float *uniforms_floats) {
    (void)handle; (void)mesh_id; (void)uniforms_floats;
}
void bhop_gfx3d_backend_draw_shadow_instanced_cached(
    void *handle, int32_t mesh_id, const float *uniforms_floats, uint32_t instance_count
) {
    (void)handle; (void)mesh_id; (void)uniforms_floats; (void)instance_count;
}
int32_t bhop_gfx3d_backend_begin_frame(void *handle, float r, float g, float b) {
    (void)handle; (void)r; (void)g; (void)b;
    return -1;
}
void bhop_gfx3d_backend_draw_cached(
    void *handle, int32_t mesh_id, const float *uniforms_floats, int32_t tex_id, int32_t wireframe
) {
    (void)handle; (void)mesh_id; (void)uniforms_floats; (void)tex_id; (void)wireframe;
}
void bhop_gfx3d_backend_draw_instanced_cached(
    void *handle, int32_t mesh_id, const float *uniforms_floats, int32_t tex_id, uint32_t instance_count, int32_t wireframe
) {
    (void)handle; (void)mesh_id; (void)uniforms_floats; (void)tex_id; (void)instance_count; (void)wireframe;
}
void bhop_gfx3d_backend_end_frame(void *handle) { (void)handle; }
