#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Write a small seed corpus of valid exchanges for the stream fuzz targets.

Seeds are taken from the bytes and generators in the existing tests:
- components/softbr_a2dp/test/voice/test_rfcomm_hfp.c
- components/softbr_a2dp/test/voice/test_voice_codec.c
- components/softbr_a2dp/test/voice/test_voice_host.cpp
- components/softbr_a2dp/third_party/softbr/br_ll/test/test_air_hop.c

Usage: seeds.py [build-dir]   (default: build/ next to this script)
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(HERE, "build")
TARGETS = ("rfcomm", "hfp", "voice_link", "voice_codec", "air", "engine")


def clean_target(target):
    d = os.path.join(BUILD, "seeds", target)
    os.makedirs(d, exist_ok=True)
    for name in os.listdir(d):
        p = os.path.join(d, name)
        if os.path.isfile(p) or os.path.islink(p):
            os.remove(p)
    return d


def write_seed(target, name, data):
    d = os.path.join(BUILD, "seeds", target)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(bytes(data))


def u16(v):
    return struct.pack("<H", v)


def clear_all():
    for target in TARGETS:
        clean_target(target)


# ==== rfcomm (fuzz_rfcomm.c: mode, then opcode steps) ====
def seeds_rfcomm():
    # test_rfcomm_hfp.c, scripted peer: UIH with AT\r on DLCI 2 (line 356) and local write RING (line 390).
    at = b"AT\r"
    write_seed("rfcomm", "01_scripted_uih.seed", bytes([4, 2, 0x0B, 0xEF, 0x00, len(at)]) + at)
    write_seed("rfcomm", "02_local_write.seed", bytes([4, 6, 2, len(b"RING")]) + b"RING")
    write_seed("rfcomm", "03_small_mtu_uih.seed", bytes([5, 2, 0x0B, 0xEF, 0x00, len(at)]) + at)
    pn = bytes([0x83, 0x11, 0x02, 0xF0, 0x00, 0x00, 0x7F, 0x00, 0x00, 0x00])
    write_seed("rfcomm", "04_mux_pn.seed", bytes([3, 3, 1, len(pn)]) + pn)
    write_seed("rfcomm", "05_initiator_ticks.seed", bytes([2, 4, 10]))


# ==== hfp (fuzz_hfp.c: mode, then opcode steps) ====
def seeds_hfp():
    # Mode: role = mode & 3, state = (mode >> 3) % 6. State 2 is SLC up, 3 incoming call, 4 call/audio.
    def chunk_at(data):
        return bytes([0, len(data)]) + data

    write_seed("hfp", "01_ag_slc_vgs.seed", bytes([(2 << 3) | 0]) + chunk_at(b"AT+VGS=5\r"))
    write_seed("hfp", "02_hf_slc_ciev.seed", bytes([(2 << 3) | 1]) + chunk_at(b"\r\n+CIEV: 2,1\r\n"))
    write_seed("hfp", "03_ag_incoming_answer.seed", bytes([(3 << 3) | 0]) + chunk_at(b"ATA\r"))
    write_seed("hfp", "04_hf_active_end.seed", bytes([(4 << 3) | 1]) + chunk_at(b"\r\n+CIEV: 1,0\r\n"))
    write_seed("hfp", "05_ag_codec_bcs.seed", bytes([(5 << 3) | 0]) + chunk_at(b"AT+BCS=2\r"))
    # test_two_calls, test_call_options: a peer with the call options (0x80), an active call (4), a second one waits
    second = bytes([8, 0, 1, 0x32])
    write_seed("hfp", "06_ag_two_calls.seed", bytes([0x80 | (4 << 3) | 0]) + second + chunk_at(b"AT+CHLD=2\r") +
               chunk_at(b"AT+CLCC\r") + chunk_at(b"AT+CHLD=3\r") + chunk_at(b"AT+CHUP\r"))
    write_seed("hfp", "07_ag_options.seed", bytes([0xE0 | 0]) + chunk_at(b"AT+BIEV=2,75\r") + chunk_at(b"AT+BVRA=1\r") +
               chunk_at(b"AT+BIA=1,0,0,0,0,,1\r") + chunk_at(b"AT+VTS=5\r"))
    write_seed("hfp", "08_hf_two_calls.seed", bytes([0x80 | (4 << 3) | 1]) + chunk_at(b'\r\n+CCWA: "2",129,1\r\n') +
               chunk_at(b"\r\n+CIEV: 3,1\r\n") + chunk_at(b"\r\n+CIEV: 4,1\r\n\r\n+CIEV: 3,0\r\n") +
               chunk_at(b"\r\n+CIEV: 4,1\r\n") + chunk_at(b"\r\n+CIEV: 2,0\r\n\r\n+CIEV: 4,0\r\n"))
    # test_vr_status: voice recognition with its status and texts, both sides (0x80 without 0x20), the audio up (4, 1)
    write_seed("hfp", "09_ag_vr_status.seed", bytes([0xC0 | (2 << 3) | 0]) + chunk_at(b"AT+BVRA=1\r") + bytes([4, 1]) +
               chunk_at(b"AT+BVRA=2\r") + chunk_at(b"AT+BIEV=1,1\r"))
    write_seed("hfp", "10_hf_vr_text.seed", bytes([0xC0 | (2 << 3) | 1]) + chunk_at(b"\r\n+BVRA: 1,1\r\n") + bytes([4, 1]) +
               chunk_at(b'\r\n+BVRA: 1,4,1A,0,1,"what is the time"\r\n') + chunk_at(b'\r\n+BVRA: 1,2,1B,1,3,"\xe2\x82\r\n'))

    # test_response_and_hold, test_voice_tag: a call that rings (3) on hold, taken and refused; the number asked for (0x40)
    write_seed("hfp", "11_ag_on_hold.seed", bytes([0x80 | (3 << 3) | 0]) + chunk_at(b"AT+BTRH=0\r") + chunk_at(b"AT+BTRH?\r") +
               chunk_at(b"AT+CLCC\r") + chunk_at(b"AT+BTRH=1\r") + chunk_at(b"AT+CHUP\r"))
    write_seed("hfp", "12_hf_on_hold.seed", bytes([0x80 | (3 << 3) | 1]) + chunk_at(b"\r\n+BTRH: 0\r\n") +
               chunk_at(b"\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,0\r\n") + chunk_at(b"\r\n+BTRH: 2\r\n\r\n+CIEV: 2,0\r\n"))
    write_seed("hfp", "13_ag_voice_tag.seed", bytes([0xC0 | (2 << 3) | 0]) + chunk_at(b"AT+BINP=1\r") + bytes([2, 19]) + chunk_at(b"AT\r"))

