// BLE-HTML's Wi-Fi route (SPEC.md section 9), for a phone or computer without Web Bluetooth or the app:
//   - an open access point named after the device; each station on it takes one of the device's seats;
//   - a DNS server that answers every name with the device's address, so the phone's captive-portal check
//     (captive.apple.com, connectivitycheck.gstatic.com, ...) reaches the HTTP server and opens the loader;
//   - an HTTP server: the loader (loader_files.c), Info, the bundle, Auth and Channel messages, and a long
//     poll that carries the device's messages.
// Each station has at most one loader session, a client of blehtml.c; a new page on the phone replaces it.
//
// Tasks:
//   httpd        the requests. A long poll with nothing to answer yet is held as an async request.
//   poll         answers held long polls when messages arrive, or empty after POLL_S; drops stations that
//                are not authorized in time.
//   dns          the DNS server.
//   radio        starts and stops the access point.
//   event loop   stations joining, getting an address, and leaving.

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blehtml.h"
#include "blehtml_priv.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

static const char *TAG = "blehtml_wifi";

#define POLL_S      20             // an events request with nothing to send is answered empty after this
#define OUT_MAX     24             // messages kept for a loader until it acknowledges them
#define OUT_BYTES   (24 * 1024)
#define CLIENT_LEN  16             // hex digits in a client id
#define ENDED_MAX   16             // ended client ids remembered, so that their requests are answered 410
#define GONE_MAX    8
#define SOCKETS_PER_STATION 2      // a held long poll and a POST
#define SOCKETS_OTHER       4      // httpd keeps 3 for itself, the DNS server takes 1

typedef struct {
    char kind;                     // 'A' Auth, 'C' Channel
    uint32_t seq;
    uint16_t len;
    uint8_t *data;
} out_t;

typedef struct {
    bool used;
    uint8_t mac[6];
    uint16_t aid;
    uint32_t ip;                   // network byte order; 0 until known
    int64_t since_us;              // when it joined, or its loader's session started
    bool expired;                  // being removed for not passing a presence check in time
    char client[CLIENT_LEN + 1];   // its loader's client id; "" for none
    blehtml_client_t h;            // blehtml.c's client for that loader
    out_t out[OUT_MAX];
    int nout;
    size_t out_bytes;
    uint32_t out_seq;
    httpd_req_t *held;             // a long poll waiting for messages (async copy of the request)
    int64_t held_until;
} sta_t;

static SemaphoreHandle_t lock;             // everything below except the address
static sta_t *stas;
static int nstas;                          // the access point's station limit
static volatile int nused;                 // stations joined
static char ended[ENDED_MAX][CLIENT_LEN + 1];
static int ended_next;
static httpd_req_t *gone[GONE_MAX];        // held long polls whose session ended; the poll task answers 410
static int ngone;
static TaskHandle_t poll_handle;
static httpd_handle_t server;

static esp_netif_t *ap_netif;
static char ap_host[16];                   // the device's address as text, "192.168.4.1"
static uint32_t ap_addr;                   // the same, network byte order

// ------------------------------------------------------------------------------------------ sessions

static void wake_work(void *arg)
{
}

// For a held request answered outside the server's task. httpd_req_async_handler_complete() (ESP-IDF 5.5) gives
// the socket back but leaves the server in select() without it, so the loader's next request on that connection
// would wait unread until other traffic woke the server (30 s, until the loader gave up, on 2026-12-05). Queued
// work wakes the server, and it watches the socket again.
static void wake_server(void)
{
    if (server) httpd_queue_work(server, wake_work, NULL);
}

// Under lock.
static void out_drop(sta_t *s, int n)
{
    for (int i = 0; i < n; i++) {
        s->out_bytes -= s->out[i].len;
        free(s->out[i].data);
    }
    memmove(s->out, s->out + n, (s->nout - n) * sizeof s->out[0]);
    s->nout -= n;
}

// Under lock. The loader has every message up to `ack`.
static void out_ack(sta_t *s, uint32_t ack)
{
    int n = 0;
    while (n < s->nout && s->out[n].seq <= ack) n++;
    out_drop(s, n);
}

