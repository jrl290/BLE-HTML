// BLE-HTML device side on ESP-IDF / NimBLE (SPEC.md).
//
// Tasks:
//   NimBLE host   GATT access and GAP callbacks. Never blocks for long: writes are copied and handed on.
//   worker        presence checks, Auth replies, on_message() for Channel messages; drops Bluetooth clients
//                 that are not authorized in time.
//   bundle        streams the page as Bundle notifications, a chunk at a time to each connection that asked;
//                 a new request from a connection cancels its running one.
//   check         one per presence check; drives the LED pattern.
// Clients: each Bluetooth connection, and each loader on the Wi-Fi route (blehtml_wifi.c), has a slot with
// its own session. Seats (Bluetooth connections plus Wi-Fi stations) are limited to max_clients, and the
// device advertises only while one is free.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blehtml.h"
#include "blehtml_priv.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "mbedtls/sha256.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

void ble_store_config_init(void);   // NimBLE's NVS store for bonds; it has no public header

static const char *TAG = "blehtml";

#define AUTH_MAX       BLEHTML_AUTH_MAX
#define CHAN_MAX       BLEHTML_CHAN_MAX
#define MAX_TOKENS     8
#define TOKEN_LEN      16
#define PIN_MAX        8
#define TIMING_CYCLES  4
#define ADV_NAME_MAX       29          // 31-byte scan response minus the field header

// 7ddf01xx-0caa-49d0-97c5-47b9d74b27cf, bytes in NimBLE's (little-endian) order
#define BLEHTML_UUID(lo) \
    BLE_UUID128_INIT(0xcf, 0x27, 0x4b, 0xd7, 0xb9, 0x47, 0xc5, 0x97, 0xd0, 0x49, 0xaa, 0x0c, (lo), 0x01, 0xdf, 0x7d)

static const ble_uuid128_t uuid_service = BLEHTML_UUID(0x00);
static const ble_uuid128_t uuid_info = BLEHTML_UUID(0x01);
static const ble_uuid128_t uuid_bundle = BLEHTML_UUID(0x02);
static const ble_uuid128_t uuid_auth = BLEHTML_UUID(0x03);
static const ble_uuid128_t uuid_chan = BLEHTML_UUID(0x04);

// ------------------------------------------------------------------------------------------ state

static blehtml_config_t cfg;
static char name_json[ADV_NAME_MAX + 1];       // cfg.name without characters that need escaping in JSON
static char device_id[13];
static char sha_hex[65];
static uint8_t own_addr_type;
static int64_t pairing_from_us;            // the pairing window opens here: start, or the end of a lock-out found at start

static uint16_t h_info, h_bundle, h_auth, h_chan;
static blehtml_wifi_out_t wifi_out;
static volatile bool synced;               // the host is in sync with the controller

typedef struct {
    uint8_t *buf;
    size_t max, len;
    uint8_t expect;
    bool dropping;
} reasm_t;

// One client's slot. A session is one Bluetooth connection, or one loader on Wi-Fi. epoch goes up when a
// session starts or ends in the slot, so events, replies and handles of an ended session are recognised
// and dropped.
typedef struct {
    bool used;                     // under slots_lock, like tr, conn and epoch
    blehtml_tr_t tr;
    uint16_t conn;                 // Bluetooth: the connection
    volatile uint32_t epoch;
    volatile uint32_t auth_epoch;  // the session that is authorized
    int64_t since_us;              // when the session started
    uint32_t expired_epoch;        // worker: the session it dropped for not being authorized in time
    bool told;                     // worker: on_client(true) was called for the session
    volatile bool sub_auth, sub_chan;
    uint8_t seq_auth, seq_chan;    // outgoing fragment numbers (under tx_lock)
    uint32_t seq_epoch;
    reasm_t auth_in, chan_in;      // NimBLE host task
    uint32_t bundle_at, bundle_end, bundle_gen;   // the part of the bundle still to send (under bundle_mux)
} client_t;

static client_t *clients;
static int nslots;                         // cfg.max_clients
static SemaphoreHandle_t slots_lock;       // slots taken and freed, seats
static int seats, ble_conns;               // seats: Bluetooth connections plus Wi-Fi stations
static void (*seats_hook)(void);
static portMUX_TYPE bundle_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t bundle_handle;

#define AUTHORIZED(i) (clients[i].used && clients[i].auth_epoch == clients[i].epoch)

static int work_slot;                      // worker task: the client of the event being handled
static uint32_t work_epoch;                // worker task: its session

static SemaphoreHandle_t tx_lock;          // one framed message at a time
static QueueHandle_t work_q;

static int failures;
static int64_t locked_until_us;
static uint8_t tokens[MAX_TOKENS][TOKEN_LEN];
static int ntokens;

typedef enum { CHECK_NONE, CHECK_PIN, CHECK_TIMING } check_kind_t;
static volatile check_kind_t check;        // set by the worker
static volatile int check_slot;            // the client whose loader started the check
static volatile uint32_t check_epoch;      // and its session
static volatile uint32_t check_gen;        // bumped when a check starts or is abandoned
static uint8_t pin[PIN_MAX];
static int pin_len;
static int pin_round;                      // worker task: the digit being shown or answered, from 0
static bool pin_wrong;                     // worker task: an earlier digit was answered wrongly
static int64_t edges[2 * TIMING_CYCLES];   // written by the check task
static int nedges;
static struct {
    bool press;
    int64_t t;
} events[2 * TIMING_CYCLES + 4];           // worker task only
static int nevents;

typedef blehtml_ev_t ev_kind_t;

typedef struct {
    ev_kind_t kind;
    int slot;
    uint32_t epoch, gen;
    int64_t t;
    uint8_t *data;
    size_t len;
} ev_t;