# ==== voice_link (fuzz_voice_link.c: mode, then opcode steps) ====
def seeds_voice_link():
    # Mode: side = mode & 1, hsp = mode & 2, state = (mode >> 3) % 5. State 4 is DLC/SLC up.
    def at_step(data):
        return bytes([4, len(data)]) + data

    write_seed("voice_link", "01_ag_hfp_vgs.seed", bytes([(4 << 3) | 0]) + at_step(b"AT+VGS=5\r"))
    write_seed("voice_link", "02_hf_hfp_ciev.seed", bytes([(4 << 3) | 1]) + at_step(b"\r\n+CIEV: 2,1\r\n"))
    write_seed("voice_link", "03_ag_hsp_ckpd.seed", bytes([(4 << 3) | 2]) + at_step(b"AT+CKPD=200\r"))
    write_seed("voice_link", "04_hf_hsp_ring.seed", bytes([(4 << 3) | 3]) + at_step(b"\r\nRING\r\n"))

    # test_voice_host.cpp test_sdp_foreign(): 94-byte SDP AttributeLists answer (HFP AG record, channel 13).
    lists = bytes([
        0x35, 0x5C, 0x35, 0x19, 0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01, 0x09, 0x00, 0x04, 0x35, 0x0C, 0x35,
        0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x09, 0x35, 0x3F, 0x09, 0x00, 0x01, 0x35, 0x14,
        0x1C, 0x00, 0x00, 0x11, 0x1F, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB, 0x19,
        0x12, 0x03, 0x09, 0x00, 0x04, 0x35, 0x0E, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x07, 0x1A, 0x00, 0x00, 0x00,
        0x03, 0x08, 0x0D, 0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x1E, 0x09, 0x01, 0x07, 0x09, 0x03,
        0x11, 0x09, 0x00, 0x2F,
    ])
    assert len(lists) == 94
    # side HF, state 1 (SDP query out, asked for HFP AG), then SDP answer, then L2CAP open (ours).
    seed = bytes([(1 << 3) | 1, 0, 6]) + u16(len(lists)) + lists
    seed += bytes([1, 3]) + u16(672)
    write_seed("voice_link", "05_sdp_foreign_connect.seed", seed)


# ==== voice_codec (fuzz_voice_codec.c: mode, then opcode steps) ====
def msbc_frame(ident):
    f = bytearray(57)
    f[0] = 0xAD
    for j in range(1, 57):
        f[j] = 0x20 + ((ident * 13 + j * 3) % 0x60)
    return bytes(f)


def msbc_wrap(frame, seq):
    h2 = (0x08, 0x38, 0xC8, 0xF8)[seq & 3]
    return bytes([0x01, h2]) + frame + b"\x00"


