#import <Foundation/Foundation.h>
#import <CoreML/CoreML.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "bhop_kernel_table.h"

__attribute__((weak))
const BhopKernelEntry *bhop_kernel_table(size_t *out_count)
{
    if (out_count) *out_count = 0;
    return NULL;
}

static void copy_nsstring(NSString *s, uint8_t *out, size_t cap, size_t *out_len)
{
    if (!out_len) return;
    if (!s || !out || cap == 0) { *out_len = 0; return; }
    const char *u = [s UTF8String];
    if (!u) { *out_len = 0; return; }
    size_t n = strlen(u);
    if (n > cap) n = cap;
    memcpy(out, u, n);
    *out_len = n;
}

/* ---- Minimal Protobuf encoder for CoreML MIL (specVersion 7, CoreML6) ------ */

typedef struct PB {
    uint8_t *data;
    size_t len, cap;
} PB;

static void pb_grow(PB *b, size_t extra)
{
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra) nc *= 2;
    b->data = realloc(b->data, nc);
    b->cap = nc;
}

static void pb_bytes_raw(PB *b, const void *p, size_t n)
{
    pb_grow(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void pb_varint(PB *b, uint64_t v)
{
    uint8_t tmp[10];
    size_t n = 0;
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) byte |= 0x80u;
        tmp[n++] = byte;
    } while (v);
    pb_bytes_raw(b, tmp, n);
}

static void pb_field_varint(PB *b, uint32_t fn, uint64_t v)
{
    pb_varint(b, ((uint64_t)fn << 3) | 0u);
    pb_varint(b, v);
}

static void pb_field_bytes(PB *b, uint32_t fn, const void *p, size_t n)
{
    pb_varint(b, ((uint64_t)fn << 3) | 2u);
    pb_varint(b, (uint64_t)n);
    pb_bytes_raw(b, p, n);
}

static void pb_field_str(PB *b, uint32_t fn, const char *s)
{
    pb_field_bytes(b, fn, s, strlen(s));
}

static void pb_field_map(PB *b, uint32_t fn, const char *key, const PB *val)
{
    PB entry = { 0 };
    pb_field_str(&entry, 1, key);
    pb_field_bytes(&entry, 2, val->data, val->len);
    pb_field_bytes(b, fn, entry.data, entry.len);
    free(entry.data);
}

static void pb_tensor_type_rank(PB *out, uint32_t mil_dt, uint32_t rank, const int64_t dims[3])
{
    PB tt = { 0 };
    pb_field_varint(&tt, 1, mil_dt); /* 10 = FLOAT16, 1 = BOOL */
    pb_field_varint(&tt, 2, rank);
    for (uint32_t i = 0; i < rank; i++) {
        PB cd = { 0 }, dim = { 0 };
        pb_field_varint(&cd, 1, (uint64_t)dims[i]);
        pb_field_bytes(&dim, 1, cd.data, cd.len);
        pb_field_bytes(&tt, 3, dim.data, dim.len);
        free(cd.data);
        free(dim.data);
    }
    pb_field_bytes(out, 1, tt.data, tt.len);
    free(tt.data);
}

static void pb_named_val_rank(PB *out, const char *name, uint32_t mil_dt, uint32_t rank, const int64_t dims[3])
{
    PB vt = { 0 };
    pb_tensor_type_rank(&vt, mil_dt, rank, dims);
    pb_field_str(out, 1, name);
    pb_field_bytes(out, 2, vt.data, vt.len);
    free(vt.data);
}

static void pb_value_f16_scalar(PB *out, double val)
{
    __fp16 h = (__fp16)val;
    uint8_t bytes[2];
    memcpy(bytes, &h, 2);
    PB tt = { 0 }, vt = { 0 }, rb = { 0 }, tv = { 0 }, iv = { 0 };
    pb_field_varint(&tt, 1, 10); /* FLOAT16 */
    pb_field_varint(&tt, 2, 0);  /* rank 0 */
    pb_field_bytes(&vt, 1, tt.data, tt.len);
    pb_field_bytes(&rb, 1, bytes, 2);
    pb_field_bytes(&tv, 7, rb.data, rb.len); /* TensorValue.bytes = field 7 */
    pb_field_bytes(&iv, 1, tv.data, tv.len);
    pb_field_bytes(out, 2, vt.data, vt.len);
    pb_field_bytes(out, 3, iv.data, iv.len);
    free(tt.data); free(vt.data); free(rb.data); free(tv.data); free(iv.data);
}

