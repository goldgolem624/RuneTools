// RuneToolsX panel: NPC Mapping (Developer). Shown only while the launcher's NPC map module (NpcMap.cpp)
// says this PC's runetools.io account is a developer or admin: the module reads the NPCs, sends the batches
// and draws the boxes and ground squares; this panel switches it, shows where the map stands around the
// player and where to go next. Every read here is the module's memory, never the network.
(function () {

  // none, partial, complete, visited with no NPCs (the ground squares' colours)
  const NM_RGB = ['#e0504a', '#f0c83c', '#3cc85a', '#8a94a6'];
  const NM_FILL = ['rgba(224,80,74,0.30)', 'rgba(240,200,60,0.70)', 'rgba(60,200,90,0.70)', 'rgba(138,148,166,0.40)'];
  const NM_WORD = ['None', 'Partial', 'Complete', 'Visited, no NPCs'];
  let nmState = null;        // the module's last answer
  let nmShown = false;       // the tab is in the menu
  let nmMapSig = '';
  let nmPick = null;         // [rx, ry] clicked on the map

  // The launcher reads again, every 20 s and after each batch the site takes, the player's square, the squares
  // with NPCs in view and the square picked here (sent along while the panel is on screen); every answer below
  // is its latest, so the panel and the boxes in game follow without anything being clicked.
  function nmRead(watching) {
    let s = null;
    const pick = watching && nmPick ? nmPick[0] + ',' + nmPick[1] : '';
    try { s = JSON.parse(rtxData.sync('host.npcMapState', !!watching, pick) || 'null'); } catch (e) { s = null; }
    return (s && typeof s === 'object' && typeof s.access === 'string') ? s : null;
  }
  // The menu entry follows the account; the open panel asks with `watching` so its position keeps coming in.
  function nmTick() {
    const s = nmRead(paneVisible('npcmap'));
    nmState = s;
    const allowed = !!(s && s.access === 'allowed');
    if (allowed === nmShown) return;
    nmShown = allowed;
    const t = TABS.find(x => x.id === 'npcmap');
    if (t) t.hidden = !allowed;
    try { renderSidebar(); } catch (e) {}
  }
  setInterval(function () { try { nmTick(); } catch (e) {} }, 1000);

  function nmSet(key, on) {
    try { rtxData.sync('act.npcMapSet', key, !!on); } catch (e) {}
    nmTick();
    paneRun('npcmap', renderNpcMap);
  }
  function nmAct(what) {
    try { rtxData.sync('act.npcMapAct', what); } catch (e) {}
    nmTick();
    paneRun('npcmap', renderNpcMap);
  }

  // ---- map squares -------------------------------------------------------------------------------
  function nmRegions(s) {
    const m = new Map();
    if (s && s.box && Array.isArray(s.box.regions))
      for (const r of s.box.regions) if (Array.isArray(r) && r.length >= 6) m.set(r[0] + ',' + r[1], r);
    return m;
  }
  // A square someone stood in that has no NPCs stays "none" on the site: shown apart, never a place to go.
  function nmRowStatus(r) { return !r ? 0 : ((r[2] | 0) === 0 && (r[3] | 0) === 0 && +r[5] > 0) ? 3 : (r[2] | 0); }
  function nmStatusAt(m, rx, ry) { return nmRowStatus(m.get(rx + ',' + ry)); }
  function nmDir(dx, dy) {
    const p = [];
    if (dy) p.push(Math.abs(dy) + (dy > 0 ? ' north' : ' south'));
    if (dx) p.push(Math.abs(dx) + (dx > 0 ? ' east' : ' west'));
    return p.length ? p.join(', ') : 'here';
  }
  // Where to go next: the nearest square that is partial, or none with NPCs known in a square beside it
  // (visited squares with no NPCs never count).
  function nmNext(s) {
    if (!s || !s.box || !s.client || !s.client.inWorld || s.client.plane !== s.box.plane) return null;
    const m = nmRegions(s), b = s.box;
    const px = s.client.x >> 6, py = s.client.y >> 6;
    const npcsNear = (rx, ry) => {
      for (let dx = -1; dx <= 1; dx++) for (let dy = -1; dy <= 1; dy++) {
        if (!dx && !dy) continue;
        const r = m.get((rx + dx) + ',' + (ry + dy));
        if (r && (r[3] | 0) > 0) return true;
      }
      return false;
    };
    let best = null;
    for (let rx = b.x0; rx <= b.x1; rx++) for (let ry = b.y0; ry <= b.y1; ry++) {
      const st = nmStatusAt(m, rx, ry);
      if (st === 2 || st === 3 || (st === 0 && !npcsNear(rx, ry))) continue;
      const d = Math.max(Math.abs(rx - px), Math.abs(ry - py)), d2 = (rx - px) * (rx - px) + (ry - py) * (ry - py);
      // nearest first; at the same distance known unfinished work before new ground
      if (!best || d < best.d || (d === best.d && (st > best.st || (st === best.st && d2 < best.d2)))) best = { rx, ry, st, d, d2, dx: rx - px, dy: ry - py };
    }
    return best;
  }

  function nmAgo(ms) {
    if (!(ms > 0)) return '';
    const s = Math.max(0, Math.round((Date.now() - ms) / 1000));
    return s < 60 ? s + ' s ago' : s < 3600 ? Math.round(s / 60) + ' min ago' : Math.round(s / 3600) + ' h ago';
  }
  // One square as the launcher last read it: status, spawns mapped, time watched, and how fresh the read is.
  function nmSquareLine(d) {
    let mapped = 0, total = 0;
    for (const r of d.spawns || []) { mapped += r[1] | 0; total += r[2] | 0; }
    const st = (!(d.status | 0) && !total && d.watched > 0) ? 3 : (d.status | 0);
    return NM_WORD[st] + (st === 3 ? '' : ' · ' + (total ? mapped + ' of ' + total + ' spawns mapped' : 'no spawns yet')) +
           ' · watched ' + Math.round(d.watched || 0) + ' min · read ' + ((d.age | 0) < 60 ? (d.age | 0) + ' s' : Math.round((d.age | 0) / 60) + ' min') + ' ago';
  }
  function nmWait(sec) { return sec >= 60 ? Math.ceil(sec / 60) + ' min' : sec + ' s'; }
  function nmNetLine(s) {
    const n = s.net || {};
    if (n.state === 'offline') return 'No connection to runetools.io, trying again in ' + nmWait(n.retryIn | 0);
    if (n.state === 'waiting') return (n.note || 'Waiting') + ', next try in ' + nmWait(n.retryIn | 0);
    if (n.state === 'ok') return 'Connected' + (n.lastOk ? ', last answer ' + nmAgo(n.lastOk) : '');
    return 'Connecting';
  }
  function nmAccessLine(a) {
    switch (a) {
      case 'unlinked': return 'Link this PC to a runetools.io developer account in Settings.';
      case 'checking': return 'Checking the linked account.';
      case 'denied': return 'The linked account cannot map NPCs.';
      case 'unavailable': return 'NPC mapping is not available on runetools.io.';
      case 'offline': return 'No connection to runetools.io.';
      default: return 'Not available.';
    }
  }

  // ---- drawing -----------------------------------------------------------------------------------
  function nmCanvasScale(cv) {
    let z = 1;
    try { if (typeof uiZoomOf === 'function') z = uiZoomOf(cv) || 1; } catch (e) {}
    return Math.max(1, Math.min(4, (z || 1) * (window.devicePixelRatio || 1)));
  }
  function nmDrawMap(cv, s, next) {
    const b = s.box, m = nmRegions(s);
    const n = b.x1 - b.x0 + 1, rows = b.y1 - b.y0 + 1;
    const W = cv.clientWidth || 300, cell = Math.max(4, Math.floor(W / Math.max(n, rows)));
    const H = cell * rows;
    if (cv.style.height !== H + 'px') cv.style.height = H + 'px';
    const k = nmCanvasScale(cv);
    const bw = Math.round(n * cell * k), bh = Math.round(H * k);
    if (cv.width !== bw || cv.height !== bh) { cv.width = bw; cv.height = bh; }
    const g = cv.getContext('2d');
    if (!g) return;
    g.setTransform(k, 0, 0, k, 0, 0);
    g.clearRect(0, 0, n * cell, H);
    cv._nm = { x0: b.x0, y1: b.y1, cell: cell };
    for (let rx = b.x0; rx <= b.x1; rx++) for (let ry = b.y0; ry <= b.y1; ry++) {
      const x = (rx - b.x0) * cell, y = (b.y1 - ry) * cell;   // north up
      g.fillStyle = NM_FILL[nmStatusAt(m, rx, ry)];
      g.fillRect(x + 1, y + 1, cell - 2, cell - 2);
    }
    const ring = (rx, ry, col, w) => {
      if (rx < b.x0 || rx > b.x1 || ry < b.y0 || ry > b.y1) return;
      g.strokeStyle = col; g.lineWidth = w;
      g.strokeRect((rx - b.x0) * cell + w / 2, (b.y1 - ry) * cell + w / 2, cell - w, cell - w);
    };
    if (nmPick) ring(nmPick[0], nmPick[1], 'rgba(255,255,255,0.55)', 1.5);
    if (next) ring(next.rx, next.ry, NM_RGB[next.st], 2.5);
    if (s.client && s.client.inWorld && s.client.plane === b.plane) {
      const fx = (s.client.x - b.x0 * 64) / 64, fy = (b.y1 * 64 + 64 - s.client.y) / 64;
      g.fillStyle = '#ffffff';
      g.beginPath(); g.arc(fx * cell, fy * cell, Math.max(2.5, cell / 6), 0, Math.PI * 2); g.fill();
      g.strokeStyle = '#0b0d12'; g.lineWidth = 1.2; g.stroke();
    }
  }

  // ---- panel -------------------------------------------------------------------------------------
  function nmEl(tag, cls, text) {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    return e;
  }
  function nmRow(id, name) {
    const r = nmEl('div', 'ov-row'); r.id = id; r.style.cursor = 'default';
    const l = nmEl('div', 'ov-l');
    const n = nmEl('div', 'ov-name', name); n.id = id + '_n';
    const s = nmEl('div', 'ov-sub', ''); s.id = id + '_s';
    l.appendChild(n); l.appendChild(s); r.appendChild(l);
    return r;
  }
  function nmToggle(id, key, name, sub) {
    const r = nmEl('div', 'ov-row'); r.id = id; r.setAttribute('role', 'button');
    const l = nmEl('div', 'ov-l');
    l.appendChild(nmEl('div', 'ov-name', name));
    l.appendChild(nmEl('div', 'ov-sub', sub));
    const pill = nmEl('div', 'ov-pill'); pill.appendChild(document.createElement('span'));
    r.appendChild(l); r.appendChild(pill);
    r.addEventListener('click', () => nmSet(key, !(nmState && nmState[key])));
    return r;
  }
  function nmText(id, t) { const e = document.getElementById(id); if (e && e.textContent !== t) e.textContent = t; }
  function nmShow(id, on) { const e = document.getElementById(id); if (e) e.style.display = on ? '' : 'none'; }

  function nmBuild(c) {
    injectStyle('nmCss', `
      .nm-map { display: block; width: 100%; max-width: 380px; margin: 4px 12px 2px; cursor: pointer; }
      .nm-legend { display: flex; flex-wrap: wrap; gap: 6px 14px; padding: 4px 12px 8px; color: var(--text-mute); font-size: 11px; }
      .nm-legend span { display: inline-flex; align-items: center; gap: 5px; }
      .nm-legend i { width: 10px; height: 10px; border-radius: 2px; display: inline-block; }
      .nm-spawns { display: flex; flex-direction: column; gap: 2px; padding: 0 12px 6px; }
      .nm-sp { display: flex; justify-content: space-between; gap: 10px; font-size: 12px; color: var(--text); padding: 3px 0; border-bottom: 1px solid var(--border); }
      .nm-sp b { font-weight: 600; font-variant-numeric: tabular-nums; }
    `);
    c.innerHTML = '';
    const wrap = nmEl('div', 'ov-wrap'); wrap.id = 'nmWrap';
    const gate = nmEl('div', 'ov-hint'); gate.id = 'nm_gate'; wrap.appendChild(gate);
    const body = nmEl('div', ''); body.id = 'nm_body';
    body.appendChild(nmRow('nm_status', 'NPC Mapping'));
    const nn = nmEl('div', 'ov-hint'); nn.id = 'nm_names'; body.appendChild(nn);
    body.appendChild(nmToggle('nm_record', 'record', 'Record sightings', 'NPC positions sent in batches'));
    body.appendChild(nmToggle('nm_colours', 'colours', 'Colour NPCs', 'Green mapped, red not yet'));
    body.appendChild(nmToggle('nm_squares', 'squares', 'Map squares on the ground', 'Around you, on this floor'));
    body.appendChild(nmEl('div', 'ov-sep'));
    body.appendChild(nmRow('nm_here', 'Map square'));
    body.appendChild(nmRow('nm_next', 'Next'));
    body.appendChild(nmRow('nm_view', 'In view'));
    const cv = nmEl('canvas', 'nm-map'); cv.id = 'nm_map';
    cv.addEventListener('click', (e) => {
      const g = cv._nm; if (!g) return;
      const p = uiEvPt(e, cv);
      const rx = g.x0 + Math.floor(p.x / g.cell), ry = g.y1 - Math.floor(p.y / g.cell);
      nmPick = (nmPick && nmPick[0] === rx && nmPick[1] === ry) ? null : [rx, ry];
      nmMapSig = '';
      nmTick();   // the launcher starts reading the picked square at once
      paneRun('npcmap', renderNpcMap);
    });
    body.appendChild(cv);
    const lg = nmEl('div', 'nm-legend');
    [2, 1, 0, 3].forEach(st => { const sp = nmEl('span'); const i = nmEl('i'); i.style.background = NM_RGB[st]; sp.appendChild(i); sp.appendChild(document.createTextNode(NM_WORD[st])); lg.appendChild(sp); });
    body.appendChild(lg);
    body.appendChild(nmRow('nm_pick', 'Selected square'));
    const sg = nmEl('div', 'mk-grp', 'Spawns here'); sg.id = 'nm_spg'; body.appendChild(sg);
    const sl = nmEl('div', 'nm-spawns'); sl.id = 'nm_spawns'; body.appendChild(sl);
    body.appendChild(nmEl('div', 'ov-sep'));
    body.appendChild(nmRow('nm_sent', 'Uploads'));
    const btns = nmEl('div', 'mk-btns');
    const b1 = nmEl('button', 'mk-btn', 'Check again'); b1.type = 'button'; b1.addEventListener('click', () => nmAct('recheck'));
    const b2 = nmEl('button', 'mk-btn', 'Export spawns'); b2.type = 'button'; b2.id = 'nm_exp'; b2.addEventListener('click', () => nmAct('export'));
    const b3 = nmEl('button', 'mk-btn', 'Open folder'); b3.type = 'button'; b3.addEventListener('click', () => nmAct('folder'));
    btns.appendChild(b1); btns.appendChild(b2); btns.appendChild(b3);
    body.appendChild(btns);
    const ex = nmEl('div', 'ov-hint'); ex.id = 'nm_export'; body.appendChild(ex);
    wrap.appendChild(body);
    c.appendChild(wrap);
    nmMapSig = '';
  }

  function renderNpcMap() {
    const c = $('content');
    if (!c) return;
    if (!document.getElementById('nmWrap')) nmBuild(c);
    const s = nmState;
    const allowed = !!(s && s.access === 'allowed');
    nmShow('nm_gate', !allowed); nmShow('nm_body', allowed);
    if (!allowed) { nmText('nm_gate', s ? nmAccessLine(s.access) : 'Not available in this launcher.'); return; }

    nmText('nm_status_s', (s.role ? s.role.charAt(0).toUpperCase() + s.role.slice(1) + ' · ' : '') + nmNetLine(s));
    // other players' conjures and transformation forms are told apart by the official names (cache index 67)
    nmShow('nm_names', s.names === 'missing' || s.names === 'loading');
    nmText('nm_names', s.names === 'missing' ? 'No official names in this game cache: other players\' conjures are not filtered out.'
                     : s.names === 'loading' ? 'Loading the official names: uploads wait until they are in.' : '');
    for (const [id, key] of [['nm_record', 'record'], ['nm_colours', 'colours'], ['nm_squares', 'squares']]) {
      const e = document.getElementById(id); if (e) e.classList.toggle('on', !!s[key]);
    }

    const cl = s.client;
    const inWorld = !!(cl && cl.inWorld);
    if (!cl || !inWorld) {
      nmText('nm_here_n', 'Map square'); nmText('nm_here_s', cl ? 'Not in the game world' : 'Waiting for the game');
    } else if (cl.instance) {
      nmText('nm_here_n', 'Map square'); nmText('nm_here_s', 'In an instance: not recorded');
    } else {
      const rx = cl.x >> 6, ry = cl.y >> 6;
      nmText('nm_here_n', 'Map square ' + rx + ', ' + ry + ' · floor ' + cl.plane);
      const h = s.here && s.here.rx === rx && s.here.ry === ry && s.here.plane === cl.plane ? s.here : null;
      nmText('nm_here_s', h ? nmSquareLine(h) : 'Loading');
    }

    const next = nmNext(s);
    nmShow('nm_next', inWorld && !(cl && cl.instance));
    if (next) {
      nmText('nm_next_n', next.d === 0 ? 'Next: stay here' : 'Next: ' + next.rx + ', ' + next.ry);
      nmText('nm_next_s', NM_WORD[next.st] + (next.d ? ' · ' + nmDir(next.dx, next.dy) : ''));
    } else {
      nmText('nm_next_n', 'Next');
      nmText('nm_next_s', s.box ? 'Nothing unfinished nearby' : 'Loading');
    }

    nmShow('nm_view', inWorld && !(cl && cl.instance));
    if (cl) {
      nmText('nm_view_n', 'In view: ' + (cl.npcs | 0) + ' NPC' + ((cl.npcs | 0) === 1 ? '' : 's'));
      nmText('nm_view_s', (cl.mapped | 0) + ' mapped, ' + (cl.unmapped | 0) + ' not yet' + ((cl.unknown | 0) ? ', ' + cl.unknown + ' loading' : ''));
    }

    const cv = document.getElementById('nm_map');
    const haveMap = !!(s.box && inWorld && cl.plane === s.box.plane);
    nmShow('nm_map', haveMap);
    if (cv && haveMap) {
      const sig = JSON.stringify([s.box.x0, s.box.y0, s.box.x1, s.box.y1, s.box.regions, cl.x, cl.y, nmPick, next && [next.rx, next.ry], cv.clientWidth]);
      if (sig !== nmMapSig) { nmMapSig = sig; nmDrawMap(cv, s, next); }
    }
    // the picked square: its own read when the launcher has one, else its row of the map
    const pk = nmPick && s.pick && s.pick.rx === nmPick[0] && s.pick.ry === nmPick[1] ? s.pick : null;
    if (nmPick && s.box) {
      const r = nmRegions(s).get(nmPick[0] + ',' + nmPick[1]);
      nmShow('nm_pick', true);
      nmText('nm_pick_n', 'Square ' + nmPick[0] + ', ' + nmPick[1]);
      const st = nmRowStatus(r);
      nmText('nm_pick_s', pk ? nmSquareLine(pk) : !r ? 'None · nothing recorded' : NM_WORD[st] + (st === 3 ? '' : ' · ' + (r[4] | 0) + ' of ' + (r[3] | 0) + ' spawns mapped') + ' · watched ' + Math.round(r[5] || 0) + ' min');
    } else nmShow('nm_pick', false);

    // spawns of the picked square, else of the player's
    const src = pk || s.here;
    const list = document.getElementById('nm_spawns');
    const sp = src && Array.isArray(src.spawns) ? src.spawns : [];
    nmText('nm_spg', pk ? 'Spawns in ' + pk.rx + ', ' + pk.ry : 'Spawns here');
    nmShow('nm_spg', sp.length > 0); nmShow('nm_spawns', sp.length > 0);
    if (list) {
      const sig = JSON.stringify(sp);
      if (list.dataset.sig !== sig) {
        list.dataset.sig = sig;
        list.innerHTML = '';
        for (const r of sp) {
          const row = nmEl('div', 'nm-sp');
          row.appendChild(nmEl('span', '', String(r[0])));
          const b = nmEl('b', '', (r[1] | 0) + ' / ' + (r[2] | 0));
          b.style.color = (r[1] | 0) >= (r[2] | 0) ? NM_RGB[2] : NM_RGB[0];
          row.appendChild(b);
          list.appendChild(row);
        }
      }
    }

    const sent = s.sent || {};
    nmText('nm_sent_n', 'Uploads: ' + (sent.samples | 0).toLocaleString() + ' samples in ' + (sent.posts | 0) + ' batches');
    nmText('nm_sent_s', (sent.pending | 0) ? (sent.pending | 0).toLocaleString() + ' waiting to send' : 'Nothing waiting');
    const ex = s.export || {};
    nmText('nm_export', ex.state === 'working' ? 'Exporting' : ex.state === 'done' ? (ex.spawns | 0) + ' spawns saved to ' + ex.path : ex.state === 'failed' ? 'Export failed' : '');
    nmShow('nm_export', ex.state && ex.state !== 'idle');
  }

  registerTab({ id: 'npcmap', label: 'NPC Mapping', cat: 'Developer', hidden: true,
                icon: '<path d="M4 6l5-2 6 2 5-2v14l-5 2-6-2-5 2z"/><path d="M9 4v14M15 6v14"/><circle cx="17.5" cy="16.5" r="2.5"/>',
                render: renderNpcMap, open: function () { nmMapSig = ''; nmTick(); } });
  Object.assign(window, { nmNext, nmRegions });
})();
