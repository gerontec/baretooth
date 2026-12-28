/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Numbers and small formats of Bluetooth Classic that the engine, the host and the radio ports share: packet types,
 * the packet header, the FHS payload, the payload header, device addresses, and the HCI commands and events, with the
 * vendor command for what HCI has no command for.
 *
 * Core Spec: the Bluetooth Core Specification. Bits go on the air least significant first unless a comment says
 * otherwise, and a device address is stored as HCI has it, the lowest byte of the LAP first.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A slot, and a central slot with the peripheral's after it. The native clock counts half slots, 312.5 us. */
#define BR_SLOT_US              625u
#define BR_TWO_SLOTS_US         (2u * BR_SLOT_US)

/* A search uses the general inquiry access code's LAP, and 0 where a packet's HEC and CRC start from an UAP. */
#define BR_LAP_GIAC             0x9E8B33u
#define BR_DCI_UAP              0x00u

/* ---- Packets ---- */

/* TYPE of the packet header (Core Spec Vol 2 Part B 6.5) */
#define BR_PKT_NULL             0x0u
#define BR_PKT_POLL             0x1u
#define BR_PKT_FHS              0x2u
#define BR_PKT_DM1              0x3u
#define BR_PKT_DH1              0x4u
#define BR_PKT_HV3              0x7u /* on the LT_ADDR of a SCO link: 30 bytes, no payload header, no FEC */
#define BR_PKT_EV3              0x7u /* on the LT_ADDR of an eSCO link: the same with a CRC, 1 to 30 bytes */
#define BR_PKT_AUX1             0x9u
#define BR_PKT_DM3              0xAu
#define BR_PKT_DH3              0xBu
#define BR_PKT_DM5              0xEu
#define BR_PKT_DH5              0xFu

/* What a packet of a type has. In line, without a table: the radio interrupt asks as well, and while the flash is
 * written it can read neither code nor constants from there (a cache error on the C6 when a pairing was saved,
 * 2026-12-16). */
#define BR_TYPES_3_SLOTS        ((1u << BR_PKT_DM3) | (1u << BR_PKT_DH3))
#define BR_TYPES_5_SLOTS        ((1u << BR_PKT_DM5) | (1u << BR_PKT_DH5))
#define BR_TYPES_FEC23          ((1u << BR_PKT_FHS) | (1u << BR_PKT_DM1) | (1u << BR_PKT_DM3) | (1u << BR_PKT_DM5))
#define BR_TYPES_CRC            (BR_TYPES_FEC23 | (1u << BR_PKT_DH1) | (1u << BR_PKT_DH3) | (1u << BR_PKT_DH5))
#define BR_ALWAYS_INLINE        static inline __attribute__((always_inline))

BR_ALWAYS_INLINE bool br_pkt_type_in(uint32_t types, uint8_t type)
{
	return type < 16u && ((types >> type) & 1u) != 0u;
}
/* more than one slot, and with that a payload header of two bytes */
BR_ALWAYS_INLINE bool br_pkt_is_multislot(uint8_t type)
{
	return br_pkt_type_in(BR_TYPES_3_SLOTS | BR_TYPES_5_SLOTS, type);
}
/* the payload is protected by the (15,10) code */
BR_ALWAYS_INLINE bool br_pkt_uses_fec23(uint8_t type)
{
	return br_pkt_type_in(BR_TYPES_FEC23, type);
}
/* a payload with a CRC (the voice packets are not in here: whether type 7 has one depends on the link) */
BR_ALWAYS_INLINE bool br_pkt_has_crc(uint8_t type)
{
	return br_pkt_type_in(BR_TYPES_CRC, type);
}
BR_ALWAYS_INLINE uint8_t br_pkt_slot_count(uint8_t type)
{
	return br_pkt_type_in(BR_TYPES_3_SLOTS, type) ? 3u : (br_pkt_type_in(BR_TYPES_5_SLOTS, type) ? 5u : 1u);
}