static void pb_arg_f16_scalar(PB *out, double val)
{
    PB v = { 0 }, bind = { 0 };
    pb_value_f16_scalar(&v, val);
    pb_field_bytes(&bind, 2, v.data, v.len);
    pb_field_bytes(out, 1, bind.data, bind.len);
    free(v.data); free(bind.data);
}

static void pb_arg_name(PB *out, const char *name)
{
    PB bind = { 0 };
    pb_field_str(&bind, 1, name);
    pb_field_bytes(out, 1, bind.data, bind.len);
    free(bind.data);
}

static void pb_arg_bool(PB *out, int val)
{
    PB tt = { 0 }, vt = { 0 }, rb = { 0 }, tv = { 0 }, iv = { 0 }, v = { 0 }, bind = { 0 };
    pb_field_varint(&tt, 1, 1); /* BOOL */
    pb_field_varint(&tt, 2, 0); /* rank 0 */
    pb_field_bytes(&vt, 1, tt.data, tt.len);
    pb_field_varint(&rb, 1, val ? 1u : 0u);
    pb_field_bytes(&tv, 3, rb.data, rb.len);
    pb_field_bytes(&iv, 1, tv.data, tv.len);
    pb_field_bytes(&v, 2, vt.data, vt.len);
    pb_field_bytes(&v, 3, iv.data, iv.len);
    pb_field_bytes(&bind, 2, v.data, v.len);
    pb_field_bytes(out, 1, bind.data, bind.len);
    free(tt.data); free(vt.data); free(rb.data); free(tv.data);
    free(iv.data); free(v.data); free(bind.data);
}

static void pb_arg_i32(PB *out, int32_t val)
{
    PB tt = { 0 }, vt = { 0 }, ri = { 0 }, tv = { 0 }, iv = { 0 }, v = { 0 }, bind = { 0 };
    pb_field_varint(&tt, 1, 7); /* INT32 */
    pb_field_varint(&tt, 2, 0); /* rank 0 */
    pb_field_bytes(&vt, 1, tt.data, tt.len);
    pb_field_varint(&ri, 1, (uint64_t)(int64_t)val);
    pb_field_bytes(&tv, 2, ri.data, ri.len);
    pb_field_bytes(&iv, 1, tv.data, tv.len);
    pb_field_bytes(&v, 2, vt.data, vt.len);
    pb_field_bytes(&v, 3, iv.data, iv.len);
    pb_field_bytes(&bind, 2, v.data, v.len);
    pb_field_bytes(out, 1, bind.data, bind.len);
    free(tt.data); free(vt.data); free(ri.data); free(tv.data);
    free(iv.data); free(v.data); free(bind.data);
}

static void pb_arg_str(PB *out, const char *s)
{
    PB tt = { 0 }, vt = { 0 }, rs = { 0 }, tv = { 0 }, iv = { 0 }, v = { 0 }, bind = { 0 };
    pb_field_varint(&tt, 1, 2); /* STRING */
    pb_field_varint(&tt, 2, 0); /* rank 0 */
    pb_field_bytes(&vt, 1, tt.data, tt.len);
    pb_field_str(&rs, 1, s);
    pb_field_bytes(&tv, 4, rs.data, rs.len);
    pb_field_bytes(&iv, 1, tv.data, tv.len);
    pb_field_bytes(&v, 2, vt.data, vt.len);
    pb_field_bytes(&v, 3, iv.data, iv.len);
    pb_field_bytes(&bind, 2, v.data, v.len);
    pb_field_bytes(out, 1, bind.data, bind.len);
    free(tt.data); free(vt.data); free(rs.data); free(tv.data);
    free(iv.data); free(v.data); free(bind.data);
}

static void pb_feat_desc(PB *out, const char *name, const int64_t dims[3])
{
    PB packed = { 0 }, aft = { 0 }, ft = { 0 };
    for (int i = 0; i < 3; i++) pb_varint(&packed, (uint64_t)dims[i]);
    pb_field_bytes(&aft, 1, packed.data, packed.len);
    pb_field_varint(&aft, 2, 65552); /* FLOAT16 */
    pb_field_bytes(&ft, 5, aft.data, aft.len);
    pb_field_str(out, 1, name);
    pb_field_bytes(out, 3, ft.data, ft.len);
    free(packed.data); free(aft.data); free(ft.data);
}

/* ---- Build CoreML .mlmodel protobuf from ANE_IR text + concrete shapes ----- */