static bool is_ended(const char *c)
{
    for (int i = 0; i < ENDED_MAX; i++) {
        if (!strcmp(ended[i], c)) return true;
    }
    return false;
}

// Under lock. Ends the station's loader session: blehtml.c drops its authorization and its presence check,
// and its requests are answered 410 from now on.
static void end_session(sta_t *s)
{
    if (!s->client[0]) return;
    ESP_LOGI(TAG, "session %s ended", s->client);
    strcpy(ended[ended_next], s->client);
    ended_next = (ended_next + 1) % ENDED_MAX;
    s->client[0] = 0;
    out_drop(s, s->nout);
    blehtml_client_close(s->h);
    s->h = 0;
    if (s->held) {
        if (ngone < GONE_MAX) gone[ngone++] = s->held;
        else {
            httpd_req_async_handler_complete(s->held);    // unanswered; the loader times out and asks again
            wake_server();
        }
        s->held = NULL;
    }
}

// Under lock.
static sta_t *sta_by_mac(const uint8_t *mac)
{
    for (int i = 0; i < nstas; i++) {
        if (stas[i].used && !memcmp(stas[i].mac, mac, 6)) return &stas[i];
    }
    return NULL;
}

// The request's source address, network byte order. httpd listens on IPv6 when lwIP has it, and then an
// IPv4 peer shows as an IPv4-mapped address.
static uint32_t peer_ip(httpd_req_t *r)
{
    struct sockaddr_storage a;
    socklen_t n = sizeof a;
    if (getpeername(httpd_req_to_sockfd(r), (struct sockaddr *)&a, &n) != 0) return 0;
    if (a.ss_family == AF_INET) return ((struct sockaddr_in *)&a)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    if (a.ss_family == AF_INET6) return ((struct sockaddr_in6 *)&a)->sin6_addr.un.u32_addr[3];
#endif
    return 0;
}

// Under lock. The station a request comes from. Stations learn their address from IP_EVENT_AP_STAIPASSIGNED;
// one that joined before the event was handled is looked up in the DHCP server's leases.
static sta_t *sta_of(httpd_req_t *r)
{
    uint32_t ip = peer_ip(r);
    if (!ip) return NULL;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nstas; i++) {
            if (stas[i].used && stas[i].ip == ip) return &stas[i];
        }
        for (int i = 0; pass == 0 && i < nstas; i++) {
            esp_netif_pair_mac_ip_t p = { 0 };
            memcpy(p.mac, stas[i].mac, 6);
            if (stas[i].used && !stas[i].ip && esp_netif_dhcps_get_clients_by_mac(ap_netif, 1, &p) == ESP_OK) {
                stas[i].ip = p.ip.addr;
            }
        }
    }
    return NULL;
}

typedef enum { CLAIM_OK, CLAIM_ENDED, CLAIM_NO_STATION, CLAIM_FULL } claim_t;

// Under lock. The station whose loader is client c. A client id the device has not seen starts a new session
// for the station the request comes from and ends that station's earlier one: the last page opened on a phone
// wins.
static claim_t claim(httpd_req_t *r, const char *c, sta_t **out)
{
    if (is_ended(c)) return CLAIM_ENDED;
    for (int i = 0; i < nstas; i++) {
        if (stas[i].used && !strcmp(stas[i].client, c)) {
            *out = &stas[i];
            return CLAIM_OK;
        }
    }
    sta_t *s = sta_of(r);
    if (!s) return CLAIM_NO_STATION;
    if (s->expired) return CLAIM_ENDED;
    end_session(s);
    blehtml_client_t h = blehtml_client_open();
    if (!h) return CLAIM_FULL;
    strcpy(s->client, c);
    s->h = h;
    s->out_seq = 0;
    s->since_us = esp_timer_get_time();    // the new page gets the full time for its presence check
    ESP_LOGI(TAG, "session %s started", c);
    *out = s;
    return CLAIM_OK;
}

