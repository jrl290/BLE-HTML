// Shared by blehtml.c (Bluetooth, clients and the presence checks) and blehtml_wifi.c (the Wi-Fi route). Not
// part of the component's API.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "blehtml.h"

#define BLEHTML_AUTH_MAX 512
#define BLEHTML_CHAN_MAX 4096
// A client that is not authorized this long after it connected (Bluetooth) or joined (Wi-Fi) is dropped,
// so that nobody can hold one of the device's seats without passing a presence check (SPEC.md 6.5).
#define BLEHTML_UNAUTH_S 120

// A loader reaches the device by Bluetooth or over the device's Wi-Fi network.
typedef enum { TR_BLE, TR_WIFI } blehtml_tr_t;

typedef enum { EV_CONNECT, EV_DISCONNECT, EV_AUTH, EV_CHAN, EV_REFUSED, EV_SHOWN, EV_TIMING_DONE } blehtml_ev_t;

// The configuration given to blehtml_start(); NULL before it.
const blehtml_config_t *blehtml_config(void);

// Seats: Bluetooth connections plus stations on the Wi-Fi network, at most max_clients. take is false when
// the device is full. The hook (set by blehtml_wifi_start()) runs after every change, on whichever task
// made it.
bool blehtml_seat_take(void);
void blehtml_seat_give(void);
bool blehtml_seats_full(void);
void blehtml_set_seats_hook(void (*hook)(void));

// A Wi-Fi loader's session: a client of its own, with its own authorization. 0 when no slot is free.
// Closing ends its authorization and its presence check.
blehtml_client_t blehtml_client_open(void);
void blehtml_client_close(blehtml_client_t c);
bool blehtml_authorized(blehtml_client_t c);

// Hands an Auth or Channel message (EV_AUTH, EV_CHAN) or a refusal (EV_REFUSED) from a Wi-Fi client to the
// worker. data is copied.
void blehtml_post(blehtml_client_t c, blehtml_ev_t kind, const uint8_t *data, size_t len, int64_t t);

// Info (SPEC.md section 3) as seen over the route.
int blehtml_info(char *out, size_t size, blehtml_tr_t tr);

// Set by blehtml_wifi_start(): queues a message for a Wi-Fi client. kind 'A' (Auth) or 'C' (Channel); a
// message for a session that has ended is dropped.
typedef void (*blehtml_wifi_out_t)(blehtml_client_t c, char kind, const uint8_t *data, size_t len);
void blehtml_set_wifi_out(blehtml_wifi_out_t out);

// The loader as the Wi-Fi route serves it, gzipped (loader_files.c, made by tools/pack_loader.py).
typedef struct {
    const char *path, *type;
    const uint8_t *data;
    size_t size;
} blehtml_file_t;
extern const blehtml_file_t blehtml_loader_files[];
