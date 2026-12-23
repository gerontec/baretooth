/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * HFP 1.8 and HSP 1.2 over RFCOMM (see hfp.h).
 */
#include "hfp.h"

#include <stdio.h>
#include <string.h>

/* The AG's indicators, in the order of its +CIND (1-based). */
enum { IND_SERVICE = 1, IND_CALL, IND_CALLSETUP, IND_CALLHELD, IND_SIGNAL, IND_ROAM, IND_BATTCHG };

static const char kCindTest[] = "+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),"
                                "(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))";

/* HF: the service level connection, one command after the other (HFP 1.8 4.2.1). */
enum { SLC_BRSF = 1, SLC_BAC, SLC_CIND_TEST, SLC_CIND_READ, SLC_CMER, SLC_CHLD, SLC_BIND, SLC_BIND_TEST, SLC_BIND_READ,
       SLC_DONE };

/* +CME ERROR codes (3GPP 27.007 9.2) */
#define CME_NOT_ALLOWED   3
#define CME_NOT_SUPPORTED 4
#define HF_IND_BATTERY    2 /* the Bluetooth SIG's number of the HF indicator */

static bool is_hsp(const hfp_t *h)
{
    return h->role == HFP_ROLE_HSP_AG || h->role == HFP_ROLE_HSP_HS;
}

/* Constant when only one side is built in (softbr_features.h), so that the other's code is dropped. */
bool hfp_is_ag(const hfp_t *h)
{
    return SOFTBR_WITH_HANDS_FREE == 0 ||
           (SOFTBR_WITH_GATEWAY != 0 && (h->role == HFP_ROLE_AG || h->role == HFP_ROLE_HSP_AG));
}

