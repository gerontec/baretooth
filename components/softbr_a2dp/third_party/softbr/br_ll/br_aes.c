/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include "br_aes.h"

#include <string.h>

#include "br_fast.h"
#include "softbr_features.h"

#if SOFTBR_WITH_SECURE_CONNECTIONS

/* One table for all four columns: 2 S, S, S, 3 S of each byte's S-box value S (FIPS 197, 5.1.1 and 5.1.3), in RAM, where
 * how long a look-up takes does not depend on what is looked up. */
static const uint32_t kT[256] BR_ISR_TABLE = {
	0xc66363a5u, 0xf87c7c84u, 0xee777799u, 0xf67b7b8du, 0xfff2f20du, 0xd66b6bbdu, 0xde6f6fb1u, 0x91c5c554u,
	0x60303050u, 0x02010103u, 0xce6767a9u, 0x562b2b7du, 0xe7fefe19u, 0xb5d7d762u, 0x4dababe6u, 0xec76769au,
	0x8fcaca45u, 0x1f82829du, 0x89c9c940u, 0xfa7d7d87u, 0xeffafa15u, 0xb25959ebu, 0x8e4747c9u, 0xfbf0f00bu,
	0x41adadecu, 0xb3d4d467u, 0x5fa2a2fdu, 0x45afafeau, 0x239c9cbfu, 0x53a4a4f7u, 0xe4727296u, 0x9bc0c05bu,
	0x75b7b7c2u, 0xe1fdfd1cu, 0x3d9393aeu, 0x4c26266au, 0x6c36365au, 0x7e3f3f41u, 0xf5f7f702u, 0x83cccc4fu,
	0x6834345cu, 0x51a5a5f4u, 0xd1e5e534u, 0xf9f1f108u, 0xe2717193u, 0xabd8d873u, 0x62313153u, 0x2a15153fu,
	0x0804040cu, 0x95c7c752u, 0x46232365u, 0x9dc3c35eu, 0x30181828u, 0x379696a1u, 0x0a05050fu, 0x2f9a9ab5u,
	0x0e070709u, 0x24121236u, 0x1b80809bu, 0xdfe2e23du, 0xcdebeb26u, 0x4e272769u, 0x7fb2b2cdu, 0xea75759fu,
	0x1209091bu, 0x1d83839eu, 0x582c2c74u, 0x341a1a2eu, 0x361b1b2du, 0xdc6e6eb2u, 0xb45a5aeeu, 0x5ba0a0fbu,
	0xa45252f6u, 0x763b3b4du, 0xb7d6d661u, 0x7db3b3ceu, 0x5229297bu, 0xdde3e33eu, 0x5e2f2f71u, 0x13848497u,
	0xa65353f5u, 0xb9d1d168u, 0x00000000u, 0xc1eded2cu, 0x40202060u, 0xe3fcfc1fu, 0x79b1b1c8u, 0xb65b5bedu,
	0xd46a6abeu, 0x8dcbcb46u, 0x67bebed9u, 0x7239394bu, 0x944a4adeu, 0x984c4cd4u, 0xb05858e8u, 0x85cfcf4au,
	0xbbd0d06bu, 0xc5efef2au, 0x4faaaae5u, 0xedfbfb16u, 0x864343c5u, 0x9a4d4dd7u, 0x66333355u, 0x11858594u,
	0x8a4545cfu, 0xe9f9f910u, 0x04020206u, 0xfe7f7f81u, 0xa05050f0u, 0x783c3c44u, 0x259f9fbau, 0x4ba8a8e3u,
	0xa25151f3u, 0x5da3a3feu, 0x804040c0u, 0x058f8f8au, 0x3f9292adu, 0x219d9dbcu, 0x70383848u, 0xf1f5f504u,
	0x63bcbcdfu, 0x77b6b6c1u, 0xafdada75u, 0x42212163u, 0x20101030u, 0xe5ffff1au, 0xfdf3f30eu, 0xbfd2d26du,
	0x81cdcd4cu, 0x180c0c14u, 0x26131335u, 0xc3ecec2fu, 0xbe5f5fe1u, 0x359797a2u, 0x884444ccu, 0x2e171739u,
	0x93c4c457u, 0x55a7a7f2u, 0xfc7e7e82u, 0x7a3d3d47u, 0xc86464acu, 0xba5d5de7u, 0x3219192bu, 0xe6737395u,
	0xc06060a0u, 0x19818198u, 0x9e4f4fd1u, 0xa3dcdc7fu, 0x44222266u, 0x542a2a7eu, 0x3b9090abu, 0x0b888883u,
	0x8c4646cau, 0xc7eeee29u, 0x6bb8b8d3u, 0x2814143cu, 0xa7dede79u, 0xbc5e5ee2u, 0x160b0b1du, 0xaddbdb76u,
	0xdbe0e03bu, 0x64323256u, 0x743a3a4eu, 0x140a0a1eu, 0x924949dbu, 0x0c06060au, 0x4824246cu, 0xb85c5ce4u,
	0x9fc2c25du, 0xbdd3d36eu, 0x43acacefu, 0xc46262a6u, 0x399191a8u, 0x319595a4u, 0xd3e4e437u, 0xf279798bu,
	0xd5e7e732u, 0x8bc8c843u, 0x6e373759u, 0xda6d6db7u, 0x018d8d8cu, 0xb1d5d564u, 0x9c4e4ed2u, 0x49a9a9e0u,
	0xd86c6cb4u, 0xac5656fau, 0xf3f4f407u, 0xcfeaea25u, 0xca6565afu, 0xf47a7a8eu, 0x47aeaee9u, 0x10080818u,
	0x6fbabad5u, 0xf0787888u, 0x4a25256fu, 0x5c2e2e72u, 0x381c1c24u, 0x57a6a6f1u, 0x73b4b4c7u, 0x97c6c651u,
	0xcbe8e823u, 0xa1dddd7cu, 0xe874749cu, 0x3e1f1f21u, 0x964b4bddu, 0x61bdbddcu, 0x0d8b8b86u, 0x0f8a8a85u,
	0xe0707090u, 0x7c3e3e42u, 0x71b5b5c4u, 0xcc6666aau, 0x904848d8u, 0x06030305u, 0xf7f6f601u, 0x1c0e0e12u,
	0xc26161a3u, 0x6a35355fu, 0xae5757f9u, 0x69b9b9d0u, 0x17868691u, 0x99c1c158u, 0x3a1d1d27u, 0x279e9eb9u,
	0xd9e1e138u, 0xebf8f813u, 0x2b9898b3u, 0x22111133u, 0xd26969bbu, 0xa9d9d970u, 0x078e8e89u, 0x339494a7u,
	0x2d9b9bb6u, 0x3c1e1e22u, 0x15878792u, 0xc9e9e920u, 0x87cece49u, 0xaa5555ffu, 0x50282878u, 0xa5dfdf7au,
	0x038c8c8fu, 0x59a1a1f8u, 0x09898980u, 0x1a0d0d17u, 0x65bfbfdau, 0xd7e6e631u, 0x844242c6u, 0xd06868b8u,
	0x824141c3u, 0x299999b0u, 0x5a2d2d77u, 0x1e0f0f11u, 0x7bb0b0cbu, 0xa85454fcu, 0x6dbbbbd6u, 0x2c16163au,
};

