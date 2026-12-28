/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for br_air.c, br_fast.c and br_proto.c: baseband packet header, HEC, CRC16, FEC 1/3 and 2/3, FHS,
 * ACL payload header and EV3/HV3 decoding of arbitrary received bits. The interrupt's decoder has to agree with the
 * general one.
 *
 * Caller contract, copied from br_engine.c, br_slave.c and br_sco.c:
 * - br_air_extract_rx expected_sw_air, expected_uap and whiten_seed7 are the link's own values (fixed per run
 *   here, as on a real link); search_fhs_seeds is true only on the inquiry path (br_engine.c line 2312).
 * - rx_ind holds bytes captured after the access address: rx_hdr and rx_len are arbitrary bytes from the air,
 *   raw_payload is raw_len valid bytes (a heap copy of exactly raw_len here). The engine's rx.max_len is
 *   BR_RX_LEN_1SLOT (40) or BR_RX_LEN_3SLOT (197) (br_engine_int.h) for ACL, and the C6 default length byte of
 *   the GIAC sync word is 44 bytes for inquiry FHS. raw_len never exceeds that limit here.
 * - br_air_extract_sync is called as br_sco.c central_rx does: len is the SCO/eSCO packet length from
 *   br_sco_add (1..30; HV3 is fixed at BR_SCO_PKT_BYTES = 30), with_crc is esco (true for EV3, false for HV3),
 *   and rx.max_len is BR_RX_LEN_EV3 (42) or BR_RX_LEN_1SLOT (40). The same len/with_crc are used here.
 * - br_fast_rx_prepare gets a key stream of payload_bytes (or none) and br_fast_rx_decode an output buffer of the same
 *   size, 4 bytes or more; raw_len is that of the same receptions.
 * - br_acl_hdr_unpack receives body/body_len from dec.body (at most 256 bytes); br_fhs_unpack receives an
 *   FHS payload of exactly 18 bytes (the engine checks dec.body_len == 18 first).
 * - br_crc16_compute, br_hec_compute, br_pkt_hdr_unpack10 and br_air_bitstream_to_c6_rx take arbitrary bytes
 *   within the baseband buffer limits (BR_RAW_BUF_MAX = 255 bytes for the C6 RX payload).
 * - Each peer buffer is copied to a heap buffer of exact length before it is passed on.
 *
 * First byte picks the link state/scenario: 0 ACL 1-slot, 1 ACL 3-slot streaming, 2 inquiry FHS, 3 eSCO EV3,
 * 4 SCO HV3. Each scenario replays one valid packet first, so decoding starts in a connected/streaming state.
 * Then steps: opcode byte, and for packet-like steps a 1 or 2 byte length and that many bytes.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "br_air.h"
#include "br_fast.h"
#include "br_proto.h"

#define MAX_STEPS       64u
#define RAW_MAX_1SLOT   40u
#define RAW_MAX_3SLOT   197u
#define RAW_MAX_1SLOT_MIC 46u  /* Secure Connections: four bytes more in the payload (br_air_extract_rx_mic) */
#define RAW_MAX_3SLOT_MIC 203u
#define RAW_MAX_EV3     42u
#define RAW_MAX_FHS     44u
#define SCO_LEN_MAX     30u
#define MAX_AIR_BYTES   512u
#define CHECK_SAME(cond) do { if (!(cond)) { abort(); } } while (0)

typedef struct {
    const uint8_t *p;
    size_t         n;
    size_t         off;
} reader_t;

static bool rd_u8(reader_t *r, uint8_t *out)
{
    if (r->off >= r->n) {
        return false;
    }
    *out = r->p[r->off++];
    return true;
}

static bool rd_u16(reader_t *r, uint16_t *out)
{
    if (r->off + 2u > r->n) {
        return false;
    }
    *out = (uint16_t)((uint16_t)r->p[r->off] | ((uint16_t)r->p[r->off + 1u] << 8));
    r->off += 2u;
    return true;
}

static bool rd_bytes(reader_t *r, uint8_t *dst, size_t len)
{
    if (r->off + len > r->n) {
        return false;
    }
    if (len > 0u) {
        memcpy(dst, &r->p[r->off], len);
        r->off += len;
    }
    return true;
}

