/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The player of a source (see btc_player.h).
 */
#include "btc_player.h"

#include <mutex>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_timer.h"
#else
extern "C" int64_t esp_timer_get_time(void); /* the host tests' */
#endif

#if SOFTBR_WITH_TRACK_INFO

namespace {

struct Player {
    btc_player_t p;
    int64_t      at_us; /* when p.position_ms was right */
};

std::mutex s_mtx; /* held for moments only, and nothing else is taken under it */
Player    *s_player    = nullptr;
bool       s_streaming = false;

bool plays(const btc_player_t &p)
{
    return p.status == BTC_PLAYER_AUTO ? s_streaming : p.status == 1u;
}

/* Brings the position up to now. */
void run(Player *pl)
{
    btc_player_t &p   = pl->p;
    const int64_t now = esp_timer_get_time();
    const uint32_t ms = (uint32_t)((now - pl->at_us) / 1000);
    if (!plays(p) || p.position_ms == 0xFFFFFFFFu) {
        pl->at_us = now;
        return;
    }
    pl->at_us += (int64_t)ms * 1000;
    p.position_ms += ms;
    if (p.duration_ms != 0u && p.position_ms > p.duration_ms) {
        p.position_ms = p.duration_ms;
    }
}

/* Calls f with the player brought up to now. */
template <typename F> esp_err_t change(F f)
{
    std::lock_guard<std::mutex> l(s_mtx);
    if (!s_player) {
        s_player = static_cast<Player *>(calloc(1u, sizeof(Player)));
        if (!s_player) {
            return ESP_ERR_NO_MEM;
        }
        s_player->p.status      = BTC_PLAYER_AUTO;
        s_player->p.battery     = 0xFFu;
        s_player->p.position_ms = 0xFFFFFFFFu;
        s_player->at_us         = esp_timer_get_time();
    }
    run(s_player);
    f(s_player->p);
    return ESP_OK;
}

/* A text cut to fit at a character: the first byte left out must not be a continuation byte. */
template <size_t N> void put(char (&dst)[N], const char *src)
{
    size_t n = src ? strnlen(src, N) : 0u;
    if (n == N) {
        n = N - 1u;
        while (n > 0u && ((uint8_t)src[n] & 0xC0u) == 0x80u) {
            n--;
        }
    }
    if (n > 0u) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

} /* namespace */

extern "C" esp_err_t btc_player_track(const char *title, const char *artist, const char *album, const char *genre,
                                      uint32_t track, uint32_t tracks, uint32_t duration_ms, uint64_t uid)
{
    return change([=](btc_player_t &p) {
        put(p.title, title);
        put(p.artist, artist);
        put(p.album, album);
        put(p.genre, genre);
        p.track       = track;
        p.tracks      = tracks;
        p.duration_ms = duration_ms;
        p.uid         = uid;
        p.position_ms = 0u;
        p.has_track   = true;
        p.track_serial++;
    });
}

extern "C" esp_err_t btc_player_no_track(void)
{
    return change([](btc_player_t &p) {
        if (p.has_track) {
            p.title[0] = p.artist[0] = p.album[0] = p.genre[0] = '\0';
            p.track = p.tracks = p.duration_ms = 0u;
            p.uid         = 0u;
            p.position_ms = 0xFFFFFFFFu;
            p.has_track   = false;
            p.track_serial++;
        }
    });
}

extern "C" void btc_player_track_again(void)
{
    std::lock_guard<std::mutex> l(s_mtx);
    if (s_player && s_player->p.has_track) {
        s_player->p.track_serial++;
    }
}

extern "C" esp_err_t btc_player_status(unsigned status, uint32_t position_ms)
{
    if (status > 4u && status != BTC_PLAYER_AUTO) {
        return ESP_ERR_INVALID_ARG;
    }
    return change([=](btc_player_t &p) {
        p.status = (uint8_t)status;
        if (position_ms != 0xFFFFFFFFu) {
            p.position_ms = position_ms;
            p.jump_serial++;
        }
    });
}

extern "C" esp_err_t btc_player_mode(unsigned mode, uint8_t value, uint8_t allowed)
{
    /* The values start at 1. */
    if (mode < 1u || mode > BTC_PLAYER_MODES || (allowed & 1u) != 0u ||
        (allowed != 0u && (value > 7u || !(allowed & (1u << value))))) {
        return ESP_ERR_INVALID_ARG;
    }
    return change([=](btc_player_t &p) {
        p.mode[mode - 1u]    = allowed != 0u ? value : (uint8_t)0u;
        p.allowed[mode - 1u] = allowed;
    });
}

extern "C" esp_err_t btc_player_battery(unsigned level)
{
    if (level > BTC_BATTERY_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    return change([=](btc_player_t &p) { p.battery = (uint8_t)level; });
}

extern "C" void btc_player_streaming(bool on)
{
    std::lock_guard<std::mutex> l(s_mtx);
    if (s_player) {
        run(s_player);
    }
    s_streaming = on;
}

extern "C" const btc_player_t *btc_player_take(void *)
{
    s_mtx.lock();
    if (!s_player) {
        return nullptr; /* still locked: player_give comes in any case */
    }
    run(s_player);
    return &s_player->p;
}

extern "C" void btc_player_give(void *)
{
    s_mtx.unlock();
}

#endif /* SOFTBR_WITH_TRACK_INFO */
