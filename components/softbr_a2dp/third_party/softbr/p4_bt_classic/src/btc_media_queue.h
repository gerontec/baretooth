/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Media packets waiting for room in the controller.
 *
 * The link to the speaker stops for 60 to 120 ms several times a second (sound trial 11, 2026-11-11: a run of 9 to
 * 20 unanswered pairs in every second, while the average rate was enough for the stream). The controller holds
 * eight packets, 70 ms of sound; what did not fit was thrown away at once, 1.3 packets a second. Here the packets
 * wait until the link has caught up, which it does at nearly twice the rate of the stream. Only when this queue is
 * full as well is a packet lost, and then the oldest one, so that the delay stays bounded.
 *
 * When BTC_MEDIA_AHEAD_MS is non-zero, SBC packets may also be encoded ahead of their deadline and held at the end
 * of the queue (`ahead`). Due packets sit at `head .. head + due - 1`, ahead packets at `head + due .. head + count - 1`,
 * and an open packet being filled frame by frame sits at `tail` (`head + count`).
 *
 * Plain data and functions, no locking: one task fills and empties it.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "softbr_features.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 32 packets of three SBC frames are 279 ms of sound at 44.1 kHz; with more frames to a packet, more. */
#ifndef BTC_MEDIA_QUEUE_DEPTH
#define BTC_MEDIA_QUEUE_DEPTH 32u
#endif
/* Milliseconds of SBC sound encoded ahead of its deadline; 0 keeps the deadline-only path. */
#ifndef BTC_MEDIA_AHEAD_MS
#define BTC_MEDIA_AHEAD_MS    0u
#endif
/* The SBC frames of the largest media packet: three 3-slot packets of 183 bytes less the 17 bytes of headers. */
#define BTC_MEDIA_PKT_MAX     532u
/* Slots always left for due packets when encoding ahead of time. */
#define BTC_MEDIA_DUE_RESERVE 4u
/* Queue depth for `ms` of ahead sound at every bitrate (3 frames per packet at 44.1 kHz: 384 samples a packet), leaving
 * BTC_MEDIA_DUE_RESERVE slots for due packets. With fewer slots less is encoded ahead at the high bitrates. */
#define BTC_MEDIA_AHEAD_MIN_DEPTH(ms) \
    ((ms) == 0u ? 0u : ((((uint32_t)(ms) * 44100u + 383999u) / 384000u) + BTC_MEDIA_DUE_RESERVE))

typedef struct {
    uint16_t len;
    uint8_t  frames;
    uint8_t  data[BTC_MEDIA_PKT_MAX];
} btc_media_pkt_t;

typedef struct {
    btc_media_pkt_t slot[BTC_MEDIA_QUEUE_DEPTH];
    uint16_t head;         /* index of the oldest packet */
    uint16_t count;        /* due + ahead packets */
    uint16_t ahead;        /* packets at the end whose time has not come */
    uint16_t high_water;   /* most due packets waiting at once since the reset */
    uint32_t dropped;      /* packets lost because the queue was full */
    uint16_t ahead_frames; /* SBC frames across the committed ahead packets */
    uint16_t open_len;     /* bytes written so far into the open packet at tail */
    uint8_t  open_frames;  /* SBC frames written so far into the open packet */
    uint8_t  open_target;  /* frames the open packet will have; 0 when no packet is open */
    uint8_t  open_bitpool; /* bitpool the open packet was begun at */
} btc_media_queue_t;

static inline void btc_media_queue_open_discard(btc_media_queue_t *q)
{
    q->open_len     = 0u;
    q->open_frames  = 0u;
    q->open_target  = 0u;
    q->open_bitpool = 0u;
}

static inline void btc_media_queue_reset(btc_media_queue_t *q)
{
    q->head         = 0u;
    q->count        = 0u;
    q->ahead        = 0u;
    q->high_water   = 0u;
    q->dropped      = 0u;
    q->ahead_frames = 0u;
    btc_media_queue_open_discard(q);
}

/* Packets whose deadline has arrived and that are waiting for the controller. */
static inline uint16_t btc_media_queue_due(const btc_media_queue_t *q)
{
    return (uint16_t)(q->count - q->ahead);
}

/* Packets that fit before the queue is full. */
static inline uint16_t btc_media_queue_room(const btc_media_queue_t *q)
{
    return (uint16_t)(BTC_MEDIA_QUEUE_DEPTH - q->count);
}

/* True while a packet is being filled frame by frame at tail. */
static inline bool btc_media_queue_has_open(const btc_media_queue_t *q)
{
    return q->open_target != 0u;
}

/* Total SBC frames held ahead of their deadline: committed ahead packets plus the open packet. */
static inline uint32_t btc_media_queue_coded_frames(const btc_media_queue_t *q)
{
    return (uint32_t)q->ahead_frames + (uint32_t)q->open_frames;
}

