import test from 'node:test';
import assert from 'node:assert/strict';

globalThis.window ??= { addEventListener() {}, removeEventListener() {} };
globalThis.document ??= {
  documentElement: { lang: 'en' },
  getElementById: () => null,
  addEventListener() {},
  removeEventListener() {},
};
globalThis.localStorage ??= { getItem: () => null, setItem() {}, removeItem() {} };
globalThis.sessionStorage ??= { getItem: () => null, setItem() {}, removeItem() {} };

const sessionMod = await import('../web/session.js');
const {
  summarizeRtcStats,
  recordRtcStats,
  snapshotRtcStats,
  isHevcDecodeFailure,
  createHevcFallbackTracker,
  readInboundVideoDiag,
  initSession,
} = sessionMod;
const { createWeakNetworkDetector, resolveSlowConnectActions, initOverlay } = await import('../web/overlay.js');

test('summarizeRtcStats formats succeeded pair and video counters', () => {
  const report = new Map([
    ['in-v', { type: 'inbound-rtp', kind: 'video', bytesReceived: 452100, framesDecoded: 120 }],
    ['tr', { type: 'transport', selectedCandidatePairId: 'cp1' }],
    ['cp1', { type: 'candidate-pair', state: 'succeeded', nominated: true, localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
    ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp', address: '100.64.0.2', port: 51234 }],
    ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp', address: '100.64.0.1', port: 49152 }],
  ]);
  const out = summarizeRtcStats(report);
  assert.equal(out, 'rxBytes=452100, decFrames=120, pair=succeeded(host->host,udp), local=host/udp, remote=host/udp');
  assert.doesNotMatch(out, /100\.64\.0\./);
  assert.doesNotMatch(out, /51234|49152/);
});

test('summarizeRtcStats surfaces failed ICE pair and deduplicates candidate types', () => {
  const report = new Map([
    ['in-v', { type: 'inbound-rtp', kind: 'video', bytesReceived: 0, framesDecoded: 0 }],
    ['cp1', { type: 'candidate-pair', state: 'failed', localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
    ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
    ['lc2', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
    ['lc3', { type: 'local-candidate', candidateType: 'srflx', protocol: 'udp' }],
    ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp' }],
  ]);
  assert.equal(
    summarizeRtcStats(report),
    'rxBytes=0, decFrames=0, pair=failed(host->host,udp), local=host/udp+srflx/udp, remote=host/udp',
  );
});

test('summarizeRtcStats handles empty report without candidates', () => {
  assert.equal(
    summarizeRtcStats(new Map()),
    'rxBytes=0, decFrames=0, pair=none, local=none, remote=none',
  );
  assert.equal(summarizeRtcStats(null), null);
});

test('snapshotRtcStats reads fresh stats and falls back to cached stats on closed or slow pc', async () => {
  const cached = new Map([
    ['cp1', { type: 'candidate-pair', state: 'failed', localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
    ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
    ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp' }],
  ]);
  recordRtcStats(cached, null);

  const closedPc = { connectionState: 'closed', getStats: async () => new Map() };
  assert.equal(
    await snapshotRtcStats(closedPc, 20),
    'rxBytes=0, decFrames=0, pair=failed(host->host,udp), local=host/udp, remote=host/udp',
  );

  const slowPc = { connectionState: 'connecting', getStats: () => new Promise(() => {}) };
  assert.equal(
    await snapshotRtcStats(slowPc, 20),
    'rxBytes=0, decFrames=0, pair=failed(host->host,udp), local=host/udp, remote=host/udp',
  );

  const livePc = {
    connectionState: 'connected',
    getStats: async () => new Map([
      ['in-v', { type: 'inbound-rtp', kind: 'video', bytesReceived: 9876, framesDecoded: 0 }],
      ['cp1', { type: 'candidate-pair', state: 'succeeded', nominated: true, localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
      ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
      ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp' }],
    ]),
  };
  assert.equal(
    await snapshotRtcStats(livePc, 50),
    'rxBytes=9876, decFrames=0, pair=succeeded(host->host,udp), local=host/udp, remote=host/udp',
  );
});

test('createWeakNetworkDetector ignores idle static desktop and warmup grace', () => {
  const det = createWeakNetworkDetector();

  // First 5 ticks are warmup grace even under heavy congestion
  for (let i = 0; i < 5; i++) {
    const res = det.sample({ rttMs: 400, lossPct: 20, pktsDelta: 100, framesDroppedDelta: 15, isRelay: true });
    assert.equal(res.trigger, false);
    assert.equal(res.streak, 0);
  }

  // Idle static desktop blips (including idle high-RTT relay with 0 traffic) must never trigger
  for (let i = 0; i < 10; i++) {
    assert.equal(det.sample({ rttMs: 25, lossPct: 100, pktsDelta: 1, framesDroppedDelta: 0 }).trigger, false);
    assert.equal(det.sample({ rttMs: 50, lossPct: 10, pktsDelta: 19, framesDroppedDelta: 0 }).trigger, false);
    assert.equal(det.sample({ rttMs: 250, lossPct: 0, pktsDelta: 0, framesDroppedDelta: 0 }).trigger, false);
    assert.equal(det.sample({ rttMs: 300, lossPct: 0, pktsDelta: 5, framesDroppedDelta: 0 }).trigger, false);
    assert.equal(det.sample({ rttMs: 20, lossPct: 0, pktsDelta: 5, framesDroppedDelta: 10 }).trigger, false);
  }
});

test('createWeakNetworkDetector resets on transient 3s spike, triggers once on 4s streak, and re-arms on reset', () => {
  const det = createWeakNetworkDetector();
  for (let i = 0; i < 5; i++) {
    det.sample({ rttMs: 20, lossPct: 0, pktsDelta: 60, framesDroppedDelta: 0, isRelay: false });
  }

  // 3 congested ticks then 1 healthy tick -> resets cleanly
  for (let i = 0; i < 3; i++) {
    const res = det.sample({ rttMs: 40, lossPct: 8, pktsDelta: 50, framesDroppedDelta: 0, isRelay: false });
    assert.equal(res.trigger, false);
    assert.equal(res.streak, i + 1);
  }
  const healthy = det.sample({ rttMs: 25, lossPct: 0, pktsDelta: 50, framesDroppedDelta: 0, isRelay: false });
  assert.equal(healthy.trigger, false);
  assert.equal(healthy.streak, 0);

  // 4 consecutive congested ticks (mixed loss, high RTT with traffic, frame drops) -> defers while canTrigger=false, fires once canTrigger=true
  assert.equal(det.sample({ rttMs: 30, lossPct: 5, pktsDelta: 20, framesDroppedDelta: 0 }).trigger, false);
  assert.equal(det.sample({ rttMs: 220, lossPct: 0, pktsDelta: 10, framesDroppedDelta: 0 }).trigger, false);
  assert.equal(det.sample({ rttMs: 250, lossPct: 0, pktsDelta: 12, framesDroppedDelta: 0 }).trigger, false);
  const deferred = det.sample({ rttMs: 30, lossPct: 0, pktsDelta: 10, framesDroppedDelta: 5, canTrigger: false });
  assert.equal(deferred.trigger, false);
  const fired = det.sample({ rttMs: 30, lossPct: 0, pktsDelta: 10, framesDroppedDelta: 5, canTrigger: true });
  assert.equal(fired.trigger, true);

  // Subsequent congested ticks do not spam
  for (let i = 0; i < 5; i++) {
    assert.equal(det.sample({ rttMs: 500, lossPct: 25, pktsDelta: 80, framesDroppedDelta: 20, isRelay: true }).trigger, false);
  }

  // reset() re-arms with fresh 5-tick warmup
  det.reset();
  for (let i = 0; i < 5; i++) {
    assert.equal(det.sample({ rttMs: 400, lossPct: 15, pktsDelta: 80, framesDroppedDelta: 10, isRelay: true }).trigger, false);
  }
  for (let i = 0; i < 3; i++) {
    assert.equal(det.sample({ rttMs: 400, lossPct: 15, pktsDelta: 80, framesDroppedDelta: 10, isRelay: true }).trigger, false);
  }
  assert.equal(det.sample({ rttMs: 400, lossPct: 15, pktsDelta: 80, framesDroppedDelta: 10, isRelay: true }).trigger, true);
});

test('isHevcDecodeFailure guards against false positives on healthy, partial, or lossy streams', () => {
  const baseBefore = { framesDecoded: 0, framesReceived: 2, packetsReceived: 20, packetsLost: 0, codec: 'video/H265' };
  const baseAfter = { framesDecoded: 0, framesReceived: 6, packetsReceived: 55, packetsLost: 0, codec: 'video/H265' };
  const base = {
    diagBefore: baseBefore,
    diagAfter: baseAfter,
    keyframeRequested: true,
    codecPref: 'auto',
    hostSupportsH264: true,
    alreadyFellBack: false,
    streamReady: false,
  };

  assert.equal(isHevcDecodeFailure(base), true);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, codec: 'video/HEVC' } }), true);

  // Never fall back twice or when healthy
  assert.equal(isHevcDecodeFailure({ ...base, alreadyFellBack: true }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, framesDecoded: 1 } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, streamReady: true }), false);

  // Closed/delayed input channel, partial/stalled delivery, or any packet loss never qualify
  assert.equal(isHevcDecodeFailure({ ...base, keyframeRequested: false }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, framesReceived: 1 } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, framesReceived: 3 } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, packetsReceived: 29 } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, packetsReceived: 34 } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagBefore: { ...baseBefore, packetsLost: 1 }, diagAfter: { ...baseAfter, packetsLost: 1 } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, packetsLost: 1 } }), false);

  // Explicit user codec preference, non-HEVC codec, or missing host H264 never qualify
  assert.equal(isHevcDecodeFailure({ ...base, codecPref: 'H265' }), false);
  assert.equal(isHevcDecodeFailure({ ...base, codecPref: 'H264' }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, codec: 'video/H264' } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, diagAfter: { ...baseAfter, codec: '' } }), false);
  assert.equal(isHevcDecodeFailure({ ...base, hostSupportsH264: false }), false);
});

