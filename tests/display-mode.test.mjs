import test from 'node:test';
import assert from 'node:assert/strict';
import { normalizeMacVirtualTarget, viewerScreenSize, viewerMatchTarget } from '../web/display-mode.js';

function withViewerEnv(env, fn) {
  const prev = {
    window: globalThis.window,
    document: globalThis.document,
    screen: globalThis.screen,
  };
  const stage = env.stage ?? null;
  globalThis.screen = env.screen ?? { width: 1920, height: 1080 };
  globalThis.document = {
    fullscreenElement: env.fullscreenElement ?? null,
    getElementById: (id) => (id === 'stage' ? stage : null),
  };
  globalThis.window = {
    devicePixelRatio: env.dpr ?? 1,
    innerWidth: env.innerWidth ?? 0,
    innerHeight: env.innerHeight ?? 0,
    outerHeight: env.outerHeight ?? 0,
    orientation: env.windowOrientation,
    navigator: { standalone: Boolean(env.navigatorStandalone) },
    matchMedia: (query) => ({
      matches: Boolean(
        (env.displayModeFullscreen && query === '(display-mode: fullscreen)') ||
          (env.displayModeStandalone && query === '(display-mode: standalone)') ||
          (env.pointerCoarse && query === '(pointer: coarse)'),
      ),
    }),
  };
  try {
    return fn();
  } finally {
    globalThis.window = prev.window;
    globalThis.document = prev.document;
    globalThis.screen = prev.screen;
  }
}

test('notched MacBook fullscreen uses usable stage size for macOS and Windows hosts', () => {
  const stage = { getBoundingClientRect: () => ({ width: 1280, height: 800 }) };
  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: { getBoundingClientRect: () => ({ width: 1280, height: 800 }) },
      stage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 800 });
      assert.deepEqual(viewerMatchTarget('macos'), { width: 1280, height: 800, hiDPI: true });
      assert.deepEqual(viewerMatchTarget('macos', { hiDPI: false }), { width: 1280, height: 800, hiDPI: false });
      assert.deepEqual(viewerMatchTarget('windows'), { width: 2560, height: 1600, hiDPI: false });
    },
  );
});

test('external 1920x1080 display fullscreen preserves full dimensions at 1x', () => {
  const stage = { getBoundingClientRect: () => ({ width: 1920, height: 1080 }) };
  withViewerEnv(
    {
      screen: { width: 1920, height: 1080 },
      dpr: 1,
      fullscreenElement: stage,
      stage,
    },
    () => {
      assert.deepEqual(viewerMatchTarget('macos'), { width: 1920, height: 1080, hiDPI: false });
      assert.deepEqual(viewerMatchTarget('windows'), { width: 1920, height: 1080, hiDPI: false });
    },
  );
});

test('windowed mode uses screen dimensions instead of arbitrary window size', () => {
  const stage = { getBoundingClientRect: () => ({ width: 1000, height: 700 }) };
  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: null,
      stage,
    },
    () => {
      assert.deepEqual(viewerMatchTarget('macos'), { width: 1280, height: 832, hiDPI: true });
      assert.deepEqual(viewerMatchTarget('windows'), { width: 2560, height: 1664, hiDPI: false });
    },
  );
});

test('fullscreen stage measurement is immune to actualPixels scrollbars', () => {
  const stage = {
    clientWidth: 1268,
    clientHeight: 800,
    getBoundingClientRect: () => ({ width: 1280, height: 800 }),
  };
  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: stage,
      stage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 800 });
    },
  );
});

test('native OS fullscreen uses stage only when browser chrome is absent', () => {
  const stage = { getBoundingClientRect: () => ({ width: 1280, height: 800 }) };
  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: null,
      displayModeFullscreen: true,
      outerHeight: 800,
      innerHeight: 800,
      stage,
    },
    () => {
      assert.deepEqual(viewerMatchTarget('macos'), { width: 1280, height: 800, hiDPI: true });
    },
  );

  const tabbedStage = { getBoundingClientRect: () => ({ width: 1280, height: 713 }) };
  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: null,
      displayModeFullscreen: true,
      outerHeight: 800,
      innerHeight: 713,
      stage: tabbedStage,
    },
    () => {
      assert.deepEqual(viewerMatchTarget('macos'), { width: 1280, height: 832, hiDPI: true });
    },
  );
});