/* A packet built in place: the slot after the last packet, which btc_media_queue_commit or
 * btc_media_queue_commit_ahead then adds. Only with room in the queue. */
static inline btc_media_pkt_t *btc_media_queue_tail(btc_media_queue_t *q)
{
    return &q->slot[(q->head + q->count) % BTC_MEDIA_QUEUE_DEPTH];
}

static inline void btc_media_queue_note_due(btc_media_queue_t *q)
{
    const uint16_t due = btc_media_queue_due(q);
    if (due > q->high_water) {
        q->high_water = due;
    }
}

/* Commits the packet at tail as due. Only when ahead == 0 and with room in the queue. */
static inline void btc_media_queue_commit(btc_media_queue_t *q)
{
    if (q->count >= BTC_MEDIA_QUEUE_DEPTH) {
        return;
    }
    q->count++;
    btc_media_queue_open_discard(q);
    btc_media_queue_note_due(q);
}

/* Commits the packet at tail as an ahead packet. Only with room in the queue. */
static inline void btc_media_queue_commit_ahead(btc_media_queue_t *q)
{
    if (q->count >= BTC_MEDIA_QUEUE_DEPTH) {
        return;
    }
    const btc_media_pkt_t *p = btc_media_queue_tail(q);
    q->ahead_frames = (uint16_t)(q->ahead_frames + p->frames);
    q->count++;
    q->ahead++;
    btc_media_queue_open_discard(q);
}

/* Moves the oldest ahead packet to the due side and returns it, or NULL when none is ahead. */
static inline const btc_media_pkt_t *btc_media_queue_release(btc_media_queue_t *q)
{
    if (q->ahead == 0u) {
        return NULL;
    }
    const uint16_t due       = btc_media_queue_due(q);
    const btc_media_pkt_t *p = &q->slot[(q->head + due) % BTC_MEDIA_QUEUE_DEPTH];
    q->ahead--;
    q->ahead_frames = q->ahead_frames >= p->frames ? (uint16_t)(q->ahead_frames - p->frames) : 0u;
    btc_media_queue_note_due(q);
    return p;
}

/* Forgets all ahead packets and any open packet; due packets stay untouched. */
static inline void btc_media_queue_drop_ahead(btc_media_queue_t *q)
{
    q->count        = (uint16_t)(q->count - q->ahead);
    q->ahead        = 0u;
    q->ahead_frames = 0u;
    btc_media_queue_open_discard(q);
}

/* Drops the oldest due packet to make room, counting it in `dropped`. Writes its frame count to `dropped_frames`
 * if non-NULL. Returns false when no due packet waits. */
static inline bool btc_media_queue_drop_due(btc_media_queue_t *q, uint8_t *dropped_frames)
{
    if (q->count <= q->ahead) {
        return false;
    }
    if (dropped_frames) {
        *dropped_frames = q->slot[q->head].frames;
    }
    q->head = (uint16_t)((q->head + 1u) % BTC_MEDIA_QUEUE_DEPTH);
    q->count--;
    q->dropped++;
    return true;
}

/* Opens a slot between the due packets and the ahead/open ones by moving the ahead packets and any open packet
 * one slot forward, copying only `len` bytes of each. Counts the new slot as due and returns it, or NULL when
 * there is not enough room. */
static inline btc_media_pkt_t *btc_media_queue_insert_due(btc_media_queue_t *q)
{
    const uint16_t need = (uint16_t)(1u + (q->open_target != 0u ? 1u : 0u));
    if (btc_media_queue_room(q) < need) {
        return NULL;
    }
    const uint16_t due = btc_media_queue_due(q);
    if (q->open_target != 0u) {
        const uint16_t         src_i = (uint16_t)((q->head + q->count) % BTC_MEDIA_QUEUE_DEPTH);
        const uint16_t         dst_i = (uint16_t)((q->head + q->count + 1u) % BTC_MEDIA_QUEUE_DEPTH);
        const btc_media_pkt_t *src   = &q->slot[src_i];
        btc_media_pkt_t       *dst   = &q->slot[dst_i];
        dst->len    = q->open_len;
        dst->frames = q->open_frames;
        if (q->open_len > 0u) {
            memcpy(dst->data, src->data, q->open_len);
        }
    }
    for (uint16_t k = q->ahead; k > 0u; k--) {
        const uint16_t         src_i = (uint16_t)((q->head + due + k - 1u) % BTC_MEDIA_QUEUE_DEPTH);
        const uint16_t         dst_i = (uint16_t)((q->head + due + k) % BTC_MEDIA_QUEUE_DEPTH);
        const btc_media_pkt_t *src   = &q->slot[src_i];
        btc_media_pkt_t       *dst   = &q->slot[dst_i];
        dst->len    = src->len;
        dst->frames = src->frames;
        if (src->len > 0u) {
            memcpy(dst->data, src->data, src->len);
        }
    }
    btc_media_pkt_t *p = &q->slot[(q->head + due) % BTC_MEDIA_QUEUE_DEPTH];
    p->len    = 0u;
    p->frames = 0u;
    q->count++;
    btc_media_queue_note_due(q);
    return p;
}

