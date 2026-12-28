/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_a2dp example: the board's half of the music player in web/. A page in the browser finds the headphones, sends
 * the sound over the board's USB port (USB-Serial-JTAG) and shows what the board tells; web_proto.h has the messages.
 *
 * Tasks: rx reads the port and never waits for anything else, so that Pause gets through at once. sound moves the music
 * from the buffer into the library, which paces it. ctl does what takes long: search, connect, start, stop.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "softbr_a2dp.h"
#include "web_proto.h"

static const char *TAG = "web_player";

#define USB_RX 4096 /* what comes in while rx copies the last bytes: 20 ms of sound */
#define USB_TX 4096
#define LINE_MAX_LEN 700 /* the longest line: a device name of 63 bytes, each escaped to 6, and the rest */
#define KEEP_FREE 40960  /* heap that stays free for the library's connections */
#define SOUND_MAX 65536
#define SOUND_MIN 8192
#define CREDIT_STEP 2048u
#define DRY_MS 10000     /* without sound for so long, the page is probably closed: the stream stops until there is some */
#define SCAN_MAX 16

typedef struct {
    char op;
    uint8_t addr[6];
    uint16_t ms;
    uint32_t nonce;
    wp_track_t *track; /* 'I': one block with the texts behind it; ctl frees it */
} cmd_t;

static QueueHandle_t s_cmds;
static SemaphoreHandle_t s_lock; /* s_sound */
static wp_sound_t s_sound;
static atomic_bool s_play;       /* the page wants sound to come out */
static atomic_bool s_dry;        /* the page has sent no sound for a while */
static esp_err_t s_init_err;
static softbr_a2dp_device_t s_found[SCAN_MAX];
static int s_found_n;

/* One line to the page in one write, so that nothing gets in between. Never waits longer than `ms`: with no page open
 * nobody reads the port, and the library's callbacks must go on. */
static void say(int ms, const char *fmt, ...)
{
    char line[LINE_MAX_LEN];
    line[0] = '\n';
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line + 1, sizeof line - 2, fmt, ap);
    va_end(ap);
    if (n < 0 || n > (int)sizeof line - 3) {
        return; /* half a line is no JSON */
    }
    line[n + 1] = '\n';
    usb_serial_jtag_write_bytes(line, (size_t)n + 2u, pdMS_TO_TICKS(ms));
}

static int log_line(const char *fmt, va_list ap)
{
    char line[200];
    int n = vsnprintf(line, sizeof line, fmt, ap);
    if (n > 0) {
        n = n < (int)sizeof line ? n : (int)sizeof line - 1;
        usb_serial_jtag_write_bytes(line, (size_t)n, 0);
    }
    return n;
}

static void addr_text(char out[18], const uint8_t a[6])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

static const char *state_name(uint32_t s)
{
    static const char *const k[] = {"idle", "scanning", "connecting", "pairing", "configuring", "connected",
                                    "streaming"};
    return s < sizeof k / sizeof k[0] ? k[s] : "?";
}

static void say_state(int ms)
{
    softbr_a2dp_status_t st;
    softbr_a2dp_get_status(&st);
    char addr[18], name[6 * sizeof st.peer_name];
    addr_text(addr, st.peer_addr);
    wp_json_text(name, sizeof name, st.peer_name);
    say(ms, "@{\"t\":\"state\",\"state\":\"%s\",\"addr\":\"%s\",\"name\":\"%s\",\"rate\":%lu,\"volume\":%u,\"avrcp\":%s,"
            "\"reason\":%u}",
        state_name(st.state), addr, name, (unsigned long)st.sample_rate, softbr_a2dp_get_volume(),
        st.avrcp ? "true" : "false", st.last_disconnect_reason);
}

static const char *key_name(uint32_t k)
{
    switch (k) {
    case SOFTBR_A2DP_KEY_PLAY: return "play";
    case SOFTBR_A2DP_KEY_PAUSE: return "pause";
    case SOFTBR_A2DP_KEY_STOP: return "stop";
    case SOFTBR_A2DP_KEY_NEXT: return "next";
    case SOFTBR_A2DP_KEY_PREV: return "prev";
    default: return NULL;
    }
}

