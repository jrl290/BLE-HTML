# BLE-HTML protocol, version 1 (draft)

A device carries its own web page and serves it over Bluetooth Low Energy (BLE). A browser with Web
Bluetooth, or a native app that implements the same loader, downloads the page from the device, checks
it, and runs it in a sandbox. The page then talks to the device through the loader over the same BLE
connection. Neither side needs Wi-Fi or the internet once the loader is installed. A device can also offer
the same page over its own Wi-Fi network, for phones with neither (section 9).

The key words MUST, SHOULD and MAY are used as in RFC 2119.

## 1. Roles

- **Device:** the BLE peripheral. It holds one page (the *bundle*) and implements the GATT service below.
- **Loader:** the program on the phone or computer. In a browser it is a web page served over HTTPS
  (Web Bluetooth only works in a secure context), cached for offline use. In a native app it is the same
  logic around a web view.
- **Device page:** the bundle, running inside the loader's sandbox. It has no Bluetooth access of its own.

A browser can't open a page from a Bluetooth device directly: there is no URL for it. That is why a
loader exists, and why one loader at one address can serve every device that implements this protocol.

## 2. GATT service

One primary service. All UUIDs are 128-bit.

| Name | UUID | Properties | Encryption | Authorization |
| --- | --- | --- | --- | --- |
| Service | `7ddf0100-0caa-49d0-97c5-47b9d74b27cf` | | | |
| Info | `7ddf0101-0caa-49d0-97c5-47b9d74b27cf` | read | no | no |
| Bundle | `7ddf0102-0caa-49d0-97c5-47b9d74b27cf` | write, notify | no | no |
| Auth | `7ddf0103-0caa-49d0-97c5-47b9d74b27cf` | write, notify | SHOULD | no |
| Channel | `7ddf0104-0caa-49d0-97c5-47b9d74b27cf` | write, write without response, notify | SHOULD | yes, if the device requires it |

The device MUST put the service UUID in its advertising data or scan response, so that a loader can
filter on it (`navigator.bluetooth.requestDevice({filters: [{services: [SERVICE]}]})`). It SHOULD put
its name in the scan response.

"Encryption SHOULD" means the device should mark the characteristic as requiring an encrypted link. The
operating system then pairs (LE Secure Connections, Just Works is enough) the first time the loader
touches it. Without encryption, anyone in range can read the traffic and inject writes into a session
that someone else authorized.

A device that bonds MUST keep each bonded central's subscriptions (CCCD values) with the bond and treat
them as current once the link is encrypted again. macOS does not write the CCCDs again when it reconnects
to a bonded device, so a device that waits for a new subscription never sends on Auth or Channel.

## 3. Info

A UTF-8 JSON object, at most 512 bytes (the largest attribute value ATT allows):

```json
{
  "blehtml": 1,
  "id": "a0b1c2d3e4f5",
  "name": "Example device",
  "bundle": {"size": 18342, "sha256": "9f2c…64 hex digits…", "encoding": "gzip"},
  "auth": ["pin"],
  "pairing": true,
  "retry_s": 0
}
```

| Field | Meaning |
| --- | --- |
| `blehtml` | Protocol version. This document is 1. |
| `id` | Stable identifier of this device, unique per device, at most 32 characters. The loader keys its tokens and its bundle cache on it. |
| `name` | Name to show to the user. |
| `bundle.size` | Size of the bundle in bytes, as stored (after compression). |
| `bundle.sha256` | SHA-256 of the bundle as stored, lowercase hex. |
| `bundle.encoding` | `gzip` or `identity`. |
| `auth` | Presence checks the device offers (section 6). Empty: no authorization, the channel is open to anyone who connects. |
| `pairing` | Whether the device accepts a new presence check right now (section 6.4). |
| `retry_s` | Seconds until the device accepts another presence check after failures; 0 when it accepts one now. |

Unknown fields MUST be ignored.

## 4. Bundle

The bundle is one HTML document with everything inlined (scripts, styles, images as `data:` URLs).
After decoding it MUST be UTF-8.

Transfer:

1. The loader subscribes to Bundle notifications.
2. The loader writes a request: `offset` (uint32, little-endian) followed by `length` (uint32,
   little-endian; 0 means up to the end).
3. The device notifies chunks, in order, each one `offset` (uint32, little-endian) followed by the data.
   A chunk carries at most min(ATT_MTU − 3, 512) − 4 bytes of data. The device stops after the requested
   range.
