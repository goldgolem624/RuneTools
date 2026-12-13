// RuneToolsX panel: Events (Developer) -- live view of the event channel (rtxEvents).
(function () {

  const EV_KEEP = 600, EV_PER_OP = 40, EV_SHOW = 200;   // kept, kept per packet (the per-tick ones crowd out the rest), drawn
  const evLog = [];                       // newest first, capped at EV_KEEP
  const evCounts = {};                    // kind -> count since page load
  const evTick = { count: 0, last: -1, dts: [], lastAt: 0 };
  let evPaused = false, evDirty = false, evTimer = null;
  const EV_KINDS = ['skill_update', 'container_update', 'runclientscript', 'buff_update', 'varp_set', 'varbit_set', 'varc_set', 'obj_add', 'obj_del', 'obj_count', 'loc_add', 'loc_anim', 'loc_del', 'spotanim', 'spotanim_actor', 'projectile', 'sound', 'area_sound', 'zone_update', 'zone_base', 'zone_clear', 'ge_offer', 'run_energy', 'run_weight', 'ping', 'container_full', 'container_reset', 'tracker_group', 'tracker_values', 'tracker_remove', 'tracker_clear', 'tracker_column', 'system_update', 'camera_target', 'cutscene', 'friends_loaded', 'private_filter', 'minimap_state', 'zone_sub', 'raw'];
  const SOPS = { message_game: 0x21, skill_update: 0x5C, container_update: 0x32, runclientscript: 0x23,
                 ge_offer: 0x54, run_energy: 0x15, run_weight: 0x07, ping_echo: 0xBE, server_tick: 0xA0,
                 varp_int: 0x04, varp_byte: 0x4F, varc_int: 0x77, varc_byte: 0x7E, varp_long: 0xA5, varbit_varint: 0x74,
                 zone_base: 0x60, zone_clear: 0x02, zone_update: 0x31, obj_add: 0x33, obj_del: 0x6D, obj_count: 0x46, loc_anim: 0x4B, loc_del: 0x1A,
                 spotanim: 0x0E, spotanim2: 0xBC, spotanim_actor: 0x75, spotanim_actor2: 0xC5, projectile: 0x9A, sound: 0x2C, area_sound: 0xA4, area_sound_abs: 0x5F };
  (async () => { try { const m = await rtxData.call('state.serverOps'); if (m && typeof m === 'object') Object.assign(SOPS, m); } catch (e) {} })();
  const evDefaultMask = () => ['run_weight', 'skill_update', 'ge_offer', 'container_update', 'runclientscript', 'run_energy', 'ping_echo', 'varp_int', 'varp_byte', 'varc_int', 'varc_byte', 'varp_long', 'varbit_varint',
                               'zone_base', 'zone_clear', 'zone_update', 'obj_add', 'obj_del', 'obj_count', 'loc_anim', 'loc_del', 'spotanim', 'spotanim2', 'spotanim_actor', 'spotanim_actor2', 'projectile', 'sound', 'area_sound', 'area_sound_abs', 'hint_arrow',
                               'varbit_byte', 'varbit_int', 'varc_long', 'zone_sub3', 'zone_sub14', 'container_full', 'container_reset', 'tracker_group', 'tracker_values', 'tracker_remove', 'tracker_clear', 'tracker_column',
                               'system_update', 'camera_target', 'cutscene', 'friends_loaded', 'private_filter', 'minimap_state']
      .map(k => SOPS[k]).filter(op => typeof op === 'number').sort((a, b) => a - b).join(',');   // mirrors kDefaultMask in companion/EventShare.h; names this host does not know are left out
  const EV_OPNAMES = { [SOPS.server_tick]: 'server_tick' };
  const EV_TYPES = [
    { name: 'skill_update',     kind: 'skill_update',     label: 'XP and levels',    note: 'every xp drop' },
    { name: 'container_update', kind: 'container_update', label: 'Inventory and bank', note: 'slot changes in any container' },
    { name: 'runclientscript',  kind: 'runclientscript',  label: 'Interface scripts', note: 'buff bar, notices, popups' },
    { name: 'varp_int',         kind: 'varp_set',         label: 'Varp (int)',       note: 'server variable set, 32-bit' },
    { name: 'varp_byte',        kind: 'varp_set',         label: 'Varp (byte)',      note: 'server variable set, small' },
    { name: 'varc_int',         kind: 'varc_set',         label: 'Varc (int)',       note: 'client variable set, 32-bit' },
    { name: 'varc_byte',        kind: 'varc_set',         label: 'Varc (byte)',      note: 'client variable set, small' },
    { name: 'varp_long',        kind: 'varp_set',         label: 'Varp (64-bit)',    note: 'server variable set, 64-bit' },
    { name: 'varbit_varint',    kind: 'varbit_set',       label: 'Varbit',           note: 'server varbit set' },
    { name: 'zone_base',        kind: 'zone_base',        label: 'Zone base',        note: 'sets the 8x8 zone the next items belong to' },
    { name: 'zone_clear',       kind: 'zone_clear',       label: 'Zone clear',       note: 'drops a zone\'s ground items' },
    { name: 'zone_update',      kind: 'zone_update',      label: 'Zone update',      note: 'batched zone items' },
    { name: 'obj_add',          kind: 'obj_add',          label: 'Ground item add',  note: 'item appears on a tile' },
    { name: 'obj_del',          kind: 'obj_del',          label: 'Ground item gone', note: 'item leaves a tile' },
    { name: 'obj_count',        kind: 'obj_count',        label: 'Ground item count', note: 'stack quantity changed' },
    { name: 'loc_anim',         kind: 'loc_anim',         label: 'Object animation', note: 'a map object plays an animation' },
    { name: 'loc_del',          kind: 'loc_del',          label: 'Object remove',    note: 'map object removed' },
    { name: 'spotanim',         kind: 'spotanim',         label: 'Graphic (tile)',   note: 'spot animation on a tile' },
    { name: 'spotanim2',        kind: 'spotanim',         label: 'Graphic (tile, offset)', note: 'spot animation with offsets' },
    { name: 'spotanim_actor',   kind: 'spotanim_actor',   label: 'Graphic (actor)',  note: 'spot animation on a player or NPC' },
    { name: 'spotanim_actor2',  kind: 'spotanim_actor',   label: 'Graphic (actor, offset)', note: 'with offsets' },
    { name: 'projectile',       kind: 'projectile',       label: 'Projectile',       note: 'projectile launched' },
    { name: 'sound',            kind: 'sound',            label: 'Sound',            note: 'sound effect' },
    { name: 'area_sound',       kind: 'area_sound',       label: 'Sound (zone tile)', note: 'sound at a tile' },
    { name: 'area_sound_abs',   kind: 'area_sound',       label: 'Sound (world tile)', note: 'sound at a packed tile' },
    { name: 'ge_offer',         kind: 'ge_offer',         label: 'Grand Exchange',   note: 'offer changes' },
    { name: 'run_energy',       kind: 'run_energy',       label: 'Run energy',       note: '' },
    { name: 'run_weight',       kind: 'run_weight',       label: 'Weight',           note: '' },
    { name: 'ping_echo',        kind: 'ping',             label: 'Ping',             note: 'server keepalive' },
    { name: 'varbit_byte',      kind: 'varbit_set',       label: 'Varbit (byte)',    note: 'server varbit set, small' },
    { name: 'varbit_int',       kind: 'varbit_set',       label: 'Varbit (int)',     note: 'server varbit set, 32-bit' },
    { name: 'varc_long',        kind: 'varc_set',         label: 'Varc (64-bit)',    note: 'client variable set, 64-bit' },
    { name: 'container_full',   kind: 'container_full',   label: 'Container (full)', note: 'a whole container, on login or interface open' },
    { name: 'container_reset',  kind: 'container_reset',  label: 'Container reset',  note: 'a container reset' },
    { name: 'tracker_group',    kind: 'tracker_group',    label: 'Tracker group',    note: 'skill, combat or loot tracker group added' },
    { name: 'tracker_values',   kind: 'tracker_values',   label: 'Tracker values',   note: 'the server\'s tracker numbers (XP/h, DPM, GP/h)' },
    { name: 'tracker_remove',   kind: 'tracker_remove',   label: 'Tracker removed',  note: '' },
    { name: 'tracker_clear',    kind: 'tracker_clear',    label: 'Tracker cell clear', note: '' },
    { name: 'tracker_column',   kind: 'tracker_column',   label: 'Tracker column',   note: 'column shown or hidden' },
    { name: 'system_update',    kind: 'system_update',    label: 'System update',    note: 'countdown seconds' },
    { name: 'camera_target',    kind: 'camera_target',    label: 'Camera target',    note: 'server points the camera at a tile' },
    { name: 'cutscene',         kind: 'cutscene',         label: 'Cutscene',         note: '' },
    { name: 'friends_loaded',   kind: 'friends_loaded',   label: 'Friends loaded',   note: '' },
    { name: 'private_filter',   kind: 'private_filter',   label: 'Private filter',   note: 'private chat filter' },
    { name: 'minimap_state',    kind: 'minimap_state',    label: 'Minimap state',    note: '' },
    { name: 'zone_sub3',        kind: 'zone_sub',         label: 'Zone item 3',      note: 'zone item body not decoded yet' },
    { name: 'zone_sub14',       kind: 'zone_sub',         label: 'Zone item 14',     note: 'zone item body not decoded yet' },
  ];
  for (const t of EV_TYPES) Object.defineProperty(t, 'op', { get() { return SOPS[t.name]; } });
  const EV_VALUES = {};                   // kind -> names of the values a packet without its own decoder carries
  (async () => {
    try {
      const rows = await rtxData.call('state.packetKinds');
      for (const r of (Array.isArray(rows) ? rows : [])) {
        if (!r || typeof r.op !== 'number' || SOPS[r.kind] != null) continue;
        SOPS[r.kind] = r.op;
        EV_VALUES[r.kind] = String(r.values || '').split(',').filter(Boolean);
        const t = { name: r.kind, kind: r.kind, label: r.kind, note: (r.values ? r.values.split(',').filter(Boolean).join(', ') : 'bytes only') + (r.sure ? '' : '\nmeaning not confirmed') };
        Object.defineProperty(t, 'op', { get() { return SOPS[t.name]; } });
        EV_TYPES.push(t);
      }
      evPaintToggles();
    } catch (e) {}
  })();

  function evOnEvent(ev) {
    if (!ev || ev.kind === 'gameTick') return;
    const k = ev.kind || 'raw';
    evCounts[k] = (evCounts[k] || 0) + 1;
    if (evPaused) return;
    evLog.unshift(ev);
    let same = 0;
    for (let i = 0; i < evLog.length; i++) if (evLog[i].op === ev.op && ++same > EV_PER_OP) { evLog.splice(i, 1); break; }
    if (evLog.length > EV_KEEP) evLog.length = EV_KEEP;
    evDirty = true;
  }
  const evSrvTick = { count: 0, last: 0, dts: [] };
  function evOnServerTick(ev) {
    const now = (typeof performance === 'object' && performance.now) ? performance.now() : Date.now();
    if (evSrvTick.last) { evSrvTick.dts.push(now - evSrvTick.last); if (evSrvTick.dts.length > 20) evSrvTick.dts.shift(); }
    evSrvTick.last = now; evSrvTick.count++;
  }

  function evOnTick(ev) {
    evTick.count++;
    if (ev.dtMs > 0) { evTick.dts.push(ev.dtMs); if (evTick.dts.length > 20) evTick.dts.shift(); }
    evTick.last = ev.tick; evTick.lastAt = Date.now();
    evDirty = true;
  }
  rtxEvents.on('*', evOnEvent);
  rtxEvents.on('gameTick', evOnTick);
  rtxEvents.on('*', ev => { if (ev && ev.op === SOPS.server_tick) evOnServerTick(ev); });

  const EV_CONTAINERS = {
    93: "Backpack", 94: "Worn equipment", 95: "Bank", 96: "Bank (tab)", 530: "Beast of Burden",
    623: "Money pouch", 670: "Cosmetic overrides", 676: "Death reclaim", 787: "Loot log",
    795: "Oddments storage", 890: "GE favourites", 930: "Death overflow",
    523: "GE collect 1", 524: "GE collect 2", 525: "GE collect 3", 526: "GE collect 4",
    527: "GE collect 5", 528: "GE collect 6", 783: "GE collect 7", 784: "GE collect 8",
  };
  function evContainer(id) { return EV_CONTAINERS[id] ? (EV_CONTAINERS[id] + " (" + id + ")") : ("container " + id); }

  const EV_ITEM = new Map(), EV_STRUCT = new Map();
  function evItemName(id) {
    if (!(id > 0)) return "";
    if (EV_ITEM.has(id)) return EV_ITEM.get(id) || "";
    EV_ITEM.set(id, "");
    (async () => {
      const info = await rtxData.call("cache.itemInfo", id);
      if (info && info.name) { EV_ITEM.set(id, info.name); evPaintSoon(); }
    })();
    return "";
  }
  let EV_PERKS = null, _evPerksAsked = false;
  function evPerkName(link) {
    if (!(link > 0)) return "";
    if (EV_PERKS) return EV_PERKS[link] || "";
    if (!_evPerksAsked) {
      _evPerksAsked = true;
      (async () => {
        const rows = await rtxData.call("cache.dbRows", 8);
        const map = {};
        for (const r of (Array.isArray(rows) ? rows : [])) {
          const nm = r && r.s && r.s["1"] && r.s["1"][0];
          const key = r && r.i && r.i["2"] && r.i["2"][0];
          if (typeof nm === "string" && key > 0) map[key] = nm;
        }
        EV_PERKS = map;
        if (Object.keys(map).length) { EV_STRUCT.clear(); evPaintSoon(); }
      })();
    }
    return "";
  }

  function evBaseItemName(nm) {
    return String(nm || "").replace(/\s+(?:[IVXLC]{1,6}|\d{1,2})$/, "").trim();
  }

  function evStructLabel(text) {
    const t = String(text || "").replace(/<[^>]*>/g, "").trim();
    if (!t) return "";
    const dash = t.match(/^([^-]{2,28}) - /);
    if (dash) return dash[1].trim();
    const stop = t.search(/[.,;:]/);
    const head = stop > 2 ? t.slice(0, stop) : t;
    return head.length > 38 ? head.slice(0, 37) + "\u2026" : head;
  }
  function evStructName(id) {
    if (!(id > 0)) return null;
    if (EV_STRUCT.has(id)) return EV_STRUCT.get(id);
    EV_STRUCT.set(id, null);
    (async () => {
      const ps = await rtxData.call("cache.structParams", id);
      const strs = (ps && ps.strs) || {};
      const ints = (ps && ps.ints) || {};
      const t = (strs["2794"] || strs[2794] || "").replace(/<[^>]*>/g, "");
      let label = evPerkName(ints["2802"] || ints[2802]);
      if (!label && t && (t.length <= 26 || / - /.test(t))) label = evStructLabel(t);
      if (!label) {
        const item = ints["4677"] || ints[4677];
        if (item > 0) {
          const info = await rtxData.call("cache.itemInfo", item);
          if (info && info.name) label = evBaseItemName(info.name);
        }
      }
      if (!label) label = evStructLabel(t);
      if (label) {
        EV_STRUCT.set(id, { label: label, full: t && t.indexOf(label) !== 0 ? (label + ": " + t) : t });
        evPaintSoon();
      }
    })();
    return null;
  }
  function evPaintSoon() { evDirty = true; }

  function evScriptText(ev) {
    const a = ev.args || [];
    if (ev.script === 10623 && a.length >= 2) {
      const st = evStructName(a[0]);
      ev._full = st ? st.full : "";
      return "buff bar " + (a[1] ? "add" : "remove") + ": " + (st ? st.label : "struct " + a[0]);
    }
    if (ev.script === 1264) {
      const strs = a.filter(x => typeof x === "string");
      const ticks = a.find(x => typeof x === "number");
      const F = ["", "When", "What", "", "Where", "World", "Who", "FC", "Link"];
      const parts = [];
      strs.forEach((v, i) => {
        if (!v) return;
        parts.push(F[i] ? (F[i] + ": " + evWire(v)) : evWire(v));
      });
      return "community event: " + parts.join(" | ") + (ticks ? "  (" + ticks + " ticks)" : "");
    }
    return "script " + ev.script + "(" + a.map(x => typeof x === "string" ? JSON.stringify(evWire(x)) : x).join(", ") + ")";
  }

  function evFields(ev) {
    switch (ev.kind) {
      case 'skill_update': return (ev.name || ('skill ' + ev.skill)) + ' Lv' + ev.level + ' xp=' + Number(ev.xp).toLocaleString('en-US');
      case 'varp_set': return 'varp ' + ev.id + ' = ' + ev.value;
      case 'varbit_set': return 'varbit ' + ev.id + ' = ' + ev.value;
      case 'varc_set': return 'varc ' + ev.id + ' = ' + ev.value;
      case 'buff_update': return (ev.active ? 'buff on: ' : 'buff off: ') + (ev.name || ('struct ' + ev.struct));
      case 'obj_add': return 'item ' + ev.item + ' x' + ev.qty + ' at ' + ev.x + ',' + ev.y + (ev.owner != null ? ' (owner ' + ev.owner + ')' : '');
      case 'obj_del': return 'item ' + ev.item + ' gone at ' + ev.x + ',' + ev.y;
      case 'obj_count': return 'item ' + ev.item + ' at ' + ev.x + ',' + ev.y + ': ' + ev.from + ' -> ' + ev.qty;
      case 'loc_add': return 'loc ' + ev.loc + ' type ' + ev.type + ' rot ' + ev.rot + ' at ' + ev.x + ',' + ev.y;
      case 'loc_anim': return 'animation ' + ev.anim + ' on the object at ' + ev.x + ',' + ev.y + ' (type ' + ev.type + ', delay ' + ev.delay + ')';
      case 'loc_del': return 'loc removed at ' + ev.x + ',' + ev.y + ' (type ' + ev.type + ')';
      case 'spotanim': return 'gfx ' + ev.gfx + ' at ' + ev.x + ',' + ev.y + ' h' + ev.height + ' d' + ev.delay;
      case 'spotanim_actor': return 'gfx ' + ev.gfx + ' on ' + ev.target + (ev.index != null ? ' #' + ev.index : ' ' + ev.x + ',' + ev.y) + ' slot ' + ev.slot;
      case 'projectile': return 'projectile gfx ' + ev.gfx + ' a=' + ev.a + ' b=' + ev.b + ' t ' + ev.t0 + '-' + ev.t1;
      case 'sound': return 'sound ' + ev.id;
      case 'area_sound': return 'sound ' + ev.id + ' at ' + ev.x + ',' + ev.y;
      case 'zone_update': return 'zone ' + ev.x + ',' + ev.y + ': ' + (ev.items || []).length + ' item(s)' + ((ev.items || []).length ? ' [' + ev.items.map(i => i.kind).join(', ') + ']' : '');
      case 'zone_base': case 'zone_clear': return ev.kind + ' ' + ev.x + ',' + ev.y + ' plane ' + ev.plane;
      case 'container_update': {
        const sl = ev.slots || [];
        const parts = [];
        for (let i = 0; i < sl.length; i++) {
          const x = sl[i];
          if (x.item < 0) {
            let j = i;
            while (j + 1 < sl.length && sl[j + 1].item < 0 && sl[j + 1].slot === sl[j].slot + 1) j++;
            parts.push(j > i ? ('slots ' + x.slot + '-' + sl[j].slot + ' emptied') : ('slot ' + x.slot + ' emptied'));
            i = j;
          } else {
            const nm = evItemName(x.item);
            parts.push('slot ' + x.slot + ' = ' + (nm || ('item ' + x.item)) + ' x' + Number(x.qty).toLocaleString('en-US'));
          }
        }
        return evContainer(ev.container) + ': ' + (parts.join(', ') || '(no slots)') + (ev.partial ? ' [partial]' : '');
      }
      case 'runclientscript': return evScriptText(ev);
      case 'ge_offer': {
        const o = (ev.offer && ev.offer.item != null) ? ev.offer : ev;   // the slot as the client holds it, else the packet's fields
        if (ev.cleared) return 'market ' + ev.market + ' slot ' + ev.slot + ' cleared';
        if (o.item == null) return 'market ' + ev.market + ' slot ' + ev.slot + ' status ' + ev.status + (ev.extended === false ? ' (plain form)' : '') + (ev.hex ? ' hex ' + ev.hex : '');
        const kind = o.type === 0 ? 'buy' : o.type === 1 ? 'sell' : ('type ' + o.type);
        const inm = evItemName(o.item);
        return 'slot ' + ev.slot + ' ' + kind + ' ' + (inm || ('item ' + o.item)) + ' x' + o.qty + ' @ ' + Number(o.price).toLocaleString('en-US')
             + ' filled ' + o.filled + '/' + o.qty + ' (' + Number(o.filledValue).toLocaleString('en-US') + ' gp) status ' + o.status;
      }
      case 'container_full': { const sl = ev.slots || []; return evContainer(ev.container) + (ev.other ? ' (other player)' : '') + ' full: ' + ev.count + ' slots, ' + sl.length + ' filled' + (ev.partial ? ' [partial]' : ''); }
      case 'container_reset': return evContainer(ev.container) + ' reset' + (ev.other ? ' (other player)' : '');
      case 'tracker_group': return 'tracker group ' + ev.groupId + ' at slot ' + ev.slot;
      case 'tracker_values': {
        const c = ev.cells || [];
        const cell = x => '[' + (x.groupId != null ? 'g' + x.groupId : x.group) + ',' + (x.rowId != null ? 'r' + x.rowId : x.row) + ',' + (x.columnId != null ? 'c' + x.columnId : x.column) + ']=' + (x.value == null ? 'none' : Number(x.value).toLocaleString('en-US'));
        return c.length + ' cell(s): ' + c.slice(0, 8).map(cell).join(' ') + (c.length > 8 ? ' ...' : '') + (ev.partial ? ' [partial]' : '');
      }
      case 'tracker_remove': return 'tracker slot ' + ev.slot + ' removed';
      case 'tracker_clear': return 'tracker cell [' + ev.group + ',' + ev.row + ',' + ev.column + '] cleared';
      case 'tracker_column': return 'tracker group ' + ev.group + ' column ' + ev.column + (ev.shown ? ' shown' : ' hidden');
      case 'system_update': return 'system update in ' + ev.seconds + ' s';
      case 'camera_target': return ev.cleared ? 'camera target cleared' : 'camera target ' + ev.x + ',' + ev.y + ' plane ' + ev.plane;
      case 'cutscene': return 'cutscene ' + ev.id;
      case 'friends_loaded': return 'friends list loaded';
      case 'private_filter': return 'private chat filter ' + ev.value;
      case 'minimap_state': return 'minimap state ' + ev.value + (ev.shown ? ' (shown)' : ' (hidden)');
      case 'zone_sub': return 'zone item sub ' + ev.sub + ' hex ' + (ev.hex || '');
      case 'run_energy': return 'energy ' + ev.value;
      case 'run_weight': return 'weight ' + ev.value;
      case 'ping': return 'echo ' + ev.a + ' / ' + ev.b;
      default: {
        const vals = EV_VALUES[ev.kind];
        if (vals && !ev.undecoded) return vals.map(k => k + ' ' + ev[k]).join(', ') || 'no values';
        const nm = EV_OPNAMES[ev.op];
        const body = 'len ' + ev.len + (ev.hex ? ' hex ' + ev.hex : '');
        return nm ? (nm + ': ' + body) : body;
      }
    }
  }
  function evEsc(s) { return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;'); }
  function evWire(s) {
    return String(s == null ? '' : s).replace(/[\u0000-\u001f\u007f-\u00a0]/g, ch =>
      '<' + ch.charCodeAt(0).toString(16).padStart(2, '0') + '>');
  }
  function evOp(op) { return '0x' + (op < 16 ? '0' : '') + op.toString(16).toUpperCase(); }

  function renderEvents() {
    const c = $('content');
    let wrap = $('evWrap');
    if (!wrap) {
      injectStyle('evCss', `
          .ev-head { display: flex; align-items: center; gap: 8px; padding: 12px 14px 8px; flex-wrap: wrap; }
          .ev-title { flex: 1; font-size: 11px; font-weight: 700; text-transform: uppercase; letter-spacing: .05em; color: var(--accent-hi); }
          .ev-btn { font-size: 11px; padding: 4px 10px; border-radius: 6px; border: 1px solid var(--border); background: var(--bg-elev); color: var(--text); cursor: pointer; white-space: nowrap; flex: none; }
          .ev-btn.on { border-color: var(--accent-hi); color: var(--accent-hi); }
          .ev-card { margin: 0 12px 10px; background: var(--bg-elev); border: 1px solid var(--border); border-radius: 10px; padding: 8px 12px; font-size: 12px; }
          .ev-stats { display: flex; flex-wrap: wrap; gap: 6px 14px; }
          .ev-stat b { color: var(--accent-hi); font-weight: 600; }
          .ev-stat span { color: var(--text-dim); }
          /* wrap: the type toggles are a row of unknown length and must not run off the panel */
          .ev-mask { display: flex; gap: 6px; align-items: center; flex-wrap: wrap; min-width: 0; }
          /* Any text in this panel can be arbitrary game or packet data, so it wraps by default;
             a long unbroken token (a hex payload, a comma separated mask) has nothing to break on
             otherwise and runs off the edge. */
          .ev-card, .ev-card > div { min-width: 0; max-width: 100%; }
          .ev-card, .ev-card * { overflow-wrap: break-word; }
          .ev-mask input { flex: 1; font-size: 11px; padding: 4px 8px; border-radius: 6px; border: 1px solid var(--border); background: var(--bg); color: var(--text); font-family: monospace; }
          .ev-list { margin: 0 12px 12px; font-family: monospace; font-size: 11px; }
          .ev-row { display: flex; gap: 8px; padding: 3px 6px; border-bottom: 1px solid var(--border); align-items: baseline; }
          .ev-row .t { color: var(--text-dim); flex: 0 0 62px; }
          .ev-row .k { flex: 0 0 120px; color: var(--accent-hi); }
          .ev-row .o { flex: 0 0 38px; color: var(--text-dim); }
          /* break-word, not break-all: break-all split 'UTC' across lines mid-word. Long hex
             payloads still wrap because they have no spaces to break on. */
          .ev-row .f { flex: 1; color: var(--text); word-break: break-word; overflow-wrap: anywhere; }
          .ev-row.raw .k { color: var(--text-dim); }
      `);
      wrap = document.createElement('div'); wrap.id = 'evWrap';
      wrap.innerHTML = `
        <div class="ev-head"><div class="ev-title">Event channel</div>
          <button class="ev-btn" id="evCopy">Copy</button>
          <button class="ev-btn" id="evCopyJson">Copy JSON</button>
          <button class="ev-btn" id="evPause">Pause</button>
          <button class="ev-btn" id="evClear">Clear</button></div>
        <div class="ev-card" id="evTickCard"></div>
        <div class="ev-card"><div class="ev-stats" id="evCounts"></div></div>
        <div class="ev-card">
          <div id="evWhat" style="font-size:11px;color:var(--text-dim);margin-bottom:6px"></div>
          <div class="ev-mask" id="evToggles"></div>
          <div class="ev-mask" style="margin-top:6px">
            <button class="ev-btn" id="evMaskAll">Everything</button>
            <button class="ev-btn" id="evMaskDef">Reset to default</button>
            <button class="ev-btn" id="evAdvBtn">Advanced</button>
          </div>
          <div id="evAdv" style="display:none;margin-top:6px">
            <div class="ev-mask"><span>Opcode mask (decimal, csv)</span><input id="evMask" spellcheck="false">
              <button class="ev-btn" id="evMaskSet">Set</button></div>
          </div>
          <div id="evMaskMsg" style="font-size:11px;color:var(--text-dim);margin-top:4px"></div></div>
        <div class="ev-list" id="evList"></div>`;
      c.appendChild(wrap);
      $('evPause').onclick = () => { evPaused = !evPaused; $('evPause').textContent = evPaused ? 'Resume' : 'Pause'; $('evPause').classList.toggle('on', evPaused); };
      $('evClear').onclick = () => { evLog.length = 0; for (const k in evCounts) delete evCounts[k]; evTick.count = 0; evTick.dts.length = 0; evDirty = true; };
      $('evCopy').onclick = () => evCopy(false);
      $('evCopyJson').onclick = () => evCopy(true);
      $('evMask').value = evDefaultMask();
      $('evMaskDef').onclick = () => { $('evMask').value = evDefaultMask(); evMaskApply(); evPaintToggles(); };
      $('evMaskAll').onclick = () => {
        const all = []; for (let i = 0; i <= 255; i++) all.push(i);
        $('evMask').value = all.join(',');
        evMaskApply(); evPaintToggles();
      };
      $('evMaskSet').onclick = () => { evMaskApply(); evPaintToggles(); };
      $('evAdvBtn').onclick = () => {
        const a = $('evAdv'); const show = a.style.display === 'none';
        a.style.display = show ? '' : 'none'; $('evAdvBtn').classList.toggle('on', show);
      };
      evPaintToggles();
      evDirty = true;
    }
    if (!evDirty) return;
    evDirty = false;
    const P = window.rtxEventsPoll || {};
    const dts = evTick.dts;
    const mean = dts.length ? dts.reduce((a, b) => a + b, 0) / dts.length : 0;
    const mn = dts.length ? Math.min.apply(null, dts) : 0, mx = dts.length ? Math.max.apply(null, dts) : 0;
    $('evTickCard').innerHTML = '<div class="ev-stats">'
      + '<div class="ev-stat"><span>gameTick</span> <b>' + evTick.count + '</b></div>'
      + '<div class="ev-stat"><span>tick</span> <b>' + evTick.last + '</b></div>'
      + '<div class="ev-stat"><span>interval</span> <b>' + (mean ? mean.toFixed(0) + ' ms' : 'n/a') + '</b> <span>(min ' + mn.toFixed(0) + ' / max ' + mx.toFixed(0) + ', last ' + dts.length + ')</span></div>'
      + (evSrvTick.count ? ('<div class="ev-stat"><span>server tick</span> <b>' + evSrvTick.count + '</b> <span>every '
          + (evSrvTick.dts.length ? (evSrvTick.dts.reduce((a, b) => a + b, 0) / evSrvTick.dts.length).toFixed(0) : '?')
          + ' ms</span></div>') : '')
      + '<div class="ev-stat"><span>cursor</span> <b>' + (P.seq || 0) + '</b></div>'
      + '<div class="ev-stat"><span>polls</span> <b>' + (P.polls || 0) + '</b> <span>fails ' + (P.fails || 0) + '</span></div>'
      + '</div>';
    const kinds = EV_KINDS.concat(Object.keys(evCounts).filter(k => EV_KINDS.indexOf(k) === -1));
    $('evCounts').innerHTML = kinds.map(k => '<div class="ev-stat"><span>' + evEsc(k) + '</span> <b>' + (evCounts[k] || 0) + '</b></div>').join('');
    $('evList').innerHTML = evLog.slice(0, EV_SHOW).map(ev => {
      let t = '';
      if (typeof ev.wall === 'number') { let d = (Date.now() % 4294967296) - ev.wall; if (d < 0) d += 4294967296; t = new Date(Date.now() - d).toTimeString().slice(0, 8); }
      const body = evFields(ev);                       // sets ev._full for the rows that have more to say
      const tip = ev._full ? ' data-tip="' + evEsc(ev._full).replace(/"/g, '&quot;') + '"' : '';
      return '<div class="ev-row' + (ev.kind === 'raw' ? ' raw' : '') + '"' + tip + '><span class="t">' + t + '</span><span class="k">' + evEsc(ev.kind || 'raw')
        + '</span><span class="o">' + evOp(ev.op) + '</span><span class="f">' + evEsc(body) + '</span></div>';
    }).join('');
  }

  function evMaskSet() {
    const out = {};
    for (const p of String(($('evMask') || {}).value || evDefaultMask()).split(',')) {
      const n = parseInt(p, 10); if (!isNaN(n)) out[n] = true;
    }
    return out;
  }
  function evPaintToggles() {
    const host = $('evToggles'); if (!host) return;
    const on = evMaskSet();
    const known = {};
    for (const t of EV_TYPES) { known[t.op] = true; for (const o of (t.with || [])) known[o] = true; }
    const extra = Object.keys(on).filter(o => !known[o]);
    host.innerHTML = '';
    for (const t of EV_TYPES) {
      if (typeof t.op !== 'number') continue;   // a type this host's opcode table does not name
      const b = document.createElement('button');
      b.className = 'ev-btn' + (on[t.op] ? ' on' : '');
      b.textContent = t.label;
      b.dataset.tip = t.note ? (t.note + '\n(packet 0x' + t.op.toString(16).toUpperCase().padStart(2, '0') + ')')
                             : ('packet 0x' + t.op.toString(16).toUpperCase().padStart(2, '0'));
      b.onclick = () => {
        const cur = evMaskSet();
        const ops = [t.op].concat(t.with || []);
        const want = !cur[t.op];
        for (const o of ops) { if (want) cur[o] = true; else delete cur[o]; }
        $('evMask').value = Object.keys(cur).map(Number).sort((a, b2) => a - b2).join(',');
        evMaskApply(); evPaintToggles();
      };
      host.appendChild(b);
    }
    const n = EV_TYPES.filter(t => on[t.op]).length;
    const total = Object.keys(on).length;
    $('evWhat').textContent = total >= 250
      ? ('Recording every packet type (' + total + '). Types without a decoder arrive as raw hex. '
         + 'This is a lot of traffic; Reset to default when you are done.')
      : ('Recording ' + n + ' of ' + EV_TYPES.filter(t => typeof t.op === 'number').length + ' named event types'
         + (extra.length ? ' and ' + extra.length + ' extra opcode' + (extra.length === 1 ? '' : 's') : '')
         + ', out of 256 the game can send. Anything not switched on is not captured at all, and '
         + 'chat has its own channel. Use Everything to see the rest as raw hex.');
    $('evMaskAll').classList.toggle('on', total >= 250);
  }

  function evCopyText() {
    const head = 'RuneToolsX event log  ' + new Date().toISOString()
      + '  client ' + (window.rtxEventsPoll ? window.rtxEventsPoll.pid : '?')
      + '  mask ' + (($('evMask') || {}).value || '')
      + '  ' + evLog.length + ' events' + nlChar;
    const rows = evLog.slice().reverse().map(ev => {
      let t = '';
      if (typeof ev.wall === 'number') { let d = (Date.now() % 4294967296) - ev.wall; if (d < 0) d += 4294967296; t = new Date(Date.now() - d).toTimeString().slice(0, 8); }
      return [t, evOp(ev.op), ev.kind || 'raw', evFields(ev)].join('\t');
    });
    return head + rows.join(nlChar);
  }
  const nlChar = String.fromCharCode(10);
  async function evCopy(asJson) {
    let text;
    if (asJson) {
      const out = evLog.slice().reverse().map(ev => {
        const o = {}; for (const k in ev) if (k.charAt(0) !== '_') o[k] = ev[k];
        if (o.kind === 'player_sync' || o.kind === 'npc_sync') delete o.hex;
        return o;
      });
      text = JSON.stringify({ at: new Date().toISOString(), pid: window.rtxEventsPoll ? window.rtxEventsPoll.pid : 0,
                              mask: (($('evMask') || {}).value || ''), events: out }, null, 1);
    } else {
      text = evCopyText();
    }
    const cap = 65536, over = text.length > cap;
    if (over) text = text.slice(0, cap - 80) + nlChar + '... trimmed at 65536 characters (' + evLog.length + ' events captured)';
    const ok = await rtxData.call('clipboard.copy', text);
    const msg = $('evMaskMsg');
    if (msg) msg.textContent = (ok === null || ok === false)
      ? 'Copy failed: the host has no clipboard binding.'
      : ('Copied ' + evLog.length + ' events' + (asJson ? ' as JSON' : '') + (over ? ', trimmed to fit the clipboard limit' : '') + '.');
  }

  async function evMaskApply() {
    const csv = $('evMask').value;
    const ok = await rtxData.call('host.eventsMask', csv);
    const n = csv.split(',').filter(x => x.trim() !== '').length;
    const what = n >= 250 ? 'every packet type (' + n + ')'
               : n > 12   ? (n + ' packet types')
               : ('packets ' + csv);
    $('evMaskMsg').textContent = ok ? ('Applied: ' + what + '. Chat is never recorded here.')
                                    : 'Could not apply: the companion is not loaded in this client.';
  }

  function evOpen() { evDirty = true; if (!evTimer) evTimer = setInterval(() => { try { paneRun('events', renderEvents); } catch (e) {} }, 250); }
  function evClose() { if (evTimer) { clearInterval(evTimer); evTimer = null; } }

registerTab({ id: 'events', render: renderEvents, open: evOpen, close: evClose });
})();