typedef struct {
    uint8_t  scenario;
    uint64_t sw_air;
    uint8_t  uap;
    uint8_t  seed7;
    uint32_t clk;
    uint8_t  raw_cap;
    uint8_t  sco_len;
    bool     sco_crc;
    bool     cipher_on;
    uint8_t  cipher_key;
} air_ctx_t;

/* A deterministic in-place XOR stream, standing in for E0 through the cipher callback contract. */
static void cipher_xor(void *ctx, uint8_t *p, size_t len)
{
    const uint8_t k = *(const uint8_t *)ctx;
    for (size_t i = 0u; i < len; i++) {
        p[i] ^= (uint8_t)(k + (uint8_t)i);
    }
}

static void post_decode(const br_rx_decoded_t *dec)
{
    if (!dec->crc_ok || dec->body_len == 0u) {
        return;
    }
    if (dec->hdr.type == BR_PKT_FHS) {
        if (dec->body_len == 18u) {
            br_fhs_t fhs;
            br_fhs_unpack(dec->body, &fhs);
        }
        return;
    }
    if (br_pkt_has_crc(dec->hdr.type)) {
        uint8_t  llid = 0u, flow = 0u, hb = 0u;
        uint16_t plen = 0u;
        (void)br_acl_hdr_unpack(br_pkt_is_multislot(dec->hdr.type), dec->body, dec->body_len,
                                &llid, &flow, &plen, &hb);
    }
}

static void extract_packet(air_ctx_t *c, const br_radio_rx_ind_t *ind, bool sync_voice, uint8_t sync_len)
{
    br_rx_decoded_t dec;
    memset(&dec, 0, sizeof(dec));
    br_payload_cipher_fn cipher = c->cipher_on ? cipher_xor : NULL;
    void *cipher_ctx = c->cipher_on ? &c->cipher_key : NULL;
    bool ok;
    if (sync_voice) {
        ok = br_air_extract_sync(c->sw_air, c->uap, c->seed7, cipher, cipher_ctx, ind, sync_len, c->sco_crc,
                                 &dec);
    } else {
        const bool acl = c->scenario < 2u;
        if (acl) {
            br_rx_decoded_t mic;
            memset(&mic, 0, sizeof(mic));
            if (br_air_extract_rx_mic(c->sw_air, c->uap, c->seed7, ind, &mic)) {
                post_decode(&mic);
            }
        }
        ok = (!acl || ind->raw_len <= (c->scenario == 0u ? RAW_MAX_1SLOT : RAW_MAX_3SLOT)) &&
             br_air_extract_rx(c->sw_air, c->uap, c->seed7, c->scenario == 2u, cipher, cipher_ctx, ind, &dec);
    }
    if (ok) {
        post_decode(&dec);
    }
}

/* Build a packet as the peer would send it, capture its post-AA bytes, copy them to a heap buffer of exact
 * length and decode them through the same path as br_engine.c / br_sco.c. */
static void decode_built_tx(air_ctx_t *c, const br_radio_tx_req_t *tx, bool sync_voice, uint8_t sync_len)
{
    uint8_t air[300];
    size_t  air_bits = 0u;
    size_t  air_len  = br_air_tx_to_bitstream(tx, air, sizeof(air), &air_bits);
    if (air_len < 14u) {
        return;
    }
    /* C6 framing: bytes 8..11 are the low sync word, 12 is rx_hdr, 13 is rx_len, 14.. follows rx_len. */
    const uint8_t rxh = air[12];
    const uint8_t rxl = air[13];
    size_t raw_len = air_len - 14u;
    if (raw_len > c->raw_cap) {
        raw_len = c->raw_cap;
    }
    uint8_t *raw_heap = NULL;
    if (raw_len > 0u) {
        raw_heap = (uint8_t *)malloc(raw_len);
        if (!raw_heap) {
            return;
        }
        memcpy(raw_heap, &air[14], raw_len);
    }
    br_radio_rx_ind_t ind;
    memset(&ind, 0, sizeof(ind));
    ind.sync_matched    = true;
    ind.rssi_dbm        = -50;
    ind.rx_timestamp_us = c->clk * BR_SLOT_US;
    ind.rx_hdr          = rxh;
    ind.rx_len          = rxl;
    ind.raw_len         = (uint16_t)raw_len;
    ind.raw_payload     = raw_heap;
    extract_packet(c, &ind, sync_voice, sync_len);
    free(raw_heap);
}

