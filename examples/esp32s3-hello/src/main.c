// BLE-HTML hello: serves page/index.html over Bluetooth LE. The page shows the device's uptime, switches
// the LED, and sends text that comes back upper-cased.

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "blehtml.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifndef LED_GPIO
#define LED_GPIO 21
#endif
#ifndef LED_ON_LEVEL
#define LED_ON_LEVEL 0
#endif

extern const uint8_t page_start[] asm("_binary_page_html_gz_start");
extern const uint8_t page_end[] asm("_binary_page_html_gz_end");

static void led(bool on)
{
    gpio_set_level(LED_GPIO, on ? LED_ON_LEVEL : !LED_ON_LEVEL);
}

// From a page: "led on", "led off", or any other text, which is sent back upper-cased to that page.
static void on_message(blehtml_client_t client, const uint8_t *data, size_t len)
{
    char text[200];
    size_t n = len < sizeof text - 1 ? len : sizeof text - 1;
    memcpy(text, data, n);
    text[n] = 0;
    char reply[220];
    if (!strcmp(text, "led on") || !strcmp(text, "led off")) {
        led(text[5] == 'n');
        snprintf(reply, sizeof reply, "LED %s", text + 4);
    } else {
        for (char *p = text; *p; p++) *p = toupper((unsigned char)*p);
        snprintf(reply, sizeof reply, "got %u bytes: %s", (unsigned)len, text);
    }
    blehtml_send(client, reply, strlen(reply));
}

static void on_client(blehtml_client_t client, bool authorized)
{
    ESP_LOGI("hello", "client %08lx %s", (unsigned long)client, authorized ? "authorized" : "gone");
}

void app_main(void)
{
    gpio_config_t io = { .pin_bit_mask = 1ULL << LED_GPIO, .mode = GPIO_MODE_OUTPUT };
    ESP_ERROR_CHECK(gpio_config(&io));
    led(false);

    blehtml_config_t cfg = {
        .name = "BLE-HTML hello",
        .bundle = page_start,
        .bundle_size = page_end - page_start,
        .bundle_gzip = true,
        .auth = BLEHTML_AUTH_PIN,        // blinked on the LED; add BLEHTML_AUTH_LED_TIMING to offer both
        .led = led,
        .pairing_window_s = 120,
        .encrypt = true,
        .max_clients = 3,                 // needs CONFIG_BT_NIMBLE_MAX_CONNECTIONS=3 (sdkconfig.defaults)
        .on_message = on_message,
        .on_client = on_client,
    };
    ESP_ERROR_CHECK(blehtml_start(&cfg));

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        char t[40];
        int n = snprintf(t, sizeof t, "uptime %lld s", (long long)(esp_timer_get_time() / 1000000));
        blehtml_send_all(t, n);           // to every page that is connected and authorized
    }
}
