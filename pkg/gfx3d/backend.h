/*
 * Backend-neutral native GPU + window C ABI for pkg/gfx3d.
 *
 * Implementations:
 *   - Windows : dx12_view.c (Direct3D 12 + Win32)
 *   - macOS : metal_view.m (Metal + Cocoa, Apple Silicon / Intel Mac)
 *   - Linux : linux_stub.c (placeholder for Vulkan + Wayland/X11 covering
 *             NVIDIA, AMD RADV, and Intel ANV, or OpenGL 4.5+ fallback)
 *
 * Canonical conventions expected by pkg/gfx3d:
 *   - Right-handed world space (+Y up), counter-clockwise front faces,
 *     column-major 4x4 matrices.
 *   - Vertex layout: 11 floats per vertex (pos[3], normal[3], uv[2], color[3]).
 *   - Instance layout: pos_scale = float4(x, y, z, scale),
 *     color = float4(r, g, b, yaw_rad).
 *   - Clip space: backends with inverted NDC Y (Vulkan) or [-1, 1] depth
 *     (OpenGL) apply clip-space fixup inside their vertex shader or projection
 *     so BunnyHopper Camera / Scene / shadow matrices remain platform-agnostic.
 */

#ifndef BHOP_GFX3D_BACKEND_H
#define BHOP_GFX3D_BACKEND_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Backend identifiers (match pkg/gfx3d.GpuBackend) */
#define BHOP_GFX3D_BACKEND_NONE     0
#define BHOP_GFX3D_BACKEND_METAL    1
#define BHOP_GFX3D_BACKEND_VULKAN   2
#define BHOP_GFX3D_BACKEND_OPENGL   3
#define BHOP_GFX3D_BACKEND_SOFTWARE 4
#define BHOP_GFX3D_BACKEND_D3D12    5

/* Shader source languages (match pkg/gfx3d.ShaderLang) */
#define BHOP_GFX3D_SHADER_MSL   1
#define BHOP_GFX3D_SHADER_GLSL  2
#define BHOP_GFX3D_SHADER_SPIRV 3
#define BHOP_GFX3D_SHADER_WGSL  4
#define BHOP_GFX3D_SHADER_HLSL  5

/* Window event kinds (match pkg/gfx3d.WindowEvent) */
#define BHOP_GFX3D_EVENT_KEYDOWN    1
#define BHOP_GFX3D_EVENT_MOUSE_DRAG 2
#define BHOP_GFX3D_EVENT_SCROLL     3
#define BHOP_GFX3D_EVENT_CLOSE      4
#define BHOP_GFX3D_EVENT_PAN        5
#define BHOP_GFX3D_EVENT_RESIZED    6

/* Special non-ASCII key codes for bhop_gfx3d_backend_is_key_down / KeyDown */
#define BHOP_GFX3D_KEY_LEFT         128
#define BHOP_GFX3D_KEY_RIGHT        129
#define BHOP_GFX3D_KEY_UP           130
#define BHOP_GFX3D_KEY_DOWN         131

/* std140-aligned 100-float uniform block shared across Metal, Vulkan, OpenGL */
typedef struct {
    float mvp[16];
    float model[16];
    float light_vp[16];
    float albedo_metallic[4];
    float emissive_roughness[4];
    float cam_pos_shading[4];
    float ambient_color[4];
    float light_pos_type[4][4];
    float light_color_int[4][4];
    float anim_params[4];
} BhopGfx3dDrawUniforms;

typedef struct {
    int32_t kind;
    int32_t key_code;
    float dx;
    float dy;
} BhopGfx3dEvent;

/* Window lifecycle & device query */
void *bhop_gfx3d_backend_open(
    const uint8_t *title,
    int32_t title_len,
    uint32_t width,
    uint32_t height,
    int32_t default_shader_lang,
    const uint8_t *default_shader_src,
    int32_t default_shader_len
);
void bhop_gfx3d_backend_close(void *handle);
void bhop_gfx3d_backend_device_info(
    void *handle,
    int32_t *backend_out,
    uint8_t *name_buf,
    int32_t name_cap,
    int32_t *name_len_out,
    uint8_t *vendor_buf,
    int32_t vendor_cap,
    int32_t *vendor_len_out
);