// blehtml.c's way to a loader: Auth replies, and Channel messages from blehtml_send().
static void wifi_out(blehtml_client_t h, char kind, const uint8_t *data, size_t len)
{
    if (len > BLEHTML_CHAN_MAX) return;
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) {
        ESP_LOGW(TAG, "no memory for a %u-byte message; dropped", (unsigned)len);
        return;
    }
    memcpy(copy, data, len);
    xSemaphoreTake(lock, portMAX_DELAY);
    sta_t *s = NULL;
    for (int i = 0; i < nstas; i++) {
        if (stas[i].used && stas[i].client[0] && stas[i].h == h) s = &stas[i];
    }
    if (!s) {                                   // for a session that has ended
        xSemaphoreGive(lock);
        free(copy);
        return;
    }
    if (s->nout == OUT_MAX || s->out_bytes + len > OUT_BYTES) {
        int n = 0;
        size_t bytes = s->out_bytes;
        while (n < s->nout && (s->nout - n >= OUT_MAX || bytes + len > OUT_BYTES)) bytes -= s->out[n++].len;
        ESP_LOGW(TAG, "loader %s is not collecting its messages; %d dropped", s->client, n);
        out_drop(s, n);
    }
    s->out[s->nout++] = (out_t){ .kind = kind, .seq = ++s->out_seq, .len = (uint16_t)len, .data = copy };
    s->out_bytes += len;
    ESP_LOGI(TAG, "out %s %c%" PRIu32 " (%u bytes)%s", s->client, kind, s->out_seq, (unsigned)len,
             s->held ? ", a poll is waiting" : "");
    xSemaphoreGive(lock);
    xTaskNotifyGive(poll_handle);
}

// Under lock. The station's messages not yet acknowledged, each as kind (1 byte), sequence number (uint32 LE),
// length (uint16 LE) and data. NULL with *size 0 when there are none (or no memory).
static uint8_t *events_body(sta_t *s, size_t *size)
{
    size_t n = 0;
    for (int i = 0; i < s->nout; i++) n += 7 + s->out[i].len;
    *size = 0;
    uint8_t *b = n ? malloc(n) : NULL;
    if (!b) return NULL;
    uint8_t *p = b;
    for (int i = 0; i < s->nout; i++) {
        uint32_t q = s->out[i].seq;
        *p++ = s->out[i].kind;
        *p++ = q;
        *p++ = q >> 8;
        *p++ = q >> 16;
        *p++ = q >> 24;
        *p++ = s->out[i].len;
        *p++ = s->out[i].len >> 8;
        memcpy(p, s->out[i].data, s->out[i].len);
        p += s->out[i].len;
    }
    *size = n;
    return b;
}

// ------------------------------------------------------------------------------------------ HTTP

static esp_err_t send_status(httpd_req_t *r, const char *status, const char *text)
{
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "text/plain");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, text);
}

static esp_err_t send_events(httpd_req_t *r, const uint8_t *body, size_t n)
{
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, (const char *)body, n);
}

// To the loader at the device's own address. A phone's captive-portal check asks for its own host name
// (captive.apple.com/hotspot-detect.html); anything but its expected answer makes the phone open this
// page in its sign-in window. ESP-IDF's captive_portal example notes that iOS needs a body with it.
static esp_err_t redirect(httpd_req_t *r)
{
    char host[64] = "";
    httpd_req_get_hdr_value_str(r, "Host", host, sizeof host);
    ESP_LOGI(TAG, "%s %s%s: redirected", r->method == HTTP_GET ? "GET" : "request", host, r->uri);
    char url[32];
    snprintf(url, sizeof url, "http://%s/", ap_host);
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", url);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, "The device's page is at the address in Location.");
}

static esp_err_t not_found(httpd_req_t *r, httpd_err_code_t err)
{
    return redirect(r);
}

static esp_err_t file_get(httpd_req_t *r)
{
    const blehtml_file_t *f = r->user_ctx;
    char host[64];
    esp_err_t e = httpd_req_get_hdr_value_str(r, "Host", host, sizeof host);
    if ((e == ESP_OK || e == ESP_ERR_HTTPD_RESULT_TRUNC) && strcmp(host, ap_host) != 0) return redirect(r);
    ESP_LOGI(TAG, "GET %s", r->uri);
    httpd_resp_set_type(r, f->type);
    httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, (const char *)f->data, f->size);
}