static void build_and_decode(air_ctx_t *c, uint8_t build_seed, const br_pkt_hdr_t *hdr, const uint8_t *body,
                             uint16_t body_len, bool sync_voice, uint8_t sync_len)
{
    br_radio_tx_req_t tx;
    memset(&tx, 0, sizeof(tx));
    br_payload_cipher_fn cipher = c->cipher_on ? cipher_xor : NULL;
    void *cipher_ctx = c->cipher_on ? &c->cipher_key : NULL;
    const uint8_t chan = (uint8_t)((c->clk / 2u) % 79u);
    const uint32_t anchor = c->clk * BR_SLOT_US;
    bool built;
    if (sync_voice) {
        built = br_air_build_sync_tx(c->sw_air, c->uap, build_seed, hdr, body, sync_len, c->sco_crc,
                                     cipher, cipher_ctx, chan, anchor, BR_TX_MODE_IN_PAYLOAD, &tx);
    } else {
        built = br_air_build_packet_tx(c->sw_air, c->uap, build_seed, hdr, body, body_len,
                                       cipher, cipher_ctx, chan, anchor, BR_TX_MODE_IN_PAYLOAD, &tx);
    }
    if (built) {
        decode_built_tx(c, &tx, sync_voice, sync_len);
    }
}

static uint16_t max_body_for_type(uint8_t type)
{
    switch (type) {
    case BR_PKT_FHS:
        return 18u;
    case BR_PKT_DM1:
        return 1u + BR_MAX_DM1_BYTES;
    case BR_PKT_DH1:
        return 1u + BR_MAX_DH1_BYTES;
    case BR_PKT_DM3:
    case BR_PKT_DM5:
        return 2u + BR_MAX_DM3_BYTES;
    case BR_PKT_DH3:
    case BR_PKT_DH5:
        return 2u + BR_MAX_DH3_BYTES;
    default:
        return 0u;
    }
}