static char up(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* s starts with p, letters compared without case. */
static bool starts(const char *s, const char *p)
{
    while (*p) {
        if (up(*s) != up(*p)) {
            return false;
        }
        s++;
        p++;
    }
    return true;
}

static int num(const char *s)
{
    int v = 0;
    bool any = false;
    while (*s == ' ') {
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        if (v > 100000) {
            return -1;
        }
        s++;
        any = true;
    }
    return any ? v : -1;
}

/* The n-th (0-based) comma-separated number of s, -1 when there is none. */
static int nth_num(const char *s, int n)
{
    while (n > 0 && *s) {
        if (*s == ',') {
            n--;
        }
        s++;
    }
    return n == 0 ? num(s) : -1;
}

static void put(hfp_t *h, const char *s)
{
    if (h->ops.send && h->up) {
        h->ops.send(h->ops.ctx, (const uint8_t *)s, strlen(s));
    }
}

static void event(hfp_t *h, hfp_event_t ev, int value, const char *text)
{
    if (h->ops.event) {
        h->ops.event(h->ops.ctx, ev, value, text ? text : "");
    }
}

static void audio(hfp_t *h, bool on, uint8_t codec)
{
    if (h->ops.audio) {
        h->ops.audio(h->ops.ctx, on, codec);
    }
}

/* ==== AG ==== */

static void ag_result(hfp_t *h, const char *s)
{
    put(h, "\r\n");
    put(h, s);
    put(h, "\r\n");
}

static void ag_ok(hfp_t *h)
{
    ag_result(h, "OK");
}

static void ag_error(hfp_t *h, int code)
{
    h->errors_sent++;
    if (h->cmee) {
        char b[24];
        snprintf(b, sizeof(b), "+CME ERROR: %d", code);
        ag_result(h, b);
    } else {
        ag_result(h, "ERROR");
    }
}

static uint8_t other_call(const hfp_t *h)
{
#if SOFTBR_WITH_CALL_OPTIONS
    return h->other;
#else
    (void)h;
    return HFP_OTHER_NONE;
#endif
}

static int ind_call(const hfp_t *h)
{
    const uint8_t o = other_call(h);
    return h->call == HFP_CALL_ACTIVE || o == HFP_OTHER_HELD || o == HFP_OTHER_JOINED ? 1 : 0;
}

static int ind_setup(const hfp_t *h)
{
    const uint8_t c = h->call;
    return c == HFP_CALL_INCOMING ? 1 : c == HFP_CALL_DIALING ? 2 : c == HFP_CALL_ALERTING ? 3 :
           other_call(h) == HFP_OTHER_WAITING ? 1 : 0;
}

static int ind_held(const hfp_t *h)
{
    return other_call(h) != HFP_OTHER_HELD ? 0 : h->call == HFP_CALL_ACTIVE ? 1 : 2;
}

static void ag_ciev(hfp_t *h, int ind, int value)
{
    if (!h->cmer || !h->slc || is_hsp(h)) {
        return;
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->ind_off & (1u << ind)) {
        return; /* AT+BIA */
    }
#endif
    char b[24];
    snprintf(b, sizeof(b), "+CIEV: %d,%d", ind, value);
    ag_result(h, b);
}

#if SOFTBR_WITH_CALL_OPTIONS
static void exchange_numbers(hfp_t *h)
{
    char n[HFP_NUMBER_MAX];
    memcpy(n, h->number, sizeof(n));
    memcpy(h->number, h->other_number, sizeof(n));
    memcpy(h->other_number, n, sizeof(n));
}

static void tell_other(hfp_t *h)
{
    event(h, HFP_EV_OTHER, h->other, h->other != HFP_OTHER_NONE && h->other_number[0] ? h->other_number : NULL);
}
#endif

/* The new states of both calls. A set-up's start goes before the change of the held call, its end after it, so that no
 * HF takes the moment between two indicators for a call that ended. swap: told even though the indicator stays as it is
 * (HFP 1.8 4.22.1). */
static void ag_set_calls(hfp_t *h, uint8_t c, uint8_t other, bool swap)
{
    const uint8_t old = h->call, old_other = other_call(h);
    const int call = ind_call(h), setup = ind_setup(h), held = ind_held(h);
    h->call = c;
#if SOFTBR_WITH_CALL_OPTIONS
    h->other = other;
#endif
    if (call != ind_call(h)) {
        ag_ciev(h, IND_CALL, ind_call(h));
    }
    const int now = ind_setup(h);
    if (setup != now && now != 0) {
        ag_ciev(h, IND_CALLSETUP, now);
    }
    if (held != ind_held(h) || swap) {
        ag_ciev(h, IND_CALLHELD, ind_held(h));
    }
    if (setup != now && now == 0) {
        ag_ciev(h, IND_CALLSETUP, 0);
    }
    if (old != c) {
        h->ring_ticks = 0u;
        event(h, HFP_EV_CALL, c, NULL);
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (old_other != other || swap) {
        tell_other(h);
    }
#else
    (void)old_other;
    (void)other;
#endif
}

static void ag_set_call(hfp_t *h, uint8_t c)
{
    if (h->call != c) {
        ag_set_calls(h, c, other_call(h), false);
    }
}

#if SOFTBR_WITH_CALL_OPTIONS
/* The two calls change places. */
static void ag_exchange(hfp_t *h)
{
    exchange_numbers(h);
    const bool in = h->in;
    h->in       = h->other_in;
    h->other_in = in;
    h->idx2     = !h->idx2;
}
#endif

static void ag_number(char *out, size_t cap, const char *what, const char *number)
{
    snprintf(out, cap, "%s\"%s\",%d", what, number, number[0] == '+' ? 145 : 129);
}

static void ag_ring(hfp_t *h)
{
    ag_result(h, "RING");
    if (h->clip && !is_hsp(h) && h->number[0]) {
        char b[24 + HFP_NUMBER_MAX];
        ag_number(b, sizeof(b), "+CLIP: ", h->number);
        ag_result(h, b);
    }
    h->ring_ticks = HFP_RING_TICKS;
}

static bool codec_neg(const hfp_t *h)
{
    return h->role == HFP_ROLE_AG && (h->local_features & HFP_AGF_CODEC_NEG) && h->peer_brsf &&
           (h->peer_features & HFP_HFF_CODEC_NEG);
}

/* AG: the audio connection, after codec negotiation when both sides have it. */
static bool ag_audio(hfp_t *h)
{
    if (!h->slc) {
        return false;
    }
    if (!codec_neg(h)) {
        h->codec = HFP_CODEC_CVSD;
        audio(h, true, HFP_CODEC_CVSD);
        return true;
    }
    const uint8_t both = (uint8_t)(h->peer_codecs & h->local_codecs & ~h->codecs_failed);
    const uint8_t pick = (both & (1u << HFP_CODEC_MSBC)) ? HFP_CODEC_MSBC : HFP_CODEC_CVSD;
    char b[16];
    snprintf(b, sizeof(b), "+BCS: %u", (unsigned)pick);
    h->codec_wait = pick;
    h->want_audio = true;
    h->wait_ticks = HFP_CMD_TICKS;
    ag_result(h, b);
    return true;
}

static void ag_slc_up(hfp_t *h)
{
    if (h->slc) {
        return;
    }
    h->slc = true;
#if SOFTBR_WITH_CALL_OPTIONS
    h->slc_ticks = 0u;
#endif
    event(h, HFP_EV_CONNECTED, 0, NULL);
}

static void ag_answered(hfp_t *h)
{
    ag_set_call(h, HFP_CALL_ACTIVE);
    if (!h->audio_on) {
        (void)ag_audio(h);
    }
}

/* The call ends: with one that waits, that one rings now; a held one stays held. */
static void ag_hangup(hfp_t *h)
{
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->other == HFP_OTHER_WAITING) {
        ag_exchange(h);
        h->other_number[0] = '\0';
        ag_set_calls(h, HFP_CALL_INCOMING, HFP_OTHER_NONE, false);
        ag_ring(h);
        return;
    }
    ag_set_calls(h, HFP_CALL_IDLE, h->other == HFP_OTHER_HELD ? HFP_OTHER_HELD : HFP_OTHER_NONE, false);
    if (h->other == HFP_OTHER_HELD) {
        return;
    }
#else
    ag_set_call(h, HFP_CALL_IDLE);
#endif
    if (h->audio_on) {
        audio(h, false, h->codec);
    }
}

#if SOFTBR_WITH_CALL_OPTIONS
static bool ag_chld_ok(const hfp_t *h, int what)
{
    const bool other = h->other == HFP_OTHER_WAITING || h->other == HFP_OTHER_HELD;
    if (h->call == HFP_CALL_INCOMING) {
        return what == HFP_CHLD_END_OTHER || what == HFP_CHLD_END_CURRENT || what == HFP_CHLD_SWAP;
    }
    switch (what) {
    case HFP_CHLD_END_OTHER:
        return other;
    case HFP_CHLD_END_CURRENT:
        return other || h->call != HFP_CALL_IDLE;
    case HFP_CHLD_SWAP:
        return (h->call == HFP_CALL_ACTIVE && h->other != HFP_OTHER_JOINED) ||
               (h->call == HFP_CALL_IDLE && h->other == HFP_OTHER_HELD);
    case HFP_CHLD_JOIN:
        return h->call == HFP_CALL_ACTIVE && h->other == HFP_OTHER_HELD;
    default:
        return false;
    }
}

/* AT+CHLD, or the same by the caller (HFP 1.8 4.22), when ag_chld_ok says so. */
static void ag_chld(hfp_t *h, int what)
{
    if (h->call == HFP_CALL_INCOMING) {
        /* the call that rings, next to a held one or alone */
        if (what == HFP_CHLD_END_OTHER) {
            ag_hangup(h);
        } else {
            ag_answered(h);
        }
        return;
    }
    switch (what) {
    case HFP_CHLD_END_OTHER:
        ag_set_calls(h, h->call, HFP_OTHER_NONE, false);
        h->other_number[0] = '\0';
        if (h->call == HFP_CALL_IDLE && h->audio_on) {
            audio(h, false, h->codec);
        }
        return;
    case HFP_CHLD_END_CURRENT:
        if (h->other != HFP_OTHER_WAITING && h->other != HFP_OTHER_HELD) {
            ag_hangup(h);
            return;
        }
        ag_exchange(h);
        h->other_number[0] = '\0';
        break;
    case HFP_CHLD_SWAP:
        if (h->call == HFP_CALL_ACTIVE && h->other != HFP_OTHER_NONE) {
            const bool same = h->other == HFP_OTHER_HELD;
            ag_exchange(h);
            ag_set_calls(h, HFP_CALL_ACTIVE, HFP_OTHER_HELD, same);
            return;
        }
        if (h->call == HFP_CALL_ACTIVE) {
            ag_exchange(h);
            h->number[0] = '\0';
            ag_set_calls(h, HFP_CALL_IDLE, HFP_OTHER_HELD, false);
            return;
        }
        ag_exchange(h);
        h->other_number[0] = '\0';
        break;
    case HFP_CHLD_JOIN:
        ag_set_calls(h, HFP_CALL_ACTIVE, HFP_OTHER_JOINED, false);
        return;
    default:
        return;
    }
    /* the other call is the one now */
    ag_set_calls(h, HFP_CALL_ACTIVE, HFP_OTHER_NONE, false);
    if (!h->audio_on) {
        (void)ag_audio(h);
    }
}

static void ag_vr(hfp_t *h, bool on)
{
    h->vr = on;
    if (on && !h->audio_on) {
        (void)ag_audio(h);
    } else if (!on && h->audio_on && ind_call(h) == 0 && ind_setup(h) == 0) {
        audio(h, false, h->codec);
    }
}

/* The commands of SOFTBR_WITH_CALL_OPTIONS; false: not one of them. */
static bool ag_option(hfp_t *h, const char *c)
{
    char b[24];
    if (starts(c, "+CHLD=?")) {
        ag_result(h, "+CHLD: (0,1,2,3)");
        ag_ok(h);
        if (h->cmer) {
            ag_slc_up(h);
        }
    } else if (starts(c, "+CHLD=")) {
        const int n = num(c + 6);
        const char *after = c + 7;
        if (n < 0 || n > HFP_CHLD_JOIN || *after != '\0') {
            ag_error(h, CME_NOT_SUPPORTED); /* 1<n> and 2<n>, for one call of several, need enhanced call control */
        } else if (!ag_chld_ok(h, n)) {
            ag_error(h, CME_NOT_ALLOWED);
        } else {
            ag_ok(h);
            event(h, HFP_EV_CHLD, n, NULL);
            ag_chld(h, n);
        }
    } else if (starts(c, "+CCWA=")) {
        h->ccwa = num(c + 6) == 1;
        ag_ok(h);
    } else if (starts(c, "+VTS=")) {
        const char t = up(c[5]);
        if (h->call != HFP_CALL_ACTIVE || c[6] != '\0' ||
            !((t >= '0' && t <= '9') || t == '*' || t == '#' || (t >= 'A' && t <= 'D'))) {
            ag_error(h, CME_NOT_ALLOWED);
        } else {
            ag_ok(h);
            event(h, HFP_EV_DTMF, t, NULL);
        }
    } else if (starts(c, "+BVRA=")) {
        const int on = num(c + 6);
        if (!(h->local_features & HFP_AGF_VR) || on < 0 || on > 1) {
            ag_error(h, CME_NOT_SUPPORTED);
        } else if (on == 1 && (!h->slc || ind_call(h) != 0 || ind_setup(h) != 0)) {
            ag_error(h, CME_NOT_ALLOWED);
        } else {
            ag_ok(h);
            if (h->vr != (on == 1)) {
                event(h, HFP_EV_VR, on, NULL);
                ag_vr(h, on == 1);
            }
        }
    } else if (starts(c, "+BIND=?")) {
        snprintf(b, sizeof(b), "+BIND: (%d)", HF_IND_BATTERY);
        ag_result(h, b);
        ag_ok(h);
    } else if (starts(c, "+BIND?")) {
        snprintf(b, sizeof(b), "+BIND: %d,1", HF_IND_BATTERY);
        ag_result(h, b);
        ag_ok(h);
    } else if (starts(c, "+BIND=")) {
        ag_ok(h); /* what the HF has; it tells the values of those we take */
    } else if (starts(c, "+BIEV=")) {
        const int v = nth_num(c + 6, 1);
        if (num(c + 6) != HF_IND_BATTERY || v < 0 || v > 100) {
            ag_error(h, CME_NOT_SUPPORTED);
        } else {
            ag_ok(h);
            event(h, HFP_EV_BATTERY, v, NULL);
        }
    } else if (starts(c, "+BIA=")) {
        /* one value per indicator, an empty one leaves it; the call's three cannot be switched off (4.35) */
        const char *p = c + 5;
        for (int i = IND_SERVICE; i <= IND_BATTCHG; i++) {
            const int v = num(p);
            if (i != IND_CALL && i != IND_CALLSETUP && i != IND_CALLHELD && (v == 0 || v == 1)) {
                h->ind_off = (uint8_t)(v == 1 ? h->ind_off & ~(1u << i) : h->ind_off | (1u << i));
            }
            p = strchr(p, ',');
            if (!p) {
                break;
            }
            p++;
        }
        ag_ok(h);
    } else {
        return false;
    }
    return true;
}
#endif

static void ag_clcc(hfp_t *h, int idx, bool in, int state, bool joined, const char *number)
{
    char b[48 + HFP_NUMBER_MAX];
    const int n = snprintf(b, sizeof(b), "+CLCC: %d,%d,%d,0,%d", idx, in ? 1 : 0, state, joined ? 1 : 0);
    if (number[0]) {
        ag_number(&b[n], sizeof(b) - (size_t)n, ",", number);
    }
    ag_result(h, b);
}

/* An outgoing call, next to one that goes on hold for it if there is one. */
static void ag_dial(hfp_t *h, const char *number)
{
    uint8_t other = other_call(h);
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->call == HFP_CALL_ACTIVE) {
        ag_exchange(h);
        other = HFP_OTHER_HELD;
    }
    h->in = false;
#endif
    snprintf(h->number, sizeof(h->number), "%s", number);
    ag_set_calls(h, HFP_CALL_DIALING, other, false);
    if (!h->audio_on) {
        (void)ag_audio(h);
    }
}

