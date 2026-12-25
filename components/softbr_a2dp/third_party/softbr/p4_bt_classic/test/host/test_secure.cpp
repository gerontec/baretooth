/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Secure Connections' ciphers against vectors made with another library (secure_vectors.py) and those of FIPS 197.
 */
#include <stdio.h>
#include <string.h>

#include "br_aes.h"
#include "br_crypto.h"
#include "btc_p256.h"
#include "secure_vectors.h"

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL [%s:%d] ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); return 1; } } while (0)

template <typename T, size_t N> static constexpr size_t len(const T (&)[N]) { return N; }

static int test_p256(void)
{
    uint8_t priv[32], pub[64], dh[32];
    for (size_t i = 0; i < len(kDh); i++) {
        const auto &v = kDh[i];
        CHECK(btc_p256_gen_keypair(v.a, priv, pub) && memcmp(priv, v.a, 32) == 0 && memcmp(pub, v.pub_a, 64) == 0, "public key %zu", i);
        CHECK(btc_p256_compute_dhkey(v.a, v.pub_b, dh) && memcmp(dh, v.dh, 32) == 0, "shared secret %zu", i);
        CHECK(btc_p256_compute_dhkey(v.b, v.pub_a, dh) && memcmp(dh, v.dh, 32) == 0, "shared secret %zu, the other side", i);
        /* a point that is not on the curve gives a part of the private key away */
        uint8_t bad[64];
        memcpy(bad, v.pub_b, 64);
        bad[i] ^= 1u;
        CHECK(!btc_p256_compute_dhkey(v.a, bad, dh), "another x is refused");
        memcpy(bad, v.pub_b, 64);
        bad[63 - i] ^= 0x80u;
        CHECK(!btc_p256_compute_dhkey(v.a, bad, dh), "another y is refused");
    }
    uint8_t zero[64] = { 0 }, big[64], n[32] = { 0x51, 0x25, 0x63, 0xfc, 0xc2, 0xca, 0xb9, 0xf3, 0x84, 0x9e, 0x17, 0xa7, 0xad, 0xfa, 0xe6, 0xbc,
                                                 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff };
    memset(big, 0xFF, sizeof(big));
    CHECK(!btc_p256_compute_dhkey(kDh[0].a, zero, dh) && !btc_p256_compute_dhkey(kDh[0].a, big, dh), "0, 0 and more than p");
    CHECK(!btc_p256_gen_keypair(zero, priv, pub) && !btc_p256_gen_keypair(big, priv, pub) && !btc_p256_gen_keypair(n, priv, pub),
          "private keys outside 1 to n - 1");
    CHECK(!btc_p256_compute_dhkey(n, kDh[0].pub_b, dh) && !btc_p256_compute_dhkey(zero, kDh[0].pub_b, dh), "nor for the secret");
    n[0]--;
    CHECK(btc_p256_gen_keypair(n, priv, pub) && memcmp(pub, kDh[4].pub_a, 64) == 0, "n - 1");
    CHECK(btc_p256_compute_dhkey(kDh[0].a, kSmall[0], dh) && !btc_p256_compute_dhkey(kDh[0].a, kSmall[1], dh), "x + p is no coordinate");
    printf("P-256: %zu exchanges\n", len(kDh));
    return 0;
}

static int test_functions(void)
{
    for (size_t i = 0; i < len(kFn); i++) {
        const auto &v = kFn[i];
        uint8_t o[16], c[4], p[4], aco[8];
        br_ssp_f1_w(v.u, v.v, 32u, v.x, v.z, o);
        CHECK(memcmp(o, v.f1, 16) == 0, "f1 %zu", i);
        br_ssp_f2_btlk_w(v.u, 32u, v.x, v.y, v.a1, v.a2, o);
        CHECK(memcmp(o, v.f2, 16) == 0, "f2 %zu", i);
        br_ssp_f3_w(v.u, 32u, v.x, v.y, v.r, v.io, v.a1, v.a2, o);
        CHECK(memcmp(o, v.f3, 16) == 0, "f3 %zu", i);
        CHECK(br_ssp_g_w(v.u, v.v, 32u, v.x, v.y) == v.g, "g %zu", i);
        br_sc_h4_h5(v.r, v.a1, v.a2, v.x, v.y, c, p, aco);
        CHECK(memcmp(c, v.sres_c, 4) == 0 && memcmp(p, v.sres_p, 4) == 0 && memcmp(aco, v.aco, 8) == 0, "h4, h5 %zu", i);
        br_sc_h3(v.r, v.a1, v.a2, v.aco, 16u, o);
        CHECK(memcmp(o, v.key, 16) == 0, "h3 %zu", i);
        br_sc_h3(v.r, v.a1, v.a2, v.aco, 7u, o);
        CHECK(memcmp(o, v.key7, 16) == 0, "h3 %zu, 7 octets", i);
    }
    printf("f1, f2, f3, g, h3, h4 and h5\n");
    return 0;
}

