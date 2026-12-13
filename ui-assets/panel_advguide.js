// RuneToolsX panel: Adventure Guide. The game's journey tiers, paths and skill training advice, with live progress.
(function () {
  let agData = null, agSites = null, agSitesBusy = false, agLive = { quests: {}, achs: {} }, agView = 'journey', agOpen = {}, agSig = '', agBusy = false, agTimer = 0;
  const esc = s => String(s == null ? '' : s).replace(/<br\s*\/?>/gi, ' ').replace(/<[^>]*>/g, '').replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  const one = (r, kind, col) => { const v = r && r[kind] && r[kind][col]; return v && v.length ? v[0] : undefined; };
  const rows = async t => { try { return JSON.parse(await rtxData.raw('cache.dbRows', t) || '[]') || []; } catch (e) { return []; } };
  const level = sk => { const s = (typeof lastSnap !== 'undefined' && lastSnap && Array.isArray(lastSnap.skills)) ? lastSnap.skills[sk] : null; return s ? (s[0] | 0) : 0; };

  async function loadGuide() {
    if (agData || agBusy) return;
    agBusy = true;
    const [journeys, tiers, paths, nodes, training] = await Promise.all([rows(391), rows(392), rows(393), rows(394), rows(395)]);
    const node = {};
    for (const r of nodes) node[r.f] = r;
    const list = (r, col) => { const a = (r.i && r.i[col]) || []; return a.filter(id => node[id]); };
    const tierById = {};
    for (const r of tiers) tierById[r.f] = { id: r.f, name: one(r, 's', 1) || 'Tier', nodes: list(r, 16) };
    const order = [];
    for (const j of journeys) for (const id of ((j.i && j.i[2]) || [])) if (tierById[id]) order.push(tierById[id]);
    agData = {
      node, tiers: order.length ? order : Object.values(tierById),
      paths: paths.map(r => ({ id: r.f, name: one(r, 's', 1) || 'Path', nodes: list(r, 12) })).filter(p => p.nodes.length),
      training: training.map(r => ({ skill: one(r, 'i', 0), from: (r.i && r.i[1]) || [], to: (r.i && r.i[2]) || [], tips: (r.s && r.s[3]) || [] })).filter(t => t.skill !== undefined),
    };
    agBusy = false;
    fetchProgress();
  }
  const info = async (kind, id) => { try { return JSON.parse(await rtxData.raw(kind, id) || 'null') || {}; } catch (e) { return {}; } };
  // the activity and agility course lists: one struct per site, read when their view is first opened
  async function loadSites() {
    if (agSites || agSitesBusy) return;
    agSitesBusy = true;
    const [act, agi, statOf, questOf] = await Promise.all([rows(396), rows(397), info('cache.enumInfo', 681), info('cache.enumInfo', 2252)]);
    const structs = {};
    const ids = act.map(r => one(r, 'i', 1)).concat(...agi.map(r => (r.i && r.i[2]) || [])).filter(id => id > 0);
    await Promise.all(ids.map(async id => { structs[id] = await info('cache.structParams', id); }));
    const str = (s, p) => (s && s.strs && s.strs[p]) || '', num = (s, p) => s && s.ints && s.ints[p];
    const activities = act.map(r => {
      const s = structs[one(r, 'i', 1)], needs = [];
      for (let k = 0; k < 20; ++k) {
        const type = num(s, 1294 + 2 * k), value = num(s, 1295 + 2 * k);
        if (type === undefined || value === undefined) continue;
        if (type < 60 && value > 1) needs.push({ skill: statOf[type], level: value });
        else if (type === 61 && questOf[value] !== undefined) needs.push({ quest: questOf[value] });
        else if (type > 61) needs.push({ other: 1 });   // judged by a game script
      }
      return { name: str(s, 1266), players: one(r, 'i', 2) || 1, text: str(s, 3631) || str(s, 4258) || str(s, 1273), reward: str(s, 1292) || str(s, 8050), needs };
    }).filter(a => a.name).sort((a, b) => a.name.localeCompare(b.name));
    const agility = agi.map(r => ({ id: r.f, name: one(r, 's', 1) || 'Course', courses: ((r.i && r.i[2]) || []).map(id => ({ name: str(structs[id], 2210), text: str(structs[id], 2211), level: num(structs[id], 2212) || 1 })) }))
      .filter(g => g.courses.length).sort((a, b) => Math.min(...a.courses.map(c => c.level)) - Math.min(...b.courses.map(c => c.level)));
    agSitesBusy = false;
    if (!activities.length && !agility.length) return;   // cache not ready: the next refresh asks again
    agSites = { activities, agility };
    paneRun('advguide', renderGuide);
  }
  const skillName = sk => (typeof SKILL_NAMES !== 'undefined' && SKILL_NAMES[sk]) || ('Skill ' + sk);
  // met: true, false, or null while the level or quest is not known
  function needState(n) {
    if (n.other) return { text: 'Other requirement, see the game', met: null };
    if (n.skill !== undefined) { const lv = level(n.skill); return { text: skillName(n.skill) + ' ' + n.level, met: lv > 0 ? lv >= n.level : null }; }
    const q = agLive.quests[n.quest];
    return { text: q ? q.name : 'Quest ' + n.quest, met: q && q.status >= 0 ? q.status === 2 : null };
  }
  function activitiesHtml() {
    let h = '';
    agSites.activities.forEach((a, i) => {
      const needs = a.needs.map(needState), met = needs.filter(n => n.met).length, key = 'a' + i, open = !!agOpen[key];
      h += '<div class="ag-group' + (open ? ' open' : '') + '"><div class="ag-head" data-key="' + key + '"><span>' + esc(a.name) + '</span><span class="ag-count' +
        (needs.length && met === needs.length ? ' all' : '') + '">' + (needs.length ? met + '/' + needs.length : '') + (a.players > 1 ? ' \u00B7 ' + a.players + '+ players' : '') + '</span></div>';
      if (open) {
        if (a.text) h += '<div class="ag-tip">' + esc(a.text) + '</div>';
        for (const n of needs) h += '<div class="ag-node' + (n.met ? ' done' : '') + '"><span class="ag-mark">' + (n.met ? '\u2713' : n.met === false ? '\u2013' : '') + '</span><span>' + esc(n.text) + '</span></div>';
        if (a.reward) h += '<div class="ag-tip">' + esc(a.reward) + '</div>';
      }
      h += '</div>';
    });
    return h;
  }
  function agilityHtml() {
    const lv = level(16);
    let h = '';
    for (const g of agSites.agility) {
      const key = 'g' + g.id, open = !!agOpen[key], first = Math.min(...g.courses.map(c => c.level));
      h += '<div class="ag-group' + (open ? ' open' : '') + '"><div class="ag-head" data-key="' + key + '"><span>' + esc(g.name) + '</span><span class="ag-count' + (lv >= first ? ' all' : '') + '">Level ' + first + '</span></div>';
      if (open) for (const c of g.courses)
        h += '<div class="ag-node' + (lv >= c.level ? ' done' : '') + '" title="' + esc(c.text) + '"><span class="ag-mark">' + (lv >= c.level ? '\u2713' : '\u2013') + '</span><span>' + esc(c.name || g.name) + '</span><span class="ag-note">' + c.level + '</span></div>';
      h += '</div>';
    }
    return h;
  }
  async function fetchProgress() {
    if (!agData) return;
    try {
      const q = JSON.parse(await rtxData.raw('state.quests') || '[]') || [];
      const quests = {}; for (const x of q) quests[x.id] = x;
      if (q.length) agLive.quests = quests;
    } catch (e) {}
    try {
      const a = JSON.parse(await rtxData.raw('state.achievements') || '[]') || [];
      const achs = {}; for (const x of a) achs[x.id] = x.complete ? 1 : 0;
      if (a.length) agLive.achs = achs;
    } catch (e) {}
    paneRun('advguide', renderGuide);
  }
  // done: true, false, or null when the node's requirement is not one the panel can judge
  function nodeState(r) {
    const quest = one(r, 'i', 10), ach = one(r, 'i', 9), skill = one(r, 'i', 20), need = one(r, 'i', 21);
    let title = one(r, 's', 1) || '', done = null, note = '';
    if (quest !== undefined) {
      const q = agLive.quests[quest];
      if (q) { if (!title) title = q.name; if (q.status >= 0) done = q.status === 2; note = q.statusText || ''; }
    } else if (ach !== undefined && agLive.achs[ach] !== undefined) done = !!agLive.achs[ach];
    else if (skill !== undefined && need !== undefined) { const lv = level(skill); if (lv > 0) { done = lv >= need; note = lv + '/' + need; } }
    return { title, done, note, text: (one(r, 's', 2) || '') + (one(r, 's', 3) || '') };
  }
  function groupHtml(kind, g) {
    const st = g.nodes.map(id => nodeState(agData.node[id])).filter(n => n.title);
    const judged = st.filter(n => n.done !== null), done = judged.filter(n => n.done).length;
    const key = kind + g.id, open = !!agOpen[key];
    let h = '<div class="ag-group' + (open ? ' open' : '') + '"><div class="ag-head" data-key="' + key + '"><span>' + esc(g.name) + '</span><span class="ag-count' +
      (judged.length && done === judged.length ? ' all' : '') + '">' + (judged.length ? done + '/' + judged.length : st.length) + '</span></div>';
    if (open) for (const n of st)
      h += '<div class="ag-node' + (n.done ? ' done' : '') + '" title="' + esc(n.text) + '"><span class="ag-mark">' + (n.done ? '\u2713' : n.done === false ? '\u2013' : '') +
        '</span><span>' + esc(n.title) + '</span><span class="ag-note">' + esc(n.note) + '</span></div>';
    return h + '</div>';
  }
  function trainingHtml() {
    let h = '';
    for (const t of agData.training.slice().sort((a, b) => a.skill - b.skill)) {
      const lv = level(t.skill) || 1;
      let k = 0;
      for (let i = 0; i < t.from.length; ++i) if (lv >= t.from[i]) k = i;
      const name = (typeof SKILL_NAMES !== 'undefined' && SKILL_NAMES[t.skill]) || ('Skill ' + t.skill);
      h += '<div class="ag-skill"><div class="ag-head"><span>' + esc(name) + '</span><span class="ag-count">' + lv + ' \u00B7 ' + (t.from[k] || 1) + '-' + (t.to[k] || 99) + '</span></div>' +
        '<div class="ag-tip">' + esc(t.tips[k] || '') + '</div></div>';
    }
    return h;
  }
  function renderGuide() {
    const c = $('content');
    if (!$('agWrap')) {
      c.innerHTML = '<div id="agWrap" class="bank-wrap"><div class="bank-top"><div id="agViews" class="wl-kinds"></div></div><div id="agBody" class="wl-body"></div></div>';
      $('agViews').addEventListener('click', e => { const v = e.target && e.target.dataset ? e.target.dataset.view : ''; if (v) { agView = v; agSig = ''; paintGuide(); } });
      $('agBody').addEventListener('click', e => {
        const hd = e.target && e.target.closest ? e.target.closest('.ag-head') : null;
        if (hd && hd.dataset.key) { agOpen[hd.dataset.key] = !agOpen[hd.dataset.key]; agSig = ''; paintGuide(); }
      });
      agSig = '';
    }
    paintGuide();
  }
  function paintGuide() {
    const body = $('agBody'); if (!body) return;
    $('agViews').innerHTML = [['journey', 'Journey'], ['paths', 'Paths'], ['training', 'Training'], ['activities', 'Activities'], ['agility', 'Agility']]
      .map(v => '<button class="wl-kind' + (agView === v[0] ? ' on' : '') + '" data-view="' + v[0] + '">' + v[1] + '</button>').join('');
    if (!agData) { body.innerHTML = '<div class="wl-empty">Reading...</div>'; return; }
    const sites = agView === 'activities' || agView === 'agility';
    if (sites && !agSites) { body.innerHTML = '<div class="wl-empty">Reading...</div>'; agSig = ''; loadSites(); return; }
    const h = agView === 'activities' ? activitiesHtml() : agView === 'agility' ? agilityHtml() : agView === 'training' ? trainingHtml()
      : (agView === 'paths' ? agData.paths.map(p => groupHtml('p', p)) : agData.tiers.map(t => groupHtml('t', t))).join('');
    const sig = agView + h.length + h;
    if (sig === agSig) return; agSig = sig;
    body.innerHTML = h || '<div class="wl-empty">No guide data in this cache.</div>';
  }

registerTab({ id: 'advguide', render: renderGuide,
  open: function () { agSig = ''; loadGuide().then(fetchProgress); clearInterval(agTimer); agTimer = setInterval(fetchProgress, 30000); },
  close: function () { clearInterval(agTimer); agTimer = 0; } });
})();
