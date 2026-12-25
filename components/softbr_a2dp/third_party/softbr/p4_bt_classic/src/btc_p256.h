/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The P-256 Diffie-Hellman key exchange of a pairing with Secure Connections (Core Spec Vol 2 Part H 7.6). Numbers with
 * the least significant octet first, as LMP sends them; a public key is x and y.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* seed: random; false when it cannot be a private key (one in 2^32): try another one */
bool btc_p256_gen_keypair(const uint8_t seed_le[32], uint8_t out_priv_le[32], uint8_t out_pub_xy_le[64]);
/* false: the peer's key is not a point of the curve */
bool btc_p256_compute_dhkey(const uint8_t priv_le[32], const uint8_t peer_pub_xy_le[64], uint8_t out_dhkey_x_le[32]);

#ifdef __cplusplus
}
#endif