static esp_err_t info_get(httpd_req_t *r)
{
    char info[BLEHTML_AUTH_MAX];
    int n = blehtml_info(info, sizeof info, TR_WIFI);
    if (n <= 0 || n >= (int)sizeof info) return send_status(r, "500 Internal Server Error", "Info does not fit");
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, info, n);
}

// Not text/html: opened directly, the page must not run outside the loader's sandbox.
static esp_err_t bundle_get(httpd_req_t *r)
{
    const blehtml_config_t *cfg = blehtml_config();
    ESP_LOGI(TAG, "GET %s", r->uri);
    httpd_resp_set_type(r, "application/octet-stream");
    if (cfg->bundle_gzip) httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, (const char *)cfg->bundle, cfg->bundle_size);
}

// The request's client id (c=, 16 hex digits) and acknowledgement (ack=, events only).
static bool client_of(httpd_req_t *r, char *c, uint32_t *ack)
{
    char q[64], a[12];
    if (httpd_req_get_url_query_str(r, q, sizeof q) != ESP_OK) return false;
    if (httpd_query_key_value(q, "c", c, CLIENT_LEN + 1) != ESP_OK || strlen(c) != CLIENT_LEN) return false;
    for (int i = 0; i < CLIENT_LEN; i++) {
        if (!isxdigit((unsigned char)c[i])) return false;
    }
    if (ack) *ack = httpd_query_key_value(q, "ack", a, sizeof a) == ESP_OK ? strtoul(a, NULL, 10) : 0;
    return true;
}