4. A new request cancels a transfer still running.

The device MUST answer a request even if it has not seen the loader subscribe on this connection. A
bonded central relies on the subscription stored from an earlier connection (section 2), and Bundle does
not require the encrypted link that would bring the stored subscription back.

The loader checks that the chunks are contiguous. If one is missing, it requests the range again from
the first missing byte. When it has `bundle.size` bytes it MUST check the SHA-256 against `Info` and
MUST discard the bundle if they differ. It SHOULD cache bundles by SHA-256, so a device whose bundle has
not changed loads without a transfer.

## 5. Framed messages (Auth and Channel)

Auth and Channel carry messages that can be longer than one attribute value, so both use the same
framing. Each write or notification is one fragment:

| Byte | Meaning |
| --- | --- |
| 0 | bit 7: last fragment of the message. Bits 0–6: fragment sequence number. |
| 1… | Message bytes. |

The sequence number counts fragments sent on that characteristic in that direction, starting at 0 on
each connection, modulo 128. A receiver that sees a gap drops the message it was assembling and starts
over with the fragment that arrived.

Fragment sizes:

- Device to loader: at most ATT_MTU − 3 bytes per notification, and never more than 512 (Android
  discards longer notifications).
- Loader to device: at most 180 bytes per write. Web Bluetooth does not report the MTU; 180 bytes fit
  in one write at the MTU that macOS, Windows and Android negotiate, and a device that negotiated a
  smaller MTU still receives them through long writes.

Maximum message size: 512 bytes on Auth. On Channel the device decides; the reference implementation
accepts 4096.

## 6. Presence check (Auth)

A presence check shows that the person using the loader can see the device. A device that lists methods
in `Info.auth` MUST refuse Channel traffic from a client (section 6.5) until that client is authorized,
either by a presence check or by a token from an earlier one.

Auth messages are UTF-8 JSON objects with an `op` field.

### 6.1 Token

After a successful check the device gives the loader a token: 16 random bytes, as 32 hex digits. The
loader stores it under `Info.id` and sends it at the start of later connections:

```
loader → {"op": "token", "token": "…32 hex…"}
device → {"op": "token", "ok": true}
```

A device SHOULD keep at least 8 tokens and forget the oldest first.

### 6.2 pin

The device shows a short code (PIN) and the user types it on a keypad in the loader. The keypad has the
digits 1 to 9 whatever the device has, so the user sees the same thing on every device. The device shows
the PIN in one of two ways, and says which in `started`:

- `blinks`: the LED blinks one digit at a time, each digit as that many blinks. Digits are 2 to 9: a
  single blink is easy to miss. The device blinks the next digit only after the loader has sent the
  answer for the previous one.
- `display`: the device shows the whole PIN on its screen, digits 1 to 9. The loader sends the digits once
  the user has typed them all, so the user can correct a digit before the last one.

```
loader → {"op": "start", "method": "pin"}
device → {"op": "started", "method": "pin", "digits": 3, "shows": "blinks"}
device → {"op": "shown", "round": 1}       ready for digit 1 (with blinks: after its blinks)
loader → {"op": "answer", "digit": 3}
device → {"op": "shown", "round": 2}
loader → {"op": "answer", "digit": 7}
device → {"op": "shown", "round": 3}
loader → {"op": "answer", "digit": 2}
device → {"op": "result", "ok": true, "token": "…"}  or  {"op": "result", "ok": false, "retry_s": 0}
```

The device takes one answer per digit, in order, and gives one result after the last, without saying
which digit was wrong. A verdict per digit would let a guesser find the PIN one digit at a time. An answer
that arrives while its digit is still blinking counts for that digit and ends it. A device with a screen
clears it when the check ends.

A guess passes once in 8^n attempts with blinks and once in 9^n with a screen, for n digits. The reference
implementation uses 3 digits with blinks (once in 512) and 6 on a screen (once in 531441).

### 6.3 led-timing

Optional. Less familiar to users than a PIN, so a device should offer it as well as `pin`, not instead.

```
loader → {"op": "start", "method": "led-timing"}
device → {"op": "started", "method": "led-timing", "cycles": 4}
         (the LED goes on and off `cycles` times; the user holds a button on screen while it is on)
loader → {"op": "press"}      when the user presses
loader → {"op": "release"}    when the user lets go
device → {"op": "result", "ok": true, "token": "…"}  after the pattern ends
```