static void on_event(softbr_a2dp_event_t evt, uint32_t arg, void *ctx)
{
    (void)ctx;
    if (evt == SOFTBR_A2DP_EVT_STATE) {
        const cmd_t c = {.op = 's'}; /* from ctl or here, whoever is free: say_state needs more stack than this has */
        (void)xQueueSend(s_cmds, &c, 0);
        say(0, "@{\"t\":\"step\",\"state\":\"%s\"}", state_name(arg));
    } else if (evt == SOFTBR_A2DP_EVT_MEDIA_KEY && key_name(arg)) {
        say(0, "@{\"t\":\"key\",\"key\":\"%s\"}", key_name(arg));
    } else if (evt == SOFTBR_A2DP_EVT_VOLUME) {
        say(0, "@{\"t\":\"volume\",\"volume\":%lu}", (unsigned long)arg);
    }
}

static softbr_a2dp_state_t state_now(void)
{
    softbr_a2dp_status_t st;
    softbr_a2dp_get_status(&st);
    return st.state;
}

/* ---- ctl ---- */

static void say_bonds(void)
{
    softbr_a2dp_bond_t b[4];
    const int n = softbr_a2dp_bonds(b, 4);
    say(200, "@{\"t\":\"bonds\",\"n\":%d}", n > 0 ? n : 0);
    for (int i = 0; i < n; i++) {
        char addr[18], name[6 * sizeof b[i].name];
        addr_text(addr, b[i].addr);
        wp_json_text(name, sizeof name, b[i].name);
        say(200, "@{\"t\":\"bond\",\"i\":%d,\"addr\":\"%s\",\"name\":\"%s\"}", i, addr, name);
    }
}

static void say_hello(uint32_t nonce)
{
    say(200, "@{\"t\":\"hello\",\"nonce\":%lu,\"proto\":%d,\"version\":\"%s\",\"chip\":\"%s\",\"buffer\":%u,\"error\":\"%s\"}",
        (unsigned long)nonce, WP_PROTOCOL, esp_app_get_description()->version, CONFIG_IDF_TARGET,
        (unsigned)s_sound.size, s_init_err == ESP_OK ? "" : esp_err_to_name(s_init_err));
    if (s_init_err == ESP_OK) {
        say_bonds();
        say_state(200);
    }
}

static void scan(uint16_t ms)
{
    const int n = softbr_a2dp_scan(s_found, SCAN_MAX, ms < 2000 ? 2000 : ms > 20000 ? 20000 : ms, true);
    s_found_n = n > 0 ? n : 0;
    for (int i = 0; i < s_found_n; i++) {
        const softbr_a2dp_device_t *d = &s_found[i];
        char addr[18], name[6 * sizeof d->name];
        addr_text(addr, d->addr);
        wp_json_text(name, sizeof name, d->name);
        say(200, "@{\"t\":\"found\",\"addr\":\"%s\",\"name\":\"%s\",\"rssi\":%d,\"audio\":%s}", addr, name, d->rssi,
            d->is_audio_sink ? "true" : "false");
    }
    say(200, "@{\"t\":\"done\",\"op\":\"scan\",\"n\":%d,\"error\":\"%s\"}", s_found_n, n < 0 ? "ESP_FAIL" : "");
}