// The request body, at most max bytes, in a new buffer; NULL if it is longer or does not arrive.
static uint8_t *read_body(httpd_req_t *r, size_t max, size_t *len)
{
    if (r->content_len > max) return NULL;
    uint8_t *b = malloc(r->content_len + 1);
    size_t got = 0;
    for (int timeouts = 0; b && got < r->content_len;) {
        int n = httpd_req_recv(r, (char *)b + got, r->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (n <= 0) {
            free(b);
            return NULL;
        }
        got += n;
    }
    *len = got;
    return b;
}

static esp_err_t claim_failed(httpd_req_t *r, claim_t k)
{
    if (k == CLAIM_ENDED) return send_status(r, "410 Gone", "session ended");
    if (k == CLAIM_NO_STATION) return send_status(r, "403 Forbidden", "not from a station on this network");
    return send_status(r, "503 Service Unavailable", "no session free");
}

static esp_err_t auth_post(httpd_req_t *r)
{
    int64_t now = esp_timer_get_time();          // led-timing presses are timed as they arrive
    char c[CLIENT_LEN + 1];
    size_t len = 0;
    if (!client_of(r, c, NULL)) return send_status(r, "400 Bad Request", "no client id (c=)");
    uint8_t *body = read_body(r, BLEHTML_AUTH_MAX, &len);
    if (!body) return send_status(r, "413 Content Too Large", "an Auth message is at most 512 bytes");
    ESP_LOGI(TAG, "auth %.*s", (int)len, (const char *)body);
    sta_t *s = NULL;
    xSemaphoreTake(lock, portMAX_DELAY);
    claim_t k = claim(r, c, &s);
    if (k == CLAIM_OK) blehtml_post(s->h, EV_AUTH, body, len, now);
    xSemaphoreGive(lock);
    free(body);
    return k == CLAIM_OK ? send_status(r, "204 No Content", "") : claim_failed(r, k);
}

static esp_err_t channel_post(httpd_req_t *r)
{
    int64_t now = esp_timer_get_time();
    char c[CLIENT_LEN + 1];
    size_t len = 0;
    if (!client_of(r, c, NULL)) return send_status(r, "400 Bad Request", "no client id (c=)");
    uint8_t *body = read_body(r, BLEHTML_CHAN_MAX, &len);
    if (!body) return send_status(r, "413 Content Too Large", "a Channel message is at most 4096 bytes");
    sta_t *s = NULL;
    xSemaphoreTake(lock, portMAX_DELAY);
    claim_t k = claim(r, c, &s);
    bool authorized = k == CLAIM_OK && blehtml_authorized(s->h);
    if (authorized) blehtml_post(s->h, EV_CHAN, body, len, now);
    else if (k == CLAIM_OK) blehtml_post(s->h, EV_REFUSED, NULL, 0, now);
    xSemaphoreGive(lock);
    free(body);
    if (k != CLAIM_OK) return claim_failed(r, k);
    if (!authorized) return send_status(r, "403 Forbidden", "not authorized");
    return send_status(r, "204 No Content", "");
}

static esp_err_t events_get(httpd_req_t *r)
{
    char c[CLIENT_LEN + 1];
    uint32_t ack = 0;
    if (!client_of(r, c, &ack)) return send_status(r, "400 Bad Request", "no client id (c=)");
    sta_t *s = NULL;
    xSemaphoreTake(lock, portMAX_DELAY);
    claim_t k = claim(r, c, &s);
    if (k != CLAIM_OK) {
        xSemaphoreGive(lock);
        return claim_failed(r, k);
    }
    out_ack(s, ack);
    httpd_req_t *old = s->held;        // this loader's earlier long poll: it gave up on that one
    s->held = NULL;
    size_t n = 0;
    uint8_t *body = events_body(s, &n);
    httpd_req_t *copy = NULL;
    if (!n && httpd_req_async_handler_begin(r, &copy) == ESP_OK) {
        s->held = copy;
        s->held_until = esp_timer_get_time() + (int64_t)POLL_S * 1000000;
    }
    ESP_LOGI(TAG, "events %s ack %" PRIu32 ": %s%s", c, ack, n ? "answered now" : copy ? "held" : "nothing, not held",
             old ? " (an earlier poll ended)" : "");
    xSemaphoreGive(lock);
    if (old) {
        send_events(old, NULL, 0);
        httpd_req_async_handler_complete(old);
    }
    if (copy) return ESP_OK;           // the poll task answers it
    esp_err_t e = send_events(r, body, n);
    free(body);
    return e;
}

typedef struct {
    httpd_req_t *r;
    uint8_t *body;
    size_t n;
} answer_t;

static answer_t *answers;                  // poll task: one per station
static uint16_t *expired_aids;

static void poll_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
        httpd_req_t *dead[GONE_MAX];
        int nans = 0, nexp = 0;
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(lock, portMAX_DELAY);
        for (int i = 0; i < nstas; i++) {
            sta_t *s = &stas[i];
            if (!s->used) continue;
            // Not authorized in time (SPEC.md 6.5): the station leaves, so that its seat comes free.
            bool authorized = s->client[0] && blehtml_authorized(s->h);
            if (!s->expired && !authorized && now - s->since_us >= (int64_t)BLEHTML_UNAUTH_S * 1000000) {
                ESP_LOGI(TAG, "station " MACSTR " not authorized after %d s; removed", MAC2STR(s->mac), BLEHTML_UNAUTH_S);
                s->expired = true;
                end_session(s);
                expired_aids[nexp++] = s->aid;
            }
            if (s->held && (s->nout || now >= s->held_until)) {
                ESP_LOGI(TAG, "events %s: held poll answered, %d messages", s->client, s->nout);
                answers[nans].r = s->held;
                answers[nans].body = events_body(s, &answers[nans].n);
                nans++;
                s->held = NULL;
            }
        }
        int ndead = ngone;
        memcpy(dead, gone, sizeof dead);
        ngone = 0;
        xSemaphoreGive(lock);
        for (int i = 0; i < ndead; i++) {
            send_status(dead[i], "410 Gone", "session ended");
            httpd_req_async_handler_complete(dead[i]);
        }
        for (int i = 0; i < nans; i++) {
            esp_err_t e = send_events(answers[i].r, answers[i].body, answers[i].n);
            if (e != ESP_OK) ESP_LOGW(TAG, "held poll answer not sent: %s", esp_err_to_name(e));
            free(answers[i].body);
            httpd_req_async_handler_complete(answers[i].r);
        }
        if (ndead || nans) wake_server();
        for (int i = 0; i < nexp; i++) esp_wifi_deauth_sta(expired_aids[i]);   // STADISCONNECTED follows
    }
}