static inline uint32_t ror(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static inline uint8_t  sbox(uint32_t b) { return (uint8_t)(kT[b & 0xFFu] >> 8); }

static inline uint32_t get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

void br_aes_key(br_aes_t *a, const uint8_t key[16])
{
	for (unsigned i = 0u; i < 4u; i++) {
		a->rk[i] = get32(&key[4u * i]);
	}
	uint32_t rcon = 1u;
	for (unsigned i = 4u; i < 44u; i++) {
		uint32_t t = a->rk[i - 1u];
		if (i % 4u == 0u) {
			t = ((uint32_t)sbox(t >> 16) << 24 | (uint32_t)sbox(t >> 8) << 16 | (uint32_t)sbox(t) << 8 | sbox(t >> 24)) ^
			    (rcon << 24);
			rcon = (rcon << 1) ^ ((rcon & 0x80u) ? 0x11Bu : 0u);
		}
		a->rk[i] = a->rk[i - 4u] ^ t;
	}
}

static void rounds(const br_aes_t *a, uint32_t s[4])
{
	const uint32_t *k = a->rk;
	uint32_t s0 = s[0] ^ k[0], s1 = s[1] ^ k[1], s2 = s[2] ^ k[2], s3 = s[3] ^ k[3];
	for (unsigned r = 1u; r < 10u; r++) {
		k += 4;
#define COLUMN(a_, b_, c_, d_, rk_) (kT[(a_) >> 24] ^ ror(kT[((b_) >> 16) & 0xFFu], 8u) ^ \
		ror(kT[((c_) >> 8) & 0xFFu], 16u) ^ ror(kT[(d_) & 0xFFu], 24u) ^ (rk_))
		const uint32_t t0 = COLUMN(s0, s1, s2, s3, k[0]);
		const uint32_t t1 = COLUMN(s1, s2, s3, s0, k[1]);
		const uint32_t t2 = COLUMN(s2, s3, s0, s1, k[2]);
		s3 = COLUMN(s3, s0, s1, s2, k[3]);
#undef COLUMN
		s0 = t0;
		s1 = t1;
		s2 = t2;
	}
	k += 4;
#define LAST(a_, b_, c_, d_, rk_) (((uint32_t)sbox((a_) >> 24) << 24 | (uint32_t)sbox((b_) >> 16) << 16 | \
		(uint32_t)sbox((c_) >> 8) << 8 | sbox(d_)) ^ (rk_))
	s[0] = LAST(s0, s1, s2, s3, k[0]);
	s[1] = LAST(s1, s2, s3, s0, k[1]);
	s[2] = LAST(s2, s3, s0, s1, k[2]);
	s[3] = LAST(s3, s0, s1, s2, k[3]);
