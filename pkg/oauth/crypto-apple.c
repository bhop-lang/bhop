#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int bhop_oauth_random_bytes(uint8_t *buf, size_t len) {
    if (!buf && len > 0) {
        return -1;
    }
    if (len > 0) {
        arc4random_buf(buf, len);
    }
    return 0;
}

int bhop_oauth_chmod(const char *path, size_t path_len, uint32_t mode) {
    if (!path || path_len == 0) {
        return -1;
    }
    char *cpath = (char *)malloc(path_len + 1);
    if (!cpath) {
        return -1;
    }
    memcpy(cpath, path, path_len);
    cpath[path_len] = '\0';
    int rc = chmod(cpath, (mode_t)mode);
    free(cpath);
    return rc == 0 ? 0 : -1;
}

int bhop_oauth_is_symlink(const char *path, size_t path_len) {
    if (!path || path_len == 0) {
        return -1;
    }
    char *cpath = (char *)malloc(path_len + 1);
    if (!cpath) {
        return -1;
    }
    memcpy(cpath, path, path_len);
    cpath[path_len] = '\0';
    struct stat st;
    int rc = lstat(cpath, &st);
    free(cpath);
    if (rc != 0) {
        return -1;
    }
    return S_ISLNK(st.st_mode) ? 1 : 0;
}

static size_t der_len_size(size_t len) {
    if (len < 128) return 1;
    if (len < 256) return 2;
    return 3;
}

static uint8_t *der_write_len(uint8_t *p, size_t len) {
    if (len < 128) {
        *p++ = (uint8_t)len;
    } else if (len < 256) {
        *p++ = 0x81;
        *p++ = (uint8_t)len;
    } else {
        *p++ = 0x82;
        *p++ = (uint8_t)((len >> 8) & 0xFF);
        *p++ = (uint8_t)(len & 0xFF);
    }
    return p;
}

static void trim_unsigned_int(const uint8_t *in, size_t in_len, const uint8_t **out, size_t *out_len, int *need_pad) {
    while (in_len > 1 && *in == 0x00) {
        in++;
        in_len--;
    }
    *out = in;
    *out_len = in_len;
    *need_pad = (in_len > 0 && (in[0] & 0x80) != 0) ? 1 : 0;
}

static uint8_t *der_write_uint(uint8_t *p, const uint8_t *val, size_t val_len, int need_pad) {
    size_t content_len = val_len + (size_t)need_pad;
    *p++ = 0x02; /* INTEGER */
    p = der_write_len(p, content_len);
    if (need_pad) {
        *p++ = 0x00;
    }
    if (val_len > 0) {
        memcpy(p, val, val_len);
        p += val_len;
    }
    return p;
}

/* Returns 1 if valid, 0 if invalid signature, -1 on key/internal error. */
int bhop_oauth_verify_rs256(
    const uint8_t *msg, size_t msg_len,
    const uint8_t *sig, size_t sig_len,
    const uint8_t *n, size_t n_len,
    const uint8_t *e, size_t e_len
) {
    if (!msg || !sig || !n || !e || n_len == 0 || e_len == 0 || sig_len == 0) {
        return -1;
    }
    const uint8_t *nt, *et;
    size_t ntl, etl;
    int npad, epad;
    trim_unsigned_int(n, n_len, &nt, &ntl, &npad);
    trim_unsigned_int(e, e_len, &et, &etl, &epad);

    size_t n_der_len = 1 + der_len_size(ntl + (size_t)npad) + ntl + (size_t)npad;
    size_t e_der_len = 1 + der_len_size(etl + (size_t)epad) + etl + (size_t)epad;
    size_t seq_content = n_der_len + e_der_len;
    size_t total_len = 1 + der_len_size(seq_content) + seq_content;
    if (total_len > 65535) {
        return -1;
    }

    uint8_t *der = (uint8_t *)malloc(total_len);
    if (!der) {
        return -1;
    }
    uint8_t *p = der;
    *p++ = 0x30; /* SEQUENCE */
    p = der_write_len(p, seq_content);
    p = der_write_uint(p, nt, ntl, npad);
    p = der_write_uint(p, et, etl, epad);

    CFDataRef key_data = CFDataCreate(kCFAllocatorDefault, der, (CFIndex)total_len);
    free(der);
    if (!key_data) {
        return -1;
    }

    int bit_size = (int)(ntl * 8);
    CFNumberRef bits_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bit_size);
    const void *keys[3] = { kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits };
    const void *vals[3] = { kSecAttrKeyTypeRSA, kSecAttrKeyClassPublic, bits_num };
    CFDictionaryRef attrs = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
    );

    CFErrorRef err = NULL;
    SecKeyRef pub_key = SecKeyCreateWithData(key_data, attrs, &err);
    CFRelease(attrs);
    CFRelease(bits_num);
    CFRelease(key_data);
    if (err) {
        CFRelease(err);
        err = NULL;
    }
    if (!pub_key) {
        return -1;
    }

    CFDataRef msg_data = CFDataCreate(kCFAllocatorDefault, msg, (CFIndex)msg_len);
    CFDataRef sig_data = CFDataCreate(kCFAllocatorDefault, sig, (CFIndex)sig_len);
    int result = -1;
    if (msg_data && sig_data) {
        Boolean ok = SecKeyVerifySignature(
            pub_key,
            kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256,
            msg_data,
            sig_data,
            &err
        );
        result = ok ? 1 : 0;
        if (err) {
            CFRelease(err);
        }
    }
    if (msg_data) CFRelease(msg_data);
    if (sig_data) CFRelease(sig_data);
    CFRelease(pub_key);
    return result;
}