test('createHevcFallbackTracker enforces failure->success->failure reset and delayed channel guard', () => {
  const before = { framesDecoded: 0, framesReceived: 2, packetsReceived: 20, packetsLost: 0, codec: 'video/H265' };
  const after = { framesDecoded: 0, framesReceived: 6, packetsReceived: 55, packetsLost: 0, codec: 'video/H265' };
  const base = {
    diagBefore: before,
    diagAfter: after,
    keyframeRequested: true,
    codecPref: 'auto',
    hostSupportsH264: true,
    alreadyFellBack: false,
    streamReady: false,
  };
  const tracker = createHevcFallbackTracker();

  // Delayed input channel (keyframeRequested=false) must not count
  assert.equal(tracker.record({ ...base, keyframeRequested: false }), false);
  assert.equal(tracker.count, 0);

  // failure -> success (reset on first frame) -> failure must NOT trigger fallback
  assert.equal(tracker.record(base), false);
  assert.equal(tracker.count, 1);
  tracker.reset();
  assert.equal(tracker.count, 0);
  assert.equal(tracker.record(base), false);
  assert.equal(tracker.count, 1);

  // Second consecutive lossless failure with sent keyframe request triggers fallback
  assert.equal(tracker.record(base), true);
  assert.equal(tracker.count, 2);
});

