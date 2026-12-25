/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for the block of Out of Band pairing data (btc_oob_read, btc_oob_write): any bytes, as an NFC tag may
 * hold them. What is read and written again must read the same, and a block that is refused must leave nothing behind.
 */
#include "btc_oob.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stddef.h>
#include <stdint.h>

#include <vector>

#define MUST(c)                                                                                                        \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::fprintf(stderr, "fuzz_oob: not true: %s\n", #c);                                                      \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

static bool same(const btc_oob_key_t &a, const btc_oob_key_t &b)
{
    return a.set == b.set && (!a.set || (std::memcmp(a.c, b.c, 16u) == 0 && std::memcmp(a.r, b.r, 16u) == 0));
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const std::vector<uint8_t> in(data, data + size); /* reads past the end are found */
    btc_oob_data_t d;
    if (!btc_oob_read(in.data(), in.size(), &d)) {
        return 0;
    }
    MUST(std::memchr(d.name, 0, sizeof(d.name)) != nullptr);
    btc_oob_t o = {};
    btc_oob_accept(&o, &d);
    MUST((o.peer != 0u) == (d.p192.set || (SOFTBR_WITH_SECURE_CONNECTIONS != 0 && d.p256.set)));

    std::vector<uint8_t> out(BTC_OOB_BLOCK_MAX);
    const size_t n = btc_oob_write(&d, out.data(), out.size());
    MUST(n >= 8u && n <= out.size());
    out.resize(n);
    btc_oob_data_t e;
    MUST(btc_oob_read(out.data(), out.size(), &e));
    MUST(std::memcmp(d.addr, e.addr, 6u) == 0 && d.cod == e.cod && std::strcmp(d.name, e.name) == 0);
    MUST(same(d.p192, e.p192) && same(d.p256, e.p256));
    return 0;
}
