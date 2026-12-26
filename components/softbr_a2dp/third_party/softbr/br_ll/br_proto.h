/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Soft-BR protocol constants, baseband packet headers, FHS structure, and HCI/vendor opcodes.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bluetooth slot timing: 625 us per slot, 312.5 us per CLKN tick. */
#define BR_SLOT_US              625u
#define BR_TWO_SLOTS_US         1250u
#define BR_FOUR_SLOTS_US        2500u

/* Standard Inquiry LAPs (Bluetooth Assigned Numbers). */
#define BR_LAP_GIAC             0x9E8B33u
#define BR_LAP_LIAC             0x9E8B00u

/* Default Check Initialization (DCI) for Inquiry FHS HEC and CRC16. */
#define BR_DCI_UAP              0x00u

/* Baseband packet TYPE codes (4 bits, Core Spec Vol 2 Part B Table 6.2). */
#define BR_PKT_NULL             0x0u
#define BR_PKT_POLL             0x1u
#define BR_PKT_FHS              0x2u
#define BR_PKT_DM1              0x3u
#define BR_PKT_DH1              0x4u
/* Local change, voice: type 7 is HV3 on the LT_ADDR of a SCO link and EV3 on the one of an eSCO link (30 bytes, no
 * payload header, no FEC; EV3 with a CRC). */
#define BR_PKT_HV3              0x7u
#define BR_PKT_EV3              0x7u
#define BR_PKT_AUX1             0x9u
#define BR_PKT_DM3              0xAu
#define BR_PKT_DH3              0xBu
#define BR_PKT_DM5              0xEu
#define BR_PKT_DH5              0xFu

/* Baseband payload header LLID codes (2 bits). */
#define BR_LLID_L2CAP_CONT      0x1u
#define BR_LLID_L2CAP_START     0x2u
#define BR_LLID_LMP             0x3u

/* Maximum user bytes per baseband packet (excluding payload header & CRC16). */
#define BR_MIC_BYTES     4u /* local change, Secure Connections: the MIC of an ACL payload (br_aes.h) */
#define BR_MAX_DM1_BYTES        17u
#define BR_MAX_DH1_BYTES        27u
/* A 1-slot packet both peers of the 2026-11-11 data probe acknowledged at once, where 27 bytes were refused about
 * 400 times for each success (hardware runs 21 and 22). */
#define BR_SHORT_DH1_BYTES      20u
#define BR_MAX_DM3_BYTES        121u
#define BR_MAX_DH3_BYTES        183u
/* The longest 3-slot packets sent (BR_VS_SET_KNOBS changes it). The full 183 bytes leave 253 us before the answer's slot;
 * it was 168 at first, to leave the radio 373 us to turn round, which neither the C3 nor the C6 needs. */
#ifndef BR_DEFAULT_DH3_CAP
#define BR_DEFAULT_DH3_CAP      BR_MAX_DH3_BYTES
#endif

/* Local change, voice: the payload of an HV3 and the longest EV3 */
#define BR_SCO_PKT_BYTES        30u
/* Local change, voice: BR_VS_SCO_ADD flags bit 7, a test (default off): the central sends its ACL only in the second
 * free central slot of an instance, as a central of another make may; an ESP32-C3/S3 central then gives up the
 * instance after the one it yields too (its radio holds the slot after a reception) */
#define BR_SCO_FLAG_ACL_SECOND  0x80u /* taken only where there is a second free slot (br_sco_diag_t test_acl_second) */

/* Distinct Classic ACL connection handle range (disjoint from BLE 0x0000..0x000F and CIS 0x0E00+). */
#define BR_ACL_HANDLE_BASE      0x0B00u
#define BR_SCO_HANDLE           0x0B01u /* local change: the one synchronous link of the ACL link */

/* H4 packet indicators. */
#define BR_H4_CMD               0x01u
#define BR_H4_ACL               0x02u
#define BR_H4_SCO               0x03u
#define BR_H4_EVT               0x04u

/* Standard Bluetooth Classic HCI Command Opcodes handled by Soft-BR. */
#define BR_HCI_OP_INQUIRY                   0x0401u
#define BR_HCI_OP_INQUIRY_CANCEL            0x0402u
#define BR_HCI_OP_CREATE_CONN               0x0405u
#define BR_HCI_OP_DISCONNECT                0x0406u
#define BR_HCI_OP_CREATE_CONN_CANCEL        0x0408u
#define BR_HCI_OP_REMOTE_NAME_REQ           0x0419u
#define BR_HCI_OP_WRITE_SCAN_ENABLE         0x0C1Au
#define BR_HCI_OP_WRITE_COD                 0x0C24u
#define BR_HCI_OP_WRITE_INQUIRY_MODE        0x0C45u /* local change: 2 asks for extended inquiry responses */
#define BR_HCI_OP_WRITE_EIR                 0x0C52u /* local change: ours */
#define BR_HCI_OP_RESET                     0x0C03u

