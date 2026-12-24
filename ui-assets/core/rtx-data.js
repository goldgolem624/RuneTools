// Coalescer (state.* and cache.* only): within one 200 ms window (a refresh() pass is 250 ms,
// so two panels reading the same thing in one pass share a single bridge call)
const rtxData = (function () {
  const HOT = /^(state|cache)\./;
  const WINDOW_MS = 200;
  // merged CSV instead of run(): the per-plugin clamp on run() (pClampStr 200) is a plugin
  const BATCH = { 'state.varps': 'varps', 'state.varbitsCsv': 'varbits', 'state.varpsLong': 'varpsLong' };
  const memo = new Map();       // key -> { t, p }: shared in-flight/just-finished promise per (method, args)
  const batches = new Map();    // method -> [{ ids, csv, resolve, reject }] awaiting the flush
  const bindCache = new Map();  // method -> binding name (from run()'s source text, computed once)
  const _errAt = new Map();

  function bindingOf(method) {
    if (bindCache.has(method)) return bindCache.get(method);
    const def = PLUGIN_API[method];
    let b = null;
    if (def && typeof def.run === 'function') {
      const m = /bridge\(\)\.(\w+)\s*\(/.exec(String(def.run));
      if (m) b = m[1];
    }
    bindCache.set(method, b);
    return b;
  }

  // Timing reads are never coalesced: the metronome interpolates from the age it gets back and a
  // memoised answer would make it jump.
  const NOMEMO = { 'state.gameTickState': 1, 'state.gameTick': 1 };
  function memoKey(method, args) {
    if (!HOT.test(method) || NOMEMO[method]) return null;
    let a = '';
    try { a = JSON.stringify(args); } catch (e) { return null; }
    return method + ' ' + a;
  }

  // A read the launcher has no value for yet answers READ_PENDING instead of building it on the page's
  // thread, but only while __rtxMayPend is set: the call is then asked again until the value is there.
  // After READ_WAIT_MS it is asked once without the flag, which builds it in place as before.
  const READ_PENDING = '{"rtxPending":1}';
  const READ_RETRY_MS = 40, READ_WAIT_MS = 30000;
  function mayPend(fn) {
    const was = window.__rtxMayPend;
    window.__rtxMayPend = true;
    try { return fn(); } finally { window.__rtxMayPend = was; }
  }
  async function untilReady(fn) {
    const until = Date.now() + READ_WAIT_MS;
    while (Date.now() < until) {
      const v = mayPend(fn);
      if (v !== READ_PENDING) return v;
      await new Promise(function (r) { setTimeout(r, READ_RETRY_MS); });
    }
    return fn();
  }
  // Only a run that is one bridge call, handed straight back, may see READ_PENDING. A run that reads
  // through other code would take READ_PENDING as data, so it gets its answers built in place.
  const DIRECT_RUN = /^\s*(?:\([^)]*\)|[\w$]+)\s*=>\s*\(?\s*bridge\(\)\./;
  const directRuns = new WeakMap();
  function passThrough(def) {
    if (!def || typeof def.run !== 'function') return false;
    let d = directRuns.get(def);
    if (d === undefined) { d = DIRECT_RUN.test(Function.prototype.toString.call(def.run)); directRuns.set(def, d); }
    return d;
  }

  function batched(method, args) {
    const csv = String(args[0] == null ? '' : args[0]);
    const ids = csv.split(/[^0-9]+/).filter(Boolean);
    return new Promise(function (resolve, reject) {
      let q = batches.get(method);
      if (!q) { q = []; batches.set(method, q); setTimeout(function () { flush(method); }, 0); }
      q.push({ ids: ids, csv: csv, resolve: resolve, reject: reject });
    });
  }
  async function flush(method) {
    const q = batches.get(method); batches.delete(method);
    if (!q || !q.length) return;
    const binding = BATCH[method];
    if (q.length === 1) {   // nothing to merge: the caller's own CSV goes through untouched
      const it = q[0];
      try { it.resolve(await untilReady(function () { return bridge()[binding](myPid(), it.csv); })); } catch (e) { it.reject(e); }
      return;
    }
    const all = new Set();
    for (const it of q) for (const id of it.ids) all.add(id);
    const merged = Array.from(all).map(Number).sort(function (a, b) { return a - b; }).join(',');
    let text;
    try { text = await untilReady(function () { return bridge()[binding](myPid(), merged); }); }
    catch (e) { for (const it of q) it.reject(e); return; }
    let obj = null;
    try { obj = JSON.parse(text); } catch (e) {}
    if (!obj || typeof obj !== 'object' || Array.isArray(obj) || obj.ok === false || !Object.keys(obj).length) {
      for (const it of q) it.resolve(text); return;
    }
    for (const it of q) {
      const sub = {};
      for (const id of it.ids) if (Object.prototype.hasOwnProperty.call(obj, id)) sub[id] = obj[id];
      it.resolve(JSON.stringify(sub));
    }
  }

  function invoke(method, args) {
    if (BATCH[method]) return batched(method, args);
    const def = PLUGIN_API[method];
    if (passThrough(def)) return untilReady(function () { return def.run(args, myPid()); });
    return def.run(args, myPid());
  }

  function raw(method) {
    const args = Array.prototype.slice.call(arguments, 1);
    const def = PLUGIN_API[method];
    if (!def) return Promise.reject(new Error('rtxData: unknown method ' + method));
    if (!bridge()) return Promise.reject(new TypeError('rtxData: no bridge for ' + method));
    const key = memoKey(method, args), now = Date.now();
    if (key) { const m = memo.get(key); if (m && now - m.t < WINDOW_MS) return m.p; }
    let p;
    try { p = Promise.resolve(invoke(method, args)); }   // the first ask runs synchronously here
    catch (e) { p = Promise.reject(e); }
    if (key) {
      memo.set(key, { t: now, p: p });
      p.catch(function () { if (memo.get(key) && memo.get(key).p === p) memo.delete(key); });
      if (memo.size > 512) for (const [k, v] of memo) if (now - v.t >= WINDOW_MS) memo.delete(k);
    }
    return p;
  }

  function sync(method) {
    const args = Array.prototype.slice.call(arguments, 1);
    const def = PLUGIN_API[method];
    if (!def) throw new Error('rtxData: unknown method ' + method);
    if (BATCH[method]) return bridge()[BATCH[method]](myPid(), ...args);   // unclamped, like flush()
    return def.run(args, myPid());
  }

  async function call(method) {
    const args = Array.prototype.slice.call(arguments, 1);
    const def = PLUGIN_API[method];
    if (!def) {
      const now = Date.now();
      if (now - (_errAt.get(method) || 0) >= 30000) { _errAt.set(method, now); console.error('rtxData: unknown method ' + method); }
      return null;
    }
    const binding = bindingOf(method) || method;
    const b = bridge();
    if (!b || (binding !== method && typeof b[binding] !== 'function')) {
      bridgeJson.lastWhy = b ? 'unsupported' : 'noclient';
      bridgeJson.whyByMethod[binding] = bridgeJson.lastWhy;
      return null;
    }
    try {
      const v = await raw.apply(null, [method].concat(args));
      if (def.json === true) return bridgeJson.parse(binding, v);
      if (def.json === 'maybe') return v ? bridgeJson.parse(binding, v) : null;
      return v;
    } catch (e) { return bridgeJson.fail(binding, e); }
  }

  return { call: call, raw: raw, sync: sync, bindingOf: bindingOf, untilReady: untilReady, passThrough: passThrough };
})();

const rtxEvents = (function () {
  const subs = new Map();
  function on(kind, fn) { if (typeof fn !== 'function') return; let a = subs.get(kind); if (!a) { a = []; subs.set(kind, a); } a.push(fn); }
  function off(kind, fn) { const a = subs.get(kind); if (!a) return; const i = a.indexOf(fn); if (i !== -1) a.splice(i, 1); }
  function emit(kind, ev) {
    const a = subs.get(kind), b = subs.get('*');
    if (a) for (const f of a.slice()) { try { f(ev); } catch (e) {} }
    if (b) for (const f of b.slice()) { try { f(ev); } catch (e) {} }
  }
  return { on: on, off: off, emit: emit };
})();


// Ids of the open interface groups, shared by every puzzle solver and read at most every 400 ms: a solver
// whose interface is not among them has nothing to do. Null when the launcher has no such call (older build),
// so a solver falls back to looking for itself.
let _igIds = null, _igAt = 0;
function openIfaceGroups() {
  if (!bridge() || typeof bridge().interfaceGroupIds !== 'function') return null;
  const now = Date.now();
  if (_igIds && now - _igAt < 400) return _igIds;
  _igAt = now;
  let arr = [];
  try { arr = JSON.parse(bridge().interfaceGroupIds(myPid()) || '[]'); } catch (e) { arr = []; }
  _igIds = new Set(Array.isArray(arr) ? arr : []);
  return _igIds;
}
