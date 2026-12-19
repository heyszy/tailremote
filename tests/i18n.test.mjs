import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const I18N_MODULE_URL = new URL('../web/i18n.js', import.meta.url).href;
const I18N_PACKS_DIR = path.resolve(__dirname, '../web/i18n');

let caseSeq = 0;

function createMemoryStorage(initial = {}) {
  const map = new Map(Object.entries(initial));
  return {
    get length() {
      return map.size;
    },
    key(i) {
      return [...map.keys()][i] ?? null;
    },
    getItem(k) {
      return map.has(k) ? map.get(k) : null;
    },
    setItem(k, v) {
      map.set(String(k), String(v));
    },
    removeItem(k) {
      map.delete(k);
    },
    clear() {
      map.clear();
    },
    _keys() {
      return [...map.keys()];
    },
  };
}

function createFakeDom() {
  const elConnect = { dataset: { i18n: 'conn.connect' }, textContent: '' };
  const elConnectionTitle = { dataset: { i18n: 'conn.connecting' }, textContent: 'Connecting to your desktop…' };
  const elPin = { dataset: { i18nTitle: 'toolbar.pinTitle' }, title: '' };
  const elInput = { dataset: { i18nPlaceholder: 'conn.authPlaceholder' }, placeholder: '' };
  const elStage = {
    dataset: { i18nAria: 'stage.aria' },
    attrs: {},
    getAttribute(name) {
      return Object.prototype.hasOwnProperty.call(this.attrs, name) ? this.attrs[name] : null;
    },
    setAttribute(name, val) {
      this.attrs[name] = val;
    },
  };
  const doc = {
    documentElement: { lang: '' },
    querySelectorAll(sel) {
      if (sel === '[data-i18n]') return [elConnect, elConnectionTitle];
      if (sel === '[data-i18n-title]') return [elPin];
      if (sel === '[data-i18n-placeholder]') return [elInput];
      if (sel === '[data-i18n-aria]') return [elStage];
      return [];
    },
  };
  return { doc, elConnect, elConnectionTitle, elPin, elInput, elStage };
}

async function withEnv({ languages = ['en-US'], storage, fetchImpl, baseUrl = 'https://test.local/i18n', timeoutMs = 150 }, fn) {
  const origNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  const origLocalStorage = Object.getOwnPropertyDescriptor(globalThis, 'localStorage');
  const origDocument = Object.getOwnPropertyDescriptor(globalThis, 'document');
  const origWindow = Object.getOwnPropertyDescriptor(globalThis, 'window');
  const origFetch = Object.getOwnPropertyDescriptor(globalThis, 'fetch');
  const origBase = globalThis.__TAILREMOTE_I18N_BASE__;
  const origTimeout = globalThis.__TAILREMOTE_I18N_TIMEOUT_MS__;

  const dom = createFakeDom();
  const winListeners = new Map();
  const fakeWindow = {
    addEventListener(type, cb) {
      if (!winListeners.has(type)) winListeners.set(type, new Set());
      winListeners.get(type).add(cb);
    },
    dispatchLanguageChange() {
      for (const cb of winListeners.get('languagechange') || []) cb();
    },
  };
  const navState = { languages: [...languages], language: languages[0] || 'en-US' };

  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    get: () => navState,
  });
  Object.defineProperty(globalThis, 'localStorage', {
    configurable: true,
    value: storage ?? createMemoryStorage(),
  });
  Object.defineProperty(globalThis, 'document', {
    configurable: true,
    value: dom.doc,
  });
  Object.defineProperty(globalThis, 'window', {
    configurable: true,
    value: fakeWindow,
  });
  Object.defineProperty(globalThis, 'fetch', {
    configurable: true,
    value: fetchImpl,
  });
  globalThis.__TAILREMOTE_I18N_BASE__ = baseUrl;
  globalThis.__TAILREMOTE_I18N_TIMEOUT_MS__ = timeoutMs;

  try {
    const mod = await import(`${I18N_MODULE_URL}?case=${++caseSeq}`);
    return await fn({ mod, dom, storage: globalThis.localStorage, navState, fakeWindow });
  } finally {
    const restore = (name, desc) => {
      if (desc) Object.defineProperty(globalThis, name, desc);
      else delete globalThis[name];
    };
    restore('navigator', origNavigator);
    restore('localStorage', origLocalStorage);
    restore('document', origDocument);
    restore('window', origWindow);
    restore('fetch', origFetch);
    if (origBase === undefined) delete globalThis.__TAILREMOTE_I18N_BASE__;
    else globalThis.__TAILREMOTE_I18N_BASE__ = origBase;
    if (origTimeout === undefined) delete globalThis.__TAILREMOTE_I18N_TIMEOUT_MS__;
    else globalThis.__TAILREMOTE_I18N_TIMEOUT_MS__ = origTimeout;
  }
}

