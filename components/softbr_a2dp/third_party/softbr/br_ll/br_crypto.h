/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The security functions of Bluetooth Classic (Core Spec Vol 2 Part H):
 *  - legacy pairing, authentication and keys, all from the block cipher SAFER+ (section 6): E21, E22, E1, E3;
 *  - the E0 stream cipher (section 4);
 *  - Secure Simple Pairing and Secure Connections, all from SHA-256 (section 7): f1, g, f2, f3, h3, h4, h5.
 *
 * Keys, random numbers and addresses are arrays with the least significant octet first, the order in which LMP sends
 * them and HCI has them. Functions of pairing are not made for speed; the E0 key stream is.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Legacy pairing and authentication ---- */

/* The key a device makes of its random number and its address: a unit key, or its half of a combination key */
void br_crypto_e21(const uint8_t rand16[16], const uint8_t bd_addr[6], uint8_t out_key[16]);
/* The initialization key: PIN (1 to 16 octets), LMP_in_rand's number, the address of the device that got it */
void br_crypto_e22(const uint8_t *pin, uint8_t pin_len, const uint8_t in_rand[16],
		const uint8_t bd_addr[6], uint8_t out_kinit[16]);
/* The answer to LMP_au_rand by the device with this address, and the ACO that both sides keep for E3 */
void br_crypto_e1(const uint8_t link_key[16], const uint8_t au_rand[16], const uint8_t bd_addr[6],
		uint8_t out_sres[4], uint8_t out_aco[12]);
/* The encryption key from LMP_start_encryption_req's number; cof: the ACO */
void br_crypto_e3(const uint8_t link_key[16], const uint8_t en_rand[16], const uint8_t cof[12],
		uint8_t out_kc[16]);

/* ---- E0 ---- */

/* The encryption key cut down to key_len_bytes (1 to 16) octets of secret */
void br_crypto_kc_prime(const uint8_t kc[16], uint8_t key_len_bytes, uint8_t out_kc_prime[16]);
/* The key stream of the packet that starts at central clock clk, from its first payload bit on (bit 0 of the first
 * byte), and the same XORed into data, 256 bytes at most. master_bd_addr: the central's address. */
void br_crypto_e0_keystream(const uint8_t kc_prime[16], const uint8_t master_bd_addr[6], uint32_t clk,
		uint8_t *out_ks, size_t len_bytes);
void br_crypto_e0_xor(const uint8_t kc_prime[16], const uint8_t master_bd_addr[6], uint32_t clk,
		uint8_t *data, size_t len_bytes);
/* The key stream in pieces: the state before its first bit, and the next len_bytes of it. The start costs as much as 27
 * bytes, and needs the tables of br_crypto_e0_init (br_crypto_kc_prime and br_crypto_e0_keystream call it). An interrupt may
 * call br_crypto_e0_next, and br_crypto_e0_start too with BR_E0_START_IN_IRAM (softbr_memory.h). */
typedef struct {
	uint32_t r1, r2, lo3, hi3, lo4, hi4;
	uint8_t  blend;      /* c_t in bits 1..0, c_(t-1) in bits 3..2 */
	uint8_t  blend_last; /* the blend the last symbol was made with */
} br_e0_t;
void br_crypto_e0_init(void);
void br_crypto_e0_start(const uint8_t kc_prime[16], const uint8_t master_bd_addr[6], uint32_t clk, br_e0_t *state);
void br_crypto_e0_next(br_e0_t *state, uint8_t *out_ks, size_t len_bytes);

/* ---- SHA-256 (FIPS 180-4) ---- */

void br_sha256(const uint8_t *data, size_t len, uint8_t out32[32]);

/* ---- Secure Simple Pairing ----
 *
 * Public keys and the DHKey have w octets: 24 (P-192), or 32 (P-256) with Secure Connections. */
#define BR_SSP_W_MAX 32u

/* f1: the commitment to nonce x (or OOB random number), z 0 or 0x80 | passkey bit */
void br_ssp_f1(const uint8_t *u, const uint8_t *v, size_t w, const uint8_t x[16], uint8_t z, uint8_t out_c[16]);
/* g: the number both sides show, before the modulo of 10^6 */
uint32_t br_ssp_g(const uint8_t *u, const uint8_t *v, size_t w, const uint8_t x[16], const uint8_t y[16]);
/* f2: the link key (key ID "btlk") */
void br_ssp_f2(const uint8_t *dhkey, size_t w, const uint8_t n1[16], const uint8_t n2[16],
		const uint8_t addr1[6], const uint8_t addr2[6], uint8_t out_link_key[16]);
/* f3: the check values of the second authentication stage */
void br_ssp_f3(const uint8_t *dhkey, size_t w, const uint8_t n1[16], const uint8_t n2[16],
		const uint8_t r[16], const uint8_t iocap[3],
		const uint8_t addr1[6], const uint8_t addr2[6], uint8_t out_e[16]);

/* ---- Secure Connections: from the link key to the encryption key (7.7.6 to 7.7.8) ----
 *
 * addr_c, rand_c: the central's; addr_p, rand_p: the peripheral's */

/* h4 and h5: both sides' answers and the ACO of a secure authentication, which becomes half of the IV */
void br_sc_h4_h5(const uint8_t link_key[16], const uint8_t addr_c[6], const uint8_t addr_p[6],
		const uint8_t rand_c[16], const uint8_t rand_p[16],
		uint8_t out_sres_c[4], uint8_t out_sres_p[4], uint8_t out_aco[8]);
/* h3, cut down to key_len octets (section 9.4): the AES key, most significant octet first as AES takes it */
void br_sc_h3(const uint8_t link_key[16], const uint8_t addr_c[6], const uint8_t addr_p[6],
		const uint8_t aco[8], uint8_t key_len, uint8_t out_key_be[16]);

#ifdef __cplusplus
}
#endif