static void leave(void)
{
    if (state_now() >= SOFTBR_A2DP_CONNECTED) {
        softbr_a2dp_disconnect();
        for (int i = 0; i < 100 && state_now() != SOFTBR_A2DP_IDLE; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

static void connect(const cmd_t *c)
{
    esp_err_t err;
    leave();
    if (c->op == 'L') {
        err = softbr_a2dp_connect_last();
    } else {
        const softbr_a2dp_device_t *d = NULL;
        for (int i = 0; i < s_found_n; i++) {
            if (memcmp(s_found[i].addr, c->addr, 6) == 0) {
                d = &s_found[i]; /* knows the device's clock: the connection comes faster */
            }
        }
        err = d ? softbr_a2dp_connect(d) : softbr_a2dp_connect_addr(c->addr);
    }
    say(200, "@{\"t\":\"done\",\"op\":\"connect\",\"error\":\"%s\"}", err == ESP_OK ? "" : esp_err_to_name(err));
    if (err == ESP_OK) {
        say_bonds();
    }
    say_state(200);
}

static void ctl_task(void *arg)
{
    (void)arg;
    cmd_t c;
    for (;;) {
        /* Also every 200 ms: the stream may have stopped or started by itself */
        if (xQueueReceive(s_cmds, &c, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (c.op == 'H') {
                say_hello(c.nonce);
            } else if (s_init_err != ESP_OK) {
                say(200, "@{\"t\":\"done\",\"op\":\"init\",\"error\":\"%s\"}", esp_err_to_name(s_init_err));
            } else if (c.op == 's') {
                say_state(200);
            } else if (c.op == 'S') {
                scan(c.ms);
            } else if (c.op == 'C' || c.op == 'L') {
                connect(&c);
            } else if (c.op == 'D') {
                leave();
                say_state(200);
            } else if (c.op == 'F') {
                softbr_a2dp_forget(c.addr);
                say_bonds();
            } else if (c.op == 'I') {
                const softbr_a2dp_track_t t = {.title = c.track->title, .artist = c.track->artist,
                                               .album = c.track->album, .duration_ms = c.track->duration_ms};
                softbr_a2dp_set_track(&t);
                softbr_a2dp_set_play_status(SOFTBR_A2DP_PLAY_AUTO, c.track->position_ms);
            }
            free(c.track);
        }
        if (s_init_err == ESP_OK) {
            const softbr_a2dp_state_t st = state_now();
            const bool play = atomic_load(&s_play) && !atomic_load(&s_dry);
            if (play && st == SOFTBR_A2DP_CONNECTED) {
                softbr_a2dp_start();
            } else if (!play && st == SOFTBR_A2DP_STREAMING) {
                softbr_a2dp_stop();
            }
        }
    }
}

/* ---- rx ---- */

static void push(cmd_t *c)
{
    if (xQueueSend(s_cmds, c, 0) != pdTRUE) {
        free(c->track);
        say(0, "@{\"t\":\"busy\"}");
    }
}

static wp_track_t *track_copy(const wp_msg_t *m)
{
    wp_track_t t;
    if (!wp_track(m, &t)) {
        return NULL;
    }
    const size_t text = m->len - 8u;
    wp_track_t *c = malloc(sizeof *c + text);
    if (c) {
        char *to = (char *)(c + 1);
        const char *from = (const char *)m->data + 8;
        memcpy(to, from, text);
        *c = (wp_track_t){t.duration_ms, t.position_ms, to + (t.title - from), to + (t.artist - from),
                          to + (t.album - from)};
    }
    return c;
}

static void on_msg(const wp_msg_t *m, void *ctx)
{
    (void)ctx;
    cmd_t c = {.op = (char)m->type};
    switch (m->type) {
    case 'A':
    case 'N':
    case 'E':
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (m->type == 'A') {
            wp_sound_put(&s_sound, m);
        } else if (m->type == 'N') {
            (void)wp_sound_new(&s_sound, m);
        } else if (m->stream == s_sound.stream) {
            s_sound.ended = true;
        }
        xSemaphoreGive(s_lock);
        return;
    case 'P':
    case 'U':
        atomic_store(&s_play, m->type == 'P');
        break; /* to ctl as well: it wakes up at once */
    case 'V':
        if (m->len == 1u && s_init_err == ESP_OK) {
            softbr_a2dp_set_volume(m->data[0] > 127u ? 127u : m->data[0]);
        }
        return;
    case 'X':
        if (s_init_err == ESP_OK) {
            (void)softbr_a2dp_cancel();
        }
        return;
    case 'H':
        if (m->len != 4u) {
            return;
        }
        c.nonce = wp_rd32(m->data);
        if (s_init_err == ESP_OK) {
            (void)softbr_a2dp_cancel(); /* a search or connect of the page before this one would hold the answer back */
        }
        atomic_store(&s_play, false); /* nor does this one play anything yet */
        break;
    case 'S':
        if (m->len != 2u) {
            return;
        }
        c.ms = wp_rd16(m->data);
        break;
    case 'C':
    case 'F':
        if (m->len != 6u) {
            return;
        }
        memcpy(c.addr, m->data, 6);
        break;
    case 'L':
    case 'D':
        break;
    case 'I':
        c.track = track_copy(m);
        if (!c.track) {
            return;
        }
        break;
    default:
        return; /* from a newer page */
    }
    push(&c);
}

static void rx_task(void *arg)
{
    (void)arg;
    static uint8_t in[512];
    static wp_parser_t parser;
    for (;;) {
        const int n = usb_serial_jtag_read_bytes(in, sizeof in, pdMS_TO_TICKS(100));
        if (n > 0) {
            wp_feed(&parser, in, (size_t)n, on_msg, NULL);
        }
    }
}

/* ---- sound ---- */

static void say_stats(void)
{
    softbr_a2dp_status_t st;
    softbr_a2dp_get_status(&st);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const unsigned fill = (unsigned)s_sound.fill, over = (unsigned)s_sound.overrun;
    xSemaphoreGive(s_lock);
    say(0, "@{\"t\":\"stats\",\"bitpool\":%u,\"sent\":%lu,\"dropped\":%lu,\"underruns\":%lu,\"fill\":%u,\"overrun\":%u,"
           "\"heap\":%u}",
        st.bitpool, (unsigned long)st.packets_sent, (unsigned long)st.packets_dropped, (unsigned long)st.pcm_underruns,
        fill, over, (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
}

static void sound_task(void *arg)
{
    (void)arg;
    static int16_t pcm[1024];
    size_t have = 0, at = 0; /* samples */
    uint32_t rate = 44100, taken = 0, said = 0;
    uint8_t ch = 2, stream = 0;
    bool ended = false, told = true;
    TickType_t t_credit = 0, t_stats = 0, t_empty = 0;
    for (;;) {
        const bool run = atomic_load(&s_play) && state_now() == SOFTBR_A2DP_STREAMING;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_sound.stream != stream || s_sound.taken < taken) { /* another stream: the rest of the last one goes */
            stream = s_sound.stream;
            have = at = 0;
            said = 0;
            told = false;
        }
        if (run && at == have) {
            have = wp_sound_take(&s_sound, pcm, sizeof pcm) / 2u;
            at = 0;
        }
        rate = s_sound.rate;
        ch = s_sound.channels;
        taken = s_sound.taken;
        ended = s_sound.ended && s_sound.fill == 0;
        const bool empty = s_sound.fill == 0 && at == have;
        xSemaphoreGive(s_lock);

        const TickType_t now = xTaskGetTickCount();
        atomic_store(&s_dry, empty && now - t_empty >= pdMS_TO_TICKS(DRY_MS));
        if (taken - said >= CREDIT_STEP || (taken != said && at == have) || now - t_credit >= pdMS_TO_TICKS(100)) {
            say(0, "@c %u %lu", stream, (unsigned long)taken); /* again and again: one may get lost */
            said = taken;
            t_credit = now;
        }
        if (now - t_stats >= pdMS_TO_TICKS(500)) {
            say_stats();
            t_stats = now;
        }
        if (at < have) {
            t_empty = now;
            at += softbr_a2dp_write(pcm + at, (have - at) / ch, rate, ch, 50) * ch;
        } else {
            /* The library holds up to 0.4 s more; the end is when that has gone out */
            if (ended && !told && now - t_empty >= pdMS_TO_TICKS(400)) {
                say(200, "@{\"t\":\"ended\",\"stream\":%u}", stream);
                told = true;
            }
            vTaskDelay(pdMS_TO_TICKS(run ? 2 : 10));
        }
    }
}

static bool sound_alloc(void)
{
    size_t n = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    n = n > SOUND_MAX ? SOUND_MAX : n;
    const size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t may = free_now > KEEP_FREE ? free_now - KEEP_FREE : 0;
    n = (n > may ? may : n) & ~(size_t)1023u;
    s_sound.size = n < SOUND_MIN ? SOUND_MIN : n;
    s_sound.buf = heap_caps_malloc(s_sound.size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_sound.buf) {
        s_sound.size = 0; /* then nothing is ever stored */
    }
    return s_sound.buf != NULL;
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t ucfg = {.tx_buffer_size = USB_TX, .rx_buffer_size = USB_RX};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&ucfg));
    esp_log_set_vprintf(log_line);
    s_lock = xSemaphoreCreateMutex();
    s_cmds = xQueueCreate(12, sizeof(cmd_t));
    if (!s_lock || !s_cmds) {
        abort();
    }

    softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
    cfg.device_name = "BareTooth player";
    s_init_err = softbr_a2dp_init(&cfg);
    if (s_init_err == ESP_OK) {
        softbr_a2dp_set_event_cb(on_event, NULL);
        ESP_LOGI(TAG, "backend: %s", softbr_a2dp_backend());
        if (!sound_alloc()) {
            s_init_err = ESP_ERR_NO_MEM;
        }
    }
    /* Without the radio the board still answers, so that the page can say what is wrong */
    BaseType_t ok = xTaskCreate(ctl_task, "ctl", 6144, NULL, 5, NULL);
    ok &= xTaskCreate(rx_task, "rx", 3072, NULL, 8, NULL);
    if (s_init_err == ESP_OK) {
        ok &= xTaskCreate(sound_task, "sound", 4096, NULL, 7, NULL);
    }
    if (ok != pdPASS) {
        abort();
    }
    push(&(cmd_t){.op = 'H'}); /* nonce 0: a page that is open learns that the board has started again */
    ESP_LOGI(TAG, "ready: sound buffer %u bytes, %u free", (unsigned)s_sound.size,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