test('en locale performs zero network requests and applies synchronously', async () => {
  let fetchCalls = 0;
  await withEnv(
    {
      languages: ['en-US'],
      fetchImpl: async () => {
        fetchCalls++;
        throw new Error('fetch must not be called for en');
      },
    },
    async ({ mod, dom }) => {
      const pending = mod.initLanguage();
      assert.equal(dom.doc.documentElement.lang, 'en');
      assert.equal(dom.elConnect.textContent, 'Connect');
      assert.equal(dom.elStage.attrs['aria-label'], 'Remote desktop');
      assert.equal(await pending, true);
      assert.equal(fetchCalls, 0);
    },
  );
});

test('non-English cache hit applies synchronously with zero fetch', async () => {
  let fetchCalls = 0;
  const storage = createMemoryStorage();
  const baseMod = await import(`${I18N_MODULE_URL}?case=${++caseSeq}`);
  storage.setItem(
    `tailremote.i18n.ja.${baseMod.I18N_VERSION}`,
    JSON.stringify({ 'conn.connect': '接続', 'stage.aria': 'リモートデスクトップ' }),
  );

  await withEnv(
    {
      languages: ['ja-JP'],
      storage,
      fetchImpl: async () => {
        fetchCalls++;
        throw new Error('fetch must not be called on cache hit');
      },
    },
    async ({ mod, dom }) => {
      const pending = mod.initLanguage();
      assert.equal(dom.doc.documentElement.lang, 'ja');
      assert.equal(dom.elConnect.textContent, '接続');
      assert.equal(dom.elStage.attrs['aria-label'], 'リモートデスクトップ');
      assert.equal(dom.elPin.title, 'Pin toolbar (keep visible)');
      assert.equal(await pending, true);
      assert.equal(fetchCalls, 0);
    },
  );
});

test('non-English cache miss renders English immediately, fetches pack, caches, and re-applies live', async () => {
  const requests = [];
  let resolveFetch;
  const fetchPromise = new Promise((r) => {
    resolveFetch = r;
  });

  await withEnv(
    {
      languages: ['zh-CN'],
      fetchImpl: async (url) => {
        requests.push(url);
        return fetchPromise;
      },
    },
    async ({ mod, dom, storage }) => {
      const changes = [];
      mod.onLanguageChange((lang) => changes.push(lang));

      const pending = mod.initLanguage();
      assert.equal(dom.doc.documentElement.lang, 'en');
      assert.equal(dom.elConnect.textContent, 'Connect');
      assert.equal(requests.length, 1);
      assert.equal(requests[0], `https://test.local/i18n/zh-Hans.json?v=${mod.I18N_VERSION}`);

      resolveFetch({
        ok: true,
        json: async () => ({
          'conn.connect': '连接',
          'stage.aria': '远程桌面',
        }),
      });

      assert.equal(await pending, true);
      assert.equal(dom.doc.documentElement.lang, 'zh-Hans');
      assert.equal(dom.elConnect.textContent, '连接');
      assert.equal(dom.elStage.attrs['aria-label'], '远程桌面');
      assert.deepEqual(changes, ['zh-Hans']);

      const cached = JSON.parse(storage.getItem(`tailremote.i18n.zh-Hans.${mod.I18N_VERSION}`));
      assert.equal(cached['conn.connect'], '连接');
    },
  );
});

