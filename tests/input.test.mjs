import test from 'node:test';
import assert from 'node:assert/strict';
import { canSwapCtrlCmd, inputSender } from '../web/input.js';
import { trackpadGain } from '../web/input-touch.js';
import { installMobileUI } from '../web/mobile-ui.js';
import { APPLE_NAV, createInputHarness as createStageHarness } from './input-harness.mjs';

test('hardwareKey forwards Chromium dead keys (keyCode 229, key === "Dead")', () => {
  const { sent, dispatchKey } = createStageHarness();

  const down = dispatchKey('keydown', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });
  const up = dispatchKey('keyup', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });

  assert.equal(down.prevented, true);
  assert.equal(up.prevented, true);
  assert.deepEqual(sent.map((e) => [e.type, e.action, e.code]), [
    ['key', 'down', 'Quote'],
    ['key', 'up', 'Quote'],
  ]);
});

test('hardwareKey forwards IME Process/229 and isComposing physical keys on #stage', async () => {
  const clipboardActions = [];
  let pasteSynced = 0;
  const { sent, dispatchKey, dispatchWindow } = createStageHarness({
    onBeforePaste: async () => { pasteSynced++; return true; },
    onRemoteClipboardAction: () => { clipboardActions.push('copy-or-cut'); },
  });

  // Process/229 down, repeat, and up emit matching frames and preventDefault
  const pDown = dispatchKey('keydown', { code: 'KeyA', key: 'Process', keyCode: 229, isComposing: false });
  const pRepeat = dispatchKey('keydown', { code: 'KeyA', key: 'Process', keyCode: 229, isComposing: false, repeat: true });
  const pUp = dispatchKey('keyup', { code: 'KeyA', key: 'Process', keyCode: 229, isComposing: false });
  assert.equal(pDown.prevented, true);
  assert.equal(pRepeat.prevented, true);
  assert.equal(pUp.prevented, true);

  // isComposing down/up and cross-IME-switch transitions
  const cDown = dispatchKey('keydown', { code: 'KeyB', key: 'b', keyCode: 66, isComposing: true });
  const cUp = dispatchKey('keyup', { code: 'KeyB', key: 'b', keyCode: 66, isComposing: false });
  const nDown = dispatchKey('keydown', { code: 'KeyC', key: 'c', keyCode: 67, isComposing: false });
  const nUp = dispatchKey('keyup', { code: 'KeyC', key: 'Process', keyCode: 229, isComposing: true });
  assert.equal(cDown.prevented, true);
  assert.equal(cUp.prevented, true);
  assert.equal(nDown.prevented, true);
  assert.equal(nUp.prevented, true);

  assert.deepEqual(sent.map((e) => [e.action, e.code, e.repeat]), [
    ['down', 'KeyA', false],
    ['down', 'KeyA', true],
    ['up', 'KeyA', false],
    ['down', 'KeyB', false],
    ['up', 'KeyB', false],
    ['down', 'KeyC', false],
    ['up', 'KeyC', false],
  ]);

  // Empty / Unidentified code is ignored and not prevented; stray IME keyup emits no up
  sent.length = 0;
  assert.equal(dispatchKey('keydown', { code: '', key: 'Process', keyCode: 229, isComposing: true }).prevented, false);
  assert.equal(dispatchKey('keydown', { code: 'Unidentified', key: 'Process', keyCode: 229, isComposing: false }).prevented, false);
  dispatchKey('keyup', { code: 'KeyZ', key: 'Process', keyCode: 229, isComposing: true });
  assert.equal(sent.length, 0);

  // blur / releaseAll releases IME-held keys; late keyup emits no duplicate up
  dispatchKey('keydown', { code: 'KeyD', key: 'Process', keyCode: 229, isComposing: false });
  dispatchWindow('blur');
  dispatchKey('keyup', { code: 'KeyD', key: 'Process', keyCode: 229, isComposing: false });
  assert.deepEqual(sent.map((e) => [e.action, e.code]), [
    ['down', 'KeyD'],
    ['up', 'KeyD'],
  ]);

  // Shortcuts marked Process/229 still invoke clipboard hooks
  sent.length = 0;
  dispatchKey('keydown', { code: 'KeyC', key: 'Process', keyCode: 229, ctrlKey: true });
  dispatchKey('keyup', { code: 'KeyC', key: 'Process', keyCode: 229, ctrlKey: true });
  dispatchKey('keydown', { code: 'KeyV', key: 'Process', keyCode: 229, ctrlKey: true });
  dispatchKey('keyup', { code: 'KeyV', key: 'Process', keyCode: 229, ctrlKey: true });
  await new Promise((r) => setTimeout(r, 110));
  assert.equal(clipboardActions.length, 1);
  assert.equal(pasteSynced, 1);
  assert.deepEqual(sent.map((e) => [e.action, e.code]), [
    ['down', 'KeyC'],
    ['up', 'KeyC'],
    ['down', 'KeyV'],
    ['up', 'KeyV'],
  ]);
});

