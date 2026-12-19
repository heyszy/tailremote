import test from 'node:test';
import assert from 'node:assert/strict';
import { resolveOfferMaxSize } from '../web/display-mode.js';
import { createInputHarness } from './input-harness.mjs';

function withScreenEnv(screen, dpr, fn) {
  const prevWindow = globalThis.window;
  const prevScreen = globalThis.screen;
  globalThis.screen = screen;
  globalThis.window = { devicePixelRatio: dpr };
  try {
    return fn();
  } finally {
    globalThis.window = prevWindow;
    globalThis.screen = prevScreen;
  }
}

test('touch viewer Maxxing requests >= 3840x2160 for landscape hosts and 2160x3840 for portrait hosts', () => {
  const devices = [
    { screen: { width: 420, height: 933 }, dpr: 3 },
    { screen: { width: 820, height: 1180 }, dpr: 2 },
    { screen: { width: 1180, height: 820 }, dpr: 2 },
  ];
  const landscapeHosts = [
    { pixelWidth: 3456, pixelHeight: 2234 },
    { pixelWidth: 3840, pixelHeight: 2160 },
  ];
  const portraitHost = { pixelWidth: 1640, pixelHeight: 2360 };

  for (const { screen, dpr } of devices) {
    withScreenEnv(screen, dpr, () => {
      for (const host of landscapeHosts) {
        const size = resolveOfferMaxSize(true, host, false);
        assert.ok(size.maxWidth >= 3840 && size.maxHeight >= 2160);
      }
      assert.deepEqual(resolveOfferMaxSize(true, portraitHost, false), {
        maxWidth: 2160,
        maxHeight: 3840,
      });
    });
  }
});

test('touch viewer Data Saver caps to 1920x1080 landscape and 1080x1920 portrait', () => {
  withScreenEnv({ width: 420, height: 933 }, 3, () => {
    assert.deepEqual(resolveOfferMaxSize(true, { pixelWidth: 3456, pixelHeight: 2234 }, true), {
      maxWidth: 1920,
      maxHeight: 1080,
    });
    assert.deepEqual(resolveOfferMaxSize(true, { pixelWidth: 1640, pixelHeight: 2360 }, true), {
      maxWidth: 1080,
      maxHeight: 1920,
    });
  });
});

test('desktop viewer requests physical screen dimensions', () => {
  const host = { pixelWidth: 3840, pixelHeight: 2160 };
  const cases = [
    { screen: { width: 1728, height: 1117 }, dpr: 2, expected: { maxWidth: 3456, maxHeight: 2234 } },
    { screen: { width: 1920, height: 1080 }, dpr: 1, expected: { maxWidth: 1920, maxHeight: 1080 } },
    { screen: { width: 2560, height: 1440 }, dpr: 1.5, expected: { maxWidth: 3840, maxHeight: 2160 } },
  ];
  for (const { screen, dpr, expected } of cases) {
    withScreenEnv(screen, dpr, () => {
      assert.deepEqual(resolveOfferMaxSize(false, host, false), expected);
    });
  }
});

test('releaseAll releases all held keys and mouse buttons without leftovers', () => {
  const { input, sent, dispatchKey, dispatchStage } = createInputHarness();
  dispatchKey('keydown', { code: 'ControlLeft', ctrlKey: true });
  dispatchKey('keydown', { code: 'KeyA', ctrlKey: true });
  dispatchStage('mousedown', { button: 0, buttons: 1, clientX: 640, clientY: 360 });
  dispatchStage('mousedown', { button: 2, buttons: 3, clientX: 640, clientY: 360 });
  sent.length = 0;

  input.releaseAll();

  const releasedKeys = sent.filter((m) => m.type === 'key' && m.action === 'up').map((m) => m.code);
  const releasedButtons = sent.filter((m) => m.type === 'pointer' && m.action === 'up').map((m) => m.button);
  assert.deepEqual(releasedKeys.sort(), ['ControlLeft', 'KeyA']);
  assert.deepEqual(releasedButtons.sort((a, b) => a - b), [0, 2]);

  sent.length = 0;
  input.releaseAll();
  assert.deepEqual(sent, []);
});