static void ag_command(hfp_t *h, const char *s)
{
    if (!starts(s, "AT")) {
        if (s[0] != '\0') {
            h->unknown++;
            ag_error(h, CME_NOT_SUPPORTED);
        }
        return;
    }
    const char *c = s + 2;
    if (*c == '\0') {
        ag_ok(h);
    } else if (starts(c, "+CKPD=")) {
        /* HSP's button (HFP AGs take it too): answer a ringing call, else set the audio up or release it */
        ag_ok(h);
        event(h, HFP_EV_BUTTON, num(c + 6), NULL);
        if (h->call == HFP_CALL_INCOMING) {
            ag_answered(h);
        } else if (h->audio_on) {
            if (is_hsp(h)) {
                h->call = HFP_CALL_IDLE;
            }
            audio(h, false, h->codec);
        } else {
            if (is_hsp(h)) {
                h->call = HFP_CALL_ACTIVE;
            }
            event(h, HFP_EV_AUDIO_REQ, 0, NULL);
            (void)ag_audio(h);
        }
    } else if (starts(c, "+VGS=") || starts(c, "+VGM=")) {
        const int g = num(c + 5);
        if (g < 0 || g > 15) {
            ag_error(h, CME_NOT_ALLOWED);
            return;
        }
        ag_ok(h);
        const bool spk = up(c[3]) == 'S';
        if (spk) {
            h->spk_gain = (uint8_t)g;
        } else {
            h->mic_gain = (uint8_t)g;
        }
        event(h, spk ? HFP_EV_SPK_GAIN : HFP_EV_MIC_GAIN, g, NULL);
    } else if (is_hsp(h)) {
        h->unknown++;
        ag_error(h, CME_NOT_SUPPORTED); /* HSP has nothing else */
    } else if (starts(c, "+BRSF=")) {
        const int f = num(c + 6);
        h->peer_features = (uint16_t)(f < 0 ? 0 : f);
        h->peer_brsf     = true;
        char b[24];
        snprintf(b, sizeof(b), "+BRSF: %u", (unsigned)h->local_features);
        ag_result(h, b);
        ag_ok(h);
    } else if (starts(c, "+BAC=")) {
        uint8_t m = 0u;
        for (int i = 0; i < 8; i++) {
            const int id = nth_num(c + 5, i);
            if (id < 0) {
                break;
            }
            if (id < 8) {
                m = (uint8_t)(m | (1u << id));
            }
        }
        if ((m & (1u << HFP_CODEC_CVSD)) == 0u) {
            ag_error(h, CME_NOT_ALLOWED); /* CVSD is mandatory */
            return;
        }
        h->peer_codecs = m;
        ag_ok(h);
        if (h->codec_wait != 0u && (m & (1u << h->codec_wait)) == 0u) {
            (void)ag_audio(h); /* the codec offered is gone: again with what is left */
        }
    } else if (starts(c, "+CIND=?")) {
        ag_result(h, kCindTest);
        ag_ok(h);
    } else if (starts(c, "+CIND?")) {
        char b[40];
#if SOFTBR_WITH_CALL_OPTIONS
        const uint8_t *const i = h->inds;
        snprintf(b, sizeof(b), "+CIND: %u,%d,%d,%d,%u,%u,%u", i[HFP_IND_SERVICE], ind_call(h), ind_setup(h), ind_held(h),
                 i[HFP_IND_SIGNAL], i[HFP_IND_ROAM], i[HFP_IND_BATTERY]);
#else
        snprintf(b, sizeof(b), "+CIND: 1,%d,%d,0,5,0,5", ind_call(h), ind_setup(h));
#endif
        ag_result(h, b);
        ag_ok(h);
    } else if (starts(c, "+CMER=")) {
        h->cmer = nth_num(c + 6, 3) == 1;
        ag_ok(h);
        if (h->cmer && !((h->local_features & HFP_AGF_3WAY) && (h->peer_features & HFP_HFF_3WAY))) {
            ag_slc_up(h); /* without three-way calling the connection is up here */
        }
#if SOFTBR_WITH_CALL_OPTIONS
        if (h->cmer && !h->slc) {
            h->slc_ticks = HFP_CHLD_TICKS; /* with it, after AT+CHLD=?, or without if the HF never asks */
        }
#endif
    } else if (starts(c, "+CMEE=")) {
        h->cmee = num(c + 6) == 1;
        ag_ok(h);
    } else if (starts(c, "+CLIP=")) {
        h->clip = num(c + 6) == 1;
        ag_ok(h);
#if SOFTBR_WITH_CALL_OPTIONS
    } else if (ag_option(h, c)) {
        return;
#endif
    } else if (starts(c, "+CCWA=") || starts(c, "+BIA=") || starts(c, "+COPS=") || starts(c, "+CNUM") ||
               starts(c, "+BTRH?")) {
        ag_ok(h);
    } else if (starts(c, "+COPS?")) {
        ag_result(h, "+COPS: 0,0,\"Soft-BR\"");
        ag_ok(h);
    } else if (starts(c, "+CLCC")) {
        static const uint8_t st[] = { 0, 4, 2, 3, 0 }; /* +CLCC status per hfp_call_t */
        const int state = st[h->call < 5u ? h->call : 0u];
#if SOFTBR_WITH_CALL_OPTIONS
        for (int i = 1; i <= 2; i++) {
            const bool joined = h->other == HFP_OTHER_JOINED;
            if (h->call != HFP_CALL_IDLE && i == (h->idx2 ? 2 : 1)) {
                ag_clcc(h, i, h->in, state, joined, h->number);
            } else if (h->other != HFP_OTHER_NONE && i == (h->idx2 ? 1 : 2)) {
                ag_clcc(h, i, h->other_in, joined ? 0 : h->other == HFP_OTHER_HELD ? 1 : 5, joined, h->other_number);
            }
        }
#else
        if (h->call != HFP_CALL_IDLE) {
            ag_clcc(h, 1, h->call == HFP_CALL_INCOMING, state, false, h->number);
        }
#endif
        ag_ok(h);
    } else if (up(c[0]) == 'A' && c[1] == '\0') {
        if (h->call != HFP_CALL_INCOMING) {
            ag_error(h, CME_NOT_ALLOWED);
            return;
        }
        ag_ok(h);
        event(h, HFP_EV_ANSWER, 0, NULL);
        ag_answered(h);
    } else if (starts(c, "+CHUP")) {
        ag_ok(h);
        if (h->call != HFP_CALL_IDLE) {
            event(h, HFP_EV_HANGUP, 0, NULL);
            ag_hangup(h);
        }
    } else if (up(c[0]) == 'D' || starts(c, "+BLDN")) {
        /* a second call puts the active one on hold (4.24) */
        const bool second = SOFTBR_WITH_CALL_OPTIONS != 0 && h->call == HFP_CALL_ACTIVE &&
                            other_call(h) == HFP_OTHER_NONE;
        if ((h->call != HFP_CALL_IDLE && !second) || !h->slc) {
            ag_error(h, CME_NOT_ALLOWED);
            return;
        }
        char n[HFP_NUMBER_MAX] = "";
        if (up(c[0]) == 'D') {
            size_t i = 0;
            for (const char *p = c + 1; *p && *p != ';' && i + 1u < sizeof(n); p++) {
                n[i++] = *p;
            }
            n[i] = '\0';
        }
        ag_ok(h);
        event(h, HFP_EV_DIAL, 0, n);
        ag_dial(h, n);
    } else if (starts(c, "+BCC")) {
        if (!codec_neg(h) || !h->slc) {
            ag_error(h, CME_NOT_ALLOWED);
            return;
        }
        ag_ok(h);
        event(h, HFP_EV_AUDIO_REQ, 0, NULL);
        (void)ag_audio(h);
    } else if (starts(c, "+BCS=")) {
        const int id = num(c + 5);
        if (h->codec_wait == 0u || id != (int)h->codec_wait) {
            ag_error(h, CME_NOT_ALLOWED);
            if (h->codec_wait != 0u) {
                (void)ag_audio(h);
            }
            return;
        }
        ag_ok(h);
        h->codec      = (uint8_t)id;
        h->codec_wait = 0u;
        h->wait_ticks = 0u;
        event(h, HFP_EV_CODEC, id, NULL);
        if (h->want_audio) {
            h->want_audio = false;
            audio(h, true, h->codec);
        }
    } else {
        /* AT+NREC (no echo cancelling here), vendor commands, anything else */
        h->unknown++;
        ag_error(h, CME_NOT_SUPPORTED);
    }
}