/* The most data a packet takes, without payload header, MIC and CRC */
#define BR_MAX_DM1_BYTES        17u
#define BR_MAX_DH1_BYTES        27u
#define BR_MAX_DM3_BYTES        121u
#define BR_MAX_DH3_BYTES        183u
#define BR_SCO_PKT_BYTES        30u  /* an HV3, and the longest EV3 */
#define BR_MIC_BYTES            4u   /* the MIC of an ACL payload with Secure Connections (br_aes.h) */
/* A 1-slot packet that both peers of a test on 2026-11-11 acknowledged at once, where they refused 27 bytes about 400
 * times for each success (hardware runs 21 and 22). */
#define BR_SHORT_DH1_BYTES      20u
/* The longest 3-slot packets sent (BR_VS_SET_KNOBS changes it). The full 183 bytes leave 253 us before the answer's slot;
 * it was 168 at first, to leave the radio 373 us to turn round, which neither the C3 nor the C6 needs. */
#ifndef BR_DEFAULT_DH3_CAP
#define BR_DEFAULT_DH3_CAP      BR_MAX_DH3_BYTES
#endif

/* The packet header without its HEC: 10 bits, in this order from bit 0 */
typedef struct {
	uint8_t lt_addr; /* 3 bits; 0: to everyone, or before there is a link */
	uint8_t type;    /* 4 bits, BR_PKT_* */
	uint8_t flow;    /* 1: go on, 0: stop sending ACL data */
	uint8_t arqn;    /* 1: your last payload has come through */
	uint8_t seqn;    /* turns over with every new payload that has a CRC */
} br_pkt_hdr_t;
BR_ALWAYS_INLINE uint16_t br_pkt_hdr_pack10(const br_pkt_hdr_t *h)
{
	return (uint16_t)((h->lt_addr & 7u) | ((h->type & 0xFu) << 3) | ((h->flow & 1u) << 7) | ((h->arqn & 1u) << 8) |
	                  ((h->seqn & 1u) << 9));
}
BR_ALWAYS_INLINE void br_pkt_hdr_unpack10(uint16_t raw10, br_pkt_hdr_t *out)
{
	out->lt_addr = (uint8_t)(raw10 & 7u);
	out->type    = (uint8_t)((raw10 >> 3) & 0xFu);
	out->flow    = (uint8_t)((raw10 >> 7) & 1u);
	out->arqn    = (uint8_t)((raw10 >> 8) & 1u);
	out->seqn    = (uint8_t)((raw10 >> 9) & 1u);
}

/* The payload of an FHS packet (Core Spec Vol 2 Part B 6.5.1.4): 144 bits, the CRC not included. In the order of the
 * air, but for one unused bit between eir and sr. */
typedef struct {
	uint64_t parity34;        /* the sender's sync word, bits 0..33 */
	uint32_t lap;
	bool     eir;             /* an extended inquiry response follows */
	uint8_t  sr;              /* scan repetition: 0, 1, 2 for R0, R1, R2 */
	uint8_t  sp;              /* scan period: 2 (the others are reserved now) */
	uint8_t  uap;
	uint16_t nap;
	uint32_t class_of_device; /* 24 bits */
	uint8_t  lt_addr;         /* for the device that was paged; 0 in an inquiry response */
	uint32_t clk27_2;         /* the sender's clock without its two lowest bits */
	uint8_t  page_scan_mode;  /* 0 */
} br_fhs_t;
void br_fhs_pack(const br_fhs_t *fhs, uint8_t out18[18]);
void br_fhs_unpack(const uint8_t in18[18], br_fhs_t *out);

/* The payload header of an ACL packet: LLID, FLOW and the length, one byte in 1-slot packets, two in longer ones.
 * br_acl_hdr_pack returns its size. br_acl_hdr_unpack returns false when the data is shorter than the header and the
 * length in it, or when a reserved bit is set; hdr_bytes is the header's size. */
