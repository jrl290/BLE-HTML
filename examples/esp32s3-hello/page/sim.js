// The hello firmware (src/main.c) for the loader's simulated device:
//   python3 tools/serve.py 8471 --dev examples/esp32s3-hello/page
//   http://localhost:8471/?mock&page=/dev/index.html&sim=/dev/sim.js
// pack_page.py packs only index.html, so this file never goes into the firmware.

export const name = 'BLE-HTML hello';

const boot = Date.now();

export function message(text, send) {
  if (text === 'led on' || text === 'led off') send(`LED ${text.slice(4)}`);
  else send(`got ${new TextEncoder().encode(text).length} bytes: ${text.toUpperCase()}`);
}

export function tick(send) {
  send(`uptime ${Math.round((Date.now() - boot) / 1000)} s`);
}
