/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include "btc_p256.h"

#include <string.h>

#include "softbr_features.h"

#if SOFTBR_WITH_SECURE_CONNECTIONS

/* y^2 = x^3 - 3x + b over p = 2^256 - 2^224 + 2^192 + 2^96 - 1 (FIPS 186-4 D.1.2.3). Field elements in Montgomery's form
 * (times 2^256), points in projective coordinates (x = X/Z, y = Y/Z). No branch and no address depends on the private
 * key. */
namespace {

struct fe {
    uint32_t w[8];
};

struct pt {
    fe x, y, z;
};

const fe kP   = {{ 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu }};
const fe kN   = {{ 0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu, 0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu }};
const fe kR2  = {{ 0x00000003u, 0x00000000u, 0xffffffffu, 0xfffffffbu, 0xfffffffeu, 0xffffffffu, 0xfffffffdu, 0x00000004u }};
const fe kOne = {{ 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u }};
const fe kB   = {{ 0x27d2604bu, 0x3bce3c3eu, 0xcc53b0f6u, 0x651d06b0u, 0x769886bcu, 0xb3ebbd55u, 0xaa3a93e7u, 0x5ac635d8u }};
const fe kGx  = {{ 0xd898c296u, 0xf4a13945u, 0x2deb33a0u, 0x77037d81u, 0x63a440f2u, 0xf8bce6e5u, 0xe12c4247u, 0x6b17d1f2u }};
const fe kGy  = {{ 0x37bf51f5u, 0xcbb64068u, 0x6b315eceu, 0x2bce3357u, 0x7c0f9e16u, 0x8ee7eb4au, 0xfe1a7f9bu, 0x4fe342e2u }};

void load(fe *a, const uint8_t le[32])
{
    for (int i = 0; i < 8; i++) {
        a->w[i] = (uint32_t)le[4 * i] | ((uint32_t)le[4 * i + 1] << 8) | ((uint32_t)le[4 * i + 2] << 16) |
                  ((uint32_t)le[4 * i + 3] << 24);
    }
}

void store(uint8_t le[32], const fe *a)
{
    for (int i = 0; i < 32; i++) {
        le[i] = (uint8_t)(a->w[i / 4] >> (8 * (i % 4)));
    }
}

/* a - b; 1 when it is negative */
uint32_t sub_raw(fe *r, const fe *a, const fe *b)
{
    uint32_t borrow = 0u;
    for (int i = 0; i < 8; i++) {
        const uint64_t d = (uint64_t)a->w[i] - b->w[i] - borrow;
        r->w[i] = (uint32_t)d;
        borrow  = (uint32_t)(d >> 32) & 1u;
    }
    return borrow;
}

/* a where mask is all ones, else b */
void pick(fe *r, uint32_t mask, const fe *a, const fe *b)
{
    for (int i = 0; i < 8; i++) {
        r->w[i] = (a->w[i] & mask) | (b->w[i] & ~mask);
    }
}

bool less(const fe *a, const fe *b)
{
    fe t;
    return sub_raw(&t, a, b) != 0u;
}

uint32_t any(const fe *a)
{
    uint32_t v = 0u;
    for (int i = 0; i < 8; i++) {
        v |= a->w[i];
    }
    return v;
}

/* carry:r, less than 2p, to less than p */
void below_p(fe *r, uint32_t carry)
{
    fe t;
    const uint32_t borrow = sub_raw(&t, r, &kP);
    pick(r, 0u - (carry | (borrow ^ 1u)), &t, r);
}

void add(fe *r, const fe *a, const fe *b)
{
    uint64_t c = 0u;
    for (int i = 0; i < 8; i++) {
        c += (uint64_t)a->w[i] + b->w[i];
        r->w[i] = (uint32_t)c;
        c >>= 32;
    }
    below_p(r, (uint32_t)c);
}

void sub(fe *r, const fe *a, const fe *b)
{
    const uint32_t mask = 0u - sub_raw(r, a, b);
    uint64_t c = 0u;
    for (int i = 0; i < 8; i++) {
        c += (uint64_t)r->w[i] + (kP.w[i] & mask);
        r->w[i] = (uint32_t)c;
        c >>= 32;
    }
}

/* a * b / 2^256; -1/p is 1 modulo 2^32 */
void mul(fe *r, const fe *a, const fe *b)
{
    uint32_t t[10] = { 0u };
    for (int i = 0; i < 8; i++) {
        uint64_t c = 0u;
        for (int j = 0; j < 8; j++) {
            c += (uint64_t)a->w[i] * b->w[j] + t[j];
            t[j] = (uint32_t)c;
            c >>= 32;
        }
        c += t[8];
        t[8] = (uint32_t)c;
        t[9] = (uint32_t)(c >> 32);
        const uint32_t m = t[0];
        c = (uint64_t)m * kP.w[0] + t[0];
        c >>= 32;
        for (int j = 1; j < 8; j++) {
            c += (uint64_t)m * kP.w[j] + t[j];
            t[j - 1] = (uint32_t)c;
            c >>= 32;
        }
        c += t[8];
        t[7] = (uint32_t)c;
        t[8] = t[9] + (uint32_t)(c >> 32);
    }
    fe v;
    memcpy(v.w, t, sizeof(v.w));
    below_p(&v, t[8]);
    *r = v;
}

/* a^(p - 2); the exponent is no secret */
void invert(fe *r, const fe *a)
{
    fe e = kP, v = *a;
    e.w[0] -= 2u;
    for (int i = 254; i >= 0; i--) {
        mul(&v, &v, &v);
        if ((e.w[i / 32] >> (i % 32)) & 1u) {
            mul(&v, &v, a);
        }
    }
    *r = v;
}

/* The complete addition for a = -3 (Renes, Costello, Batina: Complete addition formulas for prime order elliptic curves,
 * algorithm 4): right for every two points, the same one and the neutral one as well. */
void add_points(pt *r, const pt *p, const pt *q, const fe *b)
{
    fe t0, t1, t2, t3, t4, x3, y3, z3;
    mul(&t0, &p->x, &q->x);
    mul(&t1, &p->y, &q->y);
    mul(&t2, &p->z, &q->z);
    add(&t3, &p->x, &p->y);
    add(&t4, &q->x, &q->y);
    mul(&t3, &t3, &t4);
    add(&t4, &t0, &t1);
    sub(&t3, &t3, &t4);
    add(&t4, &p->y, &p->z);
    add(&x3, &q->y, &q->z);
    mul(&t4, &t4, &x3);
    add(&x3, &t1, &t2);
    sub(&t4, &t4, &x3);
    add(&x3, &p->x, &p->z);
    add(&y3, &q->x, &q->z);
    mul(&x3, &x3, &y3);
    add(&y3, &t0, &t2);
    sub(&y3, &x3, &y3);
    mul(&z3, b, &t2);
    sub(&x3, &y3, &z3);
    add(&z3, &x3, &x3);
    add(&x3, &x3, &z3);
    sub(&z3, &t1, &x3);
    add(&x3, &t1, &x3);
    mul(&y3, b, &y3);
    add(&t1, &t2, &t2);
    add(&t2, &t1, &t2);
    sub(&y3, &y3, &t2);
    sub(&y3, &y3, &t0);
    add(&t1, &y3, &y3);
    add(&y3, &t1, &y3);
    add(&t1, &t0, &t0);
    add(&t0, &t1, &t0);
    sub(&t0, &t0, &t2);
    mul(&t1, &t4, &y3);
    mul(&t2, &t0, &y3);
    mul(&y3, &x3, &z3);
    add(&y3, &y3, &t2);
    mul(&x3, &t3, &x3);
    sub(&x3, &x3, &t1);
    mul(&z3, &t4, &z3);
    mul(&t1, &t3, &t0);
    add(&z3, &z3, &t1);
    r->x = x3;
    r->y = y3;
    r->z = z3;
}

/* k times the point x, y; ox and oy as plain numbers */
void times(const fe *k, const fe *x, const fe *y, fe *ox, fe *oy)
{
    fe b, one;
    mul(&b, &kB, &kR2);
    mul(&one, &kOne, &kR2);
    pt q, sum, acc;
    mul(&q.x, x, &kR2);
    mul(&q.y, y, &kR2);
    q.z = one;
    memset(&acc, 0, sizeof(acc));
    acc.y = one;
    for (int i = 255; i >= 0; i--) {
        add_points(&acc, &acc, &acc, &b);
        add_points(&sum, &acc, &q, &b);
        const uint32_t mask = 0u - ((k->w[i / 32] >> (i % 32)) & 1u);
        pick(&acc.x, mask, &sum.x, &acc.x);
        pick(&acc.y, mask, &sum.y, &acc.y);
        pick(&acc.z, mask, &sum.z, &acc.z);
    }
    fe zi;
    invert(&zi, &acc.z);
    mul(&acc.x, &acc.x, &zi);
    mul(ox, &acc.x, &kOne);
    if (oy) {
        mul(&acc.y, &acc.y, &zi);
        mul(oy, &acc.y, &kOne);
    }
    /* what is left on the stack of the private key's way */
    volatile uint8_t *s = (volatile uint8_t *)&sum, *c = (volatile uint8_t *)&acc;
    for (size_t i = 0u; i < sizeof(pt); i++) {
        s[i] = 0u;
        c[i] = 0u;
    }
}

bool on_curve(const fe *x, const fe *y)
{
    if (!less(x, &kP) || !less(y, &kP)) {
        return false;
    }
    fe b, mx, my, l, r, t;
    mul(&b, &kB, &kR2);
    mul(&mx, x, &kR2);
    mul(&my, y, &kR2);
    mul(&l, &my, &my);
    mul(&r, &mx, &mx);
    mul(&r, &r, &mx);
    add(&t, &mx, &mx);
    add(&t, &t, &mx);
    sub(&r, &r, &t);
    add(&r, &r, &b);
    sub(&l, &l, &r);
    return any(&l) == 0u; /* 0, 0 is not on it: b is not 0 */
}

} /* namespace */

extern "C" bool btc_p256_gen_keypair(const uint8_t seed_le[32], uint8_t out_priv_le[32], uint8_t out_pub_xy_le[64])
{
    fe d, x, y;
    load(&d, seed_le);
    if (any(&d) == 0u || !less(&d, &kN)) {
        return false;
    }
    times(&d, &kGx, &kGy, &x, &y);
    store(out_priv_le, &d);
    store(out_pub_xy_le, &x);
    store(out_pub_xy_le + 32, &y);
    return true;
}

extern "C" bool btc_p256_compute_dhkey(const uint8_t priv_le[32], const uint8_t peer_pub_xy_le[64], uint8_t out_dhkey_x_le[32])
{
    fe d, x, y;
    load(&d, priv_le);
    load(&x, peer_pub_xy_le);
    load(&y, peer_pub_xy_le + 32);
    if (any(&d) == 0u || !less(&d, &kN) || !on_curve(&x, &y)) {
        return false;
    }
    times(&d, &x, &y, &x, nullptr); /* never the neutral point: the curve's order is a prime above d */
    store(out_dhkey_x_le, &x);
    return true;
}
#endif