/* Returns 1 if valid, 0 if invalid signature, -1 on key/internal error. */
int bhop_oauth_verify_es256(
    const uint8_t *msg, size_t msg_len,
    const uint8_t *sig, size_t sig_len,
    const uint8_t *x, size_t x_len,
    const uint8_t *y, size_t y_len
) {
    if (!msg || !sig || !x || !y || sig_len != 64 || x_len == 0 || x_len > 32 || y_len == 0 || y_len > 32) {
        return -1;
    }

    uint8_t point[65];
    memset(point, 0, sizeof(point));
    point[0] = 0x04;
    memcpy(point + 1 + (32 - x_len), x, x_len);
    memcpy(point + 33 + (32 - y_len), y, y_len);

    CFDataRef key_data = CFDataCreate(kCFAllocatorDefault, point, 65);
    if (!key_data) {
        return -1;
    }
    int bit_size = 256;
    CFNumberRef bits_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bit_size);
    const void *keys[3] = { kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits };
    const void *vals[3] = { kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic, bits_num };
    CFDictionaryRef attrs = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
    );

    CFErrorRef err = NULL;
    SecKeyRef pub_key = SecKeyCreateWithData(key_data, attrs, &err);
    CFRelease(attrs);
    CFRelease(bits_num);
    CFRelease(key_data);
    if (err) {
        CFRelease(err);
        err = NULL;
    }
    if (!pub_key) {
        return -1;
    }

    /* Convert raw JWS (r || s) to DER SEQUENCE { INTEGER r, INTEGER s } */
    const uint8_t *rt, *st;
    size_t rtl, stl;
    int rpad, spad;
    trim_unsigned_int(sig, 32, &rt, &rtl, &rpad);
    trim_unsigned_int(sig + 32, 32, &st, &stl, &spad);
    size_t r_der_len = 1 + der_len_size(rtl + (size_t)rpad) + rtl + (size_t)rpad;
    size_t s_der_len = 1 + der_len_size(stl + (size_t)spad) + stl + (size_t)spad;
    size_t seq_content = r_der_len + s_der_len;
    uint8_t der_sig[80];
    uint8_t *p = der_sig;
    *p++ = 0x30;
    p = der_write_len(p, seq_content);
    p = der_write_uint(p, rt, rtl, rpad);
    p = der_write_uint(p, st, stl, spad);
    size_t der_sig_len = (size_t)(p - der_sig);

    CFDataRef msg_data = CFDataCreate(kCFAllocatorDefault, msg, (CFIndex)msg_len);
    CFDataRef sig_data = CFDataCreate(kCFAllocatorDefault, der_sig, (CFIndex)der_sig_len);
    int result = -1;
    if (msg_data && sig_data) {
        Boolean ok = SecKeyVerifySignature(
            pub_key,
            kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
            msg_data,
            sig_data,
            &err
        );
        result = ok ? 1 : 0;
        if (err) {
            CFRelease(err);
        }
    }
    if (msg_data) CFRelease(msg_data);
    if (sig_data) CFRelease(sig_data);
    CFRelease(pub_key);
    return result;
}
