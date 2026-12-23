/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * HFP 1.8 and HSP 1.2 over RFCOMM (see hfp.h).
 */
#include "hfp.h"

#include <stdio.h>
#include <string.h>

#include "softbr_features.h"

/* The AG's indicators, in the order of its +CIND (1-based). */
enum { IND_SERVICE = 1, IND_CALL, IND_CALLSETUP, IND_CALLHELD, IND_SIGNAL, IND_ROAM, IND_BATTCHG };

static const char kCindTest[] = "+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),"
                                "(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))";

/* HF: the service level connection, one command after the other (HFP 1.8 4.2.1). */
enum { SLC_BRSF = 1, SLC_BAC, SLC_CIND_TEST, SLC_CIND_READ, SLC_CMER, SLC_DONE };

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

static void ag_error(hfp_t *h)
{
    h->errors_sent++;
    ag_result(h, "ERROR");
}

static int ind_call(uint8_t c)
{
    return c == HFP_CALL_ACTIVE ? 1 : 0;
}

static int ind_setup(uint8_t c)
{
    return c == HFP_CALL_INCOMING ? 1 : c == HFP_CALL_DIALING ? 2 : c == HFP_CALL_ALERTING ? 3 : 0;
}

static void ag_ciev(hfp_t *h, int ind, int value)
{
    if (!h->cmer || !h->slc || is_hsp(h)) {
        return;
    }
    char b[24];
    snprintf(b, sizeof(b), "+CIEV: %d,%d", ind, value);
    ag_result(h, b);
}

static void ag_set_call(hfp_t *h, uint8_t c)
{
    const uint8_t old = h->call;
    if (old == c) {
        return;
    }
    h->call = c;
    if (ind_call(old) != ind_call(c)) {
        ag_ciev(h, IND_CALL, ind_call(c));
    }
    if (ind_setup(old) != ind_setup(c)) {
        ag_ciev(h, IND_CALLSETUP, ind_setup(c));
    }
    h->ring_ticks = 0u;
    event(h, HFP_EV_CALL, c, NULL);
}