enum { MAX_ANE_VALS = 512 };

static int is_unary_mil_op(const char *op)
{
    return strcmp(op, "silu") == 0 || strcmp(op, "relu") == 0 ||
           strcmp(op, "exp") == 0 || strcmp(op, "exp2") == 0 ||
           strcmp(op, "log") == 0 || strcmp(op, "sqrt") == 0 ||
           strcmp(op, "rsqrt") == 0 || strcmp(op, "tanh") == 0 ||
           strcmp(op, "sin") == 0 || strcmp(op, "cos") == 0 ||
           strcmp(op, "abs") == 0 || strcmp(op, "floor") == 0 ||
           strcmp(op, "ceil") == 0;
}

static int is_binary_arith_mil_op(const char *op)
{
    return strcmp(op, "add") == 0 || strcmp(op, "sub") == 0 ||
           strcmp(op, "mul") == 0 || strcmp(op, "real_div") == 0 ||
           strcmp(op, "minimum") == 0 || strcmp(op, "maximum") == 0 ||
           strcmp(op, "pow") == 0;
}

static int is_binary_cmp_mil_op(const char *op)
{
    return strcmp(op, "greater") == 0 || strcmp(op, "greater_equal") == 0 ||
           strcmp(op, "less") == 0 || strcmp(op, "less_equal") == 0 ||
           strcmp(op, "equal") == 0 || strcmp(op, "not_equal") == 0;
}

