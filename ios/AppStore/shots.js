// Taps through the app for the App Store screenshots, on a simulator that nobody is tapping. The app runs
// this in the loader and in the device page's frame (Debug build, -inject). Set STEP before launching:
//   devices  tap Connect; with -demo-devices the device list stays open
//   pin      tap Connect and the first 3 digits of the simulated device's PIN
//   page     enter the whole PIN, then use the hello page: LED on, and send a line of text
// With -mock display -dev examples/esp32s3-hello/page -screenshots for pin and page.
const STEP = 'page';
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const until = async (test) => { for (;;) { const v = test(); if (v) return v; await wait(200); } };

if (window.top === window) {
  (async () => {
    const connect = await until(() => [...document.querySelectorAll('#panel button')].find((b) => b.textContent === 'Connect'));
    await wait(1500);
    connect.click();
    if (STEP === 'devices') return;
    const enter = await until(() => [...document.querySelectorAll('#panel button')].find((b) => b.textContent === 'Enter a code'));
    await wait(800);
    enter.click();
    const pin = await until(() => document.getElementById('mock-screen').textContent);
    await until(() => document.querySelector('.pad button:not([disabled])'));
    await wait(800);
    for (const d of pin.slice(0, STEP === 'pin' ? 3 : pin.length)) {
      [...document.querySelectorAll('.pad button')].find((b) => b.textContent === d).click();
      await wait(350);
    }
  })();
} else if (STEP === 'page' && document.getElementById('on')) {
  (async () => {
    await until(() => document.getElementById('status').textContent === 'connected');
    await wait(1000);
    document.getElementById('on').click();
    await wait(1500);
    document.getElementById('text').value = 'hello from the app';
    document.getElementById('form').requestSubmit();
  })();
}
