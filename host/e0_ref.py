#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Independent Bluetooth E0 keystream generator (Core Spec Vol 2 Part H sec. 4)."""

LENGTHS = (25, 31, 33, 39)
MASKS = tuple((1 << length) - 1 for length in LENGTHS)

# Feedback taps are state bits (exponent - 1) for every non-constant term,
# including the leading term, of each polynomial in Table 4.2.
FEEDBACK_TAPS = (
    (24, 19, 11, 7),   # t^25 + t^20 + t^12 + t^8 + 1
    (30, 23, 15, 11),  # t^31 + t^24 + t^16 + t^12 + 1
    (32, 27, 23, 3),   # t^33 + t^28 + t^24 + t^4 + 1
    (38, 35, 27, 3),   # t^39 + t^36 + t^28 + t^4 + 1
)
TAP_MASKS = tuple(
    sum(1 << bit for bit in taps) for taps in FEEDBACK_TAPS
)

# Output positions 24, 24, 32, 32 in the figures are zero-based state bits.
OUTPUT_BITS = (23, 23, 31, 31)

# Six-bit initialisation constant 111001, one bit per entry, LSB first.
CONSTANT_BITS = tuple((0b111001 >> i) & 1 for i in range(6))


def _octet_bits(value):
    """Return the eight bits of an octet, least-significant bit first."""
    return [(value >> i) & 1 for i in range(8)]


def _parity(value):
    """XOR parity of an integer, without relying on int.bit_count()."""
    return bin(value).count("1") & 1


def _t1(value):
    return value


def _t2(value):
    """GF(4) map T2: (x1, x0) -> (x0, x1 XOR x0)."""
    x1 = (value >> 1) & 1
    x0 = value & 1
    return (x0 << 1) | (x1 ^ x0)


def _loading_streams(kc, addr, clk):
    """Build the four serial input streams of Figure 4.5 (208 bits total)."""
    if len(kc) != 16:
        raise ValueError("kc must be 16 bytes")
    if len(addr) != 6:
        raise ValueError("addr must be 6 bytes")

    cl0 = (clk >> 1) & 0xFF      # CLK[8:1]
    cl1 = (clk >> 9) & 0xFF      # CLK[16:9]
    cl2 = (clk >> 17) & 0xFF     # CLK[24:17]
    clk25 = (clk >> 25) & 1
    clk26 = (clk >> 26) & 1

    # LFSR1: 1 + 4*8 + 8 + 8 = 49 bits
    lfsr1 = (
        [clk25]
        + _octet_bits(kc[0])
        + _octet_bits(kc[4])
        + _octet_bits(kc[8])
        + _octet_bits(kc[12])
        + _octet_bits(cl1)
        + _octet_bits(addr[2])
    )
    # LFSR2: 3 + 4 + 4*8 + 8 + 8 = 55 bits
    lfsr2 = (
        list(CONSTANT_BITS[0:3])
        + [(cl0 >> i) & 1 for i in range(4)]
        + _octet_bits(kc[1])
        + _octet_bits(kc[5])
        + _octet_bits(kc[9])
        + _octet_bits(kc[13])
        + _octet_bits(addr[0])
        + _octet_bits(addr[3])
    )
    # LFSR3: 1 + 4*8 + 8 + 8 = 49 bits
    lfsr3 = (
        [clk26]
        + _octet_bits(kc[2])
        + _octet_bits(kc[6])
        + _octet_bits(kc[10])
        + _octet_bits(kc[14])
        + _octet_bits(cl2)
        + _octet_bits(addr[4])
    )
    # LFSR4: 3 + 4 + 4*8 + 8 + 8 = 55 bits
    lfsr4 = (
        list(CONSTANT_BITS[3:6])
        + [(cl0 >> i) & 1 for i in range(4, 8)]
        + _octet_bits(kc[3])
        + _octet_bits(kc[7])
        + _octet_bits(kc[11])
        + _octet_bits(kc[15])
        + _octet_bits(addr[1])
        + _octet_bits(addr[5])
    )
    return [lfsr1, lfsr2, lfsr3, lfsr4]


def _outputs(state):
    return [(state[j] >> OUTPUT_BITS[j]) & 1 for j in range(4)]


def _combiner_step(state, c, c_prev):
    """Return (output bit z, next blend value c_{t+1})."""
    x = _outputs(state)
    y = sum(x)
    z = (y & 1) ^ (c & 1)
    carry = (y + c) >> 1
    c_next = carry ^ _t1(c) ^ _t2(c_prev)
    return z, c_next


