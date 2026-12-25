#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Writes secure_vectors.h: what test_secure.cpp compares the library's P-256, key functions and AES-CCM with. Everything
here is on top of Python's hashlib and the `cryptography` package, after the text of Core Spec Vol 2 Part H 7.6, 7.7 and
9; nothing is shared with the library's code. Usage: python3 secure_vectors.py > secure_vectors.h"""
import hashlib, hmac, random
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

R = random.Random(20261225)
rnd = lambda n: bytes(R.randrange(256) for _ in range(n))
le = lambda b: b[::-1]
N = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
mac = lambda k, m: hmac.new(k, m, hashlib.sha256).digest()
aes = lambda k, b: Cipher(algorithms.AES(k), modes.ECB()).encryptor().update(b)
xor = lambda a, b: bytes(x ^ y for x, y in zip(a, b))
carr = lambda b: '{ ' + ', '.join('0x%02x' % x for x in b) + ' }'

def key(d):
    k = ec.derive_private_key(d, ec.SECP256R1())
    n = k.public_key().public_numbers()
    return k, n.x.to_bytes(32, 'big'), n.y.to_bytes(32, 'big')

def nonce_acl(count, empty, periph, iv):  # Table 9.1; iv as a number
    return count.to_bytes(5, 'little')[:4] + bytes([(count >> 32) & 15 | empty << 4 | periph << 5]) + iv.to_bytes(8, 'little')

def nonce_esco(clk, day, iv):
    t = (clk >> 1) & 0x7ffffff | (day & 0x7ff) << 27 | 1 << 38
    return t.to_bytes(5, 'little') + iv.to_bytes(8, 'little')