// ------------------------------------------------------------------------------------------ DNS

// Answers every A query with the device's address and every other query with no records, so that any name
// a phone looks up, its captive-portal check first, leads to the HTTP server.
static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        ESP_LOGE(TAG, "DNS server: no socket on port 53");
        if (s >= 0) close(s);
        vTaskDelete(NULL);
        return;
    }
    static uint8_t m[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof from;
        int n = recvfrom(s, m, sizeof m, 0, (struct sockaddr *)&from, &from_len);
        if (n < 12 || (m[2] & 0x80) || m[4] != 0 || m[5] != 1) continue;   // short, a response, or not one question
        int at = 12;
        while (at < n && m[at] != 0 && !(m[at] & 0xc0)) at += m[at] + 1;
        if (at + 5 > n || m[at] != 0) continue;
        bool a_query = m[at + 1] == 0 && m[at + 2] == 1;
        at += 5;                                   // the name's last byte, type, class
        m[2] = 0x84 | (m[2] & 0x01);               // a response, authoritative, recursion desired as asked
        m[3] = 0x80;                               // recursion available, no error
        m[6] = 0;
        m[7] = 0;
        memset(m + 8, 0, 4);                       // no authority or additional records (drops EDNS)
        int len = at;
        if (a_query) {
            // the name in the question, A, IN, 10 s, 4 bytes
            static const uint8_t rr[12] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 10, 0, 4 };
            memcpy(m + len, rr, sizeof rr);
            memcpy(m + len + sizeof rr, &ap_addr, 4);
            len += sizeof rr + 4;
            m[7] = 1;
        }
        sendto(s, m, len, 0, (struct sockaddr *)&from, from_len);
    }
}

// ------------------------------------------------------------------------------------------ Wi-Fi

// The access point is off while Bluetooth clients alone fill the device (no phone could join), while the
// application has it switched off, and while it is paused.
static SemaphoreHandle_t radio_lock;       // ap_* below, and starting or stopping the access point
static bool ap_running, ap_enabled = true, ap_paused;
static TaskHandle_t radio_handle;

// Every station is gone once the access point stops; it may not report each one leaving.
static void drop_stations(void)
{
    int n = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < nstas; i++) {
        if (!stas[i].used) continue;
        end_session(&stas[i]);
        stas[i].used = false;
        n++;
    }
    nused = 0;
    xSemaphoreGive(lock);
    for (int i = 0; i < n; i++) blehtml_seat_give();
    xTaskNotifyGive(poll_handle);
}

// Starts or stops the access point to match the state; under radio_lock.
static void radio_apply(void)
{
    bool want = ap_enabled && !ap_paused && (nused > 0 || !blehtml_seats_full());
    if (want == ap_running) return;
    esp_err_t err = want ? esp_wifi_start() : esp_wifi_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not %s the access point: %s", want ? "start" : "stop", esp_err_to_name(err));
        return;
    }
    ap_running = want;
    ESP_LOGI(TAG, "access point %s", want ? "on" : ap_enabled && !ap_paused ? "off: Bluetooth clients fill the device" : "off");
    if (!want) drop_stations();
}

// Seats change on the NimBLE host task and others; the access point starts and stops here.
static void radio_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(radio_lock, portMAX_DELAY);
        radio_apply();
        xSemaphoreGive(radio_lock);
    }
}

static void seats_changed(void)
{
    if (radio_handle) xTaskNotifyGive(radio_handle);
}