static int build_mil_model_from_ir(const char *ir, size_t ir_len,
                                   const int64_t *in_shapes, uint32_t n_inputs,
                                   PB *out_model, int64_t out_dims[3],
                                   char *out_name_buf, size_t out_name_cap,
                                   uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    int64_t vshapes[MAX_ANE_VALS][3];
    uint8_t vvalid[MAX_ANE_VALS];
    uint8_t vrank[MAX_ANE_VALS];
    uint8_t vdtype[MAX_ANE_VALS];
    memset(vshapes, 0, sizeof vshapes);
    memset(vvalid, 0, sizeof vvalid);
    memset(vrank, 0, sizeof vrank);
    memset(vdtype, 0, sizeof vdtype);

    PB blk = { 0 };
    PB func = { 0 };
    PB desc = { 0 };

    uint32_t ir_n_inputs = 0;
    int out_vid = -1;

    char *copy = malloc(ir_len + 1);
    memcpy(copy, ir, ir_len);
    copy[ir_len] = '\0';

    char *saveptr = NULL;
    for (char *line = strtok_r(copy, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        if (strncmp(line, "ANE_IR ", 7) == 0) {
            continue;
        } else if (strncmp(line, "IN ", 3) == 0) {
            ir_n_inputs = (uint32_t)strtoul(line + 3, NULL, 10);
            if (ir_n_inputs != n_inputs || n_inputs > 8) {
                copy_nsstring([NSString stringWithFormat:@"ANE kernel expects %u inputs, got %u",
                               ir_n_inputs, n_inputs], err_buf, err_cap, err_len);
                free(copy); free(blk.data); free(func.data); free(desc.data);
                return -1;
            }
            for (uint32_t i = 0; i < n_inputs; i++) {
                vshapes[i][0] = in_shapes[i * 3 + 0];
                vshapes[i][1] = in_shapes[i * 3 + 1];
                vshapes[i][2] = in_shapes[i * 3 + 2];
                vvalid[i] = 1;
                vrank[i] = 3;
                vdtype[i] = 10;
                char nm[32];
                snprintf(nm, sizeof nm, "v%u", i);
                PB nv = { 0 }, fd = { 0 };
                pb_named_val_rank(&nv, nm, 10, 3, vshapes[i]);
                pb_field_bytes(&func, 1, nv.data, nv.len);
                pb_feat_desc(&fd, nm, vshapes[i]);
                pb_field_bytes(&desc, 1, fd.data, fd.len);
                free(nv.data); free(fd.data);
            }
        } else if (strncmp(line, "CONST ", 6) == 0) {
            int dst = -1;
            double fval = 0.0;
            if (sscanf(line + 6, "v%d %lf", &dst, &fval) != 2 || dst < 0 || dst >= MAX_ANE_VALS) {
                copy_nsstring(@"malformed ANE_IR const", err_buf, err_cap, err_len);
                free(copy); free(blk.data); free(func.data); free(desc.data);
                return -1;
            }
            char nm_dst[32];
            snprintf(nm_dst, sizeof nm_dst, "v%d", dst);
            int64_t zdims[3] = { 0, 0, 0 };
            PB op = { 0 }, val_pb = { 0 }, nv = { 0 };
            pb_field_str(&op, 1, "const");
            pb_value_f16_scalar(&val_pb, fval);
            pb_field_map(&op, 5, "val", &val_pb);
            pb_named_val_rank(&nv, nm_dst, 10, 0, zdims);
            pb_field_bytes(&op, 3, nv.data, nv.len);
            pb_field_bytes(&blk, 3, op.data, op.len);
            free(op.data); free(val_pb.data); free(nv.data);
            vvalid[dst] = 1;
            vrank[dst] = 0;
            vdtype[dst] = 10;
        } else if (strncmp(line, "OP ", 3) == 0) {
            char op_kind[32] = { 0 };
            int dst = -1, a = -1, b = -1, c = -1;
            int nread = sscanf(line + 3, "%31s v%d v%d v%d v%d", op_kind, &dst, &a, &b, &c);
            if (nread < 3 || dst < 0 || dst >= MAX_ANE_VALS || a < 0 || a >= MAX_ANE_VALS || !vvalid[a]) {
                copy_nsstring(@"malformed ANE_IR op", err_buf, err_cap, err_len);
                free(copy); free(blk.data); free(func.data); free(desc.data);
                return -1;
            }
            char nm_dst[32], nm_a[32], nm_b[32], nm_c[32];
            snprintf(nm_dst, sizeof nm_dst, "v%d", dst);
            snprintf(nm_a, sizeof nm_a, "v%d", a);
            snprintf(nm_b, sizeof nm_b, "v%d", b);
            snprintf(nm_c, sizeof nm_c, "v%d", c);

            PB op = { 0 };
            int64_t ds[3] = { vshapes[a][0], vshapes[a][1], vshapes[a][2] };
            uint8_t dr = vrank[a];
            uint8_t dt = 10;

            if (strcmp(op_kind, "matmul") == 0 || strcmp(op_kind, "matmul_tb") == 0) {
                int tb = (strcmp(op_kind, "matmul_tb") == 0);
                if (nread < 4 || b < 0 || b >= MAX_ANE_VALS || !vvalid[b]) {
                    free(copy); free(blk.data); free(func.data); free(desc.data);
                    return -1;
                }
                int64_t k_a = vshapes[a][2];
                int64_t k_b = tb ? vshapes[b][2] : vshapes[b][1];
                int64_t n_b = tb ? vshapes[b][1] : vshapes[b][2];
                if (k_a != k_b) {
                    copy_nsstring([NSString stringWithFormat:@"ANE matmul inner dim mismatch: %lld vs %lld",
                                   (long long)k_a, (long long)k_b], err_buf, err_cap, err_len);
                    free(copy); free(blk.data); free(func.data); free(desc.data);
                    return -1;
                }
                ds[0] = vshapes[a][0];
                ds[1] = vshapes[a][1];
                ds[2] = n_b;
                dr = 3;
                PB ax = { 0 }, ay = { 0 }, tx = { 0 }, ty = { 0 };
                pb_arg_name(&ax, nm_a);
                pb_arg_name(&ay, nm_b);
                pb_arg_bool(&tx, 0);
                pb_arg_bool(&ty, tb);
                pb_field_str(&op, 1, "matmul");
                pb_field_map(&op, 2, "x", &ax);
                pb_field_map(&op, 2, "y", &ay);
                pb_field_map(&op, 2, "transpose_x", &tx);
                pb_field_map(&op, 2, "transpose_y", &ty);
                free(ax.data); free(ay.data); free(tx.data); free(ty.data);
            } else if (is_binary_arith_mil_op(op_kind) || is_binary_cmp_mil_op(op_kind)) {
                if (nread < 4 || b < 0 || b >= MAX_ANE_VALS || !vvalid[b]) {
                    free(copy); free(blk.data); free(func.data); free(desc.data);
                    return -1;
                }
                if (vrank[a] == 3) {
                    ds[0] = vshapes[a][0]; ds[1] = vshapes[a][1]; ds[2] = vshapes[a][2];
                    dr = 3;
                } else if (vrank[b] == 3) {
                    ds[0] = vshapes[b][0]; ds[1] = vshapes[b][1]; ds[2] = vshapes[b][2];
                    dr = 3;
                } else {
                    dr = 0;
                }
                dt = is_binary_cmp_mil_op(op_kind) ? 1 : 10;
                PB ax = { 0 }, ay = { 0 };
                pb_arg_name(&ax, nm_a);
                pb_arg_name(&ay, nm_b);
                pb_field_str(&op, 1, op_kind);
                pb_field_map(&op, 2, "x", &ax);
                pb_field_map(&op, 2, "y", &ay);
                free(ax.data); free(ay.data);
            } else if (strcmp(op_kind, "neg") == 0) {
                PB ax = { 0 }, ay = { 0 };
                pb_arg_name(&ax, nm_a);
                pb_arg_f16_scalar(&ay, -1.0);
                pb_field_str(&op, 1, "mul");
                pb_field_map(&op, 2, "x", &ax);
                pb_field_map(&op, 2, "y", &ay);
                free(ax.data); free(ay.data);
            } else if (strcmp(op_kind, "select") == 0) {
                if (nread < 5 || b < 0 || b >= MAX_ANE_VALS || !vvalid[b] ||
                    c < 0 || c >= MAX_ANE_VALS || !vvalid[c]) {
                    free(copy); free(blk.data); free(func.data); free(desc.data);
                    return -1;
                }
                if (vrank[b] == 3) {
                    ds[0] = vshapes[b][0]; ds[1] = vshapes[b][1]; ds[2] = vshapes[b][2]; dr = 3;
                } else if (vrank[c] == 3) {
                    ds[0] = vshapes[c][0]; ds[1] = vshapes[c][1]; ds[2] = vshapes[c][2]; dr = 3;
                } else if (vrank[a] == 3) {
                    ds[0] = vshapes[a][0]; ds[1] = vshapes[a][1]; ds[2] = vshapes[a][2]; dr = 3;
                } else {
                    dr = 0;
                }
                PB acond = { 0 }, aa = { 0 }, ab = { 0 };
                pb_arg_name(&acond, nm_a);
                pb_arg_name(&aa, nm_b);
                pb_arg_name(&ab, nm_c);
                pb_field_str(&op, 1, "select");
                pb_field_map(&op, 2, "cond", &acond);
                pb_field_map(&op, 2, "a", &aa);
                pb_field_map(&op, 2, "b", &ab);
                free(acond.data); free(aa.data); free(ab.data);
            } else if (is_unary_mil_op(op_kind)) {
                PB ax = { 0 };
                pb_arg_name(&ax, nm_a);
                pb_field_str(&op, 1, op_kind);
                pb_field_map(&op, 2, "x", &ax);
                free(ax.data);
            } else if (strcmp(op_kind, "gelu") == 0) {
                PB ax = { 0 }, am = { 0 };
                pb_arg_name(&ax, nm_a);
                pb_arg_str(&am, "EXACT");
                pb_field_str(&op, 1, "gelu");
                pb_field_map(&op, 2, "x", &ax);
                pb_field_map(&op, 2, "mode", &am);
                free(ax.data); free(am.data);
            } else if (strcmp(op_kind, "softmax") == 0) {
                PB ax = { 0 }, aax = { 0 };
                pb_arg_name(&ax, nm_a);
                pb_arg_i32(&aax, -1);
                pb_field_str(&op, 1, "softmax");
                pb_field_map(&op, 2, "x", &ax);
                pb_field_map(&op, 2, "axis", &aax);
                free(ax.data); free(aax.data);
            } else {
                free(op.data); free(copy); free(blk.data); free(func.data); free(desc.data);
                return -1;
            }

            vshapes[dst][0] = ds[0];
            vshapes[dst][1] = ds[1];
            vshapes[dst][2] = ds[2];
            vvalid[dst] = 1;
            vrank[dst] = dr;
            vdtype[dst] = dt;
            PB nv = { 0 };
            pb_named_val_rank(&nv, nm_dst, dt, dr, ds);
            pb_field_bytes(&op, 3, nv.data, nv.len);
            pb_field_bytes(&blk, 3, op.data, op.len);
            free(nv.data); free(op.data);
        } else if (strncmp(line, "OUT ", 4) == 0) {
            if (sscanf(line + 4, "v%d", &out_vid) != 1 || out_vid < 0 || out_vid >= MAX_ANE_VALS || !vvalid[out_vid]) {
                free(copy); free(blk.data); free(func.data); free(desc.data);
                return -1;
            }
        }
    }
    free(copy);

    if (out_vid < 0) {
        free(blk.data); free(func.data); free(desc.data);
        return -1;
    }

    snprintf(out_name_buf, out_name_cap, "v%d", out_vid);
    out_dims[0] = vshapes[out_vid][0];
    out_dims[1] = vshapes[out_vid][1];
    out_dims[2] = vshapes[out_vid][2];

    pb_field_str(&blk, 2, out_name_buf);
    pb_field_str(&func, 2, "CoreML6");
    pb_field_map(&func, 3, "CoreML6", &blk);

    PB prog = { 0 };
    pb_field_varint(&prog, 1, 1);
    pb_field_map(&prog, 2, "main", &func);

    PB fd_out = { 0 };
    pb_feat_desc(&fd_out, out_name_buf, out_dims);
    pb_field_bytes(&desc, 10, fd_out.data, fd_out.len);

    pb_field_varint(out_model, 1, 7); /* specificationVersion = 7 */
    pb_field_bytes(out_model, 2, desc.data, desc.len);
    pb_field_bytes(out_model, 502, prog.data, prog.len);

    free(blk.data); free(func.data); free(prog.data); free(desc.data); free(fd_out.data);
    return 0;
}

/* ---- CoreML Runtime Wrappers ----------------------------------------------- */

@interface BhopAneModel : NSObject {
@public
    MLModel *model;
    NSURL *compiledURL;
    int64_t outDims[3];
    NSString *outName;
    uint32_t nInputs;
}
@end

@implementation BhopAneModel
- (void)dealloc
{
    if (compiledURL) {
        [[NSFileManager defaultManager] removeItemAtURL:compiledURL error:nil];
    }
}
@end

int32_t bhop_ane_is_available(void) { return 1; }

size_t bhop_ane_kernel_count(void)
{
    size_t n = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&n);
    if (!tbl) return 0;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "ane") == 0) m++;
    }
    return m;
}