def seal(k, nonce, lt, typ, llid, body):
    x = aes(k, b'\x49' + nonce + len(body).to_bytes(2, 'big'))
    x = aes(k, xor(x, bytes([0, lt | typ << 3, llid]) + bytes(13)))
    padded = body + bytes(-len(body) % 16)
    for i in range(0, len(padded), 16): x = aes(k, xor(x, padded[i:i + 16]))
    a = lambda i: aes(k, b'\x01' + nonce + i.to_bytes(2, 'big'))
    ks = b''.join(a(i + 1) for i in range(len(padded) // 16))
    return xor(body, ks) + xor(x[:4], a(0))

print('/* SPDX-License-Identifier: AGPL-3.0-or-later */\n/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */')
print('/* Made by secure_vectors.py */\n#pragma once\n#include <stdint.h>\n')
print('/* Private keys, their public keys and the shared secret, least significant octet first */')
print('static const struct { uint8_t a[32], pub_a[64], b[32], pub_b[64], dh[32]; } kDh[] = {')
SIG = 0x3f49f6d4a3c55f3874c9b3e3d2103f504aff607beb40b7995899b8a6cd3c1abd  # the debug key of Vol 4 Part E 7.6.4
pairs = [(SIG, 1), (N - 1, SIG), (2, 3), (1, 1), (N - 1, N - 1), (1 << 255, 0x55 << 200)] + [(R.randrange(1, N), R.randrange(1, N)) for _ in range(14)]
for a, b in pairs:
    ka, ax, ay = key(a); kb, bx, by = key(b)
    dh = ka.exchange(ec.ECDH(), kb.public_key())
    print('    {', ',\n      '.join(carr(v) for v in (a.to_bytes(32, 'little'), le(ax) + le(ay), b.to_bytes(32, 'little'), le(bx) + le(by), le(dh))), '},')
print('};\n')
assert key(SIG)[1].hex() == '20b003d2f297be2c5e2c83a7e9f9a5b9eff49111acf4fddbcc0301480e359de6'

P = 2**256 - 2**224 + 2**192 + 2**96 - 1
B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
sx = next(x for x in range(1, 99) if pow((x**3 - 3 * x + B) % P, (P - 1) // 2, P) == 1)
sy = pow((sx**3 - 3 * sx + B) % P, (P + 1) // 4, P)
print('/* A point whose x is small, and the same with x + p, which is no coordinate */')
print('static const uint8_t kSmall[2][64] = {', ',\n    '.join(carr(x.to_bytes(32, 'little') + sy.to_bytes(32, 'little')) for x in (sx, sx + P)), '};\n')

print('/* The key functions; every number with its least significant octet first, the AES key with the most significant */')
print('static const struct { uint8_t u[32], v[32], x[16], y[16], r[16], io[3], a1[6], a2[6], z, f1[16], f2[16], f3[16]; uint32_t g;')
print('                      uint8_t sres_c[4], sres_p[4], aco[8], key[16], key7[16]; } kFn[] = {')
for _ in range(6):
    u, v, x, y, r, io, a1, a2, z = rnd(32), rnd(32), rnd(16), rnd(16), rnd(16), rnd(3), rnd(6), rnd(6), rnd(1)
    f1 = mac(x, u + v + z)[:16]
    f2 = mac(u, x + y + b'btlk' + a1 + a2)[:16]
    f3 = mac(u, x + y + r + io + a1 + a2)[:16]
    g = int.from_bytes(hashlib.sha256(u + v + x + y).digest(), 'big') & 0xffffffff
    h5 = mac(mac(r, b'btdk' + a1 + a2)[:16], x + y)[:16]
    aco = h5[8:]
    h3 = mac(r, b'btak' + a1 + a2 + aco)[:16]
    print('    {', ', '.join(carr(le(q)) for q in (u, v, x, y, r, io, a1, a2)) + ', 0x%02x,\n     ' % z[0],
          ', '.join(carr(le(q)) for q in (f1, f2, f3)) + ', 0x%08xu,\n     ' % g,
          ', '.join(carr(le(q)) for q in (h5[:4], h5[4:8], aco)) + ',', carr(h3) + ',', carr(h3[:7] + bytes(9)), '},')
print('};\n')

print('/* Payloads: what goes in, and what comes out with its MIC */')
print('static const struct { uint8_t key[16], iv[8]; uint64_t count; uint8_t empty, periph, lt, type, llid; uint16_t n; uint8_t in[184], out[188]; } kCcm[] = {')
for n, typ in [(0, 3), (0, 4), (1, 3), (15, 4), (16, 4), (17, 3), (27, 4), (31, 10), (32, 11), (33, 11), (121, 10), (183, 11), (183, 11), (176, 11)]:
    k, iv, body = rnd(16), R.getrandbits(64), rnd(n)
    count = R.choice([0, 1, 255, 0xffffffff, R.getrandbits(36), (1 << 36) - 1]); periph = R.randrange(2); lt = R.randrange(1, 8)
    llid = 1 if n == 0 and typ == 4 else R.randrange(2, 4); empty = int(n == 0 and llid == 1)
    out = seal(k, nonce_acl(count, empty, periph, iv), lt, typ, llid, body)
    print('    {', carr(k) + ',', carr(iv.to_bytes(8, 'little')) + ', 0x%xull, %u, %u, %u, %u, %u, %u,' % (count, empty, periph, lt, typ, llid, n),
          carr(body or b'\0') + ',\n     ', carr(out), '},')
print('};\n')

print('/* Voice: the clock of the first slot, how often it came round, and the keystream */')
print('static const struct { uint8_t key[16], iv[8]; uint32_t clk; uint16_t day; uint8_t ks[30]; } kEsco[] = {')
for clk, day in [(0, 0), (0xffffffc, 1), (0x8000004, 0), (R.getrandbits(26) << 2, 31), (R.getrandbits(26) << 2, 32), (R.getrandbits(26) << 2, 2047)]:
    k, iv = rnd(16), R.getrandbits(64)
    nn = nonce_esco(clk, day, iv)
    print('    {', carr(k) + ',', carr(iv.to_bytes(8, 'little')) + ', 0x%07xu, %u,' % (clk, day),
          carr((aes(k, b'\x01' + nn + b'\0\x01') + aes(k, b'\x01' + nn + b'\0\x02'))[:30]), '},')
print('};')