test('zero-sized stage falls back cleanly to fullscreenElement, inner size, or screen', () => {
  const zeroStage = { getBoundingClientRect: () => ({ width: 0, height: 0 }) };
  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: { getBoundingClientRect: () => ({ width: 1280, height: 800 }) },
      stage: zeroStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 800 });
    },
  );

  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: { getBoundingClientRect: () => ({ width: 0, height: 0 }) },
      innerWidth: 1280,
      innerHeight: 800,
      stage: zeroStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 800 });
    },
  );

  withViewerEnv(
    {
      screen: { width: 1280, height: 832 },
      dpr: 2,
      fullscreenElement: { getBoundingClientRect: () => ({ width: 0, height: 0 }) },
      innerWidth: 0,
      innerHeight: 0,
      stage: zeroStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 832 });
    },
  );
});

test('iPadOS landscape orientation swaps portrait-fixed screen dimensions outside fullscreen', () => {
  for (const type of ['landscape-primary', 'landscape-secondary']) {
    withViewerEnv(
      {
        screen: { width: 820, height: 1180, orientation: { type, angle: 90 } },
        dpr: 2,
      },
      () => {
        assert.deepEqual(viewerScreenSize(), { width: 1180, height: 820 });
        assert.deepEqual(viewerMatchTarget('macos'), { width: 1180, height: 820, hiDPI: true });
        assert.deepEqual(viewerMatchTarget('windows'), { width: 2360, height: 1640, hiDPI: false });
      },
    );
  }

  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'portrait-primary', angle: 0 } },
      dpr: 2,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 820, height: 1180 });
    },
  );
});

test('legacy iOS window.orientation fallback handles landscape and portrait', () => {
  for (const windowOrientation of [90, -90]) {
    withViewerEnv(
      {
        screen: { width: 820, height: 1180 },
        windowOrientation,
        dpr: 2,
      },
      () => {
        assert.deepEqual(viewerScreenSize(), { width: 1180, height: 820 });
      },
    );
  }

  for (const windowOrientation of [0, 180]) {
    withViewerEnv(
      {
        screen: { width: 820, height: 1180 },
        windowOrientation,
        dpr: 2,
      },
      () => {
        assert.deepEqual(viewerScreenSize(), { width: 820, height: 1180 });
      },
    );
  }
});

test('desktop narrow windows, portrait monitors, and Android tablets keep correct orientation', () => {
  // Desktop narrow portrait window on landscape monitor must stay landscape.
  withViewerEnv(
    {
      screen: { width: 1920, height: 1080, orientation: { type: 'landscape-primary', angle: 0 } },
      innerWidth: 600,
      innerHeight: 900,
      dpr: 1,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1920, height: 1080 });
    },
  );

  // Desktop vertical monitor with wide window and angle 90 must stay portrait.
  withViewerEnv(
    {
      screen: { width: 1080, height: 1920, orientation: { type: 'portrait-primary', angle: 90 } },
      innerWidth: 1000,
      innerHeight: 600,
      dpr: 1,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1080, height: 1920 });
    },
  );

  // iPad landscape in narrow Split View / Stage Manager uses landscape screen orientation.
  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'landscape-primary', angle: 90 } },
      innerWidth: 420,
      innerHeight: 820,
      dpr: 2,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1180, height: 820 });
    },
  );

  // Android tablet landscape already reports landscape screen dimensions (no double-swap).
  withViewerEnv(
    {
      screen: { width: 1280, height: 800, orientation: { type: 'landscape-primary', angle: 0 } },
      dpr: 2,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 800 });
    },
  );
});