def seeds_voice_codec():
    frame = msbc_frame(0)
    wrapped = msbc_wrap(frame, 0)
    # CVSD receive: 30 bytes from a test_voice_codec.c frame (valid arbitrary CVSD bits).
    cvsd_bits = frame[:30]
    write_seed("voice_codec", "01_cvsd_rx.seed",
               bytes([0, 0, 0, len(cvsd_bits)]) + cvsd_bits)
    # Lost CVSD packet (status 2), as test_voice_audio.c uses.
    write_seed("voice_codec", "02_cvsd_lost.seed", bytes([0, 0, 2, 30]))
    # mSBC one 60-byte air frame.
    write_seed("voice_codec", "03_msbc_frame.seed",
               bytes([0, 1, 0, 60, 4]) + wrapped)
    # Two 30-byte halves (chunk size 30 in test_voice_codec.c).
    write_seed("voice_codec", "04_msbc_halves.seed",
               bytes([0, 1, 0, 30, 4]) + wrapped[:30] +
               bytes([1, 0, 30, 4]) + wrapped[30:])
    # First half then a lost packet (test_msbc_drop).
    write_seed("voice_codec", "05_msbc_lost.seed",
               bytes([0, 1, 0, 30, 4]) + wrapped[:30] +
               bytes([1, 2, 30, 4]))
    # msbc_wrap path: op 2 with the 57-byte frame from make_test_frame(0).
    write_seed("voice_codec", "06_msbc_wrap.seed",
               bytes([0, 2, 0, 0, 0, 4]) + frame)
    # CVSD encode/decode of 30 full-scale square samples (test_fullscale_square).
    pcm = b"".join(struct.pack("<h", 32767 if ((i // 10) % 2) == 0 else -32768)
                   for i in range(30))
    write_seed("voice_codec", "07_cvsd_encode.seed", bytes([0, 3, 30]) + pcm)


# ==== air (fuzz_air.c: mode/scenario, then opcode steps) ====
def hdr10(lt, typ, flow, arqn, seqn):
    return lt | (typ << 3) | (flow << 7) | (arqn << 8) | (seqn << 9)


def fhs_pack(parity34, lap, eir, sr, sp, uap, nap, cod, lt_addr, clk27_2, page_scan_mode):
    out = bytearray(18)

    def put(bitpos, nbits, val):
        for i in range(nbits):
            if (val >> i) & 1:
                p = bitpos + i
                out[p >> 3] |= 1 << (p & 7)

    put(0, 34, parity34 & 0x3FFFFFFFF)
    put(34, 24, lap & 0xFFFFFF)
    put(58, 1, 1 if eir else 0)
    put(59, 1, 0)
    put(60, 2, sr & 3)
    put(62, 2, sp & 3)
    put(64, 8, uap & 0xFF)
    put(72, 16, nap & 0xFFFF)
    put(88, 24, cod & 0xFFFFFF)
    put(112, 3, lt_addr & 7)
    put(115, 26, clk27_2 & 0x3FFFFFF)
    put(141, 3, page_scan_mode & 7)
    return bytes(out)


def seeds_air():
    mode_bits = 3  # flags field of op 1: slip code 0, unused bits
    # Scenario 0: connected ACL, DH1 with the test_air_hop.c DH1 body (27 bytes, 0xA0 + i).
    dh1_body = bytes([0xDE]) + bytes((0xA0 + i) & 0xFF for i in range(27))
    h = hdr10(1, 4, 1, 1, 0)  # DH1
    write_seed("air", "01_acl_dh1.seed",
               bytes([0, 1, mode_bits]) + u16(h) + u16(len(dh1_body)) + dh1_body)
    # Scenario 1: streaming ACL, DH3 with the 168-byte media body from test_air_hop.c.
    dh3_body = bytes([0x46, 0x05]) + bytes((i * 7 + 3) & 0xFF for i in range(168))
    h = hdr10(1, 11, 1, 1, 1)  # DH3
    write_seed("air", "02_acl_dh3.seed",
               bytes([1, 1, mode_bits]) + u16(h) + u16(len(dh3_body)) + dh3_body)
    # Scenarios 0 and 1: the longest packets of each type, whole (flags bit 2), from no payload bytes.
    write_seed("air", "07_longest.seed", b"".join([bytes([1])] + [
        bytes([1, 7]) + u16(hdr10(1, typ, 1, 1, 0)) + u16(n) + bytes(n)
        for typ, n in ((4, 28), (3, 18), (10, 123), (11, 170), (11, 180), (11, 185))]))
    # Scenario 2: Inquiry FHS with the fields of test_air_hop.c test_fhs_and_fec().
    fhs18 = fhs_pack(0x2331A3AE2, 0x954B80, True, 1, 2, 0x47, 0x1234, 0x240414, 1, 0x01234567, 0)
    h = hdr10(0, 2, 1, 0, 0)  # FHS
    write_seed("air", "03_inquiry_fhs.seed",
               bytes([2, 1, mode_bits]) + u16(h) + u16(18) + fhs18)
    # Scenario 3: eSCO EV3, 30 bytes after setting the length with op 5 (arg 29).
    h = hdr10(1, 7, 1, 1, 0)  # HV3/EV3 type 7
    write_seed("air", "04_esco_ev3.seed",
               bytes([3, 5, 29, 1, mode_bits]) + u16(h) + bytes([30]) + bytes([0x55]) * 30)
    # Scenario 4: SCO HV3, fixed 30 bytes (br_sco_add).
    write_seed("air", "05_sco_hv3.seed",
               bytes([4, 1, mode_bits]) + u16(h) + bytes([30]) + bytes([0x55]) * 30)
    # Direct helpers: CRC data and FEC 2/3 codeword from test_air_hop.c, payload header and FHS samples.
    crc_data = bytes([0x4E, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09])
    cw_bits = "100000000011010"
    cw = bytearray(2)
    for i, b in enumerate(cw_bits):
        if b == "1":
            cw[i >> 3] |= 1 << (i & 7)
    seed = bytes([0]) + bytes([3]) + u16(len(crc_data)) + crc_data
    seed += bytes([2]) + u16(2) + bytes(cw)
    # test_air_hop.c sample DM1 payload header {0x2E, 1..5} and the test_fhs_and_fec fields.
    dm1 = bytes([0x2E, 0x01, 0x02, 0x03, 0x04, 0x05])
    seed += bytes([4, 0x02]) + u16(len(dm1)) + dm1
    seed += bytes([4, 0x01]) + u16(18) + fhs18
    write_seed("air", "06_helpers.seed", seed)


# ==== engine (fuzz_engine.c: stage byte, then opcode steps) ====
def seeds_engine():
    # Stages are ST_SCAN=0, ST_PAGE=1, ST_CONN=2, ST_3SLOT=3, ST_ENC=4, ST_SCO=5, ST_ESCO=6, ST_ESCO_W=7,
    # ST_AES=8, ST_AES_ESCO=9.
    # A time step (op 0) lets the stage's valid link run on; bit 6 selects the ESP32-C6 receive path.
    for stage, name in ((0, "scan"), (1, "page"), (2, "conn"), (3, "3slot"), (4, "enc"),
                        (5, "sco"), (6, "esco"), (7, "esco_w"), (8, "aes"), (9, "aes_esco")):
        write_seed("engine", "%02d_%s_time.seed" % (stage + 1, name),
                   bytes([stage, 0, 10]))
        write_seed("engine", "%02d_%s_c6.seed" % (stage + 1, name),
                   bytes([stage | 0x40, 0, 10]))
    # Host L2CAP frames (op 6) on the connected and encrypted stages; the length byte gives 4..668 bytes.
    write_seed("engine", "09_conn_sdu.seed", bytes([2, 6, 0xFF, 0, 5]))
    write_seed("engine", "10_enc_sdu.seed", bytes([4, 6, 0x80, 0, 5]))
    write_seed("engine", "14_aes_sdu.seed", bytes([8, 6, 0xFF, 0, 5, 0x86, 0x80, 0, 5]))
    # Sniff mode on both sides (which node an opcode is for: its bit 7), with time and a frame, and out of it
    write_seed("engine", "13_sniff.seed", bytes([2, 13, 1, 20, 13, 3, 20, 0x8D, 3, 20, 15, 200, 6, 0x20, 15, 200,
                                                 13, 0, 0, 0x8D, 0, 0, 15, 50]))
    # Scan enable bytes from test_engine.c's inquiry/scan commands.
    write_seed("engine", "11_scan_enable.seed", bytes([0, 12, 3, 0, 2]))
    # A voice packet override (op 4) and a link add/remove (op 10) from the simulator's voice stages.
    write_seed("engine", "12_voice_packet.seed",
               bytes([5, 4, 0, 30]) + bytes([0x55]) * 30 + bytes([0, 2]))
    write_seed("engine", "13_sco_remove.seed", bytes([5, 10, 8, 0, 2]))


def main():
    clear_all()
    seeds_rfcomm()
    seeds_hfp()
    seeds_voice_link()
    seeds_voice_codec()
    seeds_air()
    seeds_engine()
    for target in TARGETS:
        d = os.path.join(BUILD, "seeds", target)
        files = sorted(os.listdir(d))
        print("seeds %s: %d file(s)" % (target, len(files)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
