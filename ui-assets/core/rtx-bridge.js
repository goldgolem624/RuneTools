  let __paneRoot = null;
  const __paneRoots = Object.create(null);   // tab id -> .content element
  function paneRoot(id) { return __paneRoots[id] || null; }
  const $ = id => (id === 'content' && __paneRoot) ? __paneRoot : document.getElementById(id);
  // ---- CS2 switch maps (rtx.cs2Switches -> %USERPROFILE%\RuneToolsX\cs2\switches.json) ----
  let _cs2SwP = null;
  function cs2SwitchScripts() {
    if (!_cs2SwP) _cs2SwP = (async () => {
      try {
        const d = JSON.parse(await bridge().cs2Switches() || '{}');
        if (d && d.scripts && Object.keys(d.scripts).length) return d.scripts;
      } catch (e) {}
      _cs2SwP = null;            // absent or unreadable: retry on a later call
      return {};
    })();
    return _cs2SwP;
  }
  async function cs2SwitchEntries(scriptId) {
    if (!bridge() || !bridge().cs2Switches) return null;
    const sc = await cs2SwitchScripts();
    const e = sc && sc[String(scriptId)];
    return (e && e.entries && typeof e.entries === 'object') ? e.entries : null;
  }
  const myPid = () => Number((window.__rtx_pid || 0));
  let activeTab = 'player';   // the FOCUSED window's tab (panel self-gates + dev reload)
  try { if (window.__rtxDevReload) { const t = localStorage.getItem('rtxDevTab');
        if (t && (String(t).indexOf('plugin:') === 0 || (TABS.some(x => x.id === t) && (t !== 'dung' || DUNG_ENABLED)))) { activeTab = t; console.log('[devreload] restored tab ' + t); }
        else console.log('[devreload] restore rejected, stored=' + t);
      } } catch (e) { console.log('[devreload] restore threw: ' + e); }
  let lastSnap  = null;
  let host      = null;   // cached after first hostInfo() call

  function bridge() {
    return (typeof window.rtx === 'object') ? window.rtx : null;
  }
  // The id of a content name from Jagex's own table (cache index 67), e.g. officialId('varbit', 'POF_...').
  // -1 when no id carries it or the table is still building (asked again next time), -2 when several do.
  const _officialIds = new Map();
  function officialId(kind, name) {
    const k = kind + ':' + name;
    if (_officialIds.has(k)) return _officialIds.get(k);
    const b = bridge();
    let id = -1;
    try { if (b && b.officialId) id = Number(b.officialId(String(kind), String(name))); } catch (e) { id = -1; }
    if (!Number.isFinite(id)) id = -1;
    if (id !== -1) _officialIds.set(k, id);
    return id;
  }
  const _bjErrAt = new Map();
  async function bridgeJson(method, ...args) {
    const b = bridge();
    if (!b || typeof b[method] !== 'function') {
      bridgeJson.lastWhy = b ? 'unsupported' : 'noclient';
      bridgeJson.whyByMethod[method] = bridgeJson.lastWhy;
      return null;
    }
    try { return bridgeJson.parse(method, await b[method](...args)); }
    catch (e) { return bridgeJson.fail(method, e); }
  }
  bridgeJson.parse = function (method, text) {
    const v = JSON.parse(text);
    if (v && typeof v === 'object' && !Array.isArray(v) && v.ok === false && typeof v.why === 'string') {
      bridgeJson.lastWhy = v.why;
      bridgeJson.whyByMethod[method] = v.why;
      return null;
    }
    delete bridgeJson.whyByMethod[method];
    return v;
  };
  bridgeJson.fail = function (method, e) {
    const now = Date.now();
    if (now - (_bjErrAt.get(method) || 0) >= 30000) { _bjErrAt.set(method, now); console.error('rtx bridgeJson ' + method + ': ' + e); }
    bridgeJson.lastWhy = 'error';
    bridgeJson.whyByMethod[method] = 'error';
    return null;
  };
  bridgeJson.lastWhy = null;          // why of the most recent failed call, null after a success-free start
  bridgeJson.whyByMethod = Object.create(null);
  function bridgeWhyText(why) {
    switch (why) {
      case 'noclient':    return 'Waiting for the game client';
      case 'unsupported': return 'Launcher too old for this panel';
      case 'pending':     return 'Loading';
      case 'noargs':
      case 'error':       return 'Reader error, see log';
      default:            return '';
    }
  }
  function paneEmpty(el, method) {
    if (!el) return false;
    const why = bridgeJson.whyByMethod[method] || null;
    const text = bridgeWhyText(why);
    if (!text) return false;
    el.innerHTML = '';
    const d = document.createElement('div');
    d.className = 'empty';
    d.textContent = text;
    el.appendChild(d);
    return true;
  }
  // ---- health check: the latest run, shared by the status strip, the toast, the menubar badge and
  // the Health Check panel. Polled from the strip refresh; nothing happens on a host without
  // healthLatest. The host's user view (RTX_HEALTH.user) says what a player is told: a failure counts
  // once it repeats, older text or data never counts, and only a feature this window uses or the
  // reader itself raises the toast. level is the menubar dot: red = the toast's case, amber = a break
  // in a feature nothing here uses. The run's own levels (rtxHealthLevel) are the panel's details.
  const RTX_HEALTH = window.__rtxHealth = { seq: -1, run: null, impact: null, level: 'none', pending: null, user: null,
                                             running: false, fresh: false, trigger: '', at: 0 };
  const RTX_HEALTH_WORDS = { moved: 'moved', format: 'changed format', gone: 'missing', new: 'new', unverified: 'not verified',
                             fallback: 'working on a fallback', stale: 'stale tables', precondition: 'needs a game state',
                             unrecorded: 'not verified' };
  function rtxHealthWord(kind) { return RTX_HEALTH_WORDS[String(kind || '').toLowerCase()] || ''; }
  function rtxHealthPanel(feature) { return String(feature || '').split(': ')[0]; }
  // The run's impact section; derived from its rows when the run does not carry one.
  function rtxHealthImpact(run) {
    if (!run) return null;
    if (run.impact && typeof run.impact === 'object') return run.impact;
    const rows = Array.isArray(run.checks) ? run.checks : [];
    const groups = { broken: {}, moved: {}, format: {}, minor: {}, unverified: {} };
    let ok = 0;
    for (const r of rows) {
      let kind = String(r.kind || '').toLowerCase();
      if (!kind) { const m = /^(MOVED|FORMAT|GONE|NEW|UNVERIFIED)\b/.exec(String(r.d || '')); kind = m ? m[1].toLowerCase() : ''; }
      const minor = !!r.minor || kind === 'stale' || kind === 'fallback';
      let bucket = null;
      if ((r.ok === 0 || r.ok === 2) && minor) bucket = 'minor';
      else if (r.ok === 0) bucket = 'broken';
      else if (r.ok === 2) bucket = kind === 'format' ? 'format' : 'moved';
      else if (r.ok === 3) bucket = 'unverified';
      else { ok++; continue; }
      // an unchecked row is a precondition unless the run says the check itself could not be made
      const pre = bucket === 'unverified' && !(kind === 'unverified' || kind === 'unrecorded' || kind === 'gone');
      const feats = (Array.isArray(r.f) && r.f.length) ? r.f : ['Other'];
      for (const f of feats) {
        const name = rtxHealthPanel(f);
        const e = groups[bucket][name] || (groups[bucket][name] = { feature: name, why: r.d || '', rows: [], need: r.need || '', precondition: pre });
        const id = r.id || r.k;
        if (e.rows.indexOf(id) < 0) e.rows.push(id);
        if (!pre) e.precondition = false;
        if (!e.need && r.need) e.need = r.need;
      }
    }
    const b = run.build || {}, bg = rows.find(r => r.id === 'build.game'), bd = String((bg && bg.d) || '');
    const ctx = run.context || {};
    return { build: { exe: b.known ? 'same' : 'unvalidated', cache: /cache changed/.test(bd) ? 'changed' : 'same', from: '',
                      to: ((run.version || '') + ' ' + (b.stamp || '')).trim(), archives: [] },
             complete: !!(ctx.complete != null ? ctx.complete : ctx.inWorld), trigger: ctx.trigger || '',
             broken: Object.values(groups.broken), moved: Object.values(groups.moved), format: Object.values(groups.format),
             minor: Object.values(groups.minor), unverified: Object.values(groups.unverified), ok, derived: true };
  }
  function rtxHealthLevel(impact) {
    if (!impact) return 'none';
    if ((impact.broken || []).length) return 'red';
    const unv = (impact.unverified || []).filter(e => !e.precondition);
    if ((impact.moved || []).length || (impact.format || []).length || unv.length) return 'amber';
    return 'green';
  }
  function rtxHealthNames(list, max) {
    const n = (list || []).map(e => (e && typeof e === 'object') ? e.feature : String(e));
    if (n.length <= max) return n.join(', ');
    return n.slice(0, max).join(', ') + ' and ' + (n.length - max) + ' more';
  }
  // "Everything" is the feature of the rows the whole reader stands on.
  function rtxHealthAll(impact) { return !!impact && (impact.broken || []).some(e => e.feature === 'Everything'); }
  function rtxHealthOpen() {
    try {
      const t = (typeof allTabs === 'function' ? allTabs() : TABS).find(x => x.id === 'health');
      if (t && typeof openTab === 'function') openTab(t);
    } catch (e) {}
  }
  // What the player reads about the host's user view: { title, sub } for the toast, the launcher
  // banner says the same.
  function rtxHealthWords(u) {
    if (!u) return null;
    if (u.state === 'reader') return { title: 'RuneTools needs an update for this game version', sub: 'Some panels may show old or empty data until then.' };
    if ((u.features || []).length) return { title: 'A RuneTools update is needed for: ' + rtxHealthNames(u.features, 4), sub: 'Everything else works.' };
    return null;
  }
  function rtxHealthToast(h) {
    const u = h.user, w = rtxHealthWords(u);
    if (!u || !u.banner || !w || typeof uiNotify !== 'function') return;
    let seen = '';
    try { seen = localStorage.getItem('rtxHealthToasted') || ''; } catch (e) {}
    if (seen === u.key) return;
    try { localStorage.setItem('rtxHealthToasted', u.key); } catch (e) {}
    uiNotify('health ' + u.key, { title: w.title, sub: w.sub, foot: 'Open Health check', onClick: rtxHealthOpen, accent: '#e05656', sticky: true });
  }
  // Names the health rows give the features a panel serves, beyond the panel's own label, id and
  // group label. The host matches whole leading words ("chat log" covers "Chat log (packet lines)").
  const RTX_HEALTH_USES = {
    player: ['skills panel', 'xp tracker', 'skill guides', 'run energy', 'weight'],
    info: ['member state', 'premier', 'members world', 'fov', 'login replies', 'system update alert', 'idle timer', 'loading detection', 'layout detection', 'settings readouts'],
    perks: ['perks panel'],
    buffs: ['buffs panel', 'buff timers', 'buff alerts', 'buff updates'],
    abilities: ['ability bar panel', 'ability cooldowns', 'action bar clock', 'cooldown overlays', 'ability tooltips'],
    tasks: ['slayer'],
    dailies: ['d&d tracker'],
    xptracker: ['xp tracker', 'skills panel', 'trackers'],
    xpmeter: ['xp tracker', 'trackers'],
    chatlog: ['chat capture', 'chat mute'],
    combatlog: ['boss hp', 'head bars', 'npc hp labels'],
    fights: ['combat log', 'boss hp'],
    inventory: ['item tooltips', 'backpack', 'loot', 'inventory highlights', 'item overlays'],
    bank: ['account key (bank cache)'],
    exchange: ['grand exchange panel', 'ge offers', 'ge alerts'],
    quests: ['browse quests', 'quests panel', 'quest helper'],
    questfocus: ['quest helper', 'dialog detection'],
    clues: ['clue scrolls', 'clue scan', 'clue scan ring'],
    worldmap: ['map window', 'map tooltips', 'map categories'],
    scene: ['scene panel', 'scene objects', 'scene npc levels', 'npc hover stats', 'npc hover ids', 'interactable npcs', 'interaction target', 'npc labels', 'loc labels'],
    overlay: ['overlays'],
    markers: ['engine markers', 'in-frame markers', 'destination marker'],
    rendering: ['rendering panel', 'hide players'],
    ticks: ['tick timers', 'metronome'],
    metronome: ['tick timers'],
    alerts: ['afk alerts', 'buff alerts', 'chat alerts', 'ge alerts', 'idle timer', 'input idle', 'system update alert'],
    menuswap: ['menu swaps', 'menu panel', 'menus', 'right-click hide entry'],
    bossinfo: ['boss hp'],
    obelisks: ['obelisk tracker'],
    kingdom: ['miscellania'],
    pof: ['pofjson'],
    vars: ['vars watcher', 'live variable changes', 'live variables', 'var updates'],
    interfaces: ['interface pins', 'interface drag'],
    netprobe: ['packet feed', 'packet decoders', 'server opcodes', 'packets'],
    events: ['events channel', 'zone events'],
    cs2: ['cs2 scripts panel'],
    sounds: ['sounds panel'],
    uisettings: ['panel positions', 'hud windows'],
  };
  // The overlay layers by the overlayState key that turns each on, with the names their rows give them.
  const RTX_HEALTH_LAYERS = [
    ['players', 'Overlay', ['player labels', 'nameplates']],
    ['npcs', 'Overlay', ['npc labels', 'npc hp labels', 'boss hp', 'slayer', 'head bars']],
    ['objects', 'Overlay', ['loc labels', 'scene objects', 'tree timers', 'obelisk tracker']],
    ['specials', 'Overlay', ['specials', 'clue scan', 'clue scan ring', 'projectiles', 'spot animations']],
    ['true_tile', 'Overlay', ['true tile overlay']],
    ['interactable', 'Overlay', ['interactable npcs']],
    ['grid', 'Overlay', ['tile markers', 'blocked tiles', 'terrain heights', 'ground overlays']],
    ['hover_outline', 'Hover outline', ['native outlines', 'hover outline', 'scenery hover outline', 'outline pulse hold']],
  ];
  const RTX_HEALTH_TIPS = ['tooltip text (item prices, levels)', 'tooltips', 'item tooltips', 'npc tooltips', 'hover tooltips', 'thieving levels', 'game text'];
  // What this window uses, as { feature name: label }: its open panels (minimised too), the overlay
  // layers on, the in-game tooltips, saved markers and menu rules, the installed plugins.
  function rtxHealthUses() {
    const out = {};
    const add = (name, label) => { const k = String(name || '').trim().toLowerCase(); if (k && !(k in out)) out[k] = label; };
    const tabs = typeof allTabs === 'function' ? allTabs() : TABS;
    const jsonHas = (raw) => { try { const v = JSON.parse(raw || 'null'); return !!v && (Array.isArray(v) ? v.length > 0 : Object.keys(v).length > 0); } catch (e) { return false; } };
    try {
      if (typeof wm !== 'undefined' && wm.wins)
        for (const w of wm.wins.values())
          for (const id of (w.tabs || [])) {
            const t = tabs.find(x => x.id === id), label = t ? t.label : String(id);
            add(label, label);
            const g = typeof TAB_GROUP_OF !== 'undefined' ? TAB_GROUP_OF[id] : null;
            if (g) add(g.label, g.label);
            for (const a of (RTX_HEALTH_USES[id] || [])) add(a, label);
          }
    } catch (e) {}
    try {
      if (typeof overlayState !== 'undefined' && overlayState) {
        if (overlayState.enabled) {
          for (const n of ['overlay', 'overlays', 'in-frame labels', 'in-frame panels', 'in-frame panels and text', 'in-frame label anchors', 'overhead anchors', 'gameview rect', 'hover'])
            add(n, 'Overlay');
          for (const [key, label, names] of RTX_HEALTH_LAYERS) if (overlayState[key]) for (const n of names) add(n, label);
        } else if (overlayState.hover_outline) for (const n of RTX_HEALTH_LAYERS[RTX_HEALTH_LAYERS.length - 1][2]) add(n, 'Hover outline');
        if (overlayState.tooltip_values) for (const n of RTX_HEALTH_TIPS) add(n, 'Tooltips');
        if (overlayState.markers && jsonHas(prefGet('rtxSceneMarks', ''))) for (const n of ['engine markers', 'markers', 'in-frame markers']) add(n, 'Markers');
      }
    } catch (e) {}
    try { if (jsonHas(localStorage.getItem('rtxMenuRules'))) for (const n of ['menu swaps', 'menus', 'right-click hide entry']) add(n, 'Right-click menu'); } catch (e) {}
    try { const m = JSON.parse(prefGet('rtxChatMute', '') || '{}') || {}; if (m.all || (Array.isArray(m.names) && m.names.length)) add('chat mute', 'Chat mute'); } catch (e) {}
    try { if (jsonHas(prefGet('rtxSoundMuted', ''))) add('sounds panel, sound mute', 'Sound mute'); } catch (e) {}
    try {
      if (typeof pluginTabs !== 'undefined' && pluginTabs.length) {
        for (const n of ['plugins', 'plugins scene api', 'events channel (plugins)', 'events channel']) add(n, 'Plugins');
        for (const p of pluginTabs) { const n = p && p.manifest && p.manifest.name; if (n) add(n, n); }
      }
    } catch (e) {}
    return out;
  }
  let _rtxUsesSent = '';
  function rtxHealthSendUses() {
    const b = bridge();
    if (!b || typeof b.healthUses !== 'function' || !myPid()) return;
    let text = '';
    try { text = JSON.stringify(rtxHealthUses()); } catch (e) { return; }
    if (text === _rtxUsesSent) return;
    try { if (b.healthUses(myPid(), text)) _rtxUsesSent = text; } catch (e) {}
  }
  // force: poll now (the panel after its own run), else at most every 3 s
  async function rtxHealthPoll(force) {
    const b = bridge();
    if (!b || typeof b.healthLatest !== 'function') return;
    const now = Date.now();
    if (!force && now - RTX_HEALTH.at < 3000) return;
    RTX_HEALTH.at = now;
    rtxHealthSendUses();
    let d = null;
    try { d = JSON.parse(await b.healthLatest(RTX_HEALTH.seq)); } catch (e) { return; }
    if (!d || typeof d !== 'object') return;
    const was = RTX_HEALTH.level;
    RTX_HEALTH.running = !!d.running;
    RTX_HEALTH.fresh = !!d.fresh;
    RTX_HEALTH.pending = d.pending || null;
    RTX_HEALTH.trigger = d.trigger || '';
    RTX_HEALTH.user = d.user || null;
    if (d.run && d.seq !== RTX_HEALTH.seq) {
      RTX_HEALTH.seq = d.seq;
      RTX_HEALTH.run = d.run;
      RTX_HEALTH.impact = rtxHealthImpact(d.run);
    }
    const u = RTX_HEALTH.user;
    RTX_HEALTH.level = !u ? 'none' : u.dot === 'red' ? 'red' : u.dot === 'amber' ? 'amber' : 'green';
    rtxHealthToast(RTX_HEALTH);
    if (was !== RTX_HEALTH.level && typeof renderMenubar === 'function') { try { renderMenubar(); } catch (e) {} }
  }

  function updateStatusStrip(st) {
    let el = document.getElementById('rtxStatusStrip');
    if (!el) {
      el = document.createElement('div');
      el.id = 'rtxStatusStrip';
      el.addEventListener('click', rtxHealthOpen);
      document.body.appendChild(el);
    }
    rtxHealthPoll();
    let text = '', click = false;
    const h = RTX_HEALTH, u = h.user, w = u && u.banner ? rtxHealthWords(u) : null;
    if (w) {
      text = w.title + '. Open Health check';
      click = true;
    } else if (h.running && h.fresh) {
      text = 'Checking the game...';
    } else if (st && st.ok === true) {
      // no run to go by: the one-byte status heuristic
      if (!st.attached) { text = 'Waiting for the game client'; updateStatusStrip._stale = 0; }
      else if (st.reader === 'stale') {
        updateStatusStrip._stale = (updateStatusStrip._stale || 0) + 1;
        if (updateStatusStrip._stale >= 3) text = 'Game updated: reader offsets stale (build ' + (st.build || '?') + ')';
      } else updateStatusStrip._stale = 0;
    }
    if (el.textContent !== text) el.textContent = text;
    el.classList.toggle('on', !!text);
    el.style.pointerEvents = click ? 'auto' : '';
    el.style.cursor = click ? 'pointer' : '';
  }
  function rtxLog(...a) { console.log('rtx', ...a); }

