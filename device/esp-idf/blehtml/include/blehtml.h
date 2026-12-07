// BLE-HTML device side for ESP-IDF (NimBLE): serves one page over Bluetooth LE (and optionally over the
// device's own Wi-Fi network), runs the presence checks and carries messages between the page and the
// firmware. Protocol: SPEC.md.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// One loader's session: a Bluetooth connection, or a page on a phone on the device's Wi-Fi network. It
// stays valid until that session ends, and later sessions get other values; 0 is never a client.
typedef uint32_t blehtml_client_t;

#define BLEHTML_AUTH_PIN         (1u << 0)   // the user types a code the device shows (SPEC.md 6.2)
#define BLEHTML_AUTH_LED_TIMING  (1u << 1)   // the user holds a button while the LED is lit (SPEC.md 6.3)

typedef struct {
    // Shown to the user and sent in the scan response. 29 bytes at most.
    const char *name;
    // The page as stored on the device: gzip-compressed (tools/pack.py) or plain, see bundle_gzip.
    const uint8_t *bundle;
    size_t bundle_size;
    bool bundle_gzip;
    // Presence checks offered (BLEHTML_AUTH_* bits). 0: no check, anyone in range can use the channel.
    uint32_t auth;
    // Turns the LED on or off. Needed for led-timing, and for pin without show_pin. Called from the
    // check task.
    void (*led)(bool on);
    // Optional, for a device with a screen: shows the PIN (digits 1-9, as a string), or clears it when
    // called with NULL. Without it the LED blinks the digits. Called from the BLE-HTML worker task.
    void (*show_pin)(const char *pin);
    // Digits in the PIN, at most 8. 0: 3 when blinked, 6 on a screen.
    uint8_t pin_digits;
    // New presence checks are accepted for this many seconds after blehtml_start(); 0 accepts them
    // at any time. Tokens from earlier checks work at any time.
    uint32_t pairing_window_s;
    // Auth and Channel writes need an encrypted link; the phone or computer pairs (Just Works) the
    // first time. Needs CONFIG_BT_NIMBLE_SECURITY_ENABLE.
    bool encrypt;
    // Clients served at once, over Bluetooth and Wi-Fi together (SPEC.md 6.5); 0 means 1. When the device
    // has this many it stops advertising, and its access point takes no more stations. Bluetooth
    // connections are also limited by CONFIG_BT_NIMBLE_MAX_CONNECTIONS. Each client takes 4.7 KB of buffers.
    uint8_t max_clients;
    // A Channel message from a client's page. Runs on the BLE-HTML worker task; blehtml_send() may be
    // called from it.
    void (*on_message)(blehtml_client_t client, const uint8_t *data, size_t len);
    // Optional: a client was authorized (true), or an authorized client's session ended (false). Runs on
    // the worker task.
    void (*on_client)(blehtml_client_t client, bool authorized);
} blehtml_config_t;

// Starts NVS (if needed), the NimBLE host and advertising. The bundle and name must stay valid.
esp_err_t blehtml_start(const blehtml_config_t *config);

// Sends one Channel message (at most 4096 bytes) to a client's page. Blocks until it is queued.
// ESP_ERR_INVALID_STATE when the client is gone, not authorized, or not subscribed to the Channel.
esp_err_t blehtml_send(blehtml_client_t client, const void *data, size_t len);

// Sends one Channel message to every client that blehtml_ready() holds for. ESP_ERR_INVALID_STATE when
// there is none.
esp_err_t blehtml_send_all(const void *data, size_t len);

// True while the client is connected, authorized and subscribed to the Channel.
bool blehtml_ready(blehtml_client_t client);

typedef struct {
    // Network name; NULL: the name given to blehtml_start(). At most 32 bytes.
    const char *ssid;
    // Wi-Fi channel 1-13; 0: channel 1.
    uint8_t channel;
    // Time between beacons in TU (1.024 ms), 100-60000; 0: 100. Beacons go out when
    // esp_wifi_get_tsf_time(WIFI_IF_AP) is a multiple of beacon_tu * 1024 us (a 40 kHz receiver
    // next to the antenna saw each one 1-4 ms after that, for about 4 ms), so a device can time sensitive work between them.
    uint16_t beacon_tu;
} blehtml_wifi_config_t;

// The Wi-Fi route (SPEC.md section 9), for phones and computers without Web Bluetooth or the app: an open
// access point, a DNS server that answers every name with the device's address (so the phone's
// captive-portal check opens the page), and an HTTP server with the loader, the page and the presence
// check. Call after blehtml_start(). Starts the default event loop and esp_netif if the application has
// not; the application must not use Wi-Fi itself. Clients on Wi-Fi reach on_message() and blehtml_send()
// like Bluetooth ones. Stations are also limited by CONFIG_LWIP_MAX_SOCKETS: each needs 2 sockets, and
// the default 10 leaves room for 3. Without a call to this function none of the Wi-Fi code is linked in.
esp_err_t blehtml_wifi_start(const blehtml_wifi_config_t *config);

// Each phone on the network counts as a client (max_clients). While Bluetooth clients alone fill the
// device, the access point is off.

// Stops the access point for work its radio would disturb, if it runs and no station is joined; true if
// it stopped it. blehtml_wifi_resume() starts it again, unless Bluetooth clients filled the device meanwhile.
bool blehtml_wifi_pause(void);
void blehtml_wifi_resume(void);

// Switches the Wi-Fi route off (a joined station is dropped) or on again. On after blehtml_wifi_start().
void blehtml_wifi_set_enabled(bool on);

// Whether the access point is running now.
bool blehtml_wifi_running(void);

#ifdef __cplusplus
}
#endif