test('stale-hash cache is ignored and evicted on fresh fetch while keeping other locales', async () => {
  const baseMod = await import(`${I18N_MODULE_URL}?case=${++caseSeq}`);
  const storage = createMemoryStorage({
    'tailremote.i18n.ja.000000000000': JSON.stringify({ 'conn.connect': '古い' }),
    [`tailremote.i18n.ko.${baseMod.I18N_VERSION}`]: JSON.stringify({ 'conn.connect': '연결' }),
  });

  await withEnv(
    {
      languages: ['ja'],
      storage,
      fetchImpl: async () => ({
        ok: true,
        json: async () => ({ 'conn.connect': '新しい接続' }),
      }),
    },
    async ({ mod, dom }) => {
      const pending = mod.initLanguage();
      assert.equal(dom.elConnect.textContent, 'Connect');
      assert.equal(await pending, true);
      assert.equal(dom.elConnect.textContent, '新しい接続');
      assert.equal(storage.getItem('tailremote.i18n.ja.000000000000'), null);
      assert.ok(storage.getItem(`tailremote.i18n.ja.${mod.I18N_VERSION}`));
      assert.ok(storage.getItem(`tailremote.i18n.ko.${mod.I18N_VERSION}`));
    },
  );
});

test('offline, 404, timeout, and malformed JSON fail open to English silently', async () => {
  const badCases = [
    { name: 'network error', impl: async () => { throw new Error('ECONNREFUSED'); } },
    { name: 'HTTP 404', impl: async () => ({ ok: false, status: 404, json: async () => ({}) }) },
    { name: 'invalid JSON', impl: async () => ({ ok: true, json: async () => { throw new SyntaxError('bad'); } }) },
    { name: 'array payload', impl: async () => ({ ok: true, json: async () => ['not', 'an', 'object'] }) },
    { name: 'empty object', impl: async () => ({ ok: true, json: async () => ({}) }) },
    { name: 'non-string value', impl: async () => ({ ok: true, json: async () => ({ 'conn.connect': 42 }) }) },
    {
      name: 'timeout abort',
      impl: (_url, opts) => new Promise((_resolve, reject) => {
        opts.signal.addEventListener('abort', () => reject(new Error('aborted')));
      }),
    },
  ];

  for (const tc of badCases) {
    await withEnv(
      {
        languages: ['de-DE'],
        fetchImpl: tc.impl,
        timeoutMs: 25,
      },
      async ({ mod, dom, storage }) => {
        const ok = await mod.initLanguage();
        assert.equal(ok, false, `expected false for ${tc.name}`);
        assert.equal(dom.elConnect.textContent, 'Connect', `expected English fallback for ${tc.name}`);
        assert.equal(storage._keys().length, 0, `must not cache invalid pack for ${tc.name}`);
      },
    );
  }
});

test('stale fetch response does not overwrite newer setLocale selection', async () => {
  const resolvers = new Map();
  await withEnv(
    {
      languages: ['en-US'],
      fetchImpl: (url) => new Promise((resolve) => {
        resolvers.set(url, resolve);
      }),
    },
    async ({ mod, dom }) => {
      await mod.initLanguage();
      const frPending = mod.setLocale('fr');
      const esPending = mod.setLocale('es');

      const frUrl = [...resolvers.keys()].find((u) => u.includes('/fr.json'));
      const esUrl = [...resolvers.keys()].find((u) => u.includes('/es.json'));
      assert.ok(frUrl && esUrl);

      resolvers.get(esUrl)({ ok: true, json: async () => ({ 'conn.connect': 'Conectar' }) });
      assert.equal(await esPending, true);
      assert.equal(dom.elConnect.textContent, 'Conectar');

      resolvers.get(frUrl)({ ok: true, json: async () => ({ 'conn.connect': 'Se connecter' }) });
      assert.equal(await frPending, false);
      assert.equal(dom.doc.documentElement.lang, 'es');
      assert.equal(dom.elConnect.textContent, 'Conectar');
    },
  );
});