/* Begins an open packet at tail with `target` frames at `bitpool`. Does not touch slot->data. */
static inline btc_media_pkt_t *btc_media_queue_open_begin(btc_media_queue_t *q, uint8_t target, uint8_t bitpool)
{
    if (q->count >= BTC_MEDIA_QUEUE_DEPTH || target == 0u) {
        return NULL;
    }
    btc_media_pkt_t *p = btc_media_queue_tail(q);
    p->len          = 0u;
    p->frames       = 0u;
    q->open_len     = 0u;
    q->open_frames  = 0u;
    q->open_target  = target;
    q->open_bitpool = bitpool;
    return p;
}

/* Buffer pointer and remaining capacity inside the open packet at tail. Only with room in the queue. */
static inline uint8_t *btc_media_queue_open_buf(btc_media_queue_t *q, uint16_t *room)
{
    btc_media_pkt_t *p = btc_media_queue_tail(q);
    if (room) {
        *room = (uint16_t)(BTC_MEDIA_PKT_MAX - q->open_len);
    }
    return &p->data[q->open_len];
}

/* Records one encoded frame appended to the open packet. */
static inline bool btc_media_queue_open_add(btc_media_queue_t *q, uint16_t frame_bytes)
{
    if (q->open_target == 0u || frame_bytes == 0u || (uint32_t)q->open_len + frame_bytes > BTC_MEDIA_PKT_MAX) {
        return false;
    }
    q->open_len = (uint16_t)(q->open_len + frame_bytes);
    q->open_frames++;
    btc_media_pkt_t *p = btc_media_queue_tail(q);
    p->len    = q->open_len;
    p->frames = q->open_frames;
    return true;
}

static inline bool btc_media_queue_open_full(const btc_media_queue_t *q)
{
    return q->open_target != 0u && q->open_frames >= q->open_target;
}

/* Puts a due packet at the end of the due side. A full queue loses its oldest due packet for it. False: the packet
 * is empty or too long, or no due packet can be dropped to make room. */
static inline bool btc_media_queue_push(btc_media_queue_t *q, const uint8_t *data, uint16_t len, uint8_t frames)
{
    if (len == 0u || len > BTC_MEDIA_PKT_MAX) {
        return false;
    }
    const uint16_t need = (uint16_t)(1u + (q->open_target != 0u ? 1u : 0u));
    if (btc_media_queue_room(q) < need) {
        if (!btc_media_queue_drop_due(q, NULL)) {
            return false;
        }
    }
    btc_media_pkt_t *p;
    if (q->ahead != 0u || q->open_target != 0u) {
        p = btc_media_queue_insert_due(q);
        if (!p) {
            return false;
        }
        p->len    = len;
        p->frames = frames;
        memcpy(p->data, data, len);
    } else {
        p = btc_media_queue_tail(q);
        p->len    = len;
        p->frames = frames;
        memcpy(p->data, data, len);
        btc_media_queue_commit(q);
    }
    return true;
}

/* The oldest due packet, or NULL when no due packet waits. */
static inline const btc_media_pkt_t *btc_media_queue_front(const btc_media_queue_t *q)
{
    return q->count > q->ahead ? &q->slot[q->head] : NULL;
}

static inline void btc_media_queue_pop(btc_media_queue_t *q)
{
    if (q->count > q->ahead) {
        q->head = (uint16_t)((q->head + 1u) % BTC_MEDIA_QUEUE_DEPTH);
        q->count--;
    }
}

/* Ahead-encoding limit in PCM frames for `ahead_ms` at `sample_rate`. */
static inline uint32_t btc_media_ahead_limit_samples(uint32_t ahead_ms, uint32_t sample_rate)
{
    return (uint32_t)((uint64_t)ahead_ms * sample_rate / 1000u);
}

/* The fill at which a writer that waits for room is let in: the target if the ring holds that and one more write, else half
 * the ring, and the packets hold the rest. */
#define BTC_MEDIA_RING_PACE(ring_frames, target_frames, ahead_ms)                              \
    ((ahead_ms) == 0u || (ring_frames) >= (target_frames) + 1024u ? (size_t)(target_frames)    \
                                                                  : ((size_t)(ring_frames) / 2u) & ~(size_t)127u)