The device times the events on its own clock, as they arrive. The reference implementation uses 4 on
periods and 4 off periods, each 1, 2 or 3 s at random, and accepts a press 0.1–0.9 s after the LED goes
on and a release 0.1–0.9 s after it goes off. Pressing before the LED goes on fails the check. The
choices are further apart than the 0.8 s acceptance window, so a press that is not timed from the LED
matches at most one of them: a guess passes once in 3^8 = 6561 attempts.

### 6.4 Limits

- A device SHOULD accept new presence checks only for a while after it is powered on (`Info.pairing`).
  The reference implementation uses 2 minutes. A device without a power switch is re-opened by
  unplugging it.
- After 3 failures the device SHOULD refuse checks for a time that doubles with each further failure
  (`retry_s`). The reference implementation starts at 60 s and stops doubling at 1 hour.
- The failure count SHOULD survive a restart; otherwise unplugging the device gives a guesser new tries.
  The reference implementation keeps it in flash until a check passes. A device that starts up locked
  is locked again for the full time, since it cannot tell how long it was off. Its pairing window opens
  when that lock-out ends, so the owner can always get in by waiting.
- Errors: `{"op": "error", "error": "<code>", "retry_s": n}` with the codes `pairing-closed`, `locked`,
  `unknown-method`, `busy`, `not-authorized`, `expired` (section 6.5).

### 6.5 Clients

A client is one loader's session: a Bluetooth connection, or a page on a phone on the device's network
(section 9). A device MAY serve several clients at once. Each has its own session: its own presence check
or token, its own fragment sequence numbers (section 5), its own Bundle transfer and its own Channel
messages. The firmware sends each message to one client, or to every authorized client; a client never
receives a reply to another client's message.

- **Seats.** Bluetooth connections and stations on the device's network share a fixed number of seats;
  the reference implementation's default is 1. While every seat is taken the device does not advertise,
  and its access point takes no more stations. A client that reaches a full device anyway is turned away:
  the device ends the Bluetooth connection, or removes the station from the network.
- **One check at a time.** The device has one LED or screen to show a PIN on, so a client that starts a
  presence check while another client's check runs gets `busy`. A `start` from the client whose check is
  running ends that check, with no result, and starts the new one.
- **Time to pass the check.** A device that requires authorization SHOULD drop a client that is still not
  authorized some time after it connected, so that nobody can hold a seat without passing a check. The
  reference implementation allows 2 minutes. Over Bluetooth it sends an `expired` error and then ends
  the connection; over Wi-Fi it ends the session and removes the station from the network.

## 7. Running the page

The loader MUST run the bundle so that it cannot reach the loader's storage or Bluetooth permissions:

- In a browser: an `<iframe sandbox="allow-scripts allow-forms allow-modals">` with the document as
  `srcdoc` and without `allow-same-origin`, which gives it an opaque origin.
- The loader inserts, at the start of `<head>`, a Content-Security-Policy that blocks network access
  (`default-src 'none'`, inline scripts and styles, `data:` and `blob:` images, fonts and media), and the
  bridge script (section 8).

A device page is self-contained and works offline. It cannot load anything from the network.

## 8. Page API

The bridge defines `window.blehtml` before the page's own scripts run:

| Member | Meaning |
| --- | --- |
| `blehtml.send(data)` | Send one Channel message. `data` is a string (sent as UTF-8), an `ArrayBuffer` or a typed array. |
| `blehtml.onmessage = (bytes) => {}` | Called with a `Uint8Array` for each Channel message from the device. Messages that arrive before the handler is set are kept and delivered when it is. |
| `blehtml.onstatus = (connected) => {}` | Called when the connection drops or comes back. |
| `blehtml.connected` | Current connection state. Set before the page's scripts run. |
| `blehtml.info` | The device's `Info` object. Set before the page's scripts run. |

Messages between the loader and the sandbox use `postMessage` with objects of the form
`{blehtml: "<kind>", …}`. Both sides check the message source (`event.source`), since the sandbox's
origin is `null`.

## 9. Wi-Fi route

Optional. For a phone or computer with neither Web Bluetooth nor the app, such as an iPhone with only
Safari: the device runs its own Wi-Fi network and serves the loader itself, so nothing has to be installed
or changed on the phone. The device page and its API are the same as over Bluetooth.