test('softKeyboard composition defers text until compositionend and cancels cleanly on blur', async () => {
  const skListeners = new Map();
  const softKeyboard = {
    value: '\u200b',
    selectionStart: 1,
    selectionEnd: 1,
    addEventListener(type, fn) {
      if (!skListeners.has(type)) skListeners.set(type, new Set());
      skListeners.get(type).add(fn);
    },
    setSelectionRange(start, end) {
      this.selectionStart = start;
      this.selectionEnd = end;
    },
    focus() {},
    blur() {},
  };
  const emitSK = (type, event = {}) => {
    for (const fn of skListeners.get(type) ?? []) fn(event);
  };
  const { sent } = createStageHarness({ softKeyboard });

  emitSK('compositionstart');
  let beforePrevented = false;
  emitSK('beforeinput', {
    isComposing: true,
    inputType: 'deleteContentBackward',
    cancelable: true,
    preventDefault() { beforePrevented = true; },
  });
  softKeyboard.value = '\u200bㄅ';
  emitSK('input', { isComposing: true, inputType: 'insertCompositionText' });
  assert.equal(beforePrevented, false);
  assert.equal(sent.length, 0);

  softKeyboard.value = '\u200b測試';
  emitSK('compositionend');
  await new Promise((r) => setTimeout(r, 10));
  assert.deepEqual(sent, [{ type: 'text', text: '測試' }]);
  assert.equal(softKeyboard.value, '\u200b');

  // Blur during composition cancels pending commit
  sent.length = 0;
  emitSK('compositionstart');
  softKeyboard.value = '\u200bㄅ';
  emitSK('blur');
  emitSK('compositionend');
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(sent.length, 0);
  assert.equal(softKeyboard.value, '\u200b');
});

test('trackpadGain scales smoothly by frame width while preserving micro-move precision', () => {
  // Portrait phone (<= 450px): always 1.0 regardless of swipe speed
  assert.equal(trackpadGain(390, 0), 1);
  assert.equal(trackpadGain(390, 2), 1);
  assert.equal(trackpadGain(390, 15), 1);
  assert.equal(trackpadGain(450, 20), 1);

  // Large screen / zoomed (1100px): micro-move stays 1.0, fast swipe reaches 1.45
  assert.equal(trackpadGain(1100, 2), 1);
  assert.equal(trackpadGain(1100, 3), 1);
  assert.equal(trackpadGain(1100, 15), 1.45);
  assert.equal(trackpadGain(1600, 20), 1.45);

  // Mid-size screen (775px): fast swipe hits midpoint 1.225
  assert.equal(trackpadGain(775, 15), 1.225);

  // Zero delta and non-finite inputs: 1.0 and never NaN
  assert.equal(trackpadGain(1100, 0), 1);
  assert.equal(trackpadGain(NaN, 0), 1);
  assert.equal(trackpadGain(390, NaN), 1);
});

test('dragTrackpad moves cursor and emits pointer move with held button state', () => {
  const { sent, input } = createStageHarness();

  input.mouseButtonDown(0);
  input.dragTrackpad(10, 5);
  input.mouseButtonUp(0);

  assert.deepEqual(
    sent.map((e) => [e.type, e.action, e.buttons]),
    [
      ['pointer', 'down', 1],
      ['pointer', 'move', 1],
      ['pointer', 'up', 0],
    ],
  );
  assert.ok(sent[1].x > sent[0].x);
  assert.ok(sent[1].y > sent[0].y);
});