void *bhop_ane_compile_ir(const uint8_t *ir, size_t ir_len,
                         const int64_t *shapes, uint32_t n_inputs,
                         int32_t compute_units,
                         uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (err_len) *err_len = 0;
    if (!ir || ir_len == 0 || !shapes || n_inputs == 0) return NULL;
    @autoreleasepool {
        PB model_pb = { 0 };
        int64_t out_dims[3] = { 0, 0, 0 };
        char out_name[32] = { 0 };
        if (build_mil_model_from_ir((const char *)ir, ir_len, shapes, n_inputs,
                                    &model_pb, out_dims, out_name, sizeof out_name,
                                    err_buf, err_cap, err_len) != 0) {
            free(model_pb.data);
            return NULL;
        }

        NSString *uuid = [[NSUUID UUID] UUIDString];
        NSURL *srcURL = [NSURL fileURLWithPath:[NSTemporaryDirectory()
                         stringByAppendingPathComponent:[NSString stringWithFormat:@"bhop_ane_%@.mlmodel", uuid]]];
        NSData *data = [NSData dataWithBytesNoCopy:model_pb.data length:model_pb.len freeWhenDone:YES];
        NSError *err = nil;
        if (![data writeToURL:srcURL options:NSDataWritingAtomic error:&err]) {
            copy_nsstring(err.localizedDescription, err_buf, err_cap, err_len);
            return NULL;
        }

        NSURL *compiledURL = [MLModel compileModelAtURL:srcURL error:&err];
        [[NSFileManager defaultManager] removeItemAtURL:srcURL error:nil];
        if (!compiledURL) {
            copy_nsstring(err.localizedDescription, err_buf, err_cap, err_len);
            return NULL;
        }

        MLModelConfiguration *cfg = [[MLModelConfiguration alloc] init];
        if (compute_units == 0) cfg.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
        else if (compute_units == 1) cfg.computeUnits = MLComputeUnitsAll;
        else cfg.computeUnits = MLComputeUnitsCPUOnly;

        MLModel *ml = [MLModel modelWithContentsOfURL:compiledURL configuration:cfg error:&err];
        if (!ml) {
            [[NSFileManager defaultManager] removeItemAtURL:compiledURL error:nil];
            copy_nsstring(err.localizedDescription, err_buf, err_cap, err_len);
            return NULL;
        }

        BhopAneModel *wrap = [[BhopAneModel alloc] init];
        wrap->model = ml;
        wrap->compiledURL = compiledURL;
        wrap->outDims[0] = out_dims[0];
        wrap->outDims[1] = out_dims[1];
        wrap->outDims[2] = out_dims[2];
        wrap->outName = [NSString stringWithUTF8String:out_name];
        wrap->nInputs = n_inputs;
        return (__bridge_retained void *)wrap;
    }
}