def _clock_lfsr(state, index, input_bit, feedback_enabled):
    feedback = _parity(state[index] & TAP_MASKS[index])
    if feedback_enabled:
        new_bit = input_bit ^ feedback
    else:
        new_bit = input_bit
    state[index] = ((state[index] << 1) & MASKS[index]) | new_bit


def _parallel_load(last_128_bits):
    """Load the last 128 output symbols as described for Figure 4.6."""
    state = [0, 0, 0, 0]
    pos = 0
    # Fill in 8-bit column blocks, register 1 through register 4 each block.
    for base in range(0, max(LENGTHS), 8):
        for j, length in enumerate(LENGTHS):
            for bit_pos in range(base, min(base + 8, length)):
                if last_128_bits[pos]:
                    state[j] |= 1 << bit_pos
                pos += 1
    if pos != 128:
        raise AssertionError("parallel load did not consume 128 bits")
    return state


def keystream(kc: bytes, addr: bytes, clk: int, n: int) -> bytes:
    """Generate n bytes of E0 keystream for Kc', BD_ADDR and CLK[26:1]."""
    streams = _loading_streams(kc, addr, clk)
    state = [0, 0, 0, 0]

    # Blend registers are ignored until reset at t=39.
    c = 0
    c_prev = 0
    init_symbols = []

    # Clocks t=1..239.  The first 128 bits fill the registers while the
    # switches are open; each switch closes at t = L_i + 1.
    for t in range(1, 240):
        for j, length in enumerate(LENGTHS):
            idx = t - 1
            input_bit = streams[j][idx] if idx < len(streams[j]) else 0
            _clock_lfsr(state, j, input_bit, feedback_enabled=(t > length))

        if t >= 39:
            z, c_next = _combiner_step(state, c, c_prev)
            if t >= 40:
                init_symbols.append(z)
            if t < 239:
                c_prev, c = c, c_next

    # Keep the blend registers used for the last initialization symbol.
    # Reload the last 128 generated symbols in parallel.
    state = _parallel_load(init_symbols[-128:])

    result = bytearray(n)
    for bit_index in range(n * 8):
        z, c_next = _combiner_step(state, c, c_prev)
        if z:
            result[bit_index >> 3] |= 1 << (bit_index & 7)
        c_prev, c = c, c_next

        # Subsequent clocks have input 0 and all switches closed.
        for j in range(4):
            _clock_lfsr(state, j, 0, feedback_enabled=True)

    return bytes(result)


_TEST_VECTORS = (
    (
        "00000000000000000000000000000000",
        "000000000000",
        0x0000000,
        "62967286c92c3ae18e182949d8edb1",
    ),
    (
        "00000000000000000000000000000000",
        "000000000000",
        0x6000000,
        "31c3d89ca06b54326cb15a4b52c26c",
    ),
    (
        "ffffffffffffffffffffffffffffffff",
        "ffffffffffff",
        0x7fffffe,
        "d1ffbf95b16b9f9e433da61acae821",
    ),
    (
        "2187f04aba9031d0780d4c53e0153a63",
        "2c7f94560f1b",
        0x40034be,
        "94996fe0bf0774253339d8a1c0a529",
    ),
)


def _selftest():
    all_ok = True
    for number, (kc_hex, addr_hex, clk, expected_hex) in enumerate(_TEST_VECTORS, 1):
        kc = bytes.fromhex(kc_hex)
        addr = bytes.fromhex(addr_hex)
        got = keystream(kc, addr, clk, 15).hex()
        ok = got == expected_hex
        all_ok = all_ok and ok
        status = "PASS" if ok else "FAIL"
        print(f"sample {number}: {status} {got}")
        if not ok:
            print(f"  expected: {expected_hex}")
    print("all four samples match" if all_ok else "self-test failed")
    return 0 if all_ok else 1


def main():
    import sys

    if len(sys.argv) == 2 and sys.argv[1] == "--selftest":
        return _selftest()
    if len(sys.argv) > 1:
        print("usage: python3 e0_ref.py [--selftest]", file=sys.stderr)
        return 2

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        kc_hex, addr_hex, clk_hex, n_text = line.split()
        kc = bytes.fromhex(kc_hex)
        addr = bytes.fromhex(addr_hex)
        clk = int(clk_hex, 16)
        n = int(n_text)
        print(keystream(kc, addr, clk, n).hex())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