#define BR_LLID_L2CAP_CONT      0x1u
#define BR_LLID_L2CAP_START     0x2u
#define BR_LLID_LMP             0x3u
uint16_t br_acl_hdr_pack(bool multislot, uint8_t llid, uint8_t flow, uint16_t payload_len, uint8_t out_hdr[2]);
bool br_acl_hdr_unpack(bool multislot, const uint8_t *buf, uint16_t buf_len,
		uint8_t *llid, uint8_t *flow, uint16_t *payload_len, uint8_t *hdr_bytes);

/* A device address in its parts (NAP:UAP:LAP, bd_addr[0] the lowest byte of the LAP) and back */
void br_bdaddr_to_parts(const uint8_t bd_addr[6], uint32_t *lap, uint8_t *uap, uint16_t *nap);
void br_parts_to_bdaddr(uint32_t lap, uint8_t uap, uint16_t nap, uint8_t bd_addr[6]);

/* ---- HCI ---- */

/* The byte before each packet between host and controller (Core Spec Vol 4 Part A) */
#define BR_H4_CMD               0x01u
#define BR_H4_ACL               0x02u
#define BR_H4_SCO               0x03u
#define BR_H4_EVT               0x04u

/* Handles of ours: away from those of the LE controller, 0x0000 to 0x000F for connections, 0x0E00 up for CIS */
#define BR_ACL_HANDLE_BASE      0x0B00u
#define BR_SCO_HANDLE           0x0B01u /* the one synchronous link of the ACL link */

/* Commands taken (Core Spec Vol 4 Part E 7.1 and 7.3) */
#define BR_HCI_OP_INQUIRY                   0x0401u
#define BR_HCI_OP_INQUIRY_CANCEL            0x0402u
#define BR_HCI_OP_CREATE_CONN               0x0405u
#define BR_HCI_OP_DISCONNECT                0x0406u
#define BR_HCI_OP_CREATE_CONN_CANCEL        0x0408u
#define BR_HCI_OP_REMOTE_NAME_REQ           0x0419u
#define BR_HCI_OP_RESET                     0x0C03u
#define BR_HCI_OP_WRITE_SCAN_ENABLE         0x0C1Au
#define BR_HCI_OP_WRITE_COD                 0x0C24u
#define BR_HCI_OP_WRITE_INQUIRY_MODE        0x0C45u /* 2 asks for extended inquiry responses */
#define BR_HCI_OP_WRITE_EIR                 0x0C52u /* our own extended inquiry response */

/* Events sent (Core Spec Vol 4 Part E 7.7) */
#define BR_HCI_EVT_INQUIRY_COMPLETE         0x01u
#define BR_HCI_EVT_INQUIRY_RESULT           0x02u
#define BR_HCI_EVT_CONN_COMPLETE            0x03u
#define BR_HCI_EVT_CONN_REQUEST             0x04u
#define BR_HCI_EVT_DISCONN_COMPLETE         0x05u
#define BR_HCI_EVT_REMOTE_NAME_COMPLETE     0x07u
#define BR_HCI_EVT_CMD_COMPLETE             0x0Eu
#define BR_HCI_EVT_CMD_STATUS               0x0Fu
#define BR_HCI_EVT_ROLE_CHANGE              0x12u /* [status][bd_addr6][new role: 0 central, 1 peripheral] */
#define BR_HCI_EVT_NUM_COMP_PKTS            0x13u
#define BR_HCI_EVT_INQUIRY_RESULT_RSSI      0x22u
#define BR_HCI_EVT_EXT_INQUIRY_RESULT       0x2Fu
#define BR_HCI_EVT_VENDOR                   0xFFu

/* One vendor command and one vendor event for the rest. Their parameters begin with "BRC6" and a sub-command or
 * sub-event; [name2] stands for a field of 2 bytes, the low one first. */