#undef LAST
}

void br_aes_block(const br_aes_t *a, const uint8_t in[16], uint8_t out[16])
{
	uint32_t s[4] = { get32(in), get32(in + 4), get32(in + 8), get32(in + 12) };
	rounds(a, s);
	for (unsigned i = 0u; i < 4u; i++) {
		put32(&out[4u * i], s[i]);
	}
}

void br_ccm_nonce_acl(uint8_t nonce[BR_CCM_NONCE], uint64_t count, bool empty_continuation, bool from_peripheral,
		const uint8_t iv[8])
{
	for (unsigned i = 0u; i < 4u; i++) {
		nonce[i] = (uint8_t)(count >> (8u * i));
	}
	nonce[4] = (uint8_t)(((count >> 32) & 0x0Fu) | (empty_continuation ? 0x10u : 0u) | (from_peripheral ? 0x20u : 0u));
	memcpy(&nonce[5], iv, 8u);
}

void br_ccm_nonce_esco(uint8_t nonce[BR_CCM_NONCE], uint32_t clk, uint16_t days, const uint8_t iv[8])
{
	nonce[0] = (uint8_t)(clk >> 1);
	nonce[1] = (uint8_t)(clk >> 9);
	nonce[2] = (uint8_t)(clk >> 17);
	nonce[3] = (uint8_t)(((clk >> 25) & 7u) | ((days & 0x1Fu) << 3));
	nonce[4] = (uint8_t)(((days >> 5) & 0x3Fu) | 0x40u);
	memcpy(&nonce[5], iv, 8u);
}

/* The blocks B0 (flags 0x49, the length) and A_i (flags 1, the counter): Tables 9.3 and 9.5 */
static void nonce_block(uint32_t b[4], uint8_t flags, const uint8_t nonce[BR_CCM_NONCE], uint16_t last)
{
	b[0] = ((uint32_t)flags << 24) | ((uint32_t)nonce[0] << 16) | ((uint32_t)nonce[1] << 8) | nonce[2];
	b[1] = get32(&nonce[3]);
	b[2] = get32(&nonce[7]);
	b[3] = ((uint32_t)nonce[11] << 24) | ((uint32_t)nonce[12] << 16) | last;
}

/* seal: MIC over what goes in, else over what comes out. Returns the MIC, encrypted. */
static uint32_t ccm(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t hdr, uint8_t llid, uint8_t *body,
		uint16_t n, bool seal)
{
	uint32_t x[4], c[4], k[4];
	nonce_block(x, 0x49u, nonce, n);
	rounds(a, x);
	x[0] ^= ((uint32_t)hdr << 16) | ((uint32_t)(llid & 3u) << 8); /* Table 9.4: ARQN, SEQN and FLOW count as 0 */
	rounds(a, x);
	nonce_block(c, 0x01u, nonce, 0u);
	const uint32_t c3 = c[3];
	for (uint16_t at = 0u, i = 1u; at < n; at = (uint16_t)(at + 16u), i++) {
		k[0] = c[0];
		k[1] = c[1];
		k[2] = c[2];
		k[3] = c3 | i;
		rounds(a, k);
		if ((uint32_t)(n - at) >= 16u) {
			for (unsigned j = 0u; j < 4u; j++) {
				const uint32_t in = get32(&body[at + 4u * j]), out = in ^ k[j];
				x[j] ^= seal ? in : out;
				put32(&body[at + 4u * j], out);
			}
		} else {
			for (unsigned j = 0u; j < (unsigned)(n - at); j++) {
				const unsigned shift = 24u - 8u * (j & 3u);
				const uint8_t  in = body[at + j], out = (uint8_t)(in ^ (uint8_t)(k[j >> 2] >> shift));
				x[j >> 2] ^= (uint32_t)(seal ? in : out) << shift;
				body[at + j] = out;
			}
		}
		rounds(a, x);
	}
	rounds(a, c); /* A0 */
	return x[0] ^ c[0];
}

void br_ccm_seal(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t hdr, uint8_t llid, uint8_t *body, uint16_t n)
{
	put32(&body[n], ccm(a, nonce, hdr, llid, body, n, true));
}

bool br_ccm_open(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t hdr, uint8_t llid, uint8_t *body, uint16_t n)
{
	const uint32_t mic = get32(&body[n]);
	return ccm(a, nonce, hdr, llid, body, n, false) == mic;
}

void br_ccm_stream(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t *ks, uint16_t n)
{
	for (uint16_t at = 0u, i = 1u; at < n; at = (uint16_t)(at + 16u), i++) {
		uint32_t k[4];
		uint8_t  b[16];
		nonce_block(k, 0x01u, nonce, i);
		rounds(a, k);
		for (unsigned j = 0u; j < 4u; j++) {
			put32(&b[4u * j], k[j]);
		}
		memcpy(&ks[at], b, n - at < 16 ? (size_t)(n - at) : 16u);
	}
}
#endif