/* ==== HF ==== */

static bool hf_queue(hfp_t *h, const char *cmd, bool user, bool first)
{
    if (h->q_n >= HFP_QUEUE) {
        return false;
    }
    uint8_t i;
    if (first) {
        h->q_head = (uint8_t)((h->q_head + HFP_QUEUE - 1u) % HFP_QUEUE);
        i = h->q_head;
    } else {
        i = (uint8_t)((h->q_head + h->q_n) % HFP_QUEUE);
    }
    snprintf(h->q[i], sizeof(h->q[i]), "%s", cmd);
    h->q_user[i] = user;
    h->q_n++;
    return true;
}

static void hf_next(hfp_t *h)
{
    if (h->waiting || h->q_n == 0u || !h->up) {
        return;
    }
    put(h, h->q[h->q_head]);
    put(h, "\r");
    h->waiting    = true;
    h->wait_ticks = HFP_CMD_TICKS;
}

/* Both sides have it: the AG's feature bit and ours. */
static bool hf_both(const hfp_t *h, unsigned agf, unsigned hff)
{
    return SOFTBR_WITH_CALL_OPTIONS != 0 && (h->peer_features & agf) != 0u && (h->local_features & hff) != 0u;
}

#if SOFTBR_WITH_CALL_OPTIONS
static bool hf_tell_battery(hfp_t *h)
{
    if (!h->batt_on || h->batt > 100u) {
        return false;
    }
    char b[24];
    snprintf(b, sizeof(b), "AT+BIEV=%d,%u", HF_IND_BATTERY, (unsigned)h->batt);
    return hf_queue(h, b, false, false);
}
#endif

static void hf_slc_step(hfp_t *h)
{
    char b[24];
    switch (h->slc_step) {
    case SLC_BRSF:
        snprintf(b, sizeof(b), "AT+BRSF=%u", (unsigned)h->local_features);
        hf_queue(h, b, false, false);
        break;
    case SLC_BAC:
        if ((h->peer_features & HFP_AGF_CODEC_NEG) && (h->local_features & HFP_HFF_CODEC_NEG)) {
            hf_queue(h, (h->local_codecs & (1u << HFP_CODEC_MSBC)) ? "AT+BAC=1,2" : "AT+BAC=1", false, false);
            break;
        }
        h->slc_step++;
        /* fall through */
    case SLC_CIND_TEST:
        hf_queue(h, "AT+CIND=?", false, false);
        break;
    case SLC_CIND_READ:
        hf_queue(h, "AT+CIND?", false, false);
        break;
    case SLC_CMER:
        hf_queue(h, "AT+CMER=3,0,0,1", false, false);
        break;
    case SLC_BIND_TEST:
        hf_queue(h, "AT+BIND=?", false, false);
        break;
    case SLC_BIND_READ:
        hf_queue(h, "AT+BIND?", false, false);
        break;
    case SLC_CHLD:
        if (hf_both(h, HFP_AGF_3WAY, HFP_HFF_3WAY)) {
            hf_queue(h, "AT+CHLD=?", false, false);
            break;
        }
        h->slc_step++;
        /* fall through */
    case SLC_BIND:
        if (hf_both(h, HFP_AGF_HF_IND, HFP_HFF_HF_IND)) {
            snprintf(b, sizeof(b), "AT+BIND=%d", HF_IND_BATTERY);
            hf_queue(h, b, false, false);
            break;
        }
        h->slc_step = SLC_DONE;
        /* fall through */
    case SLC_DONE:
        h->slc = true;
        event(h, HFP_EV_CONNECTED, 0, NULL);
        if (h->peer_features & HFP_AGF_EXT_ERR) {
            hf_queue(h, "AT+CMEE=1", false, false);
        }
        hf_queue(h, "AT+CLIP=1", false, false);
        if (hf_both(h, HFP_AGF_3WAY, HFP_HFF_3WAY)) {
            hf_queue(h, "AT+CCWA=1", false, false);
        }
        snprintf(b, sizeof(b), "AT+VGS=%u", (unsigned)h->spk_gain);
        hf_queue(h, b, false, false);
        snprintf(b, sizeof(b), "AT+VGM=%u", (unsigned)h->mic_gain);
        hf_queue(h, b, false, false);
#if SOFTBR_WITH_CALL_OPTIONS
        (void)hf_tell_battery(h);
#endif
        break;
    default:
        break;
    }
}