test('readInboundVideoDiag reads framesDecoded, framesReceived, packetsReceived, packetsLost, and codec mimeType', async () => {
  const pc = {
    getStats: async () => new Map([
      ['c1', { type: 'codec', mimeType: 'video/H265' }],
      ['in-v', { type: 'inbound-rtp', kind: 'video', codecId: 'c1', framesDecoded: 0, framesReceived: 4, packetsReceived: 64, packetsLost: 2 }],
    ]),
  };
  assert.deepEqual(await readInboundVideoDiag(pc), {
    framesDecoded: 0,
    framesReceived: 4,
    packetsReceived: 64,
    packetsLost: 2,
    codec: 'video/H265',
  });
});

test('resolveSlowConnectActions offers Data Saver on slow connect and H.264 only on non-H.264 decode stall', () => {
  assert.deepEqual(resolveSlowConnectActions({ ice: 'checking', pkts: 0, decoded: 0, dataSaver: false }), {
    showDataSaver: true,
    showFallbackH264: false,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'connected', pkts: 0, decoded: 0, dataSaver: false }), {
    showDataSaver: true,
    showFallbackH264: false,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'checking', pkts: 0, decoded: 0, dataSaver: true }), {
    showDataSaver: false,
    showFallbackH264: false,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'connected', pkts: 40, decoded: 0, codecMime: 'video/H265', codecPref: 'auto', dataSaver: false, canH264: true }), {
    showDataSaver: true,
    showFallbackH264: true,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'connected', pkts: 40, decoded: 0, codecMime: 'video/H264', codecPref: 'auto', dataSaver: false, canH264: true }), {
    showDataSaver: true,
    showFallbackH264: false,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'connected', pkts: 40, decoded: 0, codecMime: 'video/H265', codecPref: 'H264', dataSaver: true, canH264: true }), {
    showDataSaver: false,
    showFallbackH264: false,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'connected', pkts: 40, decoded: 0, codecMime: 'video/H265', codecPref: 'auto', dataSaver: true, canH264: false }), {
    showDataSaver: false,
    showFallbackH264: false,
  });
  assert.deepEqual(resolveSlowConnectActions({ ice: 'connected', pkts: 40, decoded: 2, codecMime: 'video/H265', codecPref: 'auto', dataSaver: false, canH264: true }), {
    showDataSaver: true,
    showFallbackH264: false,
  });
});