static void advertise(void);
static void adv_update(void);

// ------------------------------------------------------------------------------------------ helpers

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void to_hex(const uint8_t *b, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[b[i] >> 4];
        out[2 * i + 1] = digits[b[i] & 15];
    }
    out[2 * n] = 0;
}

static bool from_hex(const char *s, uint8_t *out, size_t n)
{
    if (!s || strlen(s) != 2 * n) return false;
    for (size_t i = 0; i < 2 * n; i++) {
        char c = s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return false;
        if (i & 1) out[i / 2] |= v;
        else out[i / 2] = v << 4;
    }
    return true;
}

static int retry_s(void)
{
    int64_t left = locked_until_us - esp_timer_get_time();
    return left > 0 ? (int)((left + 999999) / 1000000) : 0;
}

static bool pairing_open(void)
{
    return cfg.pairing_window_s == 0 ||
           esp_timer_get_time() - pairing_from_us < (int64_t)cfg.pairing_window_s * 1000000;
}

// Lock-out after the 3rd failure in a row: 60 s, doubling with each further failure, at most 1 hour.
static int lock_s(int n_failures)
{
    if (n_failures < 3) return 0;
    int n = n_failures - 3 < 6 ? n_failures - 3 : 6;
    int s = 60 << n;
    return s > 3600 ? 3600 : s;
}

// Fragment reassembly (SPEC.md section 5). True when r->buf holds a whole message of r->len bytes.
static bool reasm_push(reasm_t *r, const uint8_t *f, size_t n)
{
    if (n < 1) return false;
    uint8_t seq = f[0] & 0x7f;
    bool last = f[0] & 0x80;
    if (seq != r->expect) {        // a gap: start over with this fragment
        r->len = 0;
        r->dropping = false;
    }
    r->expect = (seq + 1) & 0x7f;
    if (!r->dropping && r->len + (n - 1) <= r->max) {
        memcpy(r->buf + r->len, f + 1, n - 1);
        r->len += n - 1;
    } else {                       // too long: drop the rest of this message
        r->dropping = true;
        r->len = 0;
    }
    if (!last) return false;
    bool whole = !r->dropping;
    r->dropping = false;
    if (!whole) r->len = 0;
    return whole;
}

static void reasm_reset(reasm_t *r)
{
    r->len = 0;
    r->expect = 0;
    r->dropping = false;
}

// Hands an event for the client's session to the worker. data is copied.
static void post(int slot, uint32_t epoch, ev_kind_t kind, const uint8_t *data, size_t len, int64_t t, uint32_t gen)
{
    ev_t ev = { .kind = kind, .slot = slot, .epoch = epoch, .gen = gen, .t = t, .len = len };
    if (len) {
        ev.data = malloc(len);
        if (!ev.data) {
            ESP_LOGW(TAG, "no memory for a %u-byte message; dropped", (unsigned)len);
            return;
        }
        memcpy(ev.data, data, len);
    }
    if (xQueueSend(work_q, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "worker queue full; event %d dropped", kind);
        free(ev.data);
    }
}

// ------------------------------------------------------------------------------------------ clients

// The handle carries the slot and the low 24 bits of its session's epoch.
static blehtml_client_t handle_of(int slot, uint32_t epoch)
{
    return (epoch & 0xffffff) << 8 | (uint32_t)(slot + 1);
}

// The slot of a client whose session is still current, with that session's epoch; -1 otherwise.
static int slot_of(blehtml_client_t h, uint32_t *epoch)
{
    int i = (int)(h & 0xff) - 1;
    if (i < 0 || i >= nslots) return -1;
    uint32_t e = clients[i].epoch;
    if (!clients[i].used || (h >> 8) != (e & 0xffffff)) return -1;
    if (epoch) *epoch = e;
    return i;
}

static void seats_changed(void)
{
    adv_update();
    if (seats_hook) seats_hook();
}

// Under slots_lock. A free slot for a new session; -1 when there is none.
static int slot_new(blehtml_tr_t tr, uint16_t conn)
{
    for (int i = 0; i < nslots; i++) {
        client_t *c = &clients[i];
        if (c->used) continue;
        c->used = true;
        c->tr = tr;
        c->conn = conn;
        c->epoch++;
        c->since_us = esp_timer_get_time();
        c->sub_auth = c->sub_chan = false;
        reasm_reset(&c->auth_in);
        reasm_reset(&c->chan_in);
        return i;
    }
    return -1;
}

// Under slots_lock. Ends the slot's session; returns its epoch.
static uint32_t slot_free(int i)
{
    client_t *c = &clients[i];
    uint32_t e = c->epoch;
    c->used = false;
    c->epoch++;                    // also ends the authorization (AUTHORIZED())
    c->conn = BLE_HS_CONN_HANDLE_NONE;
    c->sub_auth = c->sub_chan = false;
    portENTER_CRITICAL(&bundle_mux);
    c->bundle_end = 0;
    c->bundle_gen++;
    portEXIT_CRITICAL(&bundle_mux);
    return e;
}