test('mouse dock button hold-and-slide enforces 3px deadzone and drags smoothly', () => {
  function makeButton(mouseBtn) {
    const listeners = new Map();
    const classes = new Set();
    const captured = new Set();
    return {
      dataset: { mouseBtn: String(mouseBtn) },
      classList: {
        add: (c) => classes.add(c),
        remove: (c) => classes.delete(c),
        contains: (c) => classes.has(c),
      },
      setPointerCapture: (id) => captured.add(id),
      releasePointerCapture: (id) => captured.delete(id),
      hasPointerCapture: (id) => captured.has(id),
      addEventListener(type, fn) {
        if (!listeners.has(type)) listeners.set(type, []);
        listeners.get(type).push(fn);
      },
      dispatch(type, props) {
        const event = { preventDefault() {}, stopPropagation() {}, ...props };
        for (const fn of listeners.get(type) ?? []) fn(event);
      },
    };
  }

  const leftBtn = makeButton(0);
  const rightBtn = makeButton(2);
  const dockClasses = new Set();
  const dockStyle = {
    transform: '',
    transition: '',
    setProperty() {},
  };
  const noopEl = {
    hidden: true,
    style: { setProperty() {} },
    setAttribute() {},
    addEventListener() {},
    querySelectorAll: () => [],
  };
  const byId = {
    mouseDock: {
      ...noopEl,
      style: dockStyle,
      classList: {
        add: (c) => dockClasses.add(c),
        remove: (c) => dockClasses.delete(c),
        contains: (c) => dockClasses.has(c),
      },
      querySelectorAll: () => [leftBtn, rightBtn],
    },
    dockKeyboard: { ...noopEl },
    mouseButton: { ...noopEl },
    keyBar: { ...noopEl },
    softKeyboard: { ...noopEl },
    keyboardButton: { ...noopEl },
  };
  globalThis.window = { innerWidth: 390, innerHeight: 844, addEventListener() {}, removeEventListener() {} };
  globalThis.document = { getElementById: (id) => byId[id] ?? null };

  const calls = [];
  installMobileUI({
    touchViewer: true,
    zoom: {},
    input: {
      mouseButtonDown: (code) => calls.push(['down', code]),
      mouseButtonUp: (code) => calls.push(['up', code]),
      dragTrackpad: (dx, dy) => calls.push(['drag', dx, dy]),
      showCursor() {},
      syncCursor() {},
      isSoftKeyboardOpen: () => false,
      openSoftKeyboard() {},
      closeSoftKeyboard() {},
    },
    getHost: () => null,
    getPrefs: () => ({ touch: 'trackpad' }),
    save() {},
    closePanel() {},
  });

  // Normal click with <3px jitter never calls dragTrackpad or drifts mouseDock
  leftBtn.dispatch('pointerdown', { pointerId: 1, clientX: 100, clientY: 200 });
  leftBtn.dispatch('pointermove', { pointerId: 1, clientX: 102, clientY: 201 }); // hypot ~2.24 < 3
  leftBtn.dispatch('pointerup', { pointerId: 1, clientX: 102, clientY: 201 });
  assert.deepEqual(calls, [
    ['down', 0],
    ['up', 0],
  ]);
  assert.equal(dockClasses.has('dragging'), false);
  assert.equal(dockStyle.transform, '');

  // Hold-and-slide >=3px drags incrementally, applies bounded rubber-band drift, and springs back on release
  calls.length = 0;
  rightBtn.dispatch('pointerdown', { pointerId: 7, clientX: 50, clientY: 50 });
  rightBtn.dispatch('pointermove', { pointerId: 99, clientX: 90, clientY: 90 });
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: 53, clientY: 54 }); // hypot 5 >= 3
  assert.equal(dockClasses.has('dragging'), true);
  assert.equal(dockStyle.transition, 'none');
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: 60, clientY: 52 });
  const parseDockOffset = (transform) => {
    const m = transform.match(/translate3d\(calc\(-50% \+ ([^)]+)px\), ([^)]+)px, 0\)/);
    assert.ok(m, `unexpected transform: ${transform}`);
    return [parseFloat(m[1]), parseFloat(m[2])];
  };
  const [txUp, tyDown] = parseDockOffset(dockStyle.transform);
  assert.ok(txUp > 0 && txUp <= 14);
  assert.ok(tyDown > 0 && tyDown <= 2);
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: -500, clientY: -500 }); // extreme drag bounded
  const [txExtreme, tyExtreme] = parseDockOffset(dockStyle.transform);
  assert.ok(Math.abs(txExtreme) <= 14);
  assert.ok(tyExtreme >= -6 && tyExtreme < 0);
  rightBtn.dispatch('pointercancel', { pointerId: 7 });
  assert.equal(dockClasses.has('dragging'), false);
  assert.equal(dockStyle.transition, 'transform 0.28s cubic-bezier(0.22, 1, 0.36, 1)');
  assert.equal(dockStyle.transform, '');
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: 70, clientY: 60 }); // after release: ignored
  assert.deepEqual(calls, [
    ['down', 2],
    ['drag', 3, 4],
    ['drag', 7, -2],
    ['drag', -560, -552],
    ['up', 2],
  ]);
});