bool blehtml_wifi_pause(void)
{
    if (!radio_lock) return false;
    xSemaphoreTake(radio_lock, portMAX_DELAY);
    bool stopped = false;
    if (ap_running && !nused) {
        ap_paused = true;
        radio_apply();
        stopped = !ap_running;
        ap_paused = stopped;
    }
    xSemaphoreGive(radio_lock);
    return stopped;
}

void blehtml_wifi_resume(void)
{
    if (!radio_lock) return;
    xSemaphoreTake(radio_lock, portMAX_DELAY);
    ap_paused = false;
    radio_apply();
    xSemaphoreGive(radio_lock);
}

void blehtml_wifi_set_enabled(bool on)
{
    if (!radio_lock) return;
    xSemaphoreTake(radio_lock, portMAX_DELAY);
    ap_enabled = on;
    radio_apply();
    xSemaphoreGive(radio_lock);
}

bool blehtml_wifi_running(void)
{
    return ap_running;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        xSemaphoreTake(lock, portMAX_DELAY);
        sta_t *s = sta_by_mac(e->mac);
        if (s) s->aid = e->aid;                 // joined again without leaving: keeps its seat
        xSemaphoreGive(lock);
        if (s) return;
        if (!blehtml_seat_take()) {
            ESP_LOGW(TAG, "station " MACSTR " joined a full device; removed", MAC2STR(e->mac));
            esp_wifi_deauth_sta(e->aid);
            return;
        }
        xSemaphoreTake(lock, portMAX_DELAY);
        for (int i = 0; !s && i < nstas; i++) {
            if (stas[i].used) continue;
            s = &stas[i];
            *s = (sta_t){ .used = true, .aid = e->aid, .since_us = esp_timer_get_time() };
            memcpy(s->mac, e->mac, 6);
            nused++;
        }
        xSemaphoreGive(lock);
        if (!s) {                               // more stations than the access point allows: not expected
            blehtml_seat_give();
            esp_wifi_deauth_sta(e->aid);
            return;
        }
        ESP_LOGI(TAG, "station " MACSTR " joined", MAC2STR(e->mac));
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        xSemaphoreTake(lock, portMAX_DELAY);
        sta_t *s = sta_by_mac(e->mac);
        if (s) {
            end_session(s);
            s->used = false;
            nused--;
        }
        xSemaphoreGive(lock);
        if (!s) return;
        ESP_LOGI(TAG, "station " MACSTR " left", MAC2STR(e->mac));
        blehtml_seat_give();
        xTaskNotifyGive(poll_handle);
    }
}

static void ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ip_event_ap_staipassigned_t *e = data;
    xSemaphoreTake(lock, portMAX_DELAY);
    sta_t *s = sta_by_mac(e->mac);
    if (s) s->ip = e->ip.addr;
    xSemaphoreGive(lock);
}