### 9.1 Network

- An open access point (no password) named after the device. Each station on it takes a seat (section
  6.5). While Bluetooth connections alone fill the device the access point is off, so the network
  disappears from phones' lists until a seat comes free.
- DHCP gives the device's address as router and DNS server. The DNS server answers every A query with the
  device's address, and every other query with no records.
- Phones test a new network by fetching a known address (Apple: `captive.apple.com/hotspot-detect.html`,
  Android: `/generate_204`, Windows: `/connecttest.txt`). The device answers a request for any path it
  does not serve, and a request for the loader under any other host name, with `302` and a body,
  `Location: http://<device address>/`. The phone takes the network for one with a sign-in page and opens
  the loader in its sign-in window.

### 9.2 Requests

All on `http://<device address>`, all answered with `Cache-Control: no-store`:

| Request | Answer |
| --- | --- |
| `GET /`, `/loader.js`, `/protocol.js`, `/sandbox.js` | The loader, with `Content-Encoding: gzip`. |
| `GET /blehtml/info` | Info (section 3). `pairing` is always true here (section 9.3). |
| `GET /blehtml/bundle` | The bundle as `application/octet-stream` (opened directly, it must not run outside the sandbox), with `Content-Encoding: gzip` when its encoding is `gzip`. |
| `POST /blehtml/auth?c=<client>` | Body: one Auth message (section 6). `204`. |
| `POST /blehtml/channel?c=<client>` | Body: one Channel message. `204`, or `403` before the session is authorized. |
| `GET /blehtml/events?c=<client>&ack=<n>` | The device's messages after number `n`. |

**Sessions.** `<client>` is 16 hex digits the loader picks at random when it starts. Each station has at
most one session, which is one client (section 6.5). A request with a client id the device has not seen
starts a session for the station it comes from and ends that station's earlier one: the last page opened
on a phone takes over. The session also ends when the station leaves the network. Requests from an ended
session are answered `410`, and a request from an address that is not a station on the network `403`. A
session starts unauthorized. A station whose page is not authorized within the time in section 6.5,
counted from when it joined or from when its latest page started, is removed from the network.

**Events.** A long poll: the device answers as soon as it has messages numbered above `ack`, or after
20 s with an empty body. The body is the messages back to back, each one:

| Bytes | Meaning |
| --- | --- |
| 1 | Kind: `A` (0x41) Auth, `C` (0x43) Channel. |
| 4 | Sequence number, uint32, little-endian; from 1 in each session. |
| 2 | Length, uint16, little-endian. |
| length | The message. |

The loader sends the highest number it has received as `ack`. The device keeps each message until a
request acknowledges it, so messages in an answer that never arrived come again. A new events request
from the current client answers its earlier one, if still held, with an empty body.

### 9.3 Presence check

The same Auth messages and checks as section 6. One check runs at a time across all clients (`busy`).

- **No tokens.** Anyone in range of the open network can read its traffic, and a token read there would
  work over Bluetooth. The device never gives one over Wi-Fi (the `result` has no `token`) and answers
  `token` with `ok: false`. Every session starts with a presence check.
- **No pairing window.** Since every visit needs a check, a window after power-up would lock out every
  visit after the first minutes. The failure count and the lock-out (6.4) are shared with Bluetooth.

### 9.4 Loader

The loader runs in Wi-Fi mode when it is not in a secure context (it came from the device over `http`),
or with `?wifi`. Then it:

- stores nothing: no tokens, and no bundle cache, since every device that serves the loader has the same
  origin (the address its DHCP hands out, typically `192.168.4.1`), so one device could plant a page in
  the cache under another's checksum;
- does not check the SHA-256: `crypto.subtle` is missing outside a secure context, and the bundle comes
  from the same server as the loader itself;
- runs the page in the same sandbox, with the same page API (section 8).

### 9.5 Limits

The open network carries the presence check and all Channel traffic in the clear. Someone in radio range
can read it, and can send Channel messages as the current client by using the client id they read. The
device accepts them only while that session is authorized, but cannot tell the two senders apart.

## 10. Not covered yet

- Signed bundles (a manufacturer key, so the loader can show who made the page).
- Storage for the device page (a key-value store the loader keeps per device id).
- More than one bundle per device, and resources other than the HTML document.
- Encryption on the Wi-Fi route, such as a key agreed from the PIN.