size_t bhop_ane_kernel_ir(const uint8_t *name, size_t name_len, uint8_t *out, size_t cap)
{
    if (!name || name_len == 0) return 0;
    size_t count = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&count);
    if (!tbl) return 0;
    for (size_t i = 0; i < count; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "ane") == 0 &&
            tbl[i].name && strlen(tbl[i].name) == name_len &&
            memcmp(tbl[i].name, name, name_len) == 0) {
            if (!out || cap == 0) return tbl[i].source_len;
            size_t n = tbl[i].source_len;
            if (n > cap) n = cap;
            memcpy(out, tbl[i].source, n);
            return n;
        }
    }
    return 0;
}

void *bhop_ane_load_kernel(const uint8_t *name, size_t name_len,
                          const int64_t *shapes, uint32_t n_inputs,
                          int32_t compute_units,
                          uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (err_len) *err_len = 0;
    if (!name || name_len == 0 || !shapes || n_inputs == 0) return NULL;

    size_t count = 0;
    const BhopKernelEntry *tbl = bhop_kernel_table(&count);
    const BhopKernelEntry *found = NULL;
    for (size_t i = 0; i < count; i++) {
        if (tbl[i].target && strcmp(tbl[i].target, "ane") == 0 &&
            tbl[i].name && strlen(tbl[i].name) == name_len &&
            memcmp(tbl[i].name, name, name_len) == 0) {
            found = &tbl[i];
            break;
        }
    }
    if (!found) {
        @autoreleasepool {
            NSString *nm = [[NSString alloc] initWithBytes:name length:name_len encoding:NSUTF8StringEncoding];
            copy_nsstring([NSString stringWithFormat:@"compiled ANE kernel '%@' not found (declare in bhop.manifest or --kernel-target=ane)", nm ? nm : @""],
                          err_buf, err_cap, err_len);
        }
        return NULL;
    }
    return bhop_ane_compile_ir((const uint8_t *)found->source, found->source_len,
                              shapes, n_inputs, compute_units, err_buf, err_cap, err_len);
}

