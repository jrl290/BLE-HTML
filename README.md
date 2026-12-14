# BLE-HTML

A device carries its own web page and serves it over Bluetooth Low Energy. A loader page in the browser
connects with Web Bluetooth, downloads the device's page, checks it against the SHA-256 the device
announces, and runs it in a sandbox. The page then talks to the firmware over the same connection. The
phone or computer stays on its own Wi-Fi; nothing goes through the internet once the loader is cached.

A device can also serve the same page over its own open Wi-Fi network, for a phone with neither Web
Bluetooth nor the app: joining the network opens the page in the phone's sign-in window (SPEC.md section 9).

The protocol is in [SPEC.md](SPEC.md).

## Layout

| Path | Contents |
| --- | --- |
| `SPEC.md` | The protocol: GATT service, bundle transfer, message framing, presence checks, sandbox and page API. |
| `loader/` | The loader: a static site with no build step (`index.html`, `loader.js`, `protocol.js`, `sandbox.js`, `sw.js`), and `mock.js`, a simulated device. |
| `device/esp-idf/blehtml/` | Device side as an ESP-IDF component on NimBLE. |
| `examples/esp32s3-hello/` | Firmware for an ESP32-S3 that serves a small page: uptime, LED on/off, echo. |
| `tools/pack.py` | Gzips a page reproducibly (no timestamp, so the same page keeps the same SHA-256). |
| `tools/pack_loader.py` | Embeds the loader in the component (`loader_files.c`) for the Wi-Fi route. Run it after changing the loader; `--check` tells whether it is needed. |
| `tools/wifi-sim.mjs` | A simulated device on the Wi-Fi route (Node), for testing the loader's Wi-Fi mode in a browser. |
| `ios/` | The iPhone and iPad app: the loader in a web view, with Web Bluetooth supplied through CoreBluetooth (`web-bluetooth.js`, `BluetoothBridge.swift`). |
| `tools/macos-test/` | A Mac app (CoreBluetooth, no browser) that checks a device: Info, bundle and SHA-256, refusals before authorization, and optionally a failed PIN check. |

## Trying the loader without hardware

```bash
python3 tools/serve.py
```

Open `http://localhost:8471/?mock` in Chrome or Edge. The mock device behaves like the firmware at the
GATT level (185-byte MTU, chunked bundle, framed messages, both presence checks, lock-out after three
failures) and shows its LED in the corner of the page. With `?mock=display` it shows its PIN on a
simulated screen there instead of blinking it.

A device page of your own can run against a simulator of your device:

```bash
python3 tools/serve.py 8471 --dev path/to/page
```

`http://localhost:8471/?mock&page=/dev/index.html&sim=/dev/sim.js` loads `index.html` as the bundle, and
`sim.js` answers its Channel messages: it exports `message(text, send)`, and optionally `name` and
`tick(send)` (called every 5 s once the page is authorized). The hello example has one:
`python3 tools/serve.py 8471 --dev examples/esp32s3-hello/page`. A query
for the simulator goes inside the `sim` value, encoded (`sim=/dev/sim.js%3Ftype%3D18`).

Wi-Fi mode, against a simulated device that answers the same HTTP requests as the firmware:

```bash
node tools/wifi-sim.mjs --page path/to/index.html --sim path/to/sim.js
```

Open `http://localhost:8473/?wifi`. The simulator prints the PIN it would blink (also at `/dev/pin`), and
`/dev/leave` ends the session as if the phone had left the network.

## Hosting the loader

The loader is published at https://jrl290.github.io/BLE-HTML/ from `loader/`, by
`.github/workflows/pages.yml` on each push to main. Any static HTTPS host works; Web Bluetooth needs a secure context. The service worker (`sw.js`) caches the
loader on the first visit over HTTPS, so it opens offline afterwards. On `localhost` it is not registered,
so edits show up on reload.

Browsers: Chrome and Edge on Windows, macOS and ChromeOS, and Chrome on Android. Brave has Web Bluetooth
switched off until "Web Bluetooth API" is enabled in brave://flags. Safari and Firefox have no
Web Bluetooth, and every browser on iOS uses Safari's engine, so iPhone and iPad use the app in `ios/`
(below) or the Wi-Fi route.

## iPhone and iPad app

The app in `ios/` runs the loader in a web view and supplies `navigator.bluetooth` from CoreBluetooth. It
carries its own copy of `loader/` and serves it at `blehtml://app/`, so it never loads anything from the
network. The device page still runs in the loader's sandbox: the bridge answers only the loader's own frame,
and refuses calls from any other frame or origin. The shim covers what the loader uses: `requestDevice`
with service filters (the device list is a native sheet), GATT connect and disconnect, services and
characteristics, reads, writes with and without response, notifications, and `gattserverdisconnected`.
It needs iOS 16.4 or later (`DecompressionStream`).

The Xcode project is generated from `ios/project.yml`:

```bash
brew install xcodegen
```

```bash
cd ios && xcodegen
```

For signing, create `ios/Config/Local.xcconfig` (git-ignored) containing `DEVELOPMENT_TEAM = <team ID>`.
A bundle ID belongs to one team, so under any team but the repository owner's add
`PRODUCT_BUNDLE_IDENTIFIER = <an ID of your own>` too. Open `ios/BLEHTML.xcodeproj`, choose the iPhone or
iPad, and run. The phone needs Developer Mode on (Settings > Privacy & Security).

The simulator has no Bluetooth. Launched with `-mock`, the app uses the mock device instead (`-mock display`
for the simulated screen), set under the scheme's Run > Arguments or from the command line:

```bash
xcrun simctl launch booted io.github.jrl290.blehtml -mock display
```

`-dev <folder>` runs a device page and its simulator from a folder on the Mac (as `tools/serve.py --dev`
does), `-inject <file>` runs a script in the loader and the device page to tap through them, and
`-screenshots` and `-demo-devices` set up App Store screenshots; `ios/BLEHTML/DevOptions.swift` lists them.
`ios/AppStore/shots.js` is the script that took the store screenshots, and `ios/AppStore/caption.swift`
adds their captions. These options exist only in Debug
builds. Debug builds also print the loader's console
warnings and errors to Xcode's console, and the web view can be inspected from Safari's Develop menu.

## Device side (ESP-IDF)

Add `device/esp-idf` to `EXTRA_COMPONENT_DIRS` and call `blehtml_start()`:

```c
blehtml_config_t cfg = {
    .name = "My device",
    .bundle = page_start, .bundle_size = page_end - page_start, .bundle_gzip = true,
    .auth = BLEHTML_AUTH_PIN,         // the user types a PIN the LED blinks (or a screen shows)
    .led = led,                       // void led(bool on)
    // .show_pin = show_pin,         // a device with a screen: void show_pin(const char *pin), NULL clears it
    .pairing_window_s = 120,          // new presence checks only in the first 2 minutes after power-up
    .encrypt = true,
    .max_clients = 1,                 // pages served at once, over Bluetooth and Wi-Fi together
    .on_message = on_message,         // void on_message(blehtml_client_t client, const uint8_t *data, size_t len)
};
ESP_ERROR_CHECK(blehtml_start(&cfg));
blehtml_send(client, "hello", 5);     // to one page, once blehtml_ready(client)
blehtml_send_all("hello", 5);         // to every page that is ready
```

Each page is a client with its own session and its own presence check (SPEC.md 6.5). `on_message` says
which client a message came from, so the reply goes back to that page only. `on_client(client, authorized)`,
if set, hears when a client passes its check and when an authorized client leaves. Several clients suit a
device people watch together; a device where two users at once could undo each other's work, like a
programmer writing to another device, keeps `max_clients` at 1. Bluetooth connections are also limited by
`CONFIG_BT_NIMBLE_MAX_CONNECTIONS` (1 by default), and each client takes 4.7 KB of buffers. A client that
has not passed a check 2 minutes after it connected is dropped, so nobody can hold a seat without the PIN.

The Wi-Fi route is one more call after `blehtml_start()`. The network is named after the device and open;
each phone on it is a client, with the same page and presence check. Without this call none of the Wi-Fi
code is linked in.

```c
ESP_ERROR_CHECK(blehtml_wifi_start(NULL));   // or &(blehtml_wifi_config_t){ .ssid = "...", .channel = 6 }
```

Phones on the network take seats like Bluetooth connections do, and while Bluetooth clients alone fill
the device its access point is off. Each phone needs 2 lwIP sockets, so the default
`CONFIG_LWIP_MAX_SOCKETS=10` allows 3. Firmware whose own radio work suffers from the access point can stop
it around that work with `blehtml_wifi_pause()` and `blehtml_wifi_resume()`; the pause does nothing while a station is joined, and
returns false then. `blehtml_wifi_set_enabled(false)` switches the route off altogether. `beacon_tu` sets
the beacon interval (default 100 TU, about 0.1 s); `include/blehtml.h` says how to predict when each
beacon goes out, for firmware that wants to keep its own work clear of them.

`sdkconfig` needs NimBLE (`CONFIG_BT_ENABLED`, `CONFIG_BT_NIMBLE_ENABLED`), and for `encrypt`,
`CONFIG_BT_NIMBLE_SECURITY_ENABLE` and `CONFIG_BT_NIMBLE_SM_SC`. With `CONFIG_BT_NIMBLE_NVS_PERSIST` the
bonds survive a restart. The example's `sdkconfig.defaults` sets all of them.

Build the example with PlatformIO:

```bash
cd examples/esp32s3-hello && pio run
```

`pack_page.py` packs `page/index.html` into `src/page.html.gz` before each build.

## Status

- The loader, run against the mock device in Chromium: connect, page download and checksum, both
  presence checks (pass and fail), token reuse after a dropped link, page and firmware messages in both
  directions.
- The component and the example build with ESP-IDF 5.5 (PlatformIO `espressif32@6.12.0`) without warnings.
- On hardware (an ESP32-S3-WROOM-1U-N8R8 with an antenna, checked from macOS with `tools/macos-test`):
  the 1022-byte page downloads in 0.04 s with a matching SHA-256, on the first connection and on later
  ones after bonding; Channel messages and a made-up token are refused before authorization; a PIN check
  (blinked) runs and refuses a wrong answer.
- The Wi-Fi route: the loader in Wi-Fi mode against `tools/wifi-sim.mjs` in Chromium (PIN check, a wrong
  PIN, the session ending, a second page taking over, a larger device page and its simulator). The
  firmware runs on an ESP32-S3-WROOM-1U board next to Bluetooth (Bluetooth still checked with `tools/macos-test`);
  not yet tried from a phone.
- The iOS app in the simulator (iPhone 17, iOS 26.5) with the mock device: connect, PIN check, the
  device page and its messages in both directions, a dropped link and a reconnect without a new PIN check.
  Without `-mock` the native device list opens and reports that there is no Bluetooth. Not yet run on an
  iPhone or iPad against a device.
- Not covered yet: signed bundles, storage for the device page, encryption on the Wi-Fi route (SPEC.md
  section 10).
