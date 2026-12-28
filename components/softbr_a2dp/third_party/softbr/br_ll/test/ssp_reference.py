#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""The numbers in test_hashes() of test_crypto.c, from Python's hashlib and hmac after the text of Core Spec Vol 2 Part H
7.7. Usage: python3 ssp_reference.py"""
import hashlib, hmac

state = 0x9E3779B97F4A7C15

def rnd(n):  # rnd_fill of spec_util.h
    global state
    out = []
    for _ in range(n):
        state ^= state << 13 & (1 << 64) - 1
        state ^= state >> 7
        state ^= state << 17 & (1 << 64) - 1
        out.append(state >> 32 & 255)
    return bytes(out)

mac = lambda k, m: hmac.new(k, m, hashlib.sha256).digest()[:16]
le = lambda b: b[::-1]  # the library has numbers with their least significant octet first

print('SHA-256', hashlib.sha256(b''.join(hashlib.sha256(bytes(i & 255 for i in range(n))).digest() for n in range(300))).hexdigest())
for w in (24, 32):
    seen = hashlib.sha256()
    for _ in range(200):
        u, v, x, y, r, io, a1, a2, z = (le(rnd(n)) for n in (w, w, 16, 16, 16, 3, 6, 6, 1))
        seen.update(le(mac(x, u + v + z)))
        seen.update(hashlib.sha256(u + v + x + y).digest()[-4:][::-1])
        seen.update(le(mac(u, x + y + b'btlk' + a1 + a2)))
        seen.update(le(mac(u, x + y + r + io + a1 + a2)))
        h5 = mac(mac(r, b'btdk' + a1 + a2), x + y)
        seen.update(le(h5[:4]) + le(h5[4:8]) + le(h5[8:]))
        seen.update(mac(r, b'btak' + a1 + a2 + h5[8:]))
    print('SSP, %d octets' % w, seen.hexdigest())