#if SOFTBR_WITH_CALL_OPTIONS
/* Whose numbers they are when the calls change to c and o. The indicators do not say which call is left when one of two
 * goes: then our own request does, or the number is not known any more. */
static void hf_numbers(hfp_t *h, uint8_t c, uint8_t o)
{
    const bool was_active = h->call == HFP_CALL_ACTIVE;
    if (was_active && (c == HFP_CALL_DIALING || c == HFP_CALL_ALERTING) && h->other != HFP_OTHER_HELD) {
        exchange_numbers(h); /* the active one goes on hold for a call that is dialled */
        h->number[0] = '\0';
    } else if (o == HFP_OTHER_HELD && h->other != HFP_OTHER_HELD && was_active) {
        exchange_numbers(h); /* the waiting call was taken, or the only one put on hold */
    } else if (o == HFP_OTHER_NONE && h->other != HFP_OTHER_NONE) {
        if (c == HFP_CALL_ACTIVE && (h->call == HFP_CALL_IDLE || h->chld == HFP_CHLD_END_CURRENT)) {
            exchange_numbers(h); /* the other one is the current call now */
        } else if (h->other == HFP_OTHER_HELD && h->chld != HFP_CHLD_END_OTHER) {
            h->number[0] = '\0';
        }
        h->other_number[0] = '\0';
    }
    if (c == HFP_CALL_IDLE && o == HFP_OTHER_NONE) {
        h->number[0] = '\0';
    }
    if (o != h->other) {
        h->chld = 0xFFu;
    }
}
#endif

/* The calls' states from the AG's indicators, which come one at a time. settled: what looks like a passing state
 * counts. */
static void hf_calls(hfp_t *h, bool settled)
{
    uint8_t c = HFP_CALL_IDLE;
    if (h->i_setup >= 2u && (h->i_call == 0u || SOFTBR_WITH_CALL_OPTIONS != 0)) {
        c = h->i_setup == 2u ? HFP_CALL_DIALING : HFP_CALL_ALERTING; /* the active one is on hold */
    } else if (h->i_call != 0u && (h->i_held != 2u || SOFTBR_WITH_CALL_OPTIONS == 0)) {
        c = HFP_CALL_ACTIVE;
    } else if (h->i_setup == 1u) {
        c = HFP_CALL_INCOMING;
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->i_setup != 1u || h->i_call == 0u) {
        h->waiting_call = false;
    }
    const uint8_t o = h->i_held != 0u ? HFP_OTHER_HELD
                      : h->waiting_call && c == HFP_CALL_ACTIVE ? HFP_OTHER_WAITING : HFP_OTHER_NONE;
    if (!settled && c == HFP_CALL_IDLE && o == HFP_OTHER_HELD &&
        (h->call == HFP_CALL_DIALING || h->call == HFP_CALL_ALERTING ||
         (h->call == HFP_CALL_ACTIVE && h->other != HFP_OTHER_HELD))) {
        /* the second call was answered (callheld 1 comes next) or it failed (nothing does); the only call went on hold,
         * for one that is being dialled (callsetup 2 comes next) or just so */
        h->settle = 2u;
        return;
    }
    h->settle = 0u;
#else
    (void)settled;
#endif
#if SOFTBR_WITH_CALL_OPTIONS
    hf_numbers(h, c, o);
#endif
    if (c != h->call) {
        h->call = c;
        event(h, HFP_EV_CALL, c, NULL);
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (o != h->other) {
        h->other = o;
        tell_other(h);
    }
#endif
}

/* The first text in quotes of s */
static void quoted(const char *s, char *out, size_t cap)
{
    const char *q = strchr(s, '"');
    size_t n = 0u;
    if (q) {
        for (q++; *q && *q != '"' && n + 1u < cap; q++) {
            out[n++] = *q;
        }
    }
    out[n] = '\0';
}

#if SOFTBR_WITH_CALL_OPTIONS
/* The AG's other indicators: told when the position is one we know. */
static void hf_indicator(hfp_t *h, uint8_t pos, int value)
{
    const uint8_t at[HFP_INDS] = { [HFP_IND_SERVICE] = h->ind.service, [HFP_IND_SIGNAL] = h->ind.signal,
                                   [HFP_IND_ROAM] = h->ind.roam, [HFP_IND_BATTERY] = h->ind.battchg };
    for (int i = 0; i < HFP_INDS; i++) {
        if (at[i] == pos && value >= 0 && value <= 255) {
            event(h, HFP_EV_IND, (i << 8) | value, NULL);
        }
    }
}

/* The unsolicited results of SOFTBR_WITH_CALL_OPTIONS */
static void hf_option(hfp_t *h, const char *s)
{
    if (starts(s, "+CCWA:")) {
        quoted(s, h->other_number, sizeof(h->other_number));
        if (h->i_call != 0u) {
            h->waiting_call = true;
        }
        if (h->other == HFP_OTHER_WAITING) {
            tell_other(h); /* the indicator came first */
        }
    } else if (starts(s, "+BSIR:")) {
        h->in_band = num(s + 6) == 1;
    } else if (starts(s, "+BVRA:")) {
        const bool on = num(s + 6) == 1;
        if (on != h->vr) {
            h->vr = on;
            event(h, HFP_EV_VR, on ? 1 : 0, NULL);
        }
    } else if (starts(s, "+BIND:") && !strchr(s, '(') && num(s + 6) == HF_IND_BATTERY) {
        const bool was = h->batt_on;
        h->batt_on = nth_num(s + 6, 1) == 1;
        if (h->batt_on && !was && h->slc && hf_tell_battery(h)) {
            hf_next(h);
        }
    }
}
#endif

/* +CIND: ("service",(0,1)),("call",(0,1)),...: the position of each indicator we know by name. */
static void hf_cind_names(hfp_t *h, const char *s)
{
    memset(&h->ind, 0, sizeof(h->ind));
    uint8_t pos = 0u;
    for (const char *p = s; *p; p++) {
        if (*p != '"') {
            continue;
        }
        const char *e = strchr(p + 1, '"');
        if (!e) {
            break;
        }
        pos++;
        const size_t n = (size_t)(e - p - 1);
        struct { const char *name; uint8_t *at; } k[] = {
            { "call", &h->ind.call }, { "callsetup", &h->ind.callsetup }, { "call_setup", &h->ind.callsetup },
            { "callheld", &h->ind.callheld }, { "service", &h->ind.service }, { "signal", &h->ind.signal },
            { "roam", &h->ind.roam }, { "battchg", &h->ind.battchg },
        };
        for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            if (strlen(k[i].name) == n && strncmp(p + 1, k[i].name, n) == 0) {
                *k[i].at = pos;
            }
        }
        p = e;
    }
    h->ind_parsed = pos;
}