esp_err_t blehtml_wifi_start(const blehtml_wifi_config_t *config)
{
    const blehtml_config_t *cfg = blehtml_config();
    if (!cfg || lock) return ESP_ERR_INVALID_STATE;
    // The Wi-Fi driver, the DHCP server and httpd log every start and every bad request at INFO.
    static const char *quiet[] = { "wifi", "wifi_init", "phy_init", "esp_netif_lwip", "httpd_uri", "httpd_txrx", "httpd_parse" };
    for (size_t i = 0; i < sizeof quiet / sizeof quiet[0]; i++) esp_log_level_set(quiet[i], ESP_LOG_WARN);

    // As many stations as the device has seats, and as lwIP has sockets for.
    nstas = cfg->max_clients ? cfg->max_clients : 1;
    int by_sockets = (CONFIG_LWIP_MAX_SOCKETS - SOCKETS_OTHER) / SOCKETS_PER_STATION;
    if (nstas > by_sockets) nstas = by_sockets;
#ifdef ESP_WIFI_MAX_CONN_NUM
    if (nstas > ESP_WIFI_MAX_CONN_NUM) nstas = ESP_WIFI_MAX_CONN_NUM;
#endif
    if (nstas < 1) return ESP_ERR_INVALID_STATE;
    stas = calloc(nstas, sizeof *stas);
    answers = calloc(nstas, sizeof *answers);
    expired_aids = calloc(nstas, sizeof *expired_aids);
    lock = xSemaphoreCreateMutex();
    radio_lock = xSemaphoreCreateMutex();
    if (!stas || !answers || !expired_aids || !lock || !radio_lock) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    ap_netif = esp_netif_create_default_wifi_ap();
    if (!ap_netif) return ESP_FAIL;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&init)) != ESP_OK) return err;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if ((err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL)) != ESP_OK) return err;
    if ((err = esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, ip_event, NULL)) != ESP_OK) return err;

    wifi_config_t w = { 0 };
    const char *ssid = config && config->ssid ? config->ssid : cfg->name;
    size_t n = strlen(ssid) < sizeof w.ap.ssid ? strlen(ssid) : sizeof w.ap.ssid;
    memcpy(w.ap.ssid, ssid, n);
    w.ap.ssid_len = n;
    w.ap.channel = config && config->channel ? config->channel : 1;
    w.ap.authmode = WIFI_AUTH_OPEN;
    w.ap.max_connection = nstas;
    w.ap.beacon_interval = config && config->beacon_tu ? config->beacon_tu : 100;
    if ((err = esp_wifi_set_mode(WIFI_MODE_AP)) != ESP_OK) return err;
    // One 20 MHz channel instead of the default 40: Bluetooth shares the radio and the band.
    if (esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20) != ESP_OK) ESP_LOGW(TAG, "could not set a 20 MHz channel");
    if ((err = esp_wifi_set_config(WIFI_IF_AP, &w)) != ESP_OK) return err;
    if ((err = esp_wifi_start()) != ESP_OK) return err;
    ap_running = true;

    esp_netif_ip_info_t ip;
    if ((err = esp_netif_get_ip_info(ap_netif, &ip)) != ESP_OK) return err;
    ap_addr = ip.ip.addr;
    esp_ip4addr_ntoa(&ip.ip, ap_host, sizeof ap_host);

    if (xTaskCreate(poll_task, "blehtml_poll", 3072, NULL, 5, &poll_handle) != pdPASS) return ESP_ERR_NO_MEM;
    if (xTaskCreate(dns_task, "blehtml_dns", 3072, NULL, 4, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    if (xTaskCreate(radio_task, "blehtml_radio", 3072, NULL, 5, &radio_handle) != pdPASS) return ESP_ERR_NO_MEM;
    blehtml_set_wifi_out(wifi_out);
    blehtml_set_seats_hook(seats_changed);
    seats_changed();                    // Bluetooth clients may already fill the device

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.max_open_sockets = CONFIG_LWIP_MAX_SOCKETS - SOCKETS_OTHER;
    hc.max_uri_handlers = 12;
    hc.lru_purge_enable = true;
    hc.stack_size = 6144;
    if ((err = httpd_start(&server, &hc)) != ESP_OK) return err;
    for (const blehtml_file_t *f = blehtml_loader_files; f->path; f++) {
        httpd_uri_t u = { .uri = f->path, .method = HTTP_GET, .handler = file_get, .user_ctx = (void *)f };
        httpd_register_uri_handler(server, &u);
    }
    const httpd_uri_t api[] = {
        { .uri = "/blehtml/info", .method = HTTP_GET, .handler = info_get },
        { .uri = "/blehtml/bundle", .method = HTTP_GET, .handler = bundle_get },
        { .uri = "/blehtml/auth", .method = HTTP_POST, .handler = auth_post },
        { .uri = "/blehtml/channel", .method = HTTP_POST, .handler = channel_post },
        { .uri = "/blehtml/events", .method = HTTP_GET, .handler = events_get },
    };
    for (size_t i = 0; i < sizeof api / sizeof api[0]; i++) {
        if ((err = httpd_register_uri_handler(server, &api[i])) != ESP_OK) return err;
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found);
    ESP_LOGI(TAG, "open network \"%.*s\" for %d station%s, the page at http://%s/", (int)n, (const char *)w.ap.ssid,
             nstas, nstas == 1 ? "" : "s", ap_host);
    return ESP_OK;
}