static void ag_ring(hfp_t *h)
{
    ag_result(h, "RING");
    if (h->clip && !is_hsp(h) && h->number[0]) {
        char b[24 + HFP_NUMBER_MAX];
        snprintf(b, sizeof(b), "+CLIP: \"%s\",129", h->number);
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
    event(h, HFP_EV_CONNECTED, 0, NULL);
}

static void ag_answered(hfp_t *h)
{
    ag_set_call(h, HFP_CALL_ACTIVE);
    if (!h->audio_on) {
        (void)ag_audio(h);
    }
}

static void ag_hangup(hfp_t *h)
{
    ag_set_call(h, HFP_CALL_IDLE);
    if (h->audio_on) {
        audio(h, false, h->codec);
    }
}

static void ag_command(hfp_t *h, const char *s)
{
    if (!starts(s, "AT")) {
        if (s[0] != '\0') {
            h->unknown++;
            ag_error(h);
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
            ag_error(h);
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
        ag_error(h); /* HSP has nothing else */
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
            ag_error(h); /* CVSD is mandatory */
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
        snprintf(b, sizeof(b), "+CIND: 1,%d,%d,0,5,0,5", ind_call(h->call), ind_setup(h->call));
        ag_result(h, b);
        ag_ok(h);
    } else if (starts(c, "+CMER=")) {
        h->cmer = nth_num(c + 6, 3) == 1;
        ag_ok(h);
        if (h->cmer && !((h->local_features & HFP_AGF_3WAY) && (h->peer_features & HFP_HFF_3WAY))) {
            ag_slc_up(h); /* without three-way calling the connection is up here */
        }
    } else if (starts(c, "+CMEE=")) {
        h->cmee = num(c + 6) == 1;
        ag_ok(h);
    } else if (starts(c, "+CLIP=")) {
        h->clip = num(c + 6) == 1;
        ag_ok(h);
    } else if (starts(c, "+CCWA=") || starts(c, "+BIA=") || starts(c, "+COPS=") || starts(c, "+CNUM") ||
               starts(c, "+BTRH?")) {
        ag_ok(h);
    } else if (starts(c, "+COPS?")) {
        ag_result(h, "+COPS: 0,0,\"Soft-BR\"");
        ag_ok(h);
    } else if (starts(c, "+CLCC")) {
        if (h->call != HFP_CALL_IDLE) {
            static const uint8_t st[] = { 0, 4, 2, 3, 0 }; /* +CLCC status per hfp_call_t */
            char b[32];
            snprintf(b, sizeof(b), "+CLCC: 1,%d,%u,0,0", h->call == HFP_CALL_INCOMING ? 1 : 0,
                     (unsigned)st[h->call < 5u ? h->call : 0u]);
            ag_result(h, b);
        }
        ag_ok(h);
    } else if (up(c[0]) == 'A' && c[1] == '\0') {
        if (h->call != HFP_CALL_INCOMING) {
            ag_error(h);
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
        if (h->call != HFP_CALL_IDLE || !h->slc) {
            ag_error(h);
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
        ag_set_call(h, HFP_CALL_DIALING);
        if (!h->audio_on) {
            (void)ag_audio(h);
        }
    } else if (starts(c, "+BCC")) {
        if (!codec_neg(h) || !h->slc) {
            ag_error(h);
            return;
        }
        ag_ok(h);
        event(h, HFP_EV_AUDIO_REQ, 0, NULL);
        (void)ag_audio(h);
    } else if (starts(c, "+BCS=")) {
        const int id = num(c + 5);
        if (h->codec_wait == 0u || id != (int)h->codec_wait) {
            ag_error(h);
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
        /* AT+NREC (no echo cancelling here), AT+CHLD (no three-way calling), AT+BIND (no HF indicators), AT+BVRA,
         * vendor commands, anything else */
        h->unknown++;
        ag_error(h);
    }
}

/* ==== HF ==== */

static void hf_queue(hfp_t *h, const char *cmd, bool user, bool first)
{
    if (h->q_n >= HFP_QUEUE) {
        return;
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
    case SLC_DONE:
        h->slc = true;
        event(h, HFP_EV_CONNECTED, 0, NULL);
        if (h->peer_features & HFP_AGF_EXT_ERR) {
            hf_queue(h, "AT+CMEE=1", false, false);
        }
        hf_queue(h, "AT+CLIP=1", false, false);
        snprintf(b, sizeof(b), "AT+VGS=%u", (unsigned)h->spk_gain);
        hf_queue(h, b, false, false);
        snprintf(b, sizeof(b), "AT+VGM=%u", (unsigned)h->mic_gain);
        hf_queue(h, b, false, false);
        break;
    default:
        break;
    }
}

static void hf_call_from(hfp_t *h, int call, int setup)
{
    uint8_t c = HFP_CALL_IDLE;
    if (call == 1) {
        c = HFP_CALL_ACTIVE;
    } else if (setup == 1) {
        c = HFP_CALL_INCOMING;
    } else if (setup == 2) {
        c = HFP_CALL_DIALING;
    } else if (setup == 3) {
        c = HFP_CALL_ALERTING;
    }
    if (c != h->call) {
        h->call = c;
        event(h, HFP_EV_CALL, c, NULL);
    }
}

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

static void hf_line(hfp_t *h, const char *s)
{
    if (strcmp(s, "OK") == 0) {
        hf_done(h, true);
    } else if (strcmp(s, "ERROR") == 0 || starts(s, "+CME ERROR")) {
        hf_done(h, false);
    } else if (strcmp(s, "RING") == 0) {
        event(h, HFP_EV_RING, 0, NULL);
        if (h->call == HFP_CALL_IDLE && is_hsp(h)) {
            h->call = HFP_CALL_INCOMING;
        }
    } else if (starts(s, "+BRSF:")) {
        const int f = num(s + 6);
        h->peer_features = (uint16_t)(f < 0 ? 0 : f);
        h->peer_brsf     = true;
    } else if (starts(s, "+CIND:")) {
        const char *v = s + 6;
        while (*v == ' ') {
            v++;
        }
        if (*v == '(') {
            hf_cind_names(h, v);
        } else {
            const int call  = h->ind.call ? nth_num(v, h->ind.call - 1) : 0;
            const int setup = h->ind.callsetup ? nth_num(v, h->ind.callsetup - 1) : 0;
            hf_call_from(h, call, setup);
        }
    } else if (starts(s, "+CIEV:")) {
        const int i = num(s + 6), v = nth_num(s + 6, 1);
        if (i <= 0 || v < 0) {
            return;
        }
        int call  = ind_call(h->call), setup = ind_setup(h->call);
        if (i == h->ind.call) {
            call = v;
        } else if (i == h->ind.callsetup) {
            setup = v;
        }
        hf_call_from(h, call, setup);
    } else if (starts(s, "+CLIP:")) {
        const char *q = strchr(s, '"');
        size_t n = 0u;
        if (q) {
            for (q++; *q && *q != '"' && n + 1u < sizeof(h->number); q++) {
                h->number[n++] = *q;
            }
        }
        h->number[n] = '\0';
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
    }
    /* anything else (+BSIR, +BVRA, +CCWA, +CLCC, +COPS, ...) is not needed here */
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
    hfp_init(h, (hfp_role_t)role, &ops);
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
}

void hfp_input(hfp_t *h, const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        const char c = (char)p[i];
        if (c == '\r' || c == '\n') {
            if (h->line_over) {
                if (hfp_is_ag(h)) {
                    ag_error(h);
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
}

bool hfp_audio_connect(hfp_t *h)
{
    if (!h->up) {
        return false;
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
    if (!hfp_is_ag(h) || !h->up || h->call != HFP_CALL_IDLE || (h->role == HFP_ROLE_AG && !h->slc)) {
        return false;
    }
    snprintf(h->number, sizeof(h->number), "%s", number ? number : "");
    ag_set_call(h, HFP_CALL_INCOMING);
    ag_ring(h);
    return true;
}

bool hfp_ag_outgoing(hfp_t *h)
{
    if (!hfp_is_ag(h) || h->role != HFP_ROLE_AG || !h->slc || h->call != HFP_CALL_IDLE) {
        return false;
    }
    ag_set_call(h, HFP_CALL_DIALING);
    if (!h->audio_on) {
        (void)ag_audio(h);
    }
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
    hf_queue(h, cmd, false, false);
    hf_next(h);
    return true;
}

bool hfp_hf_answer(hfp_t *h)
{
    if (h->role == HFP_ROLE_HSP_HS) {
        return hfp_hs_button(h);
    }
    return hf_cmd(h, "ATA");
}

bool hfp_hf_hangup(hfp_t *h)
{
    if (h->role == HFP_ROLE_HSP_HS) {
        return hfp_hs_button(h);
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

bool hfp_send_command(hfp_t *h, const char *cmd)
{
    if (hfp_is_ag(h) || !h->up || !cmd || strlen(cmd) >= sizeof(h->q[0])) {
        return false;
    }
    hf_queue(h, cmd, true, false);
    hf_next(h);
    return true;
}