test('hardwareKey triggers clipboard sync for Ctrl+Shift+C/V and ignores Meta+Shift+C/V', async () => {
  let pasteCount = 0;
  let copyCount = 0;
  const { dispatchKey, dispatchPaste } = createStageHarness({
    onBeforePaste: async () => { pasteCount++; },
    onRemoteClipboardAction: async () => { copyCount++; },
  });

  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true, shiftKey: true });
  dispatchPaste();
  dispatchKey('keydown', { code: 'KeyC', ctrlKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyX', ctrlKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyV', metaKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyC', metaKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true, altKey: true });
  dispatchKey('keydown', { code: 'KeyC', ctrlKey: true, altKey: true });
  dispatchKey('keydown', { code: 'KeyV', metaKey: true });
  dispatchPaste();
  dispatchKey('keydown', { code: 'KeyC', metaKey: true });

  await new Promise((resolve) => setImmediate(resolve));
  assert.equal(pasteCount, 2);
  assert.equal(copyCount, 3);
});

test('releaseAll cancels pending paced moves, wheels, and settle timers on inputSender', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const sender = inputSender(channel, mouseChannel);
  const { input } = createStageHarness({ send: sender });

  sender({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  sender({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.205, y: 0.205, modifiers: 0 });
  channel.bufferedAmount = 64;
  sender({ type: 'wheel', x: 0.2, y: 0.2, dx: 0, dy: 20, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
  assert.equal(relFrames[0][0], 0x01);

  input.releaseAll();
  channel.bufferedAmount = 0;
  channel.onbufferedamountlow?.();
  mouseChannel.onbufferedamountlow?.();
  await new Promise((resolve) => setTimeout(resolve, 20));

  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
});

test('releaseAll cancels pending sender timers through production wrapper callback', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const current = { sendInput: inputSender(channel, mouseChannel) };
  const { input } = createStageHarness({
    send: (data) => current?.sendInput(data) ?? false,
    cancelPending: () => current?.sendInput.cancelPending?.(),
  });

  current.sendInput({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  current.sendInput({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.205, y: 0.205, modifiers: 0 });
  channel.bufferedAmount = 64;
  current.sendInput({ type: 'wheel', x: 0.2, y: 0.2, dx: 0, dy: 20, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
  assert.equal(relFrames[0][0], 0x01);

  input.releaseAll();
  channel.bufferedAmount = 0;
  channel.onbufferedamountlow?.();
  mouseChannel.onbufferedamountlow?.();
  await new Promise((resolve) => setTimeout(resolve, 20));

  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
});

test('only the active reliable channel releases latched modifiers on close', () => {
  const previous = new EventTarget();
  const current = new EventTarget();
  current.readyState = 'open';
  current.send = () => {};
  inputSender(previous);
  const { input } = createStageHarness({ send: inputSender(current) });

  input.toggleModifier('ShiftLeft');
  previous.dispatchEvent(new Event('close'));
  assert.equal(input.hasModifier('ShiftLeft'), true);

  current.readyState = 'closed';
  current.dispatchEvent(new Event('close'));
  assert.equal(input.hasModifier('ShiftLeft'), false);
});

test('mouse side buttons (3/4) cancel browser navigation and emit paired down/up events', () => {
  const { sent, dispatchStage, dispatchWindow } = createStageHarness();

  for (const [button, bit] of [[3, 8], [4, 16]]) {
    sent.length = 0;
    const down = dispatchStage('mousedown', { button, clientX: 640, clientY: 360 });
    const up = dispatchWindow('mouseup', { button, clientX: 640, clientY: 360 });
    const aux = dispatchStage('auxclick', { button });

    assert.equal(down.prevented, true);
    assert.equal(up.prevented, true);
    assert.equal(aux.prevented, true);
    assert.deepEqual(sent.map((e) => [e.type, e.action, e.button, e.buttons]), [
      ['pointer', 'down', button, bit],
      ['pointer', 'up', button, 0],
    ]);
  }
});

test('mouse side buttons handle outside-viewport release, letterbox, blur/close, and out-of-range', () => {
  const { sent, input, dispatchStage, dispatchWindow } = createStageHarness({
    zoom: {
      frame: { left: 100, top: 0, width: 1080, height: 720 },
      viewport: { left: 0, top: 0, right: 1280, bottom: 720, width: 1280, height: 720 },
      scale: 1,
      isZoomed: false,
      view: { scale: 1, frame: { left: 100, top: 0, width: 1080, height: 720 } },
      clientToRemote: () => ({ x: 0.5, y: 0.5 }),
      clientToFrame: () => ({ x: 0.5, y: 0.5 }),
    },
  });

  // Letterbox press inside stage cancels navigation without emitting remote event
  const letterbox = dispatchStage('mousedown', { button: 3, clientX: 10, clientY: 360 });
  assert.equal(letterbox.prevented, true);
  assert.equal(sent.length, 0);

  // Outside-viewport release still cancels navigation and releases held side button
  const down = dispatchStage('mousedown', { button: 3, clientX: 640, clientY: 360 });
  const outsideUp = dispatchWindow('mouseup', { button: 3, clientX: 2000, clientY: 360, target: {} });
  assert.equal(down.prevented, true);
  assert.equal(outsideUp.prevented, true);
  assert.deepEqual(sent.map((e) => [e.action, e.button, e.buttons]), [
    ['down', 3, 8],
    ['up', 3, 0],
  ]);

  // Blur releases held button 4; stray mouseup on stage cancels navigation without duplicate up
  sent.length = 0;
  dispatchStage('mousedown', { button: 4, clientX: 640, clientY: 360 });
  dispatchWindow('blur');
  const strayUp = dispatchWindow('mouseup', { button: 4, clientX: 640, clientY: 360 });
  assert.equal(strayUp.prevented, true);
  assert.deepEqual(sent.map((e) => [e.action, e.button, e.buttons]), [
    ['down', 4, 16],
    ['up', 4, 0],
  ]);

  // Out-of-range buttons are ignored
  sent.length = 0;
  assert.equal(dispatchStage('mousedown', { button: -1 }).prevented, false);
  assert.equal(dispatchStage('mousedown', { button: 5 }).prevented, false);
  input.mouseButtonDown(-1);
  input.mouseButtonDown(5);
  assert.equal(sent.length, 0);

  // Channel close clears held side-button state; stray mouseup cancels navigation cleanly
  const channel = new EventTarget();
  channel.readyState = 'open';
  const closeSent = [];
  channel.send = (d) => closeSent.push(d);
  const closedHarness = createStageHarness({ send: inputSender(channel) });
  closedHarness.dispatchStage('mousedown', { button: 3, clientX: 640, clientY: 360 });
  const countBeforeClose = closeSent.length;
  channel.readyState = 'closed';
  channel.dispatchEvent(new Event('close'));
  const postCloseUp = closedHarness.dispatchWindow('mouseup', { button: 3, clientX: 640, clientY: 360 });
  assert.equal(postCloseUp.prevented, true);
  assert.equal(closeSent.length, countBeforeClose);
});

test('Windows SAS hotkey Ctrl+Alt+End / Ctrl+Alt+Delete releases modifiers and sends sas', () => {
  const { sent, dispatchKey } = createStageHarness({
    getHost: () => ({ platform: 'windows' }),
  });

  dispatchKey('keydown', { code: 'ControlLeft', ctrlKey: true });
  dispatchKey('keydown', { code: 'AltLeft', ctrlKey: true, altKey: true });
  sent.length = 0;

  const endRes = dispatchKey('keydown', { code: 'End', ctrlKey: true, altKey: true });
  assert.equal(endRes.prevented, true);
  assert.deepEqual(sent.map((e) => (e.type === 'key' ? [e.type, e.action, e.code] : [e.type])), [
    ['key', 'up', 'ControlLeft'],
    ['key', 'up', 'AltLeft'],
    ['sas'],
  ]);

  // Repeat does not re-send SAS
  sent.length = 0;
  const repeatRes = dispatchKey('keydown', { code: 'End', ctrlKey: true, altKey: true, repeat: true });
  assert.equal(repeatRes.prevented, true);
  assert.equal(sent.length, 0);

  // Ctrl+Alt+Delete also triggers SAS
  const delRes = dispatchKey('keydown', { code: 'Delete', ctrlKey: true, altKey: true });
  assert.equal(delRes.prevented, true);
  assert.deepEqual(sent, [{ type: 'sas' }]);

  // Meta+Ctrl+Alt+End does not trigger SAS
  sent.length = 0;
  dispatchKey('keydown', { code: 'End', ctrlKey: true, altKey: true, metaKey: true });
  assert.equal(sent.some((e) => e.type === 'sas'), false);
});

test('Non-Windows host passes Ctrl+Alt+End and Ctrl+Alt+Delete through as normal keys', () => {
  for (const platform of ['macos', 'linux']) {
    const { sent, dispatchKey } = createStageHarness({
      getHost: () => ({ platform }),
    });
    dispatchKey('keydown', { code: 'End', ctrlKey: true, altKey: true });
    dispatchKey('keydown', { code: 'Delete', ctrlKey: true, altKey: true });
    assert.equal(sent.some((e) => e.type === 'sas'), false);
    assert.deepEqual(sent.map((e) => [e.type, e.action, e.code]), [
      ['key', 'down', 'End'],
      ['key', 'down', 'Delete'],
    ]);
  }
});

test('macOS Safari Cmd+V routes focus to contenteditable paste catcher without releasing keys, and Ctrl+V bypasses 80ms delay', async () => {
  const origNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: { platform: 'MacIntel', userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 Safari/605.1.15' },
  });
  try {
    const payloads = [];
    const { sent, stage, dispatchKey, dispatchWindow } = createStageHarness({
      onBeforePaste: async (p) => { payloads.push(await p); return true; },
    });
    stage.focus();
    assert.equal(stage.children.length, 1);
    const catcher = stage.children[0];
    assert.equal(catcher.contentEditable, 'true');

    // Hold MetaLeft then press Cmd+V -> focus shifts to catcher without releasing MetaLeft
    dispatchKey('keydown', { code: 'MetaLeft', metaKey: true });
    const cmdV = dispatchKey('keydown', { code: 'KeyV', metaKey: true });
    assert.equal(cmdV.prevented, false);
    assert.equal(globalThis.document.activeElement, catcher);
    assert.equal(sent.some((e) => e.action === 'up' && e.code === 'MetaLeft'), false);

    // Native paste event resolves payload and restores focus to stage
    dispatchWindow('paste', {
      clipboardData: { files: [], items: [], getData: (k) => (k === 'text/plain' ? 'safari-paste' : '') },
    });
    assert.equal(globalThis.document.activeElement, stage);
    await new Promise((r) => setImmediate(r));
    assert.deepEqual(payloads, [{ kind: 'text', text: 'safari-paste' }]);
    assert.equal(sent.some((e) => e.action === 'down' && e.code === 'KeyV'), true);

    // Blurring pasteCatcher mid-capture releases held modifiers so nothing sticks
    sent.length = 0;
    dispatchKey('keydown', { code: 'KeyV', metaKey: true });
    assert.equal(globalThis.document.activeElement, catcher);
    globalThis.document.activeElement = null;
    catcher.dispatchEvent('blur');
    assert.equal(sent.some((e) => e.action === 'up' && e.code === 'MetaLeft'), true);
    await new Promise((r) => setImmediate(r));

    // Ctrl+V on macOS bypasses 80ms pendingPaste timer and calls onBeforePaste(undefined) immediately
    stage.focus();
    payloads.length = 0;
    const ctrlV = dispatchKey('keydown', { code: 'KeyV', ctrlKey: true });
    assert.equal(ctrlV.prevented, true);
    assert.equal(globalThis.document.activeElement, stage);
    await new Promise((r) => setImmediate(r));
    assert.deepEqual(payloads, [undefined]);
  } finally {
    if (origNav) Object.defineProperty(globalThis, 'navigator', origNav);
    else delete globalThis.navigator;
  }
});

test('installInput normalizes outermost right and bottom pixels to exact 1.0', () => {
  const { sent, dispatchWindow } = createStageHarness();
  dispatchWindow('mousemove', { clientX: 0, clientY: 0 });
  dispatchWindow('mousemove', { clientX: 1279, clientY: 719 });
  dispatchWindow('mousemove', { clientX: 1279.5, clientY: 719.5 });
  dispatchWindow('mousemove', { clientX: 1280, clientY: 720 });
  assert.equal(sent.length, 3);
  assert.deepEqual({ x: sent[0].x, y: sent[0].y }, { x: 0, y: 0 });
  assert.deepEqual({ x: sent[1].x, y: sent[1].y }, { x: 1, y: 1 });
  assert.deepEqual({ x: sent[2].x, y: sent[2].y }, { x: 1, y: 1 });
});

test('installInput distinguishes physical Ctrl+Wheel from browser pinch magnify', () => {
  const { sent, dispatchKey, dispatchStage, dispatchWindow } = createStageHarness();

  // Browser pinch (ctrlKey: true, deltaMode: 0, no physical Control held) -> magnify
  dispatchStage('wheel', { clientX: 640, clientY: 360, ctrlKey: true, deltaMode: 0, deltaY: -10 });
  assert.equal(sent.some((e) => e.type === 'magnify' && e.phase === 'begin'), true);
  assert.equal(sent.some((e) => e.type === 'magnify' && e.phase === 'change'), true);

  // Transition to physical Ctrl+Wheel ends active pinch before sending wheel
  sent.length = 0;
  dispatchKey('keydown', { code: 'ControlLeft', ctrlKey: true });
  const w1 = dispatchStage('wheel', { clientX: 640, clientY: 360, ctrlKey: true, deltaMode: 0, deltaY: 120 });
  assert.equal(w1.prevented, true);
  assert.equal(sent.some((e) => e.type === 'magnify' && e.phase === 'end'), true);
  assert.equal(sent.some((e) => e.type === 'wheel' && e.dy === 120), true);

  // Release physical Control -> browser pinch works again
  sent.length = 0;
  dispatchKey('keyup', { code: 'ControlLeft', ctrlKey: false });
  dispatchStage('wheel', { clientX: 640, clientY: 360, ctrlKey: true, deltaMode: 0, deltaY: -10 });
  assert.equal(sent.some((e) => e.type === 'magnify' && e.phase === 'begin'), true);

  // Line/page deltaMode with ctrlKey emits wheel even without prior Control keydown
  sent.length = 0;
  dispatchStage('wheel', { clientX: 640, clientY: 360, ctrlKey: true, deltaMode: 1, deltaY: 3 });
  assert.equal(sent.some((e) => e.type === 'wheel' && e.dy === 48), true);
  assert.equal(sent.some((e) => e.type === 'magnify' && e.phase === 'begin'), false);

  // Blur clears physical Control state cleanly
  dispatchKey('keydown', { code: 'ControlRight', ctrlKey: true });
  dispatchWindow('blur', {});
  sent.length = 0;
  dispatchStage('wheel', { clientX: 640, clientY: 360, ctrlKey: true, deltaMode: 0, deltaY: -10 });
  assert.equal(sent.some((e) => e.type === 'magnify' && e.phase === 'begin'), true);
});

test('installInput reconciles stale mouse buttons from event.buttons without teleporting', () => {
  const { stage, sent, dispatchStage, dispatchWindow } = createStageHarness();

  // Press button 0 at (100, 100), then miss mouseup and re-enter with buttons: 0
  dispatchStage('mousedown', { button: 0, clientX: 100, clientY: 100, buttons: 1 });
  const downPos = { x: sent[0].x, y: sent[0].y };
  sent.length = 0;

  dispatchWindow('mousemove', { clientX: 640, clientY: 360, buttons: 0, target: stage });
  assert.equal(sent.length, 2);
  assert.equal(sent[0].action, 'up');
  assert.equal(sent[0].button, 0);
  assert.deepEqual({ x: sent[0].x, y: sent[0].y }, downPos);
  assert.equal(sent[1].action, 'move');
  assert.equal(sent[1].buttons, 0);

  // Multi-button drag: partial release drops only released bit
  sent.length = 0;
  dispatchStage('mousedown', { button: 0, clientX: 200, clientY: 200, buttons: 1 });
  dispatchStage('mousedown', { button: 2, clientX: 200, clientY: 200, buttons: 3 });
  sent.length = 0;
  dispatchWindow('mousemove', { clientX: 300, clientY: 200, buttons: 1, target: stage });
  assert.equal(sent[0].action, 'up');
  assert.equal(sent[0].button, 2);
  assert.equal(sent[1].action, 'move');
  assert.equal(sent[1].buttons, 1);

  // Move outside stage with buttons: 0 releases remaining button and emits no clamped move
  sent.length = 0;
  dispatchWindow('mousemove', { clientX: 10, clientY: 10, buttons: 0, target: {} });
  assert.equal(sent.length, 1);
  assert.equal(sent[0].action, 'up');
  assert.equal(sent[0].button, 0);

  // External drag-in (state.buttons === 0, event.buttons === 1) never synthesizes down
  sent.length = 0;
  dispatchWindow('mousemove', { clientX: 400, clientY: 300, buttons: 1, target: stage });
  assert.equal(sent.length, 1);
  assert.equal(sent[0].action, 'move');
  assert.equal(sent[0].buttons, 0);
});

test('installInput paste timeout aborts hung sync and drains queued keyboard input', async () => {
  let receivedSignal = null;
  const { sent, dispatchKey, dispatchWindow } = createStageHarness({
    pasteTimeoutMs: 40,
    onBeforePaste: (_ready, opts) => {
      receivedSignal = opts?.signal || null;
      return new Promise(() => {}); // hung forever
    },
  });

  dispatchKey('keydown', { code: 'ControlLeft', ctrlKey: true });
  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true });
  dispatchKey('keydown', { code: 'KeyA', ctrlKey: false });
  dispatchKey('keyup', { code: 'ControlLeft', ctrlKey: false });

  assert.ok(receivedSignal);
  assert.equal(receivedSignal.aborted, false);

  await new Promise((r) => setTimeout(r, 150));

  assert.equal(receivedSignal.aborted, true);
  assert.equal(sent.some((e) => e.action === 'down' && e.code === 'KeyV'), false);
  assert.equal(sent.some((e) => e.action === 'down' && e.code === 'KeyA'), true);
  assert.equal(sent.some((e) => e.action === 'up' && e.code === 'ControlLeft'), true);

  // Blur / releaseAll aborts in-flight paste immediately
  receivedSignal = null;
  dispatchKey('keydown', { code: 'ControlLeft', ctrlKey: true });
  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true });
  assert.ok(receivedSignal);
  assert.equal(receivedSignal.aborted, false);
  dispatchWindow('blur', {});
  assert.equal(receivedSignal.aborted, true);
});

test('installInput paste timeout resets on keepAlive progress and completes long uploads', async () => {
  const { sent, dispatchKey } = createStageHarness({
    pasteTimeoutMs: 40,
    onBeforePaste: (_ready, opts) => new Promise((resolve) => {
      let ticks = 0;
      const iv = setInterval(() => {
        ticks++;
        opts?.keepAlive?.();
        if (ticks >= 4) {
          clearInterval(iv);
          resolve(true);
        }
      }, 20);
    }),
  });

  dispatchKey('keydown', { code: 'ControlLeft', ctrlKey: true });
  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true });
  await new Promise((r) => setTimeout(r, 150));
  assert.equal(sent.some((e) => e.action === 'down' && e.code === 'KeyV'), true);
});