#define BR_HCI_OP_VENDOR_BRC6               0xFC31u
#define BR_VENDOR_MAGIC_0                   'B'
#define BR_VENDOR_MAGIC_1                   'R'
#define BR_VENDOR_MAGIC_2                   'C'
#define BR_VENDOR_MAGIC_3                   '6'
/* BR_VS_SCO_ADD, flags bit 7, a test (default off): the central sends its ACL only in the second free central slot of an
 * instance, as a central of another make may; an ESP32-C3/S3 central then gives up the instance after the one it yields
 * too (its radio holds the slot after a reception). Taken only where there is a second free slot (br_sco_diag_t
 * test_acl_second). */
#define BR_SCO_FLAG_ACL_SECOND              0x80u

typedef enum {
	BR_VS_PING              = 0x01, /* what the engine can do, our address and the clock now */
	BR_VS_GET_DIAG          = 0x02, /* the counters: slots, packets with a bad HEC or CRC, acknowledged or not */
	BR_VS_SET_KNOBS         = 0x03, /* how to send, Gauss filter, longest 3-slot packet, poll interval */
	BR_VS_SEND_LMP          = 0x04, /* [handle2][lmp..]: queue an LMP PDU of 1 to 17 bytes */
	BR_VS_START_ENC         = 0x05, /* as the central: hold L2CAP back, send LMP_start_encryption_req, then take encrypted
	                                 * packets and after that send them. With 8 more bytes, the IV, the key is one for
	                                 * AES-CCM */
	BR_VS_STOP_ENC          = 0x06, /* encryption off, now */
	BR_VS_SET_AFH           = 0x07, /* a new hop map: LMP_set_AFH to the peer, both change at its instant */
	BR_VS_SET_BD_ADDR       = 0x08, /* another address of ours; its LAP made one these radios can receive, if asked */
	BR_VS_ABORT_ALL         = 0x09, /* end a search, a page and the link at once */
	BR_VS_SET_TX_SLOTS      = 0x0A, /* [slots]: longest ACL packet the peer allows us, 1 or 3 (LMP_max_slot) */
	BR_VS_GET_CHAN_STATS    = 0x0B, /* Returns pairs on the air and pairs answered per RF channel (79 + 79 bytes) */
	BR_VS_GET_GAPS          = 0x0C, /* Returns and clears the gaps in the peer's answers: [count][missed] then per gap
	                                 * start (us, 32 bit), length (100 us units, 16 bit), pairs (16 bit) */
	BR_VS_GET_CHAN_WINDOW   = 0x0D, /* Returns and clears GET_CHAN_STATS's counts since the last call (79 + 79 bytes;
	                                 * both halve together when the first reaches 255) */
	BR_VS_SET_RX_SLOTS      = 0x0E, /* [slots]: longest packet the peer may send us, 1 or 3 (we sent LMP_max_slot) */
	BR_VS_SLAVE_ENC         = 0x0F, /* [handle2][on][kc_prime16] ([iv8], AES-CCM): peripheral side of encryption start and stop;
	                                 * BR_VSEVT_ENC_STATE follows at once for off, and for on when the central has
	                                 * sent something encrypted */
	/* Role switch (Core Spec Vol 2 Part B 8.6.5, Part C 4.4): */
	BR_VS_SLOT_OFFSET       = 0x10, /* [handle2][tid]: as the peripheral, queue LMP_slot_offset with our slot offset and
	                                 * BD_ADDR; returns the offset (2 bytes) */
	BR_VS_SWITCH_REQ        = 0x11, /* [handle2][tid]: queue LMP_switch_req with an instant 200 ms ahead (as the
	                                 * peripheral LMP_slot_offset first); returns the instant (CLK[27:1], 4 bytes) */
	BR_VS_ROLE_SWITCH       = 0x12, /* [handle2][instant4][offset2]: the switch was agreed: TDD switch at the instant
	                                 * (CLK[27:1] of the central's clock; 0xFFFFFFFF: the one of our LMP_switch_req),
	                                 * offset: the peer's LMP_slot_offset (as the central). Encryption must be off.
	                                 * Ends with HCI_Role_Change */
	BR_VS_STOP_ENC_LMP      = 0x13, /* [handle2]: as the central, queue LMP_stop_encryption_req (encrypted); its
	                                 * acknowledgement turns E0 off both ways (BR_VSEVT_ENC_STATE) */
	/* Voice (Core Spec Vol 2 Part B 8.6.2 and 8.6.3; the host negotiates the link with LMP): */
	BR_VS_SCO_ADD           = 0x14, /* [handle2][esco][lt_addr][T][D][W][flags][len][idle]: reserved slots from
	                                 * now on. esco 0: SCO with HV3 (LT_ADDR of the ACL link), 1: eSCO with EV3 on
	                                 * lt_addr; T, D, W in slots (T even, D even and below T, W 0 or 2, 0 for SCO);
	                                 * flags: the timing control flags of the LMP PDU (bit 1: initialization 2; bit 7,
	                                 * BR_SCO_FLAG_ACL_SECOND, a test: the central sends its ACL in the second free
	                                 * central slot of an instance, not the first); len: bytes per packet (1..30, 30 for
	                                 * HV3); idle: the byte sent when the host has given nothing. Data on BR_SCO_HANDLE
	                                 * in H4 type 0x03 both ways. Returns [magic4][0x14] after the status */
	BR_VS_SCO_REMOVE        = 0x15, /* [handle2]: the reserved slots end */
	BR_VS_GET_SCO_DIAG      = 0x16, /* returns br_sco_diag_t (see br_engine.h) */
	BR_VS_SET_LSTO          = 0x17, /* [slots2]: link supervision timeout of this link (Core Spec Vol 2 Part B 3.1);
	                                 * at least 400 slots, 0 (none): the longest. 5 s on a new link */
	BR_VS_SNIFF             = 0x18, /* [handle2][what][tid][flags][D2][T2][attempt2][timeout2]: Sniff mode (Core Spec
	                                 * Vol 2 Part B 8.7), what: BR_SNIFF_*. The parameters as in LMP_sniff_req; T 0: the
	                                 * ones given last. The host negotiates with LMP; BR_SNIFF_ASK queues our
	                                 * LMP_sniff_req, whose timing control flag needs the central's clock */
	BR_VS_GET_LOAD          = 0x19, /* Returns and clears, as the peripheral: [answers2][spare2], the central's packets we
	                                 * answered since the last call, and those of them for which we had nothing to send
	                                 * (0 and 0 as the central) */
} br_vendor_subcmd_t;

/* BR_VS_SNIFF, what. The last two wait until everything in the LMP queue is acknowledged. */
enum {
	BR_SNIFF_ACTIVE = 0,      /* Active mode now */
	BR_SNIFF_TRANSITION,      /* the central: poll as in Active mode and at each anchor point (8.7.1) */
	BR_SNIFF_ASK,             /* queue LMP_sniff_req with TID `tid`; the central goes to BR_SNIFF_TRANSITION */
	BR_SNIFF_ON_WHEN_SENT,    /* Sniff mode */
	BR_SNIFF_ACTIVE_WHEN_SENT /* Active mode */
};

typedef enum {
	BR_VSEVT_LMP_RX         = 0x01, /* [handle2][len][lmp..]: an LMP PDU has come in */
	BR_VSEVT_ENC_STATE      = 0x02, /* [handle2][status][on]: encryption is on or off now */
	BR_VSEVT_MIC_FAILED     = 0x04, /* [handle2][n]: the n-th packet with a wrong MIC since this key is in use: at the
	                                 * third a new key has to be made (Core Spec Vol 2 Part H 9.5) */
} br_vendor_evt_t;

#ifdef __cplusplus
}
#endif