// NimBLE host task. The slot of a Bluetooth connection; with create, a new one for a connection not seen
// before, which takes a seat. -1 when there is none; a connection that finds the device full is dropped.
static int ble_slot(uint16_t conn, bool create)
{
    xSemaphoreTake(slots_lock, portMAX_DELAY);
    for (int i = 0; i < nslots; i++) {
        if (clients[i].used && clients[i].tr == TR_BLE && clients[i].conn == conn) {
            xSemaphoreGive(slots_lock);
            return i;
        }
    }
    int i = -1;
    bool full = false;
    struct ble_gap_conn_desc d;
    if (create && ble_gap_conn_find(conn, &d) == 0) {
        if (seats < nslots) i = slot_new(TR_BLE, conn);
        if (i >= 0) {
            seats++;
            ble_conns++;
        } else {
            full = true;
        }
    }
    uint32_t e = i >= 0 ? clients[i].epoch : 0;
    xSemaphoreGive(slots_lock);
    if (i >= 0) {
        post(i, e, EV_CONNECT, NULL, 0, 0, 0);
        seats_changed();
    }
    if (full) {
        ESP_LOGW(TAG, "connection %u: all %d seats taken; dropped", conn, nslots);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    return i;
}

// NimBLE host task: a Bluetooth connection ended.
static void ble_slot_end(uint16_t conn)
{
    int slot = -1;
    uint32_t e = 0;
    xSemaphoreTake(slots_lock, portMAX_DELAY);
    for (int i = 0; i < nslots; i++) {
        if (clients[i].used && clients[i].tr == TR_BLE && clients[i].conn == conn) slot = i;
    }
    if (slot >= 0) {
        e = slot_free(slot);
        seats--;
        ble_conns--;
    }
    xSemaphoreGive(slots_lock);
    if (slot >= 0) {
        post(slot, e, EV_DISCONNECT, NULL, 0, 0, 0);
        seats_changed();
    }
}

// ------------------------------------------------------------------------------------------ sending

// One notification. Waits (up to 2 s) while the stack has no buffer for it.
static int notify(uint16_t conn, uint16_t handle, const uint8_t *data, uint16_t len)
{
    for (int tries = 0; tries < 400; tries++) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
        if (om) {
            int rc = ble_gatts_notify_custom(conn, handle, om);   // frees om whatever happens
            if (rc != BLE_HS_ENOMEM && rc != BLE_HS_EBUSY) return rc;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return BLE_HS_ETIMEOUT;
}

// Bytes in one notification: ATT_MTU - 3, but never more than 512, the largest attribute value ATT allows.
// Android drops longer ones ("value.len larger than GATT_MAX_ATTR_LEN, discard" in logcat, Pixel 5 at MTU 517).
static uint16_t notify_room(uint16_t conn)
{
    uint16_t mtu = ble_att_mtu(conn);
    uint16_t room = mtu > 23 ? mtu - 3 : 20;
    return room > 512 ? 512 : room;
}

// A framed message to a Bluetooth client's session. BLE_HS_ENOTCONN when that session has ended.
static int send_framed(int slot, uint32_t epoch, uint16_t handle, bool chan, const uint8_t *msg, size_t len)
{
    static uint8_t frag[AUTH_MAX + 1];
    client_t *c = &clients[slot];
    xSemaphoreTake(tx_lock, portMAX_DELAY);
    uint16_t conn = c->conn;
    if (!c->used || c->epoch != epoch) {
        xSemaphoreGive(tx_lock);
        return BLE_HS_ENOTCONN;
    }
    if (c->seq_epoch != epoch) {
        c->seq_epoch = epoch;
        c->seq_auth = c->seq_chan = 0;
    }
    uint8_t *seq = chan ? &c->seq_chan : &c->seq_auth;
    size_t room = notify_room(conn);
    if (room > sizeof frag) room = sizeof frag;
    room -= 1;
    size_t at = 0;
    int rc;
    do {
        size_t n = len - at < room ? len - at : room;
        memcpy(frag + 1, msg + at, n);
        at += n;
        frag[0] = (*seq & 0x7f) | (at >= len ? 0x80 : 0);
        *seq = (*seq + 1) & 0x7f;
        rc = notify(conn, handle, frag, n + 1);
    } while (rc == 0 && at < len);
    xSemaphoreGive(tx_lock);
    return rc;
}

// An Auth message to a client's session.
static void auth_send(int slot, uint32_t epoch, const char *fmt, ...)
{
    char text[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (n <= 0 || n >= (int)sizeof text) return;
    client_t *c = &clients[slot];
    if (!c->used || c->epoch != epoch) return;
    if (c->tr == TR_WIFI) {
        if (wifi_out) wifi_out(handle_of(slot, epoch), 'A', (const uint8_t *)text, n);
    } else if (c->sub_auth) {
        send_framed(slot, epoch, h_auth, false, (const uint8_t *)text, n);
    }
}

// To the loader of the event being handled (work_slot, work_epoch).
#define auth_reply(...) auth_send(work_slot, work_epoch, __VA_ARGS__)

static void auth_error(const char *code)
{
    auth_reply("{\"op\":\"error\",\"error\":\"%s\",\"retry_s\":%d}", code, retry_s());
}

// ------------------------------------------------------------------------------------------ tokens

static void load_tokens(void)
{
    nvs_handle_t h;
    size_t size = sizeof tokens;
    if (nvs_open("blehtml", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_blob(h, "tokens", tokens, &size) == ESP_OK) ntokens = size / TOKEN_LEN;
    nvs_close(h);
}

static void store_token(const uint8_t *t)
{
    memmove(tokens[1], tokens[0], (MAX_TOKENS - 1) * TOKEN_LEN);   // newest first, the oldest drops off
    memcpy(tokens[0], t, TOKEN_LEN);
    if (ntokens < MAX_TOKENS) ntokens++;
    nvs_handle_t h;
    if (nvs_open("blehtml", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS unavailable: the token only lasts until restart");
        return;
    }
    if (nvs_set_blob(h, "tokens", tokens, ntokens * TOKEN_LEN) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGW(TAG, "could not save the token");
    }
    nvs_close(h);
}

// The failure count is kept in NVS, so that unplugging the device does not give a guesser new tries.
static void save_failures(void)
{
    nvs_handle_t h;
    if (nvs_open("blehtml", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "failures", failures > 255 ? 255 : failures) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGW(TAG, "could not save the failure count");
    }
    nvs_close(h);
}

// At start: a device that was locked when it lost power is locked again for the full time (it has no
// clock to tell how long it was off), and its pairing window opens when that lock-out ends.
static void load_failures(void)
{
    nvs_handle_t h;
    uint8_t n = 0;
    if (nvs_open("blehtml", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "failures", &n);
        nvs_close(h);
    }
    failures = n;
    int64_t now = esp_timer_get_time();
    locked_until_us = failures >= 3 ? now + (int64_t)lock_s(failures) * 1000000 : 0;
    pairing_from_us = failures >= 3 ? locked_until_us : now;
}

static bool token_known(const char *hex)
{
    uint8_t t[TOKEN_LEN];
    if (!from_hex(hex, t, TOKEN_LEN)) return false;
    for (int i = 0; i < ntokens; i++) {
        if (memcmp(tokens[i], t, TOKEN_LEN) == 0) return true;
    }
    return false;
}

// ------------------------------------------------------------------------------------------ presence checks

static void set_authorized(void)
{
    client_t *c = &clients[work_slot];
    if (!c->used || c->epoch != work_epoch) return;
    c->auth_epoch = work_epoch;    // void if the session ends meanwhile: the slot's epoch moves on
    if (!c->told) {
        c->told = true;
        if (cfg.on_client) cfg.on_client(handle_of(work_slot, work_epoch), true);
    }
}

static void result(bool ok)
{
    if (ok) {
        if (failures) {
            failures = 0;
            save_failures();
        }
        if (clients[work_slot].tr == TR_WIFI) {
            // No token over Wi-Fi: the network is open, so anyone in range could read it and use it over
            // Bluetooth. The authorization lasts until the session ends.
            set_authorized();
            auth_reply("{\"op\":\"result\",\"ok\":true}");
            return;
        }
        uint8_t t[TOKEN_LEN];
        char hex[2 * TOKEN_LEN + 1];
        esp_fill_random(t, sizeof t);
        store_token(t);
        to_hex(t, sizeof t, hex);
        set_authorized();
        auth_reply("{\"op\":\"result\",\"ok\":true,\"token\":\"%s\"}", hex);
        return;
    }
    failures++;
    save_failures();
    if (failures >= 3) locked_until_us = esp_timer_get_time() + (int64_t)lock_s(failures) * 1000000;
    auth_reply("{\"op\":\"result\",\"ok\":false,\"retry_s\":%d}", retry_s());
}

// Waits ms; false as soon as the check is abandoned or moves on (checked every 50 ms).
static bool wait_ms(uint32_t gen, int ms)
{
    for (; ms > 0 && gen == check_gen; ms -= 50) vTaskDelay(pdMS_TO_TICKS(ms < 50 ? ms : 50));
    return gen == check_gen;
}

static void check_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    if (check == CHECK_PIN) {
        // One digit as blinks; the worker starts the next one when the loader answers this one.
        int n = pin[pin_round];
        bool go = wait_ms(gen, 1000);
        for (int i = 0; go && i < n; i++) {
            cfg.led(true);
            go = wait_ms(gen, 300);
            cfg.led(false);
            go = go && wait_ms(gen, 300);
        }
        if (go) post(check_slot, check_epoch, EV_SHOWN, NULL, 0, 0, gen);
    } else {
        // Further apart than the 0.8 s a press or release may lag its edge (timing_ok), so a press that
        // is not timed from the LED matches at most one choice: a guess passes once in 3^8.
        static const int period_ms[] = { 1000, 2000, 3000 };
        bool go = wait_ms(gen, 1500);
        for (int c = 0; go && c < TIMING_CYCLES; c++) {
            cfg.led(true);
            edges[2 * c] = esp_timer_get_time();
            go = wait_ms(gen, period_ms[esp_random() % 3]);
            cfg.led(false);
            edges[2 * c + 1] = esp_timer_get_time();
            go = go && wait_ms(gen, period_ms[esp_random() % 3]);
        }
        go = go && wait_ms(gen, 400);   // with the last off period: >= 1 s for the last release
        if (go) post(check_slot, check_epoch, EV_TIMING_DONE, NULL, 0, 0, gen);
    }
    cfg.led(false);
    vTaskDelete(NULL);
}

static void abandon_check(void)
{
    if (check == CHECK_PIN && cfg.show_pin) cfg.show_pin(NULL);
    check = CHECK_NONE;
    check_gen++;
}

// Starts the LED pattern for the check (for a blinked PIN, the current digit). A pattern still running
// stops within 50 ms, since the new generation ends its waits.
static void run_pattern(void)
{
    uint32_t gen = ++check_gen;
    if (xTaskCreate(check_task, "blehtml_led", 3072, (void *)(uintptr_t)gen, 5, NULL) != pdPASS) {
        abandon_check();
        auth_error("busy");
    }
}

static void start_check(check_kind_t kind)
{
    check = kind;
    check_slot = work_slot;
    check_epoch = work_epoch;
    if (kind == CHECK_TIMING) {
        nevents = 0;
        nedges = 2 * TIMING_CYCLES;
        auth_reply("{\"op\":\"started\",\"method\":\"led-timing\",\"cycles\":%d}", TIMING_CYCLES);
        run_pattern();
        return;
    }
    // Blinked digits are 2-9: a single blink is easy to miss. On a screen they are 1-9, the loader's keypad.
    bool screen = cfg.show_pin != NULL;
    char text[PIN_MAX + 1];
    pin_len = cfg.pin_digits ? cfg.pin_digits : screen ? 6 : 3;
    for (int i = 0; i < pin_len; i++) {
        pin[i] = screen ? 1 + esp_random() % 9 : 2 + esp_random() % 8;
        text[i] = '0' + pin[i];
    }
    text[pin_len] = 0;
#ifdef BLEHTML_TEST_LOG_PIN
    // Test builds only, so that a test can type the PIN in: anyone with the console would pass the check.
    ESP_LOGW(TAG, "test build: PIN %s", text);
#endif
    pin_round = 0;
    pin_wrong = false;
    auth_reply("{\"op\":\"started\",\"method\":\"pin\",\"digits\":%d,\"shows\":\"%s\"}", pin_len,
               screen ? "display" : "blinks");
    if (screen) {
        cfg.show_pin(text);
        auth_reply("{\"op\":\"shown\",\"round\":1}");
    } else {
        run_pattern();
    }
}

// Presses 0.1-0.9 s after each LED-on edge, releases 0.1-0.9 s after each LED-off edge, alternating.
static bool timing_ok(void)
{
    if (nevents != nedges) return false;
    for (int i = 0; i < nedges; i++) {
        if (events[i].press != (i % 2 == 0)) return false;
        int64_t d = events[i].t - edges[i];
        if (d < 100000 || d > 900000) return false;
    }
    return true;
}

static const char *json_str(const cJSON *j, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void handle_auth(const uint8_t *data, size_t len, int64_t t)
{
    cJSON *j = cJSON_ParseWithLength((const char *)data, len);
    if (!j) return;
    const char *op = json_str(j, "op");
    if (!op) {
        cJSON_Delete(j);
        return;
    }
    bool ble = clients[work_slot].tr == TR_BLE;
    bool checking = check_slot == work_slot && check_epoch == work_epoch;   // this client's check
    if (!strcmp(op, "token")) {
        bool ok = ble && token_known(json_str(j, "token"));   // tokens never travel over Wi-Fi
        if (ok) set_authorized();
        auth_reply("{\"op\":\"token\",\"ok\":%s}", ok ? "true" : "false");
    } else if (!strcmp(op, "start")) {
        const char *m = json_str(j, "method");
        bool pin_ok = m && !strcmp(m, "pin") && (cfg.auth & BLEHTML_AUTH_PIN);
        bool timing = m && !strcmp(m, "led-timing") && (cfg.auth & BLEHTML_AUTH_LED_TIMING) && cfg.led;
        // A loader that gave up waiting for "started" asks again; its old check goes, with no verdict on it.
        if (check != CHECK_NONE && checking) abandon_check();
        if (check != CHECK_NONE) auth_error("busy");          // one LED or screen: one check at a time
        else if (retry_s() > 0) auth_error("locked");
        else if (ble && !pairing_open()) auth_error("pairing-closed");
        else if (pin_ok) start_check(CHECK_PIN);
        else if (timing) start_check(CHECK_TIMING);
        else auth_error("unknown-method");
    } else if (!strcmp(op, "answer") && check == CHECK_PIN && checking) {
        // One digit at a time, and no verdict until the last: a wrong digit only shows in the result.
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "digit");
        if (!cJSON_IsNumber(d) || d->valueint != pin[pin_round]) pin_wrong = true;
        if (++pin_round == pin_len) {
            abandon_check();
            result(!pin_wrong);
        } else if (cfg.show_pin) {
            auth_reply("{\"op\":\"shown\",\"round\":%d}", pin_round + 1);
        } else {
            run_pattern();               // also stops this digit if it is still blinking
        }
    } else if ((!strcmp(op, "press") || !strcmp(op, "release")) && check == CHECK_TIMING && checking) {
        if (nevents < (int)(sizeof events / sizeof events[0])) {
            events[nevents].press = !strcmp(op, "press");
            events[nevents].t = t;
            nevents++;
        }
    }
    cJSON_Delete(j);
}

// Drops Bluetooth clients that were not authorized within BLEHTML_UNAUTH_S of connecting, after telling
// their loader why. The Wi-Fi route does the same for its stations.
static void expire_clients(void)
{
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (cfg.auth == 0 || now - last < 1000000) return;
    last = now;
    for (int i = 0; i < nslots; i++) {
        client_t *c = &clients[i];
        uint32_t e = c->epoch;
        if (!c->used || c->tr != TR_BLE || AUTHORIZED(i) || c->expired_epoch == e) continue;
        if (now - c->since_us < (int64_t)BLEHTML_UNAUTH_S * 1000000) continue;
        c->expired_epoch = e;
        uint16_t conn = c->conn;
        ESP_LOGI(TAG, "connection %u not authorized after %d s; dropped", conn, BLEHTML_UNAUTH_S);
        if (check != CHECK_NONE && check_slot == i && check_epoch == e) abandon_check();
        auth_send(i, e, "{\"op\":\"error\",\"error\":\"expired\",\"retry_s\":%d}", retry_s());
        vTaskDelay(pdMS_TO_TICKS(200));                // for the error to go out first
        if (c->used && c->epoch == e) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static void worker_task(void *arg)
{
    for (;;) {
        ev_t ev;
        if (xQueueReceive(work_q, &ev, pdMS_TO_TICKS(1000)) != pdTRUE) {
            expire_clients();
            continue;
        }
        work_slot = ev.slot;
        work_epoch = ev.epoch;
        client_t *c = &clients[ev.slot];
        bool current = c->used && c->epoch == ev.epoch;
        switch (ev.kind) {
        case EV_CONNECT:
            if (current && cfg.auth == 0) set_authorized();
            break;
        case EV_DISCONNECT:
            // Events of a session come before the DISCONNECT that ends it, and those of the slot's next
            // session after it, so told still belongs to the session that ended.
            if (check != CHECK_NONE && check_slot == ev.slot && check_epoch == ev.epoch) abandon_check();
            if (c->told) {
                c->told = false;
                if (cfg.on_client) cfg.on_client(handle_of(ev.slot, ev.epoch), false);
            }
            break;
        case EV_AUTH:
            if (current) handle_auth(ev.data, ev.len, ev.t);
            break;
        case EV_CHAN:
            if (current && AUTHORIZED(ev.slot) && cfg.on_message) cfg.on_message(handle_of(ev.slot, ev.epoch), ev.data, ev.len);
            break;
        case EV_REFUSED:
            if (current) auth_error("not-authorized");
            break;
        case EV_SHOWN:
            if (current && check == CHECK_PIN && ev.gen == check_gen) auth_reply("{\"op\":\"shown\",\"round\":%d}", pin_round + 1);
            break;
        case EV_TIMING_DONE:
            if (current && check == CHECK_TIMING && ev.gen == check_gen) {
                abandon_check();
                result(timing_ok());
            }
            break;
        }
        free(ev.data);
        expire_clients();
    }
}

// ------------------------------------------------------------------------------------------ bundle

// Sends whether or not this connection has seen the loader subscribe: a central that is already bonded (macOS)
// does not write the CCCD again, and NimBLE restores the stored one only once the link is encrypted, which
// Bundle does not require. The request itself says the loader is listening.
// One chunk to each connection in turn, so that one long transfer does not hold up the others.
static void bundle_task(void *arg)
{
    static uint8_t chunk[4 + AUTH_MAX];
    for (;;) {
        bool sent = false;
        for (int i = 0; i < nslots; i++) {
            client_t *c = &clients[i];
            portENTER_CRITICAL(&bundle_mux);
            uint32_t at = c->bundle_at, end = c->bundle_end, gen = c->bundle_gen;
            uint16_t conn = c->conn;
            portEXIT_CRITICAL(&bundle_mux);
            if (at >= end || conn == BLE_HS_CONN_HANDLE_NONE) continue;
            uint32_t room = notify_room(conn) - 4;
            if (room > AUTH_MAX) room = AUTH_MAX;
            uint32_t n = end - at < room ? end - at : room;
            put32(chunk, at);
            memcpy(chunk + 4, cfg.bundle + at, n);
            int rc = notify(conn, h_bundle, chunk, n + 4);
            bool ok = rc == 0;
            if (!ok) ESP_LOGW(TAG, "bundle: a %u-byte chunk to connection %u was not sent (%d)", (unsigned)(n + 4), conn, rc);
            portENTER_CRITICAL(&bundle_mux);
            if (c->bundle_gen == gen) {        // no new request meanwhile
                if (ok) c->bundle_at = at + n;
                else c->bundle_end = 0;
            }
            portEXIT_CRITICAL(&bundle_mux);
            sent = true;
        }
        if (!sent) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

// ------------------------------------------------------------------------------------------ GATT

static int build_info(char *out, size_t size, blehtml_tr_t tr)
{
    char auth[40] = "";
    if (cfg.auth & BLEHTML_AUTH_PIN) strcat(auth, "\"pin\"");
    if (cfg.auth & BLEHTML_AUTH_LED_TIMING) strcat(auth, *auth ? ",\"led-timing\"" : "\"led-timing\"");
    return snprintf(out, size,
                    "{\"blehtml\":1,\"id\":\"%s\",\"name\":\"%s\",\"bundle\":{\"size\":%u,\"sha256\":\"%s\","
                    "\"encoding\":\"%s\"},\"auth\":[%s],\"pairing\":%s,\"retry_s\":%d}",
                    device_id, name_json, (unsigned)cfg.bundle_size, sha_hex, cfg.bundle_gzip ? "gzip" : "identity",
                    auth, tr == TR_WIFI || pairing_open() ? "true" : "false", retry_s());
}

static int access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    int slot = ble_slot(conn_handle, true);      // requests can come before the CONNECT event (see gap_event)
    if (slot < 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
    client_t *c = &clients[slot];
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (attr_handle != h_info) return BLE_ATT_ERR_READ_NOT_PERMITTED;
        char info[AUTH_MAX];
        int n = build_info(info, sizeof info, TR_BLE);
        if (n <= 0 || n >= (int)sizeof info) return BLE_ATT_ERR_UNLIKELY;
        return os_mbuf_append(ctxt->om, info, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;

    int64_t now = esp_timer_get_time();          // press/release are timed here, as they arrive
    static uint8_t frag[AUTH_MAX];               // host task only
    uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, frag, sizeof frag, &n) != 0) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;

    if (attr_handle == h_bundle) {
        if (n < 4) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        uint32_t offset = get32(frag), length = n >= 8 ? get32(frag + 4) : 0, size = cfg.bundle_size;
        portENTER_CRITICAL(&bundle_mux);
        c->bundle_at = offset;
        c->bundle_end = length && offset + length < size ? offset + length : size;
        c->bundle_gen++;
        portEXIT_CRITICAL(&bundle_mux);
        xTaskNotifyGive(bundle_handle);
        return 0;
    }
    if (attr_handle == h_auth) {
        if (reasm_push(&c->auth_in, frag, n)) {
            post(slot, c->epoch, EV_AUTH, c->auth_in.buf, c->auth_in.len, now, 0);
            c->auth_in.len = 0;
        }
        return 0;
    }
    if (attr_handle == h_chan) {
        if (reasm_push(&c->chan_in, frag, n)) {
            if (AUTHORIZED(slot)) post(slot, c->epoch, EV_CHAN, c->chan_in.buf, c->chan_in.len, now, 0);
            else post(slot, c->epoch, EV_REFUSED, NULL, 0, now, 0);
            c->chan_in.len = 0;
        }
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static struct ble_gatt_chr_def chrs[] = {
    { .uuid = &uuid_info.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_READ, .val_handle = &h_info },
    { .uuid = &uuid_bundle.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
      .val_handle = &h_bundle },
    { .uuid = &uuid_auth.u, .access_cb = access_cb, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
      .val_handle = &h_auth },
    { .uuid = &uuid_chan.u, .access_cb = access_cb,
      .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY, .val_handle = &h_chan },
    { 0 },
};

static const struct ble_gatt_svc_def svcs[] = {
    { .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &uuid_service.u, .characteristics = chrs },
    { 0 },
};

// ------------------------------------------------------------------------------------------ GAP

static int gap_event(struct ble_gap_event *e, void *arg)
{
    switch (e->type) {
    // ESP-IDF's NimBLE reports CONNECT to a peripheral only after reading the central's version and
    // features. By then a bonded central (macOS) has already encrypted the link, NimBLE has restored its
    // subscriptions (SUBSCRIBE events below), and it may have made GATT requests. So a connection gets its
    // slot from whichever of these comes first.
    case BLE_GAP_EVENT_CONNECT:
        if (e->connect.status == 0) ble_slot(e->connect.conn_handle, true);
        adv_update();              // advertising ended with the connection; it goes on while seats are free
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ble_slot_end(e->disconnect.conn.conn_handle);
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        adv_update();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE: {
        if (e->subscribe.reason == BLE_GAP_SUBSCRIBE_REASON_TERM) break;   // the connection is going
        int slot = ble_slot(e->subscribe.conn_handle, true);
        if (slot < 0) break;
        if (e->subscribe.attr_handle == h_auth) clients[slot].sub_auth = e->subscribe.cur_notify;
        else if (e->subscribe.attr_handle == h_chan) clients[slot].sub_chan = e->subscribe.cur_notify;
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // The phone forgot the bond and pairs again: drop ours and let it.
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(e->repeat_pairing.conn_handle, &d) == 0) ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        break;
    }
    return 0;
}

// Advertises while a seat and a NimBLE connection are free.
static bool adv_room(void)
{
    return seats < nslots && ble_conns < CONFIG_BT_NIMBLE_MAX_CONNECTIONS;
}

static void advertise(void)
{
    if (!synced || !adv_room()) return;
    struct ble_hs_adv_fields adv = { 0 };
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.uuids128 = &uuid_service;
    adv.num_uuids128 = 1;
    adv.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&adv);
    if (rc == 0) {
        struct ble_hs_adv_fields rsp = { 0 };
        rsp.name = (const uint8_t *)cfg.name;
        rsp.name_len = strlen(cfg.name) < ADV_NAME_MAX ? strlen(cfg.name) : ADV_NAME_MAX;
        rsp.name_is_complete = strlen(cfg.name) <= ADV_NAME_MAX;
        rc = ble_gap_adv_rsp_set_fields(&rsp);
    }
    if (rc == 0) {
        struct ble_gap_adv_params p = { .conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN };
        rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    }
    // ENOMEM: a connection NimBLE has not reported yet holds its last connection slot. Advertising
    // starts again when a seat comes free.
    if (rc != 0 && rc != BLE_HS_EALREADY && rc != BLE_HS_ENOMEM) ESP_LOGE(TAG, "advertising failed: %d", rc);
}

static void adv_update(void)
{
    if (!synced) return;
    if (adv_room()) advertise();
    else ble_gap_adv_stop();
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &own_addr_type);
    synced = true;
    adv_update();
}

static void on_reset(int reason)
{
    ESP_LOGE(TAG, "NimBLE host reset, reason %d", reason);
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// ------------------------------------------------------------------------------------------ public

static bool ready(int slot)
{
    client_t *c = &clients[slot];
    return AUTHORIZED(slot) && (c->tr == TR_WIFI || c->sub_chan);
}

static esp_err_t send_to(int slot, uint32_t epoch, const void *data, size_t len)
{
    if (clients[slot].tr == TR_WIFI) {
        if (!wifi_out) return ESP_ERR_INVALID_STATE;
        wifi_out(handle_of(slot, epoch), 'C', data, len);
        return ESP_OK;
    }
    int rc = send_framed(slot, epoch, h_chan, true, data, len);
    return rc == 0 ? ESP_OK : rc == BLE_HS_ENOTCONN ? ESP_ERR_INVALID_STATE : ESP_FAIL;
}

bool blehtml_ready(blehtml_client_t client)
{
    int i = slot_of(client, NULL);
    return i >= 0 && ready(i);
}

esp_err_t blehtml_send(blehtml_client_t client, const void *data, size_t len)
{
    if (len > CHAN_MAX) return ESP_ERR_INVALID_SIZE;
    uint32_t e;
    int i = slot_of(client, &e);
    if (i < 0 || !ready(i)) return ESP_ERR_INVALID_STATE;
    return send_to(i, e, data, len);
}

esp_err_t blehtml_send_all(const void *data, size_t len)
{
    if (len > CHAN_MAX) return ESP_ERR_INVALID_SIZE;
    bool tried = false, sent = false;
    for (int i = 0; i < nslots; i++) {
        uint32_t e = clients[i].epoch;
        if (!ready(i)) continue;
        tried = true;
        if (send_to(i, e, data, len) == ESP_OK) sent = true;
    }
    return !tried ? ESP_ERR_INVALID_STATE : sent ? ESP_OK : ESP_FAIL;
}

// ------------------------------------------------------------------------------------------ for blehtml_wifi.c

static bool started;

const blehtml_config_t *blehtml_config(void)
{
    return started ? &cfg : NULL;
}

bool blehtml_seat_take(void)
{
    xSemaphoreTake(slots_lock, portMAX_DELAY);
    bool ok = seats < nslots;
    if (ok) seats++;
    xSemaphoreGive(slots_lock);
    if (ok) seats_changed();
    return ok;
}

void blehtml_seat_give(void)
{
    xSemaphoreTake(slots_lock, portMAX_DELAY);
    if (seats > 0) seats--;
    xSemaphoreGive(slots_lock);
    seats_changed();
}

bool blehtml_seats_full(void)
{
    return seats >= nslots;
}

void blehtml_set_seats_hook(void (*hook)(void))
{
    seats_hook = hook;
}

blehtml_client_t blehtml_client_open(void)
{
    xSemaphoreTake(slots_lock, portMAX_DELAY);
    int i = slot_new(TR_WIFI, BLE_HS_CONN_HANDLE_NONE);
    uint32_t e = i >= 0 ? clients[i].epoch : 0;
    xSemaphoreGive(slots_lock);
    if (i < 0) return 0;
    post(i, e, EV_CONNECT, NULL, 0, 0, 0);
    return handle_of(i, e);
}

void blehtml_client_close(blehtml_client_t client)
{
    uint32_t e = 0;
    xSemaphoreTake(slots_lock, portMAX_DELAY);
    int i = slot_of(client, NULL);
    if (i >= 0) e = slot_free(i);
    xSemaphoreGive(slots_lock);
    if (i >= 0) post(i, e, EV_DISCONNECT, NULL, 0, 0, 0);
}

bool blehtml_authorized(blehtml_client_t client)
{
    int i = slot_of(client, NULL);
    return i >= 0 && AUTHORIZED(i);
}

void blehtml_post(blehtml_client_t client, blehtml_ev_t kind, const uint8_t *data, size_t len, int64_t t)
{
    uint32_t e;
    int i = slot_of(client, &e);
    if (i >= 0) post(i, e, kind, data, len, t, 0);
}

int blehtml_info(char *out, size_t size, blehtml_tr_t tr)
{
    return build_info(out, size, tr);
}

void blehtml_set_wifi_out(blehtml_wifi_out_t out)
{
    wifi_out = out;
}

esp_err_t blehtml_start(const blehtml_config_t *config)
{
    if (!config || !config->name || !config->bundle || !config->bundle_size) return ESP_ERR_INVALID_ARG;
    if ((config->auth & BLEHTML_AUTH_PIN) && !config->led && !config->show_pin) return ESP_ERR_INVALID_ARG;
    if ((config->auth & BLEHTML_AUTH_LED_TIMING) && !config->led) return ESP_ERR_INVALID_ARG;
    if (config->pin_digits > PIN_MAX) return ESP_ERR_INVALID_ARG;
    cfg = *config;

    size_t k = 0;
    for (const char *p = cfg.name; *p && k < ADV_NAME_MAX; p++) {
        if (*p != '"' && *p != '\\' && (unsigned char)*p >= 0x20) name_json[k++] = *p;
    }
    name_json[k] = 0;

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BT);
    to_hex(mac, 6, device_id);

    uint8_t sha[32];
    mbedtls_sha256(cfg.bundle, cfg.bundle_size, sha, 0);
    to_hex(sha, 32, sha_hex);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;
    load_tokens();
    load_failures();

    nslots = cfg.max_clients ? cfg.max_clients : 1;
    clients = calloc(nslots, sizeof *clients);
    if (!clients) return ESP_ERR_NO_MEM;
    for (int i = 0; i < nslots; i++) {
        client_t *c = &clients[i];
        c->conn = BLE_HS_CONN_HANDLE_NONE;
        c->auth_epoch = c->expired_epoch = UINT32_MAX;
        c->auth_in = (reasm_t){ .buf = malloc(AUTH_MAX), .max = AUTH_MAX };
        c->chan_in = (reasm_t){ .buf = malloc(CHAN_MAX), .max = CHAN_MAX };
        if (!c->auth_in.buf || !c->chan_in.buf) return ESP_ERR_NO_MEM;
    }

    tx_lock = xSemaphoreCreateMutex();
    slots_lock = xSemaphoreCreateMutex();
    work_q = xQueueCreate(16, sizeof(ev_t));
    if (!tx_lock || !slots_lock || !work_q) return ESP_ERR_NO_MEM;
    if (xTaskCreate(worker_task, "blehtml", 6144, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    if (xTaskCreate(bundle_task, "blehtml_bundle", 3072, NULL, 4, &bundle_handle) != pdPASS) return ESP_ERR_NO_MEM;

    err = nimble_port_init();
    if (err != ESP_OK) return err;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    if (cfg.encrypt) {
        chrs[2].flags |= BLE_GATT_CHR_F_WRITE_ENC;
        chrs[3].flags |= BLE_GATT_CHR_F_WRITE_ENC;
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;          // Just Works
        ble_hs_cfg.sm_bonding = 1;
        ble_hs_cfg.sm_sc = 1;
        ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(svcs);
    if (rc == 0) rc = ble_gatts_add_svcs(svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT service registration failed: %d", rc);
        return ESP_FAIL;
    }
    ble_svc_gap_device_name_set(cfg.name);
    ble_store_config_init();
    started = true;
    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "\"%s\" (id %s) serving a %u-byte page to %d client%s at a time, sha256 %.16s...", name_json,
             device_id, (unsigned)cfg.bundle_size, nslots, nslots == 1 ? "" : "s", sha_hex);
    return ESP_OK;
}