test('visibilitychange foreground watchdog checks decoded frame progress and reconnects only on stall', async (t) => {
  const elements = new Map();
  const makeEl = () => ({
    hidden: false,
    disabled: false,
    open: false,
    paused: false,
    muted: true,
    srcObject: null,
    videoWidth: 1920,
    readyState: 4,
    textContent: '',
    style: {},
    classList: { toggle() {}, add() {}, remove() {}, contains: () => false },
    play: () => Promise.resolve(),
    pause() {},
    focus() {},
    addEventListener() {},
    removeEventListener() {},
  });
  const getEl = (id) => {
    if (!elements.has(id)) elements.set(id, makeEl());
    return elements.get(id);
  };

  const docListeners = new Map();
  const prevDoc = globalThis.document;
  const prevWin = globalThis.window;
  const prevFetch = globalThis.fetch;
  const prevMediaStream = globalThis.MediaStream;
  const prevRtcPeerConnection = globalThis.RTCPeerConnection;
  const prevRtpReceiver = globalThis.RTCRtpReceiver;
  const prevScreen = globalThis.screen;
  const prevBroadcastChannel = globalThis.BroadcastChannel;

  let offerCalls = 0;
  const sentRaw = [];
  const frameReadings = [undefined, null, 10, 15, 15, 15, 0, 0];
  let activePc = null;

  class FakeRTCPeerConnection {
    constructor() {
      this.connectionState = 'new';
      this.iceConnectionState = 'new';
      this.localDescription = null;
      this.closed = false;
      activePc = this;
    }
    createDataChannel() {
      return {
        readyState: 'open',
        bufferedAmount: 0,
        send: (msg) => sentRaw.push(msg),
        addEventListener() {},
        close() {},
      };
    }
    addTransceiver() {
      return { setCodecPreferences() {} };
    }
    async createOffer() {
      return { type: 'offer', sdp: 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n' };
    }
    async setLocalDescription(desc) {
      this.localDescription = desc;
    }
    async setRemoteDescription() {}
    async getStats() {
      const framesDecoded = frameReadings.length > 0 ? frameReadings.shift() : 15;
      const report = { type: 'inbound-rtp', kind: 'video', framesReceived: 100, packetsReceived: 100, packetsLost: 0 };
      if (framesDecoded !== undefined) report.framesDecoded = framesDecoded;
      return new Map([['in-v', report]]);
    }
    close() {
      this.closed = true;
      this.connectionState = 'closed';
    }
  }

  globalThis.document = {
    documentElement: { lang: 'en' },
    visibilityState: 'visible',
    getElementById: getEl,
    addEventListener(type, fn) {
      docListeners.set(type, fn);
    },
    removeEventListener(type) {
      docListeners.delete(type);
    },
  };
  globalThis.window = {
    RTCPeerConnection: FakeRTCPeerConnection,
    devicePixelRatio: 1,
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.RTCPeerConnection = FakeRTCPeerConnection;
  globalThis.MediaStream = class {
    addTrack() {}
    getVideoTracks() { return []; }
  };
  globalThis.RTCRtpReceiver = { getCapabilities: () => ({ codecs: [] }) };
  globalThis.screen = { width: 1920, height: 1080 };
  globalThis.BroadcastChannel = undefined;
  globalThis.fetch = async (url) => {
    if (String(url).includes('/api/offer')) offerCalls++;
    return {
      ok: true,
      status: 200,
      text: async () => JSON.stringify({ sessionID: `sess-${offerCalls}`, sdp: 'v=0\r\n' }),
      json: async () => ({ sessionID: `sess-${offerCalls}`, sdp: 'v=0\r\n' }),
    };
  };

  t.mock.timers.enable({ apis: ['setTimeout', 'setInterval'] });
  try {
    initOverlay({
      getHost: () => ({ name: 'TestHost', codecs: ['H264'] }),
      getPrefs: () => ({ fps: 60, audio: false, codec: 'H264', dataSaver: false }),
      getPanels: () => ({ refreshUpdate() {}, closePanel() {} }),
      getTransfer: () => ({ resetSession() {}, showToast() {}, hasActionToast: () => false }),
      getCurrent: () => sessionMod.current,
      getConnStates: () => ({ ice: 'connected', conn: 'connected' }),
      getRtcStats: () => null,
      refreshRtcStats: async () => null,
      recordRtcStats: () => {},
      clearConnectOverlay: () => {},
      reveal: () => {},
      load: async () => {},
    });
    initSession({
      touchViewer: false,
      getHost: () => ({ name: 'TestHost', codecs: ['H264'] }),
      getDisplay: () => ({ id: 'disp-1', pixelWidth: 1920, pixelHeight: 1080 }),
      getPrefs: () => ({ fps: 60, audio: false, codec: 'H264', dataSaver: false }),
      refreshSound: () => {},
      scheduleHide: () => {},
      onFirstFrame: () => {},
      onDisplayChange: () => async () => {},
      getInput: () => ({ releaseAll() {} }),
      getTransfer: () => ({ resetSession() {}, showToast() {}, hasActionToast: () => false }),
    });

    await sessionMod.connect();
    assert.equal(offerCalls, 1);

    const video = getEl('screen');
    const markSessionActive = () => {
      activePc.connectionState = 'connected';
      activePc.ontrack({ track: { kind: 'video' }, receiver: {} });
      video.onloadeddata?.();
      video.onplaying?.();
    };
    markSessionActive();
    const onVisibilityChange = docListeners.get('visibilitychange');
    assert.equal(typeof onVisibilityChange, 'function');

    const flush = () => new Promise((r) => setImmediate(r));

    // Missing or null framesDecoded counter must not trigger a spurious reconnect
    for (let i = 0; i < 2; i++) {
      onVisibilityChange({ type: 'visibilitychange' });
      await flush();
      t.mock.timers.tick(1200);
      await flush();
      assert.equal(offerCalls, 1);
    }

    // Advancing decoded frames (10 -> 15) must not reconnect
    onVisibilityChange({ type: 'visibilitychange' });
    await flush();
    t.mock.timers.tick(1200);
    await flush();
    assert.equal(offerCalls, 1);
    assert.ok(sentRaw.includes('request-keyframe'));

    // Stalled decoded frames (15 -> 15) must trigger reconnect
    onVisibilityChange({ type: 'visibilitychange' });
    await flush();
    t.mock.timers.tick(1200);
    await flush();
    assert.equal(offerCalls, 2);

    // Numeric 0 -> 0 decoded frames must trigger reconnect after 1200ms
    markSessionActive();
    onVisibilityChange({ type: 'visibilitychange' });
    await flush();
    t.mock.timers.tick(1200);
    await flush();
    assert.equal(offerCalls, 3);
  } finally {
    sessionMod.stopSession?.();
    t.mock.timers.reset();
    globalThis.document = prevDoc;
    globalThis.window = prevWin;
    globalThis.fetch = prevFetch;
    globalThis.MediaStream = prevMediaStream;
    globalThis.RTCPeerConnection = prevRtcPeerConnection;
    globalThis.RTCRtpReceiver = prevRtpReceiver;
    globalThis.screen = prevScreen;
    globalThis.BroadcastChannel = prevBroadcastChannel;
  }
});

test('setTouchCursorShape hides touch cursor on none and restores on default', async () => {
  const prevDoc = globalThis.document;
  const prevWin = globalThis.window;
  const svg = { innerHTML: '' };
  const touchCursor = {
    style: {
      display: '',
      props: new Map(),
      setProperty(k, v) { this.props.set(k, v); },
    },
    querySelector(sel) { return sel === 'svg' ? svg : null; },
  };
  const elements = new Map([
    ['stage', { style: { cursor: '' }, classList: { remove() {}, add() {}, toggle() {} }, hidden: false }],
    ['touchCursor', touchCursor],
    ['authForm', { hidden: true, onsubmit: null }],
    ['authToken', { value: '', focus() {} }],
    ['authError', { hidden: true, textContent: '' }],
    ['authSubmit', { disabled: false }],
    ['reconnect', { hidden: true }],
    ['overlay', { hidden: true }],
    ['overlayTitle', { textContent: '' }],
    ['overlayMsg', { textContent: '' }],
    ['overlayDetail', { hidden: true, textContent: '' }],
    ['overlayActions', { hidden: true, innerHTML: '' }],
    ['hud', { hidden: true }],
    ['hudText', { textContent: '' }],
  ]);
  globalThis.document = {
    getElementById: (id) => elements.get(id) || { style: {}, classList: { add() {}, remove() {}, toggle() {} }, hidden: false },
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.window = { addEventListener() {}, removeEventListener() {} };
  try {
    const overlay = await import('../web/overlay.js');
    overlay.initOverlay({ onAuth: () => {}, onReconnect: () => {} });
    overlay.setTouchCursorShape('none');
    assert.equal(touchCursor.style.display, 'none');
    overlay.setTouchCursorShape('default');
    assert.equal(touchCursor.style.display, '');
    assert.notEqual(svg.innerHTML, '');
    overlay.setTouchCursorShape('none');
    assert.equal(touchCursor.style.display, 'none');
    overlay.resetRemoteCursor();
    assert.equal(touchCursor.style.display, '');
    assert.equal(elements.get('stage').style.cursor, '');
  } finally {
    globalThis.document = prevDoc;
    globalThis.window = prevWin;
  }
});

test('resolveHostCaptureCause maps session-locked and ignores unrelated status', async () => {
  const { resolveHostCaptureCause } = await import('../web/overlay.js');
  const cause = resolveHostCaptureCause({
    lastSessionErrorCode: 'session-locked',
    lastSessionError: 'BitBlt desktop (HRESULT 0x80070006)',
  });
  assert.equal(cause?.code, 'session-locked');
  assert.match(cause?.message || '', /locked/i);
  assert.equal(cause?.rawError, 'BitBlt desktop (HRESULT 0x80070006)');
  assert.equal(resolveHostCaptureCause({ lastSessionError: 'BitBlt desktop (HRESULT 0x80070006)' }), null);
  assert.equal(resolveHostCaptureCause(null), null);
});

test('overlay resolves session-locked cause during slow connect and failure, preserving AI raw error', async (t) => {
  const prevDoc = globalThis.document;
  const prevWin = globalThis.window;
  const prevFetch = globalThis.fetch;
  const prevSessionStorage = globalThis.sessionStorage;
  const prevNavigator = globalThis.navigator;
  const prevLocation = globalThis.location;

  const makeEl = (extra = {}) => ({
    hidden: false,
    textContent: '',
    value: '',
    disabled: false,
    dataset: {},
    style: { setProperty() {} },
    classList: {
      _set: new Set(),
      add(c) { this._set.add(c); },
      remove(c) { this._set.delete(c); },
      toggle(c, force) {
        if (force === undefined) {
          if (this._set.has(c)) this._set.delete(c);
          else this._set.add(c);
        } else if (force) this._set.add(c);
        else this._set.delete(c);
      },
      contains(c) { return this._set.has(c); },
    },
    focus() {},
    ...extra,
  });

  const elements = new Map([
    ['connection', makeEl({ hidden: false })],
    ['connectionTitle', makeEl()],
    ['connectionSub', makeEl({ hidden: true })],
    ['authForm', makeEl({ hidden: true, onsubmit: null })],
    ['authToken', makeEl()],
    ['authError', makeEl({ hidden: true })],
    ['authSubmit', makeEl()],
    ['switchDirection', makeEl({ hidden: true })],
    ['keepDirection', makeEl({ hidden: true })],
    ['addVirtualButton', makeEl({ hidden: true })],
    ['dataSaverButton', makeEl({ hidden: false })],
    ['fallbackH264Button', makeEl({ hidden: false })],
    ['reconnect', makeEl({ hidden: true })],
    ['copyForAI', makeEl({ hidden: true, onclick: null })],
  ]);

  let copiedText = '';
  let statusPayload = {
    lastSessionErrorCode: 'session-locked',
    lastSessionError: 'BitBlt desktop (HRESULT 0x80070006)',
  };

  globalThis.document = {
    visibilityState: 'visible',
    getElementById: (id) => elements.get(id) || makeEl(),
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.window = { addEventListener() {}, removeEventListener() {} };
  globalThis.sessionStorage = { getItem: () => null, removeItem() {}, setItem() {} };
  globalThis.location = { href: 'https://host.ts.net/' };
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      userAgent: 'TestBrowser/1.0',
      clipboard: { writeText: async (text) => { copiedText = text; } },
    },
  });
  globalThis.fetch = async (url) => {
    assert.equal(url, '/api/status');
    return { ok: true, status: 200, text: async () => JSON.stringify(statusPayload) };
  };
  const flush = async () => {
    for (let i = 0; i < 8; i++) await Promise.resolve();
  };

  try {
    const overlay = await import('../web/overlay.js');
    const curSession = { pc: { iceConnectionState: 'connected', connectionState: 'connecting' } };
    t.mock.timers.enable({ apis: ['setTimeout', 'setInterval'] });
    const ctrl = overlay.initOverlay({
      getHost: () => ({ platform: 'windows', version: '2.2.0', codecs: ['H264'] }),
      getPrefs: () => ({ codec: 'auto', fps: 60, dataSaver: false, hud: false }),
      getPanels: () => ({}),
      getTransfer: () => ({}),
      getCurrent: () => curSession,
      getConnStates: () => ({ ice: 'connected', conn: 'failed' }),
      getRtcStats: () => null,
      refreshRtcStats: () => {},
      readInboundVideoDiag: async () => ({ packetsReceived: 0, framesDecoded: 0, codec: '' }),
      clearConnectOverlay: () => {},
      reveal: () => {},
      load: () => {},
    });

    ctrl.startSlowConnectDiag(curSession);
    t.mock.timers.tick(4000);
    await flush();
    assert.match(elements.get('connectionSub').textContent, /locked/i);
    assert.equal(elements.get('connectionSub').hidden, false);
    assert.equal(elements.get('dataSaverButton').hidden, true);
    assert.equal(elements.get('fallbackH264Button').hidden, true);
    ctrl.clearSlowConnect();

    ctrl.showConnection('Connection lost.', true, { context: 'WebRTC session', error: 'Connection failed' });
    await flush();
    assert.match(elements.get('connectionTitle').textContent, /locked/i);
    assert.equal(elements.get('copyForAI').hidden, false);
    await elements.get('copyForAI').onclick();
    assert.match(copiedText, /hostCause=session-locked/);
    assert.match(copiedText, /BitBlt desktop \(HRESULT 0x80070006\)/);

    // Unrelated errors (host update / virtual display) must not be overwritten by session-locked.
    copiedText = '';
    ctrl.showConnection('Update failed.', true, { context: 'Host update', error: 'Checksum mismatch' });
    await flush();
    assert.equal(elements.get('connectionTitle').textContent, 'Update failed.');
    await elements.get('copyForAI').onclick();
    assert.doesNotMatch(copiedText, /hostCause=session-locked/);

    // Stale async response must not overwrite a newer showConnection call.
    let resolveDelayed;
    globalThis.fetch = async () => new Promise((resolve) => {
      resolveDelayed = () => resolve({ ok: true, status: 200, text: async () => JSON.stringify(statusPayload) });
    });
    ctrl.showConnection('Connection lost.', true, { context: 'WebRTC session', error: 'Connection failed' });
    ctrl.showConnection('Connecting to your desktop…', false);
    resolveDelayed();
    await flush();
    assert.equal(elements.get('connectionTitle').textContent, 'Connecting to your desktop…');
  } finally {
    t.mock.timers.reset();
    globalThis.document = prevDoc;
    globalThis.window = prevWin;
    globalThis.fetch = prevFetch;
    globalThis.sessionStorage = prevSessionStorage;
    Object.defineProperty(globalThis, 'navigator', { configurable: true, value: prevNavigator });
    globalThis.location = prevLocation;
  }
});