void bhop_ane_model_free(void *model_ptr)
{
    if (!model_ptr) return;
    @autoreleasepool {
        BhopAneModel *wrap = (__bridge_transfer BhopAneModel *)model_ptr;
        (void)wrap;
    }
}

void bhop_ane_model_out_shape(void *model_ptr, int64_t *out_dims)
{
    if (!model_ptr || !out_dims) return;
    BhopAneModel *wrap = (__bridge BhopAneModel *)model_ptr;
    out_dims[0] = wrap->outDims[0];
    out_dims[1] = wrap->outDims[1];
    out_dims[2] = wrap->outDims[2];
}

void *bhop_ane_array_alloc_f16(int64_t d0, int64_t d1, int64_t d2)
{
    if (d0 <= 0 || d1 <= 0 || d2 <= 0) return NULL;
    @autoreleasepool {
        size_t total = (size_t)d0 * (size_t)d1 * (size_t)d2;
        void *buf = calloc(total, 2);
        if (!buf) return NULL;
        NSError *err = nil;
        MLMultiArray *arr = [[MLMultiArray alloc]
            initWithDataPointer:buf
                          shape:@[@(d0), @(d1), @(d2)]
                       dataType:MLMultiArrayDataTypeFloat16
                        strides:@[@(d1 * d2), @(d2), @(1)]
                    deallocator:^(void *bytes) { free(bytes); }
                          error:&err];
        if (!arr) {
            free(buf);
            return NULL;
        }
        return (__bridge_retained void *)arr;
    }
}

void bhop_ane_array_free(void *arr_ptr)
{
    if (!arr_ptr) return;
    @autoreleasepool {
        MLMultiArray *arr = (__bridge_transfer MLMultiArray *)arr_ptr;
        (void)arr;
    }
}

void *bhop_ane_array_data_f16(void *arr_ptr)
{
    if (!arr_ptr) return NULL;
    MLMultiArray *arr = (__bridge MLMultiArray *)arr_ptr;
    return arr.dataPointer;
}

size_t bhop_ane_array_count(void *arr_ptr)
{
    if (!arr_ptr) return 0;
    MLMultiArray *arr = (__bridge MLMultiArray *)arr_ptr;
    return (size_t)arr.count;
}

