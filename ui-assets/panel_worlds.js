// RuneToolsX panel: Worlds. The game's own world list with players, activity and location.
(function () {
  let wlData = null, wlTerm = '', wlKind = 'all', wlSort = 'world', wlDir = 1, wlSig = '', wlBusy = false, wlTimer = 0;
  const WL_COLS = [['world', 'World'], ['members', 'Type'], ['activity', 'Activity'], ['location', 'Location'], ['players', 'Players'], ['ping', 'Ping']];
  const esc = s => String(s == null ? '' : s).replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));

  async function fetchWorlds() {
    if (wlBusy) return;
    wlBusy = true;
    try {
      const d = JSON.parse(await rtxData.raw('state.worlds') || '{}');
      if (d && Array.isArray(d.worlds)) wlData = d;
    } catch (e) {}
    wlBusy = false;
    paneRun('worlds', renderWorlds);
  }
  function renderWorlds() {
    const c = $('content');
    if (!$('wlWrap')) {
      c.innerHTML = '<div id="wlWrap" class="bank-wrap"><div class="bank-top">' +
        '<input id="wlSearch" class="bank-search" type="text" spellcheck="false" placeholder="Search world, activity or location...">' +
        '<div id="wlKinds" class="wl-kinds"></div><div id="wlMeta" class="bank-meta"></div></div>' +
        '<div id="wlBody" class="wl-body"></div></div>';
      const inp = $('wlSearch'); inp.value = wlTerm;
      inp.addEventListener('input', () => { wlTerm = inp.value; paintWorlds(); });
      $('wlKinds').addEventListener('click', e => { const k = e.target && e.target.dataset ? e.target.dataset.kind : ''; if (k) { wlKind = k; paintWorlds(); } });
      $('wlBody').addEventListener('click', e => {
        const k = e.target && e.target.dataset ? e.target.dataset.sort : '';
        if (!k) return;
        if (wlSort === k) wlDir = -wlDir; else { wlSort = k; wlDir = k === 'players' ? -1 : 1; }
        paintWorlds();
      });
      wlSig = '';
    }
    paintWorlds();
  }
  function paintWorlds() {
    const body = $('wlBody'); if (!body) return;
    const all = wlData ? wlData.worlds : [];
    const t = wlTerm.trim().toLowerCase();
    const rows = all.filter(w => (wlKind === 'all' || (wlKind === 'members') === !!w.members) &&
      (!t || String(w.world) === t || (w.activity || '').toLowerCase().indexOf(t) !== -1 || (w.location || '').toLowerCase().indexOf(t) !== -1));
    const pings = all.some(w => w.ping > 0);
    const key = wlSort === 'ping' && !pings ? 'world' : wlSort;
    rows.sort((a, b) => {
      const x = a[key], y = b[key];
      const r = typeof x === 'string' || typeof y === 'string' ? String(x || '').localeCompare(String(y || '')) : (x === y ? 0 : x < y ? -1 : 1);
      return (r || a.world - b.world) * wlDir;
    });
    const sig = JSON.stringify([t, wlKind, key, wlDir, wlData ? wlData.world : 0, rows.map(w => [w.world, w.players, w.ping, w.activity])]);
    if (sig === wlSig) return; wlSig = sig;
    $('wlKinds').innerHTML = [['all', 'All'], ['members', 'Members'], ['free', 'Free']]
      .map(k => '<button class="wl-kind' + (wlKind === k[0] ? ' on' : '') + '" data-kind="' + k[0] + '">' + k[1] + '</button>').join('');
    const total = all.reduce((n, w) => n + (w.players > 0 ? w.players : 0), 0);
    $('wlMeta').innerHTML = all.length ? rows.length + ' of ' + all.length + ' worlds<br>' + total.toLocaleString() + ' players' : '';
    if (!all.length) { body.innerHTML = '<div class="wl-empty">' + (wlData ? 'Open the world list in game once to load it.' : 'Reading...') + '</div>'; return; }
    const cols = WL_COLS.filter(c => c[0] !== 'ping' || pings);
    let h = '<div class="wl-table' + (pings ? ' ping' : '') + '"><div class="wl-tr wl-head">' +
      cols.map(c => '<span data-sort="' + c[0] + '"' + (key === c[0] ? ' class="on"' : '') + '>' + c[1] + (key === c[0] ? (wlDir > 0 ? ' \u25B4' : ' \u25BE') : '') + '</span>').join('') + '</div>';
    for (const w of rows) {
      h += '<div class="wl-tr' + (wlData.world === w.world ? ' you' : '') + (w.players < 0 ? ' off' : '') + '"><span>' + w.world + '</span><span>' + (w.members ? 'Members' : 'Free') +
        '</span><span title="' + esc(w.activity) + '">' + esc(w.activity) + '</span><span title="' + esc(w.location) + '">' + esc(w.location) + '</span><span>' +
        (w.players < 0 ? 'Offline' : w.players) + '</span>' + (pings ? '<span>' + (w.ping > 0 ? w.ping + ' ms' : '') + '</span>' : '') + '</div>';
    }
    body.innerHTML = h + '</div>';
  }

registerTab({ id: 'worlds', render: renderWorlds,
  open: function () { wlSig = ''; fetchWorlds(); clearInterval(wlTimer); wlTimer = setInterval(fetchWorlds, 15000); },
  close: function () { clearInterval(wlTimer); wlTimer = 0; } });
})();