test('iPad Home Screen standalone PWA uses visible stage height even with Magic Keyboard', () => {
  const landscapeStage = { getBoundingClientRect: () => ({ width: 1180, height: 796 }) };
  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'landscape-primary', angle: 90 } },
      dpr: 2,
      navigatorStandalone: true,
      pointerCoarse: false,
      stage: landscapeStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1180, height: 796 });
      assert.deepEqual(viewerMatchTarget('macos'), { width: 1180, height: 796, hiDPI: true });
      assert.deepEqual(viewerMatchTarget('windows'), { width: 2360, height: 1592, hiDPI: false });
    },
  );

  const portraitStage = { getBoundingClientRect: () => ({ width: 820, height: 1156 }) };
  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'portrait-primary', angle: 0 } },
      dpr: 2,
      navigatorStandalone: true,
      pointerCoarse: true,
      stage: portraitStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 820, height: 1156 });
    },
  );
});

test('touch standalone PWA uses visible stage while desktop PWA and browser tabs keep screen size', () => {
  const stage = { getBoundingClientRect: () => ({ width: 1000, height: 700 }) };

  // Android touch standalone PWA uses visible stage.
  withViewerEnv(
    {
      screen: { width: 1280, height: 800, orientation: { type: 'landscape-primary', angle: 0 } },
      dpr: 2,
      displayModeStandalone: true,
      pointerCoarse: true,
      stage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1000, height: 700 });
    },
  );

  // Desktop standalone PWA windowed keeps physical screen dimensions.
  withViewerEnv(
    {
      screen: { width: 1280, height: 832, orientation: { type: 'landscape-primary', angle: 0 } },
      dpr: 2,
      displayModeStandalone: true,
      pointerCoarse: false,
      stage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1280, height: 832 });
    },
  );

  // Touch Safari tab (non-standalone) keeps orientation-adjusted screen dimensions.
  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'landscape-primary', angle: 90 } },
      dpr: 2,
      displayModeStandalone: false,
      navigatorStandalone: false,
      pointerCoarse: true,
      stage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1180, height: 820 });
    },
  );

  // Standalone zero-sized stage falls back to innerWidth/innerHeight, then orientation-adjusted screen.
  const zeroStage = { getBoundingClientRect: () => ({ width: 0, height: 0 }) };
  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'landscape-primary', angle: 90 } },
      dpr: 2,
      navigatorStandalone: true,
      innerWidth: 1180,
      innerHeight: 796,
      stage: zeroStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1180, height: 796 });
    },
  );
  withViewerEnv(
    {
      screen: { width: 820, height: 1180, orientation: { type: 'landscape-primary', angle: 90 } },
      dpr: 2,
      navigatorStandalone: true,
      innerWidth: 0,
      innerHeight: 0,
      stage: zeroStage,
    },
    () => {
      assert.deepEqual(viewerScreenSize(), { width: 1180, height: 820 });
    },
  );
});

test('macOS virtual match target normalizes narrow phone viewports to 640x600 floor', () => {
  withViewerEnv(
    {
      screen: { width: 390, height: 844, orientation: { type: 'portrait-primary', angle: 0 } },
      dpr: 3,
      pointerCoarse: true,
    },
    () => {
      assert.deepEqual(viewerMatchTarget('macos'), { width: 390, height: 844, hiDPI: true });
      assert.deepEqual(viewerMatchTarget('macos', { virtual: true }), { width: 640, height: 1386, hiDPI: true });
      assert.deepEqual(viewerMatchTarget('macos', { hiDPI: false, virtual: true }), { width: 640, height: 1386, hiDPI: false });
      assert.deepEqual(viewerMatchTarget('windows', { virtual: true }), { width: 1170, height: 2532, hiDPI: false });
    },
  );

  withViewerEnv(
    {
      screen: { width: 390, height: 844, orientation: { type: 'landscape-primary', angle: 90 } },
      dpr: 3,
      pointerCoarse: true,
    },
    () => {
      assert.deepEqual(viewerMatchTarget('macos'), { width: 844, height: 390, hiDPI: true });
      assert.deepEqual(viewerMatchTarget('macos', { virtual: true }), { width: 1298, height: 600, hiDPI: true });
    },
  );

  assert.deepEqual(normalizeMacVirtualTarget({ width: 820, height: 1180, hiDPI: true }), {
    width: 820,
    height: 1180,
    hiDPI: true,
  });
  assert.deepEqual(normalizeMacVirtualTarget({ width: 0, height: 0, hiDPI: true }), {
    width: 0,
    height: 0,
    hiDPI: true,
  });
});