static void setup_state(air_ctx_t *c, uint8_t mode)
{
    memset(c, 0, sizeof(*c));
    const uint8_t scenario = (uint8_t)(mode % 5u);
    const uint8_t spin = (uint8_t)((mode >> 3) & 0x1Fu);
    c->scenario = scenario;
    c->clk = (uint32_t)spin << 2;
    c->cipher_on = (mode & 0x80u) != 0u;
    c->cipher_key = (uint8_t)(mode * 29u + 11u);
    switch (scenario) {
    case 0u:
        c->sw_air = br_syncword_from_lap(0x954B80u);
        c->uap = 0x47u;
        c->seed7 = br_whiten_seed_clk(c->clk);
        c->raw_cap = RAW_MAX_1SLOT_MIC;
        break;
    case 1u:
        c->sw_air = br_syncword_from_lap(0x954B80u);
        c->uap = 0x47u;
        c->seed7 = br_whiten_seed_clk(c->clk);
        c->raw_cap = RAW_MAX_3SLOT_MIC;
        break;
    case 2u:
        c->sw_air = br_syncword_from_lap(BR_LAP_GIAC);
        c->uap = BR_DCI_UAP;
        c->seed7 = br_whiten_seed_x(spin);
        c->raw_cap = RAW_MAX_FHS;
        break;
    case 3u:
        c->sw_air = br_syncword_from_lap(0x954B80u);
        c->uap = 0x47u;
        c->seed7 = br_whiten_seed_clk(c->clk);
        c->raw_cap = RAW_MAX_EV3;
        c->sco_len = (uint8_t)(1u + (spin % SCO_LEN_MAX));
        c->sco_crc = true;
        break;
    default:
        c->sw_air = br_syncword_from_lap(0x954B80u);
        c->uap = 0x47u;
        c->seed7 = br_whiten_seed_clk(c->clk);
        c->raw_cap = RAW_MAX_1SLOT;
        c->sco_len = BR_SCO_PKT_BYTES;
        c->sco_crc = false;
        break;
    }
    /* Replay one valid packet so every scenario starts in a connected/streaming decode, not idle. */
    br_pkt_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    uint8_t body[240];
    memset(body, 0, sizeof(body));
    if (scenario == 0u) {
        hdr.lt_addr = 1u;
        hdr.type = BR_PKT_DH1;
        hdr.flow = 1u;
        hdr.arqn = 1u;
        uint8_t ah[2];
        br_acl_hdr_pack(false, BR_LLID_L2CAP_START, 1u, BR_MAX_DH1_BYTES, ah);
        body[0] = ah[0];
        for (uint16_t i = 0; i < BR_MAX_DH1_BYTES; i++) {
            body[1u + i] = (uint8_t)(0xA0u + i);
        }
        build_and_decode(c, c->seed7, &hdr, body, (uint16_t)(1u + BR_MAX_DH1_BYTES), false, 0u);
    } else if (scenario == 1u) {
        hdr.lt_addr = 1u;
        hdr.type = BR_PKT_DH3;
        hdr.flow = 1u;
        hdr.arqn = 1u;
        hdr.seqn = 1u;
        uint8_t ah[2];
        br_acl_hdr_pack(true, BR_LLID_L2CAP_START, 1u, 168u, ah);
        body[0] = ah[0];
        body[1] = ah[1];
        for (uint16_t i = 0; i < 168u; i++) {
            body[2u + i] = (uint8_t)(i * 7u + 3u);
        }
        build_and_decode(c, c->seed7, &hdr, body, 170u, false, 0u);
    } else if (scenario == 2u) {
        hdr.lt_addr = 0u;
        hdr.type = BR_PKT_FHS;
        hdr.flow = 1u;
        br_fhs_t fhs;
        memset(&fhs, 0, sizeof(fhs));
        fhs.parity34 = br_syncword_from_lap(0x954B80u) & 0x3FFFFFFFFULL;
        fhs.lap = 0x954B80u;
        fhs.sr = 1u;
        fhs.sp = 2u;
        fhs.uap = 0x47u;
        fhs.nap = 0x55AAu;
        fhs.class_of_device = 0x240404u;
        fhs.lt_addr = 0u;
        fhs.clk27_2 = 0x12345u;
        br_fhs_pack(&fhs, body);
        build_and_decode(c, br_whiten_seed_x(19u), &hdr, body, 18u, false, 0u);
    } else if (scenario == 3u) {
        hdr.lt_addr = 1u;
        hdr.type = BR_PKT_HV3;
        hdr.flow = 1u;
        hdr.arqn = 1u;
        memset(body, 0x55, c->sco_len);
        build_and_decode(c, c->seed7, &hdr, body, c->sco_len, true, c->sco_len);
    } else {
        hdr.lt_addr = 1u;
        hdr.type = BR_PKT_HV3;
        hdr.flow = 1u;
        hdr.arqn = 1u;
        memset(body, 0x55, BR_SCO_PKT_BYTES);
        build_and_decode(c, c->seed7, &hdr, body, BR_SCO_PKT_BYTES, true, BR_SCO_PKT_BYTES);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }
    reader_t rd = { data, size, 0u };
    uint8_t mode = 0u;
    (void)rd_u8(&rd, &mode);

    air_ctx_t ctx;
    setup_state(&ctx, mode);

    for (unsigned step = 0u; step < MAX_STEPS && rd.off < rd.n; step++) {
        uint8_t op = 0u;
        if (!rd_u8(&rd, &op)) {
            break;
        }
        switch (op % 7u) {
        case 0u: {
            /* Raw peer packet: rx_hdr, rx_len, then raw_payload bytes, copied to an exact heap buffer. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            const uint16_t max_in = (uint16_t)(2u + ctx.raw_cap);
            if (len > max_in) {
                len = max_in;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t tmp[BR_RAW_BUF_MAX];
            if (!rd_bytes(&rd, tmp, len)) {
                return 0;
            }
            uint8_t  rxh = 0u, rxl = 0u;
            uint16_t raw_len = 0u;
            uint8_t *raw_heap = NULL;
            if (len >= 1u) {
                rxh = tmp[0];
            }
            if (len >= 2u) {
                rxl = tmp[1];
                raw_len = (uint16_t)(len - 2u);
                if (raw_len > 0u) {
                    raw_heap = (uint8_t *)malloc(raw_len);
                    if (!raw_heap) {
                        return 0;
                    }
                    memcpy(raw_heap, &tmp[2], raw_len);
                }
            }
            br_radio_rx_ind_t ind;
            memset(&ind, 0, sizeof(ind));
            ind.sync_matched    = true;
            ind.rssi_dbm        = -55;
            ind.rx_timestamp_us = ctx.clk * BR_SLOT_US;
            ind.rx_hdr          = rxh;
            ind.rx_len          = rxl;
            ind.raw_len         = raw_len;
            ind.raw_payload     = raw_heap;
            const bool sync_voice = ctx.scenario == 3u || ctx.scenario == 4u;
            extract_packet(&ctx, &ind, sync_voice, ctx.sco_len);
            free(raw_heap);
            break;
        }
        case 1u: {
            /* A valid packet built from fuzz fields and decoded: the peer's header and payload are fuzzed. */
            uint8_t flags = 0u;
            uint16_t raw10 = 0u;
            if (!rd_u8(&rd, &flags) || !rd_u16(&rd, &raw10)) {
                return 0;
            }
            br_pkt_hdr_t hdr;
            br_pkt_hdr_unpack10((uint16_t)(raw10 & 0x3FFu), &hdr);
            uint8_t body[240];
            memset(body, 0, sizeof(body));
            const bool sync_voice = ctx.scenario == 3u || ctx.scenario == 4u;
            if (sync_voice) {
                uint8_t plen = 0u;
                if (!rd_u8(&rd, &plen)) {
                    return 0;
                }
                if (ctx.scenario == 3u) {
                    if (plen == 0u) {
                        plen = 1u;
                    }
                    if (plen > SCO_LEN_MAX) {
                        plen = SCO_LEN_MAX;
                    }
                } else {
                    plen = BR_SCO_PKT_BYTES;
                }
                if (rd.off + plen > rd.n) {
                    plen = (uint8_t)(rd.n - rd.off);
                }
                if (!rd_bytes(&rd, body, plen)) {
                    return 0;
                }
                hdr.type = BR_PKT_HV3;
                build_and_decode(&ctx, ctx.seed7, &hdr, body, plen, true, plen);
            } else {
                uint16_t body_len = 0u;
                if (!rd_u16(&rd, &body_len)) {
                    return 0;
                }
                const uint16_t maxb = max_body_for_type(hdr.type);
                if (body_len > maxb) {
                    body_len = maxb;
                }
                /* flags bit 2: a whole packet of that length, its payload header right, whatever input is left */
                const bool whole = (flags & 4u) != 0u && br_pkt_has_crc(hdr.type) && hdr.type != BR_PKT_FHS;
                uint16_t given = body_len;
                if (rd.off + given > rd.n) {
                    given = (uint16_t)(rd.n - rd.off);
                }
                if (!rd_bytes(&rd, body, given)) {
                    return 0;
                }
                if (whole) {
                    const bool     multi = br_pkt_is_multislot(hdr.type);
                    const uint16_t hb    = multi ? 2u : 1u;
                    if (body_len < hb) {
                        body_len = hb;
                    }
                    uint8_t ah[2] = { 0u, 0u };
                    br_acl_hdr_pack(multi, (uint8_t)(1u + body[0] % 3u), 1u, (uint16_t)(body_len - hb), ah);
                    memcpy(body, ah, hb);
                } else {
                    body_len = given;
                }
                uint8_t build_seed = ctx.seed7;
                if (ctx.scenario == 2u && hdr.type == BR_PKT_FHS) {
                    /* Inquiry: the peer's X seed differs from the one we guessed, so search_fhs_seeds runs. */
                    build_seed = br_whiten_seed_x((uint8_t)(((ctx.clk >> 2) & 0x1Fu) ^ 0x15u));
                }
                build_and_decode(&ctx, build_seed, &hdr, body, body_len, false, 0u);
            }
            break;
        }
        case 2u: {
            /* The interrupt's decoder: the bits after a sync word (the first four bytes are what is wrong in its second
             * half), and what it says against what br_air_extract_rx says. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > RAW_MAX_3SLOT + 2u) {
                len = RAW_MAX_3SLOT + 2u;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            if (len < 4u) {
                break;
            }
            uint8_t first[2];
            uint8_t *heap = (uint8_t *)malloc(len - 2u);
            if (!heap) {
                return 0;
            }
            if (!rd_bytes(&rd, first, 2u) || !rd_bytes(&rd, heap, len - 2u)) {
                free(heap);
                return 0;
            }
            heap[0] ^= (uint8_t)(ctx.sw_air >> 48);
            heap[1] ^= (uint8_t)(ctx.sw_air >> 56);
            br_radio_rx_ind_t ind;
            memset(&ind, 0, sizeof(ind));
            ind.sync_matched = true;
            ind.rx_hdr       = (uint8_t)(first[0] ^ (uint8_t)(ctx.sw_air >> 32));
            ind.rx_len       = (uint8_t)(first[1] ^ (uint8_t)(ctx.sw_air >> 40));
            ind.raw_payload  = heap;
            ind.raw_len      = (uint16_t)(len - 2u);

            const uint16_t room = ctx.scenario == 1u ? BR_FAST_BODY_MAX : 32u;
            uint8_t *ks  = (uint8_t *)calloc(room, 1u);
            uint8_t *out = (uint8_t *)malloc(room);
            if (ks && out) {
                br_payload_cipher_fn cipher = ctx.cipher_on ? cipher_xor : NULL;
                if (ctx.cipher_on) {
                    cipher_xor(&ctx.cipher_key, ks, room);
                }
                br_fast_rx_t fast;
                br_fast_res_t res;
                br_fast_rx_prepare(&fast, ctx.sw_air, ctx.uap, ctx.seed7, ctx.cipher_on ? ks : NULL, room);
                br_fast_rx_decode(&fast, &ind, &res, out);
                br_rx_decoded_t dec;
                if (br_air_extract_rx(ctx.sw_air, ctx.uap, ctx.seed7, false, cipher, &ctx.cipher_key, &ind, &dec) &&
                    dec.hec_ok && dec.bit_slip == 0) {
                    CHECK_SAME(res.hec_ok && memcmp(&res.hdr, &dec.hdr, sizeof(dec.hdr)) == 0);
                    if (br_pkt_has_crc(dec.hdr.type) && !br_pkt_type_in(BR_TYPES_5_SLOTS | (1u << BR_PKT_FHS), dec.hdr.type)) {
                        CHECK_SAME(res.crc_ok == dec.crc_ok || res.cut_off);
                        CHECK_SAME(!res.crc_ok || (res.body_len == dec.body_len && memcmp(out, dec.body, dec.body_len) == 0));
                    }
                } else {
                    CHECK_SAME(!res.hec_ok || !br_pkt_has_crc(res.hdr.type) || !res.crc_ok);
                }
            }
            free(ks);
            free(out);
            free(heap);
            break;
        }
        case 3u: {
            /* CRC16 over a heap copy of len bytes. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > BR_RAW_BUF_MAX) {
                len = BR_RAW_BUF_MAX;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t *heap = (uint8_t *)malloc(len > 0u ? len : 1u);
            if (!heap) {
                return 0;
            }
            if (!rd_bytes(&rd, heap, len)) {
                free(heap);
                return 0;
            }
            (void)br_crc16_compute(heap, (size_t)len, ctx.uap);
            free(heap);
            break;
        }
        case 4u: {
            /* Header, HEC, FHS payload and ACL payload header helpers on a heap copy of len bytes. */
            uint8_t flags = 0u;
            uint16_t len = 0u;
            if (!rd_u8(&rd, &flags) || !rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > BR_RAW_BUF_MAX) {
                len = BR_RAW_BUF_MAX;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t *heap = (uint8_t *)malloc(len > 0u ? len : 1u);
            if (!heap) {
                return 0;
            }
            if (!rd_bytes(&rd, heap, len)) {
                free(heap);
                return 0;
            }
            const uint16_t raw10 = (uint16_t)(((len >= 2u ? (uint16_t)heap[0] : (uint16_t)len) |
                                               (uint16_t)((len >= 2u ? (uint16_t)heap[1] : (uint16_t)flags)
                                                          << 8)) & 0x3FFu);
            br_pkt_hdr_t hdr;
            br_pkt_hdr_unpack10(raw10, &hdr);
            (void)br_hec_compute(raw10, ctx.uap);
            if ((flags & 1u) != 0u && len >= 18u) {
                br_fhs_t fhs;
                br_fhs_unpack(heap, &fhs);
            }
            if ((flags & 2u) != 0u) {
                uint8_t  llid = 0u, flow = 0u, hb = 0u;
                uint16_t plen = 0u;
                (void)br_acl_hdr_unpack((flags & 4u) != 0u, heap, len, &llid, &flow, &plen, &hb);
            }
            free(heap);
            break;
        }
        case 5u: {
            /* Advance the simulated clock/seed and toggle cipher or EV3 length. */
            uint8_t arg = 0u;
            if (!rd_u8(&rd, &arg)) {
                return 0;
            }
            ctx.clk = (ctx.clk + 2u * ((uint32_t)(arg & 0x1Fu) + 1u)) & 0x0FFFFFFFu;
            if (ctx.scenario == 2u) {
                ctx.seed7 = br_whiten_seed_x((uint8_t)(((ctx.clk >> 2) ^ arg) & 0x1Fu));
            } else {
                ctx.seed7 = br_whiten_seed_clk(ctx.clk);
            }
            if (ctx.scenario == 3u) {
                ctx.sco_len = (uint8_t)(1u + (arg % SCO_LEN_MAX));
            }
            if ((arg & 0x80u) != 0u) {
                ctx.cipher_on = !ctx.cipher_on;
            }
            if ((arg & 0x40u) != 0u) {
                ctx.cipher_key = (uint8_t)(arg * 13u + 7u);
            }
            break;
        }
        default: {
            /* Arbitrary air bitstream through the C6 RX framing, then decoded as a peer packet. */
            uint8_t flags = 0u;
            uint16_t len = 0u;
            if (!rd_u8(&rd, &flags) || !rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > MAX_AIR_BYTES) {
                len = MAX_AIR_BYTES;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t *heap = (uint8_t *)malloc(len > 0u ? len : 1u);
            if (!heap) {
                return 0;
            }
            if (!rd_bytes(&rd, heap, len)) {
                free(heap);
                return 0;
            }
            uint8_t  raw[BR_RAW_BUF_MAX];
            uint8_t  rxh = 0u, rxl = 0u;
            uint16_t raw_len = 0u;
            const bool id_only = (flags & 1u) != 0u;
            const int8_t slip = (int8_t)((int)((flags >> 1) & 7u) - 3);
            const bool found = br_air_bitstream_to_c6_rx(heap, (size_t)len * 8u, ctx.sw_air, id_only, slip,
                                                         &rxh, &rxl, raw, &raw_len);
            free(heap);
            if (found && raw_len > 0u && raw_len <= BR_RAW_BUF_MAX) {
                if (raw_len > ctx.raw_cap) {
                    raw_len = ctx.raw_cap;
                }
                uint8_t *raw_heap = (uint8_t *)malloc(raw_len);
                if (raw_heap) {
                    memcpy(raw_heap, raw, raw_len);
                    br_radio_rx_ind_t ind;
                    memset(&ind, 0, sizeof(ind));
                    ind.sync_matched    = true;
                    ind.rssi_dbm        = -60;
                    ind.rx_timestamp_us = ctx.clk * BR_SLOT_US;
                    ind.rx_hdr          = rxh;
                    ind.rx_len          = rxl;
                    ind.raw_len         = raw_len;
                    ind.raw_payload     = raw_heap;
                    const bool sync_voice = ctx.scenario == 3u || ctx.scenario == 4u;
                    extract_packet(&ctx, &ind, sync_voice, ctx.sco_len);
                    free(raw_heap);
                }
            }
            break;
        }
        }
    }
    return 0;
}