test('async locale pack does not clobber dynamically mutated connectionTitle or title', async () => {
  let resolveFetch;
  const fetchPromise = new Promise((r) => {
    resolveFetch = r;
  });

  await withEnv(
    {
      languages: ['zh-CN'],
      fetchImpl: () => fetchPromise,
    },
    async ({ mod, dom }) => {
      const pending = mod.initLanguage();
      assert.equal(dom.elConnectionTitle.textContent, 'Connecting to your desktop…');
      assert.equal(dom.elConnect.textContent, 'Connect');

      dom.elConnectionTitle.textContent = 'Enter access token to connect';
      dom.elPin.title = 'Unpin toolbar (auto-hide)';

      resolveFetch({
        ok: true,
        json: async () => ({
          'conn.connecting': '正在连接到桌面…',
          'conn.connect': '连接',
          'toolbar.pinTitle': '固定工具栏（保持显示）',
        }),
      });

      assert.equal(await pending, true);
      assert.equal(dom.elConnectionTitle.textContent, 'Enter access token to connect');
      assert.equal(dom.elPin.title, 'Unpin toolbar (auto-hide)');
      assert.equal(dom.elConnect.textContent, '连接');
    },
  );
});

test('all 8 external locale JSON packs load and apply cleanly', async () => {
  await withEnv(
    {
      languages: ['en-US'],
      fetchImpl: async (url) => {
        const m = /\/([^/?]+)\.json\?/.exec(url);
        assert.ok(m, `unexpected URL: ${url}`);
        const packPath = path.join(I18N_PACKS_DIR, `${decodeURIComponent(m[1])}.json`);
        const json = JSON.parse(fs.readFileSync(packPath, 'utf8'));
        return { ok: true, json: async () => json };
      },
    },
    async ({ mod, dom }) => {
      await mod.initLanguage();
      for (const lang of mod.SUPPORTED_LOCALES) {
        if (lang === 'en') continue;
        const ok = await mod.setLocale(lang);
        assert.equal(ok, true, `failed to load ${lang}`);
        assert.equal(dom.doc.documentElement.lang, lang);
        assert.ok(dom.elConnect.textContent.length > 0);
        assert.notEqual(dom.elConnect.textContent, 'conn.connect');
      }
      assert.equal(await mod.setLocale(null), true);
      assert.equal(dom.doc.documentElement.lang, 'en');
    },
  );
});

test('fork-only strings are translated even though the official packs lack them', async () => {
  await withEnv(
    {
      languages: ['zh-CN'],
      fetchImpl: async () => ({ ok: true, json: async () => ({ 'conn.connect': '连接' }) }),
    },
    async ({ mod }) => {
      assert.equal(await mod.initLanguage(), true);
      assert.equal(mod.t('conn.connect'), '连接');
      assert.equal(mod.t('toolbar.disconnect'), '断开连接');
      assert.equal(mod.t('conn.disconnected'), '已断开连接。');
      for (const lang of mod.SUPPORTED_LOCALES) {
        assert.equal(await mod.setLocale(lang), true);
        assert.ok(mod.t('toolbar.disconnect').length > 0);
        if (lang !== 'en') assert.notEqual(mod.t('toolbar.disconnect'), 'Disconnect', lang);
      }
      assert.equal(await mod.setLocale('en'), true);
      assert.equal(mod.t('toolbar.disconnect'), 'Disconnect');
    },
  );
});

test('an official pack that adds a fork-only key takes precedence', async () => {
  await withEnv(
    {
      languages: ['ja-JP'],
      fetchImpl: async () => ({ ok: true, json: async () => ({ 'toolbar.disconnect': '接続を切る' }) }),
    },
    async ({ mod }) => {
      assert.equal(await mod.initLanguage(), true);
      assert.equal(mod.t('toolbar.disconnect'), '接続を切る');
      assert.equal(mod.t('conn.disconnected'), '切断しました。');
    },
  );
});