static int test_ccm(void)
{
    /* FIPS 197, appendices B and C.1 */
    static const uint8_t k[2][16] = { { 0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c },
                                      { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 } };
    static const uint8_t in[2][16] = { { 0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d, 0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07, 0x34 },
                                       { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff } };
    static const uint8_t out[2][16] = { { 0x39, 0x25, 0x84, 0x1d, 0x02, 0xdc, 0x09, 0xfb, 0xdc, 0x11, 0x85, 0x97, 0x19, 0x6a, 0x0b, 0x32 },
                                        { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a } };
    br_aes_t a;
    uint8_t o[16];
    for (int i = 0; i < 2; i++) {
        br_aes_key(&a, k[i]);
        br_aes_block(&a, in[i], o);
        CHECK(memcmp(o, out[i], 16) == 0, "FIPS 197, %d", i);
    }
    for (size_t i = 0; i < len(kCcm); i++) {
        const auto &v = kCcm[i];
        uint8_t nonce[BR_CCM_NONCE], b[189];
        const uint8_t hdr = (uint8_t)(v.lt | (v.type << 3));
        br_aes_key(&a, v.key);
        br_ccm_nonce_acl(nonce, v.count, v.empty != 0u, v.periph != 0u, v.iv);
        memset(b, 0xA5, sizeof(b));
        memcpy(b, v.in, v.n);
        br_ccm_seal(&a, nonce, hdr, v.llid, b, v.n);
        CHECK(memcmp(b, v.out, v.n + 4u) == 0 && b[v.n + 4u] == 0xA5u, "payload %zu", i);
        CHECK(br_ccm_open(&a, nonce, hdr, v.llid, b, v.n) && memcmp(b, v.in, v.n) == 0, "back, %zu", i);
        for (unsigned bit = 0; bit < 8u * (v.n + 4u); bit++) {
            memcpy(b, v.out, v.n + 4u);
            b[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
            CHECK(!br_ccm_open(&a, nonce, hdr, v.llid, b, v.n), "payload %zu with bit %u changed", i, bit);
        }
        for (unsigned bit = 0; bit < 8u * BR_CCM_NONCE; bit++) {
            memcpy(b, v.out, v.n + 4u);
            nonce[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
            CHECK(!br_ccm_open(&a, nonce, hdr, v.llid, b, v.n), "payload %zu, another nonce", i);
            nonce[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
        }
        for (unsigned bit = 0; bit < 7u; bit++) {
            memcpy(b, v.out, v.n + 4u);
            CHECK(!br_ccm_open(&a, nonce, (uint8_t)(hdr ^ (1u << bit)), v.llid, b, v.n), "payload %zu, another header", i);
        }
        memcpy(b, v.out, v.n + 4u);
        CHECK(!br_ccm_open(&a, nonce, hdr, v.llid ^ 1u, b, v.n), "payload %zu, another LLID", i);
    }
    for (size_t i = 0; i < len(kEsco); i++) {
        const auto &v = kEsco[i];
        uint8_t nonce[BR_CCM_NONCE], ks[31];
        br_aes_key(&a, v.key);
        br_ccm_nonce_esco(nonce, v.clk, v.day, v.iv);
        ks[30] = 0xA5u;
        br_ccm_stream(&a, nonce, ks, 30u);
        CHECK(memcmp(ks, v.ks, 30) == 0 && ks[30] == 0xA5u, "voice %zu", i);
    }
    printf("AES-CCM: %zu payloads, %zu of voice\n", len(kCcm), len(kEsco));
    return 0;
}

int main(void)
{
    const int r = test_p256() + test_functions() + test_ccm();
    printf(r ? "secure: FAILED\n" : "secure: all passed\n");
    return r;
}