static void hf_done(hfp_t *h, bool ok)
{
    if (!h->waiting) {
        return;
    }
    const bool user = h->q_user[h->q_head];
    const char *cmd = h->q[h->q_head];
    if (ok && starts(cmd, "AT+BCS=")) {
        h->codec = (uint8_t)num(cmd + 7);
        event(h, HFP_EV_CODEC, h->codec, NULL);
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (ok && starts(cmd, "AT+BVRA=")) {
        const bool on = num(cmd + 8) == 1;
        if (on != h->vr) {
            h->vr = on;
            event(h, HFP_EV_VR, on ? 1 : 0, NULL);
        }
    }
#endif
    h->waiting    = false;
    h->wait_ticks = 0u;
    h->q_head     = (uint8_t)((h->q_head + 1u) % HFP_QUEUE);
    h->q_n--;
    if (user) {
        event(h, HFP_EV_RESULT, ok ? 0 : 1, NULL);
    }
    if (h->slc_step != 0u && h->slc_step < SLC_DONE && !user) {
        /* an ERROR does not stop the setup: an old AG may not know AT+BRSF or AT+BAC */
        h->slc_step++;
        hf_slc_step(h);
    }
    hf_next(h);
}

static uint8_t hf_value(int v)
{
    return v > 0 && v <= 3 ? (uint8_t)v : 0u;
}

static void hf_line(hfp_t *h, const char *s)
{
    if (strcmp(s, "OK") == 0) {
        hf_done(h, true);
    } else if (strcmp(s, "ERROR") == 0 || starts(s, "+CME ERROR")) {
#if SOFTBR_WITH_CALL_OPTIONS
        h->chld = 0xFFu; /* perhaps that */
#endif
        hf_done(h, false);
    } else if (strcmp(s, "RING") == 0) {
#if SOFTBR_WITH_CALL_OPTIONS
        event(h, HFP_EV_RING, h->in_band ? 1 : 0, NULL);
#else
        event(h, HFP_EV_RING, 0, NULL);
#endif
        if (h->call == HFP_CALL_IDLE && is_hsp(h)) {
            h->call = HFP_CALL_INCOMING;
        }
    } else if (starts(s, "+BRSF:")) {
        const int f = num(s + 6);
        h->peer_features = (uint16_t)(f < 0 ? 0 : f);
        h->peer_brsf     = true;
#if SOFTBR_WITH_CALL_OPTIONS
        h->in_band = (h->peer_features & HFP_AGF_INBAND_RING) != 0u;
#endif
    } else if (starts(s, "+CIND:")) {
        const char *v = s + 6;
        while (*v == ' ') {
            v++;
        }
        if (*v == '(') {
            hf_cind_names(h, v);
        } else {
            h->i_call  = h->ind.call && nth_num(v, h->ind.call - 1) == 1;
            h->i_setup = hf_value(h->ind.callsetup ? nth_num(v, h->ind.callsetup - 1) : 0);
            h->i_held  = hf_value(h->ind.callheld ? nth_num(v, h->ind.callheld - 1) : 0);
#if SOFTBR_WITH_CALL_OPTIONS
            h->waiting_call = true; /* a call that comes in next to an active one; hf_calls drops it otherwise */
            for (uint8_t i = 1u; i <= h->ind_parsed; i++) {
                hf_indicator(h, i, nth_num(v, i - 1));
            }
#endif
            hf_calls(h, true);
        }
    } else if (starts(s, "+CIEV:")) {
        const int i = num(s + 6), v = nth_num(s + 6, 1);
        if (i <= 0 || v < 0) {
            return;
        }
        if (i == h->ind.call) {
            h->i_call = v == 1;
        } else if (i == h->ind.callsetup) {
#if SOFTBR_WITH_CALL_OPTIONS
            if (v == 1 && h->i_setup != 1u && h->i_call != 0u) {
                h->waiting_call = true; /* while a call is active; not the moment between call 1 and callsetup 0 */
            }
#endif
            h->i_setup = hf_value(v);
        } else if (i == h->ind.callheld) {
#if SOFTBR_WITH_CALL_OPTIONS
            if (v == 1 && h->i_held == 1u && h->call == HFP_CALL_ACTIVE && h->other == HFP_OTHER_HELD) {
                exchange_numbers(h); /* told again: the calls were swapped (4.22.1) */
                tell_other(h);
            }
#endif
            h->i_held = hf_value(v);
        } else {
#if SOFTBR_WITH_CALL_OPTIONS
            hf_indicator(h, (uint8_t)(i > 255 ? 0 : i), v);
#endif
            return;
        }
        hf_calls(h, false);
    } else if (starts(s, "+CLIP:")) {
        quoted(s, h->number, sizeof(h->number));
        event(h, HFP_EV_CLIP, 0, h->number);
    } else if (starts(s, "+BCS:")) {
        const int id = num(s + 5);
        char b[16];
        if (id > 0 && id < 8 && (h->local_codecs & (1u << id))) {
            snprintf(b, sizeof(b), "AT+BCS=%d", id);
        } else {
            snprintf(b, sizeof(b), "%s", (h->local_codecs & (1u << HFP_CODEC_MSBC)) ? "AT+BAC=1,2" : "AT+BAC=1");
        }
        if (h->waiting) {
            hf_queue(h, b, false, false);
        } else {
            hf_queue(h, b, false, true);
            hf_next(h);
        }
    } else if ((starts(s, "+VGS") || starts(s, "+VGM")) && (s[4] == ':' || s[4] == '=')) {
        const int g = num(s + 5);
        if (g >= 0 && g <= 15) {
            const bool spk = up(s[3]) == 'S';
            if (spk) {
                h->spk_gain = (uint8_t)g;
            } else {
                h->mic_gain = (uint8_t)g;
            }
            event(h, spk ? HFP_EV_SPK_GAIN : HFP_EV_MIC_GAIN, g, NULL);
        }
    } else {
        /* anything else (+CLCC, +COPS, +CHLD, ...) is not needed here */
#if SOFTBR_WITH_CALL_OPTIONS
        hf_option(h, s);
#endif
    }
}

/* ==== Common ==== */

void hfp_init(hfp_t *h, hfp_role_t role, const hfp_ops_t *ops)
{
    memset(h, 0, sizeof(*h));
    h->role = (uint8_t)role;
    if (ops) {
        h->ops = *ops;
    }
    h->local_features = (role == HFP_ROLE_AG) ? HFP_AG_FEATURES : (role == HFP_ROLE_HF) ? HFP_HF_FEATURES : 0u;
    h->local_codecs   = (uint8_t)((1u << HFP_CODEC_CVSD) | (1u << HFP_CODEC_MSBC));
    h->peer_codecs    = (uint8_t)(1u << HFP_CODEC_CVSD);
    h->spk_gain       = 12u;
    h->mic_gain       = 12u;
#if SOFTBR_WITH_CALL_OPTIONS
    h->inds[HFP_IND_SERVICE] = 1u;
    h->inds[HFP_IND_SIGNAL]  = 5u;
    h->inds[HFP_IND_BATTERY] = 5u;
    h->batt = 0xFFu;
    h->chld = 0xFFu;
#endif
}

void hfp_set_codecs(hfp_t *h, uint8_t mask)
{
    h->local_codecs = (uint8_t)(mask | (1u << HFP_CODEC_CVSD));
}

void hfp_connected(hfp_t *h)
{
    const hfp_ops_t ops = h->ops;
    const uint8_t role = h->role, codecs = h->local_codecs, spk = h->spk_gain, mic = h->mic_gain;
    const uint16_t feat = h->local_features;
#if SOFTBR_WITH_CALL_OPTIONS
    uint8_t inds[HFP_INDS];
    memcpy(inds, h->inds, sizeof(inds));
    const uint8_t batt = h->batt;
    const bool in_band = hfp_is_ag(h) && h->in_band;
#endif
    hfp_init(h, (hfp_role_t)role, &ops);
#if SOFTBR_WITH_CALL_OPTIONS
    memcpy(h->inds, inds, sizeof(inds));
    h->batt    = batt;
    h->in_band = in_band;
#endif
    h->local_codecs   = codecs;
    h->local_features = feat;
    h->spk_gain       = spk;
    h->mic_gain       = mic;
    h->up = true;
    if (is_hsp(h)) {
        h->slc = true;
        event(h, HFP_EV_CONNECTED, 0, NULL);
    } else if (!hfp_is_ag(h) && h->role == HFP_ROLE_HF) {
        h->slc_step = SLC_BRSF;
        hf_slc_step(h);
        hf_next(h);
    }
}

void hfp_disconnected(hfp_t *h)
{
    const bool had = h->up;
    h->up       = false;
    h->slc      = false;
    h->waiting  = false;
    h->q_n      = 0u;
    h->slc_step = 0u;
    if (had && h->call != HFP_CALL_IDLE) {
        h->call = HFP_CALL_IDLE;
        event(h, HFP_EV_CALL, HFP_CALL_IDLE, NULL);
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (had && h->other != HFP_OTHER_NONE) {
        h->other = HFP_OTHER_NONE;
        event(h, HFP_EV_OTHER, HFP_OTHER_NONE, NULL);
    }
    if (had && h->vr) {
        h->vr = false;
        event(h, HFP_EV_VR, 0, NULL);
    }
#endif
}

void hfp_input(hfp_t *h, const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        const char c = (char)p[i];
        if (c == '\r' || c == '\n') {
            if (h->line_over) {
                if (hfp_is_ag(h)) {
                    ag_error(h, CME_NOT_SUPPORTED);
                }
            } else if (h->line_len > 0u) {
                h->line[h->line_len] = '\0';
                if (hfp_is_ag(h)) {
                    ag_command(h, h->line);
                } else {
                    hf_line(h, h->line);
                }
            }
            h->line_len  = 0u;
            h->line_over = false;
            continue;
        }
        if (h->line_len == 0u && c == ' ') {
            continue;
        }
        if (h->line_len + 1u >= HFP_LINE_MAX) {
            h->line_over = true;
            continue;
        }
        h->line[h->line_len++] = c;
    }
}

void hfp_tick(hfp_t *h)
{
    if (!h->up) {
        return;
    }
    if (hfp_is_ag(h)) {
        if (h->call == HFP_CALL_INCOMING && h->ring_ticks != 0u && --h->ring_ticks == 0u) {
            ag_ring(h);
        }
#if SOFTBR_WITH_CALL_OPTIONS
        if (h->slc_ticks != 0u && --h->slc_ticks == 0u) {
            ag_slc_up(h);
        }
#endif
        if (h->codec_wait != 0u && h->wait_ticks != 0u && --h->wait_ticks == 0u) {
            /* the HF did not answer +BCS: CVSD, which needs no negotiation */
            h->timeouts++;
            h->codec_wait = 0u;
            h->codec      = HFP_CODEC_CVSD;
            if (h->want_audio) {
                h->want_audio = false;
                audio(h, true, HFP_CODEC_CVSD);
            }
        }
        return;
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->settle != 0u && --h->settle == 0u) {
        hf_calls(h, true);
    }
#endif
    if (h->waiting && h->wait_ticks != 0u && --h->wait_ticks == 0u) {
        h->timeouts++;
        hf_done(h, false); /* no answer: given up, the next one goes */
    }
}

void hfp_audio_state(hfp_t *h, bool on)
{
    h->audio_on = on;
    if (!on && h->role == HFP_ROLE_HSP_AG && h->call == HFP_CALL_ACTIVE) {
        h->call = HFP_CALL_IDLE;
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (!on && h->vr) {
        /* without audio there is nothing to recognize (4.25) */
        h->vr = false;
        if (hfp_is_ag(h)) {
            ag_result(h, "+BVRA: 0");
        }
        event(h, HFP_EV_VR, 0, NULL);
    }
#endif
}

bool hfp_audio_connect(hfp_t *h)
{
    if (!h->up) {
        return false;
    }
    if (h->audio_on) {
        return true;
    }
    switch (h->role) {
    case HFP_ROLE_AG:
        return hfp_is_ag(h) && ag_audio(h);
    case HFP_ROLE_HSP_AG:
        h->codec = HFP_CODEC_CVSD;
        h->call  = HFP_CALL_ACTIVE;
        audio(h, true, HFP_CODEC_CVSD);
        return true;
    case HFP_ROLE_HF:
        if (hfp_is_ag(h) || !h->slc) {
            return false;
        }
        if ((h->peer_features & HFP_AGF_CODEC_NEG) && (h->local_features & HFP_HFF_CODEC_NEG)) {
            hf_queue(h, "AT+BCC", false, false);
            hf_next(h);
        } else {
            h->codec = HFP_CODEC_CVSD;
            audio(h, true, HFP_CODEC_CVSD); /* without codec negotiation the HF may set it up itself */
        }
        return true;
    case HFP_ROLE_HSP_HS:
        return hfp_hs_button(h);
    default:
        return false;
    }
}

bool hfp_ag_codec_failed(hfp_t *h, uint8_t codec)
{
    if (!hfp_is_ag(h) || h->role != HFP_ROLE_AG || !h->slc || !codec_neg(h) || codec == HFP_CODEC_CVSD || codec >= 8u) {
        return false;
    }
    h->codecs_failed = (uint8_t)(h->codecs_failed | (1u << codec));
    return ag_audio(h);
}

bool hfp_audio_disconnect(hfp_t *h)
{
    if (!h->up || !h->audio_on) {
        return false;
    }
    if (h->role == HFP_ROLE_HSP_HS) {
        return hfp_hs_button(h); /* the AG releases it */
    }
    audio(h, false, h->codec);
    return true;
}

static bool hf_gain(hfp_t *h, const char *what, uint8_t gain, bool spk)
{
    if (gain > 15u || !h->up) {
        return false;
    }
    char b[24];
    if (spk) {
        h->spk_gain = gain;
    } else {
        h->mic_gain = gain;
    }
    if (hfp_is_ag(h)) {
        if (h->role == HFP_ROLE_AG && !(h->peer_features & HFP_HFF_VOLUME)) {
            return false;
        }
        /* HSP 1.2 4.7: +VGS=<gain>; HFP: +VGS: <gain> */
        snprintf(b, sizeof(b), is_hsp(h) ? "+%s=%u" : "+%s: %u", what, (unsigned)gain);
        ag_result(h, b);
        return true;
    }
    snprintf(b, sizeof(b), "AT+%s=%u", what, (unsigned)gain);
    hf_queue(h, b, false, false);
    hf_next(h);
    return true;
}

bool hfp_set_speaker(hfp_t *h, uint8_t gain)
{
    return hf_gain(h, "VGS", gain, true);
}

bool hfp_set_mic(hfp_t *h, uint8_t gain)
{
    return hf_gain(h, "VGM", gain, false);
}

bool hfp_ag_incoming(hfp_t *h, const char *number)
{
    if (!hfp_is_ag(h) || !h->up || (h->role == HFP_ROLE_AG && !h->slc)) {
        return false;
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->role == HFP_ROLE_AG && h->call == HFP_CALL_ACTIVE && h->other == HFP_OTHER_NONE) {
        snprintf(h->other_number, sizeof(h->other_number), "%s", number ? number : "");
        h->other_in = true;
        if (h->ccwa) {
            char b[24 + HFP_NUMBER_MAX];
            ag_number(b, sizeof(b), "+CCWA: ", h->other_number);
            ag_result(h, b);
        }
        ag_set_calls(h, h->call, HFP_OTHER_WAITING, false);
        return true;
    }
#endif
    if (h->call != HFP_CALL_IDLE) {
        return false;
    }
    snprintf(h->number, sizeof(h->number), "%s", number ? number : "");
#if SOFTBR_WITH_CALL_OPTIONS
    h->in = true;
    if (h->other == HFP_OTHER_NONE) {
        h->idx2 = false;
    }
#endif
    ag_set_call(h, HFP_CALL_INCOMING);
#if SOFTBR_WITH_CALL_OPTIONS
    if (h->in_band && !is_hsp(h) && !h->audio_on) {
        (void)ag_audio(h); /* the ring tone comes over it (4.13.1) */
    }
#endif
    ag_ring(h);
    return true;
}

bool hfp_ag_outgoing(hfp_t *h)
{
    const bool second = SOFTBR_WITH_CALL_OPTIONS != 0 && h->call == HFP_CALL_ACTIVE && other_call(h) == HFP_OTHER_NONE;
    if (!hfp_is_ag(h) || h->role != HFP_ROLE_AG || !h->slc || (h->call != HFP_CALL_IDLE && !second)) {
        return false;
    }
    ag_dial(h, "");
    return true;
}

bool hfp_ag_alerting(hfp_t *h)
{
    if (!hfp_is_ag(h) || h->role != HFP_ROLE_AG || h->call != HFP_CALL_DIALING) {
        return false;
    }
    ag_set_call(h, HFP_CALL_ALERTING);
    return true;
}

bool hfp_ag_answered(hfp_t *h)
{
#if SOFTBR_WITH_CALL_OPTIONS
    if (hfp_is_ag(h) && h->up && h->call == HFP_CALL_ACTIVE && h->other == HFP_OTHER_WAITING) {
        ag_chld(h, HFP_CHLD_SWAP);
        return true;
    }
#endif
    if (!hfp_is_ag(h) || !h->up || h->call == HFP_CALL_IDLE || h->call == HFP_CALL_ACTIVE) {
        return false;
    }
    ag_answered(h);
    return true;
}

bool hfp_ag_ended(hfp_t *h)
{
    if (!hfp_is_ag(h) || !h->up || h->call == HFP_CALL_IDLE) {
        return false;
    }
    ag_hangup(h);
    return true;
}

static bool hf_cmd(hfp_t *h, const char *cmd)
{
    if (hfp_is_ag(h) || h->role != HFP_ROLE_HF || !h->slc) {
        return false;
    }
    const bool ok = hf_queue(h, cmd, false, false);
    hf_next(h);
    return ok;
}

static bool hf_chld(hfp_t *h, hfp_chld_t what)
{
    char b[16];
    snprintf(b, sizeof(b), "AT+CHLD=%u", (unsigned)what);
    if (!hf_cmd(h, b)) {
        return false;
    }
#if SOFTBR_WITH_CALL_OPTIONS
    h->chld = (uint8_t)what;
#endif
    return true;
}

bool hfp_hf_room(const hfp_t *h)
{
    return h->q_n < HFP_QUEUE;
}

bool hfp_hf_answer(hfp_t *h)
{
    if (h->role == HFP_ROLE_HSP_HS) {
        return hfp_hs_button(h);
    }
    if (other_call(h) == HFP_OTHER_WAITING) {
        return hf_chld(h, HFP_CHLD_SWAP); /* the active one on hold */
    }
    return hf_cmd(h, "ATA");
}

bool hfp_hf_hangup(hfp_t *h)
{
    if (h->role == HFP_ROLE_HSP_HS) {
        return hfp_hs_button(h);
    }
    if (h->call == HFP_CALL_IDLE && other_call(h) == HFP_OTHER_HELD) {
        return hf_chld(h, HFP_CHLD_END_OTHER); /* AT+CHUP is for the active one */
    }
    return hf_cmd(h, "AT+CHUP");
}

bool hfp_hf_dial(hfp_t *h, const char *number)
{
    char b[8 + HFP_NUMBER_MAX];
    if (number && number[0]) {
        snprintf(b, sizeof(b), "ATD%.*s;", (int)(HFP_NUMBER_MAX - 1u), number);
    } else {
        snprintf(b, sizeof(b), "AT+BLDN");
    }
    return hf_cmd(h, b);
}

bool hfp_hs_button(hfp_t *h)
{
    if (hfp_is_ag(h) || h->role != HFP_ROLE_HSP_HS || !h->up) {
        return false;
    }
    hf_queue(h, "AT+CKPD=200", false, false);
    hf_next(h);
    return true;
}

#if SOFTBR_WITH_CALL_OPTIONS
void hfp_ag_set_options(hfp_t *h, bool voice_recognition, bool in_band_ring)
{
    if (h->role != HFP_ROLE_AG) {
        return;
    }
    h->local_features = (uint16_t)((h->local_features & ~(HFP_AGF_VR | HFP_AGF_INBAND_RING)) |
                                   (voice_recognition ? HFP_AGF_VR : 0u) | (in_band_ring ? HFP_AGF_INBAND_RING : 0u));
    h->in_band = in_band_ring;
}

bool hfp_chld(hfp_t *h, hfp_chld_t what)
{
    if (!h->slc || (unsigned)what > HFP_CHLD_JOIN) {
        return false;
    }
    if (hfp_is_ag(h)) {
        if (h->role != HFP_ROLE_AG || !ag_chld_ok(h, what)) {
            return false;
        }
        ag_chld(h, what);
        return true;
    }
    if (!hf_both(h, HFP_AGF_3WAY, HFP_HFF_3WAY)) {
        return false;
    }
    return hf_chld(h, what);
}

bool hfp_hf_dtmf(hfp_t *h, char tone)
{
    const char t = up(tone);
    if (h->call != HFP_CALL_ACTIVE || !((t >= '0' && t <= '9') || t == '*' || t == '#' || (t >= 'A' && t <= 'D'))) {
        return false;
    }
    char b[16];
    snprintf(b, sizeof(b), "AT+VTS=%c", t);
    return hf_cmd(h, b);
}

bool hfp_voice_recognition(hfp_t *h, bool on)
{
    if (!h->slc || is_hsp(h) || on == h->vr) {
        return false;
    }
    if (!hfp_is_ag(h)) {
        return hf_both(h, HFP_AGF_VR, HFP_HFF_VR) && hf_cmd(h, on ? "AT+BVRA=1" : "AT+BVRA=0");
    }
    if (!(h->local_features & HFP_AGF_VR) || !(h->peer_features & HFP_HFF_VR) ||
        (on && (ind_call(h) != 0 || ind_setup(h) != 0))) {
        return false;
    }
    ag_result(h, on ? "+BVRA: 1" : "+BVRA: 0");
    event(h, HFP_EV_VR, on ? 1 : 0, NULL);
    ag_vr(h, on);
    return true;
}

bool hfp_hf_battery(hfp_t *h, uint8_t percent)
{
    if (hfp_is_ag(h) || percent > 100u) {
        return false;
    }
    if (h->batt == percent) {
        return true;
    }
    h->batt = percent;
    if (h->slc && hf_tell_battery(h)) {
        hf_next(h);
    }
    return true;
}

bool hfp_ag_indicator(hfp_t *h, hfp_ind_t which, uint8_t value)
{
    static const uint8_t most[HFP_INDS] = { [HFP_IND_SERVICE] = 1u, [HFP_IND_SIGNAL] = 5u, [HFP_IND_ROAM] = 1u,
                                            [HFP_IND_BATTERY] = 5u };
    static const uint8_t pos[HFP_INDS] = { [HFP_IND_SERVICE] = IND_SERVICE, [HFP_IND_SIGNAL] = IND_SIGNAL,
                                           [HFP_IND_ROAM] = IND_ROAM, [HFP_IND_BATTERY] = IND_BATTCHG };
    if (!hfp_is_ag(h) || (unsigned)which >= HFP_INDS || value > most[which]) {
        return false;
    }
    if (h->inds[which] != value) {
        h->inds[which] = value;
        ag_ciev(h, pos[which], value);
    }
    return true;
}
#endif

bool hfp_send_command(hfp_t *h, const char *cmd)
{
    if (hfp_is_ag(h) || !h->up || !cmd || strlen(cmd) >= sizeof(h->q[0])) {
        return false;
    }
    hf_queue(h, cmd, true, false);
    hf_next(h);
    return true;
}