int32_t bhop_ane_run(void *model_ptr, void *const *inputs, uint32_t n_inputs,
                    void *out_arr_ptr, double *out_ns,
                    uint8_t *err_buf, size_t err_cap, size_t *err_len)
{
    if (out_ns) *out_ns = 0.0;
    if (err_len) *err_len = 0;
    if (!model_ptr || !inputs || !out_arr_ptr) return -1;

    @autoreleasepool {
        BhopAneModel *wrap = (__bridge BhopAneModel *)model_ptr;
        if (n_inputs != wrap->nInputs) {
            copy_nsstring(@"input count mismatch", err_buf, err_cap, err_len);
            return -1;
        }
        NSMutableDictionary<NSString *, MLFeatureValue *> *dict =
            [NSMutableDictionary dictionaryWithCapacity:n_inputs];
        for (uint32_t i = 0; i < n_inputs; i++) {
            MLMultiArray *a = (__bridge MLMultiArray *)inputs[i];
            NSString *k = [NSString stringWithFormat:@"v%u", i];
            dict[k] = [MLFeatureValue featureValueWithMultiArray:a];
        }
        NSError *err = nil;
        MLDictionaryFeatureProvider *prov = [[MLDictionaryFeatureProvider alloc] initWithDictionary:dict error:&err];
        if (!prov) {
            copy_nsstring(err.localizedDescription, err_buf, err_cap, err_len);
            return -1;
        }

        CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
        id<MLFeatureProvider> res = [wrap->model predictionFromFeatures:prov error:&err];
        CFAbsoluteTime t1 = CFAbsoluteTimeGetCurrent();
        if (!res) {
            copy_nsstring(err.localizedDescription, err_buf, err_cap, err_len);
            return -1;
        }
        if (out_ns) *out_ns = (t1 - t0) * 1e9;

        MLMultiArray *src = [[res featureValueForName:wrap->outName] multiArrayValue];
        MLMultiArray *dst = (__bridge MLMultiArray *)out_arr_ptr;
        if (!src || src.dataType != MLMultiArrayDataTypeFloat16 ||
            src.shape.count != 3 || dst.shape.count != 3 ||
            src.shape[0].integerValue != dst.shape[0].integerValue ||
            src.shape[1].integerValue != dst.shape[1].integerValue ||
            src.shape[2].integerValue != dst.shape[2].integerValue) {
            copy_nsstring(@"output shape mismatch", err_buf, err_cap, err_len);
            return -1;
        }

        NSInteger d0 = dst.shape[0].integerValue;
        NSInteger d1 = dst.shape[1].integerValue;
        NSInteger d2 = dst.shape[2].integerValue;
        NSInteger ss0 = src.strides[0].integerValue;
        NSInteger ss1 = src.strides[1].integerValue;
        NSInteger ss2 = src.strides[2].integerValue;
        NSInteger ds0 = dst.strides[0].integerValue;
        NSInteger ds1 = dst.strides[1].integerValue;
        NSInteger ds2 = dst.strides[2].integerValue;

        uint16_t *dstPtr = (uint16_t *)dst.dataPointer;
        void (^copyBlock)(const void *) = ^(const void *bytes) {
            const uint16_t *srcPtr = (const uint16_t *)bytes;
            if (ss2 == 1 && ds2 == 1 &&
                ss1 == d2 && ds1 == d2 &&
                ss0 == d1 * d2 && ds0 == d1 * d2) {
                memcpy(dstPtr, srcPtr, (size_t)(d0 * d1 * d2) * 2);
            } else if (ss2 == 1 && ds2 == 1) {
                for (NSInteger i = 0; i < d0; i++) {
                    for (NSInteger j = 0; j < d1; j++) {
                        memcpy(dstPtr + i * ds0 + j * ds1,
                               srcPtr + i * ss0 + j * ss1,
                               (size_t)d2 * 2);
                    }
                }
            } else {
                for (NSInteger i = 0; i < d0; i++) {
                    for (NSInteger j = 0; j < d1; j++) {
                        for (NSInteger k = 0; k < d2; k++) {
                            dstPtr[i * ds0 + j * ds1 + k * ds2] =
                                srcPtr[i * ss0 + j * ss1 + k * ss2];
                        }
                    }
                }
            }
        };

        if (@available(macOS 12.3, *)) {
            [src getBytesWithHandler:^(const void *bytes, NSInteger size) {
                (void)size;
                copyBlock(bytes);
            }];
        } else {
            copyBlock(src.dataPointer);
        }
        return 0;
    }
}
