/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* Small helpers of test_bits.c, test_air.c, test_hop.c and test_crypto.c. */
#pragma once

#include "spec_samples.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL [%s:%d]: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
		return 1; \
	} \
} while (0)

static inline uint8_t hex_digit(char c)
{
	return (uint8_t)(c <= '9' ? c - '0' : c - 'a' + 10);
}

/* Octets of a number in hexadecimal; as_number: the last printed one first */
static inline size_t from_hex(const char *hex, uint8_t *out, int as_number)
{
	const size_t n = strlen(hex) / 2u;
	for (size_t i = 0; i < n; i++) {
		out[as_number ? n - 1u - i : i] = (uint8_t)(hex_digit(hex[2u * i]) << 4 | hex_digit(hex[2u * i + 1u]));
	}
	return n;
}

static inline uint32_t bit_of(const uint8_t *b, size_t at)
{
	return (uint32_t)(b[at >> 3] >> (at & 7u)) & 1u;
}

/* A pseudo random sequence of its own for each test */
static inline uint32_t rnd32(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return (uint32_t)(*s >> 32);
}
static inline void rnd_fill(uint64_t *s, void *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		((uint8_t *)p)[i] = (uint8_t)rnd32(s);
	}
}