/* Vendor-specific HCI opcode for Soft-BR control, LMP bridge, encryption, AFH, and diagnostics. */
#define BR_HCI_OP_VENDOR_BRC6               0xFC31u
#define BR_VENDOR_MAGIC_0                   'B'
#define BR_VENDOR_MAGIC_1                   'R'
#define BR_VENDOR_MAGIC_2                   'C'
#define BR_VENDOR_MAGIC_3                   '6'

typedef enum {
	BR_VS_PING              = 0x01, /* Returns fw capabilities, local Classic BD_ADDR, current CLK */
	BR_VS_GET_DIAG          = 0x02, /* Returns slot counters, ACK/NAK/CRC/HEC stats, crash fuse state */
	BR_VS_SET_KNOBS         = 0x03, /* Runtime radio knobs: tx_mode, gauss_bt05, dh3_cap, poll_interval */
	BR_VS_SEND_LMP          = 0x04, /* Queue 1..17 B LMP PDU (LLID=3) on active ACL handle */
	BR_VS_START_ENC         = 0x05, /* Atomic E0 start: pause L2CAP, send LMP_start_encryption_req, RX E0 -> TX E0.
	                                 * Local change: with 8 more bytes, the IV, the key is one for AES-CCM */
	BR_VS_STOP_ENC          = 0x06, /* Disable E0 encryption on active link */
	BR_VS_SET_AFH           = 0x07, /* Schedule AFH channel map + send LMP_set_afh with future instant */
	BR_VS_SET_BD_ADDR       = 0x08, /* Override local Classic BD_ADDR (auto-adjusts LAP[13:6] if requested) */
	BR_VS_ABORT_ALL         = 0x09, /* Immediate teardown of Inquiry/Page/ACL */
	BR_VS_SET_TX_SLOTS      = 0x0A, /* [slots]: longest ACL packet the peer allows us, 1 or 3 (LMP_max_slot) */
	BR_VS_GET_CHAN_STATS    = 0x0B, /* Returns pairs on the air and pairs answered per RF channel (79 + 79 bytes) */
	BR_VS_GET_GAPS          = 0x0C, /* Returns and clears the gaps in the peer's answers: [count][missed] then per gap
	                                 * start (us, 32 bit), length (100 us units, 16 bit), pairs (16 bit) */
	BR_VS_GET_CHAN_WINDOW   = 0x0D, /* Returns and clears GET_CHAN_STATS's counts since the last call (79 + 79 bytes;
	                                 * both halve together when the first reaches 255) */
	BR_VS_SET_RX_SLOTS      = 0x0E, /* [slots]: longest packet the peer may send us, 1 or 3 (we sent LMP_max_slot) */
	BR_VS_SLAVE_ENC         = 0x0F, /* [handle2][on][kc_prime16] (local change: [iv8], AES-CCM): peripheral side of encryption start and stop;
	                                 * BR_VSEVT_ENC_STATE follows at once for off, and for on when the central has
	                                 * sent something encrypted (local change) */
	/* Local change, role switch (Core Spec Vol 2 Part B 8.6.5, Part C 4.4): */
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
	/* Local change, voice (Core Spec Vol 2 Part B 8.6.2 and 8.6.3; the host negotiates the link with LMP): */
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
	                                 * (local change; 0 and 0 as the central) */
	BR_VS_CRASH_TEST        = 0x7F, /* Intentional panic in test builds only (guarded) */
} br_vendor_subcmd_t;

/* Local change: BR_VS_SNIFF, what. The last two wait until everything in the LMP queue is acknowledged. */
enum {
	BR_SNIFF_ACTIVE = 0,      /* Active mode now */
	BR_SNIFF_TRANSITION,      /* the central: poll as in Active mode and at each anchor point (8.7.1) */
	BR_SNIFF_ASK,             /* queue LMP_sniff_req with TID `tid`; the central goes to BR_SNIFF_TRANSITION */
	BR_SNIFF_ON_WHEN_SENT,    /* Sniff mode */
	BR_SNIFF_ACTIVE_WHEN_SENT /* Active mode */
};

