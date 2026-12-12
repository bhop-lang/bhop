#define _POSIX_C_SOURCE 200809L /* mode_t, chmod, lstat, S_ISLNK under -std=c11 */

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int bhop_oauth_random_bytes(uint8_t *buf, size_t len) {
    if (!buf && len > 0) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    return RAND_bytes(buf, (int)len) == 1 ? 0 : -1;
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

int bhop_oauth_verify_rs256(
    const uint8_t *msg, size_t msg_len,
    const uint8_t *sig, size_t sig_len,
    const uint8_t *n, size_t n_len,
    const uint8_t *e, size_t e_len
) {
    if (!msg || !sig || !n || !e || n_len == 0 || e_len == 0 || sig_len == 0) {
        return -1;
    }
    BIGNUM *bn_n = BN_bin2bn(n, (int)n_len, NULL);
    BIGNUM *bn_e = BN_bin2bn(e, (int)e_len, NULL);
    if (!bn_n || !bn_e) {
        BN_free(bn_n);
        BN_free(bn_e);
        return -1;
    }
    RSA *rsa = RSA_new();
    if (!rsa || RSA_set0_key(rsa, bn_n, bn_e, NULL) != 1) {
        RSA_free(rsa);
        BN_free(bn_n);
        BN_free(bn_e);
        return -1;
    }
    EVP_PKEY *pkey = EVP_PKEY_new();
    if (!pkey || EVP_PKEY_assign_RSA(pkey, rsa) != 1) {
        EVP_PKEY_free(pkey);
        RSA_free(rsa);
        return -1;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int res = -1;
    if (ctx && EVP_DigestVerifyInit(ctx, NULL, EVP_sha256(), NULL, pkey) == 1) {
        int v = EVP_DigestVerify(ctx, sig, sig_len, msg, msg_len);
        res = (v == 1) ? 1 : 0;
    }
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    return res;
}

int bhop_oauth_verify_es256(
    const uint8_t *msg, size_t msg_len,
    const uint8_t *sig, size_t sig_len,
    const uint8_t *x, size_t x_len,
    const uint8_t *y, size_t y_len
) {
    if (!msg || !sig || !x || !y || sig_len != 64 || x_len == 0 || x_len > 32 || y_len == 0 || y_len > 32) {
        return -1;
    }
    EC_KEY *ec = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    BIGNUM *bn_x = BN_bin2bn(x, (int)x_len, NULL);
    BIGNUM *bn_y = BN_bin2bn(y, (int)y_len, NULL);
    if (!ec || !bn_x || !bn_y || EC_KEY_set_public_key_affine_coordinates(ec, bn_x, bn_y) != 1) {
        EC_KEY_free(ec);
        BN_free(bn_x);
        BN_free(bn_y);
        return -1;
    }
    BN_free(bn_x);
    BN_free(bn_y);

    EVP_PKEY *pkey = EVP_PKEY_new();
    if (!pkey || EVP_PKEY_assign_EC_KEY(pkey, ec) != 1) {
        EVP_PKEY_free(pkey);
        EC_KEY_free(ec);
        return -1;
    }

    ECDSA_SIG *ecdsa_sig = ECDSA_SIG_new();
    BIGNUM *bn_r = BN_bin2bn(sig, 32, NULL);
    BIGNUM *bn_s = BN_bin2bn(sig + 32, 32, NULL);
    if (!ecdsa_sig || !bn_r || !bn_s || ECDSA_SIG_set0(ecdsa_sig, bn_r, bn_s) != 1) {
        ECDSA_SIG_free(ecdsa_sig);
        BN_free(bn_r);
        BN_free(bn_s);
        EVP_PKEY_free(pkey);
        return -1;
    }
    uint8_t *der = NULL;
    int der_len = i2d_ECDSA_SIG(ecdsa_sig, &der);
    ECDSA_SIG_free(ecdsa_sig);
    if (der_len <= 0 || !der) {
        EVP_PKEY_free(pkey);
        return -1;
    }

    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int res = -1;
    if (ctx && EVP_DigestVerifyInit(ctx, NULL, EVP_sha256(), NULL, pkey) == 1) {
        int v = EVP_DigestVerify(ctx, der, (size_t)der_len, msg, msg_len);
        res = (v == 1) ? 1 : 0;
    }
    OPENSSL_free(der);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    return res;
}