/* The level at which sound starts to go out: `target_frames`, or what is sure to be reached when that is less: a ring filled to
 * `ring_pace` by a writer that waits for room, and the queue with packets of `pkt_samples` and at most `limit_samples` ahead.
 * Headphones that take short packets only get one frame in each. */
static inline size_t btc_media_prime_target(size_t target_frames, size_t ring_pace, uint32_t limit_samples, size_t pkt_samples)
{
    const size_t most  = (size_t)(BTC_MEDIA_QUEUE_DEPTH - BTC_MEDIA_DUE_RESERVE) * pkt_samples;
    const size_t holds = ring_pace + (most < limit_samples ? most : (size_t)limit_samples);
    return holds < target_frames ? holds : target_frames;
}

/* True when one more SBC frame may be encoded ahead into the open packet:
 * coded-ahead sound is below `limit_samples`, the queue has room for the open packet and at least 2 more slots,
 * and committed ahead packets stay below BTC_MEDIA_QUEUE_DEPTH - BTC_MEDIA_DUE_RESERVE. */
static inline bool btc_media_queue_can_encode_ahead(const btc_media_queue_t *q, uint16_t spf, uint32_t limit_samples)
{
    if (limit_samples == 0u || spf == 0u) {
        return false;
    }
    if (btc_media_queue_coded_frames(q) * (uint32_t)spf >= limit_samples) {
        return false;
    }
    if (btc_media_queue_room(q) < 3u) {
        return false;
    }
    if (BTC_MEDIA_QUEUE_DEPTH <= BTC_MEDIA_DUE_RESERVE ||
        q->ahead >= BTC_MEDIA_QUEUE_DEPTH - BTC_MEDIA_DUE_RESERVE) {
        return false;
    }
    return true;
}

typedef enum {
    BTC_MEDIA_DEADLINE_RELEASE        = 0, /* release the oldest ahead packet */
    BTC_MEDIA_DEADLINE_INSERT_SILENCE = 1, /* insert a silence packet before ahead/open */
    BTC_MEDIA_DEADLINE_BUILD_TAIL     = 2, /* finish open packet (or begin one) at tail and commit as due */
} btc_media_deadline_action_t;

/* Decides what the stream task does at an SBC packet deadline, updating `*primed`. */
static inline btc_media_deadline_action_t btc_media_deadline_decide(
    const btc_media_queue_t *q, size_t ring_avail, uint16_t spf, uint8_t frames_per_pkt,
    size_t target_frames, bool writer_gone, bool *primed, bool *underrun,
    size_t *take_from_ring, uint8_t *out_pkt_frames)
{
    const size_t coded_samples = (size_t)btc_media_queue_coded_frames(q) * (size_t)spf;
    const size_t level         = ring_avail + coded_samples;
    *underrun       = false;
    *take_from_ring = 0u;

    if (q->ahead > 0u) {
        const uint8_t ahead_f = q->slot[(q->head + btc_media_queue_due(q)) % BTC_MEDIA_QUEUE_DEPTH].frames;
        if (*primed || level >= target_frames) {
            *primed         = true;
            *out_pkt_frames = ahead_f;
            return BTC_MEDIA_DEADLINE_RELEASE;
        }
        if (writer_gone) {
            *out_pkt_frames = ahead_f;
            return BTC_MEDIA_DEADLINE_RELEASE;
        }
        *out_pkt_frames = frames_per_pkt;
        return BTC_MEDIA_DEADLINE_INSERT_SILENCE;
    }

    const bool    has_open       = btc_media_queue_has_open(q);
    const uint8_t pkt_frames     = has_open ? q->open_target : frames_per_pkt;
    const size_t  open_samples   = has_open ? (size_t)q->open_frames * (size_t)spf : 0u;
    const size_t  needed_samples = (size_t)pkt_frames * (size_t)spf;
    const size_t  need_from_ring = needed_samples > open_samples ? needed_samples - open_samples : 0u;

    if (level >= needed_samples && (*primed || level >= target_frames)) {
        *primed         = true;
        *take_from_ring = need_from_ring;
        *out_pkt_frames = pkt_frames;
        return BTC_MEDIA_DEADLINE_BUILD_TAIL;
    }

    if (*primed && !writer_gone) {
        *underrun = true;
    }
    *primed = false;

    if (writer_gone) {
        *take_from_ring = ring_avail < need_from_ring ? ring_avail : need_from_ring;
        *out_pkt_frames = pkt_frames;
        return BTC_MEDIA_DEADLINE_BUILD_TAIL;
    }

    *out_pkt_frames = frames_per_pkt;
    return has_open ? BTC_MEDIA_DEADLINE_INSERT_SILENCE : BTC_MEDIA_DEADLINE_BUILD_TAIL;
}

#ifdef __cplusplus
}
#endif