test('swapCtrlCmd swaps Control and Meta on cross-OS desktop only, keeps Alt and paste sync', async () => {
  const winNav = { platform: 'Win32', userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64)' };
  const prevNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  try {
    Object.defineProperty(globalThis, 'navigator', { value: APPLE_NAV, configurable: true });
    assert.deepEqual(['windows', 'linux', 'macos'].map((p) => canSwapCtrlCmd(p, false)), [true, true, false]);
    assert.equal(canSwapCtrlCmd('windows', true), false);
    Object.defineProperty(globalThis, 'navigator', { value: winNav, configurable: true });
    assert.deepEqual(['macos', 'windows', 'linux'].map((p) => canSwapCtrlCmd(p, false)), [true, false, false]);
    let pastes = 0;
    const onBeforePaste = async (ready) => { await ready; pastes++; return true; };
    const macToWin = createStageHarness({ nav: APPLE_NAV, getHost: () => ({ platform: 'windows' }), getSwapCtrlCmd: () => true, onBeforePaste });
    macToWin.dispatchStage('mousedown', { button: 0, metaKey: true });
    macToWin.dispatchStage('wheel', { deltaX: 0, deltaY: 12, deltaMode: 0, metaKey: true });
    for (const [t, p] of [
      ['keydown', { code: 'ControlRight', ctrlKey: true }], ['keyup', { code: 'ControlRight' }],
      ['keydown', { code: 'AltLeft', altKey: true }], ['keyup', { code: 'AltLeft' }],
      ['keydown', { code: 'MetaLeft', metaKey: true }], ['keydown', { code: 'KeyV', metaKey: true }],
    ]) macToWin.dispatchKey(t, p);
    macToWin.dispatchPaste();
    await new Promise((r) => setTimeout(r, 20));
    macToWin.dispatchKey('keyup', { code: 'MetaLeft' });
    assert.deepEqual(macToWin.sent.filter((e) => e.type === 'key').map((e) => [e.action, e.code, e.modifiers]), [
      ['down', 'MetaRight', 8], ['up', 'MetaRight', 0], ['down', 'AltLeft', 4], ['up', 'AltLeft', 0],
      ['down', 'ControlLeft', 2], ['down', 'KeyV', 2], ['up', 'KeyV', 2], ['up', 'ControlLeft', 0],
    ]);
    assert.equal(macToWin.sent.find((e) => e.type === 'pointer' && e.action === 'down').modifiers, 2);
    const wheel = macToWin.sent.find((e) => e.type === 'wheel');
    assert.deepEqual([wheel.dx, wheel.dy, wheel.modifiers], [0, 12, 2]);
    const winToMac = createStageHarness({ nav: winNav, getHost: () => ({ platform: 'macos' }), getSwapCtrlCmd: () => true, onBeforePaste });
    for (const code of ['ControlLeft', 'KeyV']) winToMac.dispatchKey('keydown', { code, ctrlKey: true });
    winToMac.dispatchPaste();
    await new Promise((r) => setTimeout(r, 20));
    assert.equal(pastes, 2);
    assert.deepEqual(winToMac.sent.filter((e) => e.type === 'key').map((e) => [e.action, e.code, e.modifiers]), [['down', 'MetaLeft', 8], ['down', 'KeyV', 8]]);
  } finally { if (prevNav) Object.defineProperty(globalThis, 'navigator', prevNav); else delete globalThis.navigator; }
});