/* GPU-resident mesh, texture, and instance resource cache */
void bhop_gfx3d_backend_upload_mesh(
    void *handle,
    int32_t mesh_id,
    const float *vertex_floats,
    uint32_t vertex_count,
    const uint32_t *indices,
    uint32_t index_count
);
int32_t bhop_gfx3d_backend_has_mesh(void *handle, int32_t mesh_id);
void bhop_gfx3d_backend_free_mesh(void *handle, int32_t mesh_id);

void bhop_gfx3d_backend_upload_texture(
    void *handle,
    int32_t tex_id,
    const uint8_t *rgb_bytes,
    uint32_t width,
    uint32_t height
);
int32_t bhop_gfx3d_backend_has_texture(void *handle, int32_t tex_id);
void bhop_gfx3d_backend_free_texture(void *handle, int32_t tex_id);

void bhop_gfx3d_backend_upload_instances(
    void *handle,
    const float *inst_pos_scale,
    const float *inst_color,
    uint32_t instance_count
);
/* Bind two same-device float4 streams (MTLBuffer or ID3D12Resource).
 * The producer completes writes before this call and may resume after end_frame. */
int32_t bhop_gfx3d_backend_upload_instances_external(
    void *handle,
    void *pos_gpu_handle,
    void *col_gpu_handle,
    uint32_t instance_count
);

/* Shader override */
int32_t bhop_gfx3d_backend_set_shader(
    void *handle,
    int32_t shader_lang,
    const uint8_t *src,
    int32_t src_len
);

/* Window input & metadata */
int32_t bhop_gfx3d_backend_is_key_down(void *handle, int32_t ascii_key);
void bhop_gfx3d_backend_set_title(void *handle, const uint8_t *title, int32_t title_len);
int32_t bhop_gfx3d_backend_poll(
    void *handle,
    int32_t *kind_out,
    int32_t *key_out,
    float *dx_out,
    float *dy_out
);
void bhop_gfx3d_backend_size(void *handle, uint32_t *w_out, uint32_t *h_out);
void bhop_gfx3d_backend_logical_size(void *handle, float *w_out, float *h_out);

/* 2D HUD overlay primitives (logical coordinates, drawn over 3D before present) */
void bhop_gfx3d_backend_hud_rect(
    void *handle,
    float x, float y, float w, float h,
    float r, float g, float b, float a
);
void bhop_gfx3d_backend_hud_text(
    void *handle,
    float x, float y, float size,
    float r, float g, float b, float a,
    const uint8_t *text,
    int32_t text_len
);

/* Two-pass frame encoding: directional shadow map + MSAA PBR color pass */
int32_t bhop_gfx3d_backend_begin_shadow(void *handle);
void bhop_gfx3d_backend_draw_shadow_cached(void *handle, int32_t mesh_id, const float *uniforms_floats);
void bhop_gfx3d_backend_draw_shadow_instanced_cached(
    void *handle,
    int32_t mesh_id,
    const float *uniforms_floats,
    uint32_t instance_count
);
int32_t bhop_gfx3d_backend_begin_frame(void *handle, float r, float g, float b);
void bhop_gfx3d_backend_draw_cached(
    void *handle,
    int32_t mesh_id,
    const float *uniforms_floats,
    int32_t tex_id,
    int32_t wireframe
);
void bhop_gfx3d_backend_draw_instanced_cached(
    void *handle,
    int32_t mesh_id,
    const float *uniforms_floats,
    int32_t tex_id,
    uint32_t instance_count,
    int32_t wireframe
);
void bhop_gfx3d_backend_end_frame(void *handle);

#ifdef __cplusplus
}
#endif

#endif /* BHOP_GFX3D_BACKEND_H */
