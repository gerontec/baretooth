/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for the extended inquiry response (btc_eir.h): one from the air is read, and what was read is built
 * and read again. Anyone in range can send one to a board that searches, before any pairing.
 *
 * Caller contract (btc_host.cpp): the bytes behind the first 15 of the event, 240 at most; the name goes on as text.
 */
#include "btc_eir.h"

#include <cstdlib>
#include <cstring>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size > BTC_EIR_MAX) {
        size = BTC_EIR_MAX;
    }
    uint8_t *p = static_cast<uint8_t *>(std::malloc(size > 0u ? size : 1u)); /* exact, for ASan */
    if (p == nullptr) {
        return 0;
    }
    if (size > 0u) {
        std::memcpy(p, data, size);
    }
    btc_eir_t r;
    btc_eir_parse(p, size, &r);
    std::free(p);
    if (std::memchr(r.name, 0, sizeof(r.name)) == nullptr || (r.name_full && r.name[0] == '\0')) {
        std::abort();
    }

    uint8_t        e[BTC_EIR_MAX];
    btc_eir_t      again;
    const uint16_t uuids[] = {0x110Bu, 0x111Eu};
    if (btc_eir_build(e, r.name, uuids, 2u) > sizeof(e)) {
        std::abort();
    }
    btc_eir_parse(e, sizeof(e), &again);
    if (std::strcmp(again.name, r.name) != 0 || again.services != (BTC_EIR_SVC_AUDIO_SINK | BTC_EIR_SVC_HEADSET)) {
        std::abort();
    }
    return 0;
}