typedef enum {
	BR_VSEVT_LMP_RX         = 0x01, /* [magic4][0x01][handle_lo][handle_hi][len][lmp_bytes...] */
	BR_VSEVT_ENC_STATE      = 0x02, /* [magic4][0x02][handle_lo][handle_hi][status][enc_on] */
	BR_VSEVT_MIC_FAILED     = 0x04, /* local change: [handle_lo][handle_hi][n]: the n-th packet with a wrong MIC since this key
	                                 * is in use: at the third a new key has to be made (Vol 2 Part H 9.5) */
	BR_VSEVT_DIAG_SNAPSHOT  = 0x03, /* Periodic/requested diagnostic telemetry */
} br_vendor_evt_t;

/* Standard HCI Event Codes emitted by Soft-BR. */
#define BR_HCI_EVT_INQUIRY_COMPLETE         0x01u
#define BR_HCI_EVT_INQUIRY_RESULT           0x02u
#define BR_HCI_EVT_CONN_COMPLETE            0x03u
#define BR_HCI_EVT_CONN_REQUEST             0x04u
#define BR_HCI_EVT_DISCONN_COMPLETE         0x05u
#define BR_HCI_EVT_REMOTE_NAME_COMPLETE     0x07u
#define BR_HCI_EVT_CMD_COMPLETE             0x0Eu
#define BR_HCI_EVT_CMD_STATUS               0x0Fu
#define BR_HCI_EVT_ROLE_CHANGE              0x12u /* local change: [status][bd_addr6][new role: 0 central, 1 peripheral] */
#define BR_HCI_EVT_NUM_COMP_PKTS            0x13u
#define BR_HCI_EVT_INQUIRY_RESULT_RSSI      0x22u
#define BR_HCI_EVT_EXT_INQUIRY_RESULT       0x2Fu
#define BR_HCI_EVT_VENDOR                   0xFFu

/* Decoded 10-bit Baseband Packet Header. */
typedef struct {
	uint8_t lt_addr; /* 0..7 */
	uint8_t type;    /* BR_PKT_* */
	uint8_t flow;    /* 1 = GO, 0 = STOP */
	uint8_t arqn;    /* 1 = ACK, 0 = NAK */
	uint8_t seqn;    /* 0 or 1 */
} br_pkt_hdr_t;

/* Decoded 144-bit (18-byte) FHS Payload (Core Spec Vol 2 Part B §6.5.1.4). */
typedef struct {
	uint64_t parity34;          /* Low 34 bits of sender's SyncWord (sw_air[33:0]) */
	uint32_t lap;               /* 24-bit Lower Address Part */
	bool     eir;               /* Extended Inquiry Response follows */
	uint8_t  sr;                /* 2-bit Scan Repetition mode (R0=0, R1=1, R2=2) */
	uint8_t  sp;                /* 2-bit Scan Period (mandatory=2 in modern spec) */
	uint8_t  uap;               /* 8-bit Upper Address Part */
	uint16_t nap;               /* 16-bit Non-significant Address Part */
	uint32_t class_of_device;   /* 24-bit Class of Device */
	uint8_t  lt_addr;           /* 3-bit assigned LT_ADDR (1..7 in Page Master Response, 0 in Inquiry) */
	uint32_t clk27_2;           /* 26 bits: sender's CLK[27:2] */
	uint8_t  page_scan_mode;    /* 3-bit Page Scan Mode (0 = mandatory) */
} br_fhs_t;

void br_bdaddr_to_parts(const uint8_t bd_addr[6], uint32_t *lap, uint8_t *uap, uint16_t *nap);
void br_parts_to_bdaddr(uint32_t lap, uint8_t uap, uint16_t nap, uint8_t bd_addr[6]);

uint16_t br_pkt_hdr_pack10(const br_pkt_hdr_t *h);
void br_pkt_hdr_unpack10(uint16_t raw10, br_pkt_hdr_t *out);

void br_fhs_pack(const br_fhs_t *fhs, uint8_t out18[18]);
void br_fhs_unpack(const uint8_t in18[18], br_fhs_t *out);

/* Pack/unpack 1-byte (DM1/DH1) or 2-byte (DM3/DH3/DM5/DH5) ACL baseband payload header. */
bool br_pkt_is_multislot(uint8_t pkt_type);
bool br_pkt_uses_fec23(uint8_t pkt_type);
bool br_pkt_has_crc(uint8_t pkt_type);
uint8_t br_pkt_slot_count(uint8_t pkt_type);
uint16_t br_acl_hdr_pack(bool multislot, uint8_t llid, uint8_t flow, uint16_t payload_len, uint8_t out_hdr[2]);
bool br_acl_hdr_unpack(bool multislot, const uint8_t *buf, uint16_t buf_len,
		uint8_t *llid, uint8_t *flow, uint16_t *payload_len, uint8_t *hdr_bytes);

#ifdef __cplusplus
}
#endif
