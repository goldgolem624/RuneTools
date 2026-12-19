// rtx-gametext-gen.js: builds the game text table (window.GAME_TEXT, see core/rtx-gametext.js) from the
// decompiled client scripts of the script export, in the page, so a game update needs no manual step.
//
// Each root script (and every helper it reaches) is translated into JavaScript over the runtime in
// core/rtx-gametext-rt.js, which supplies var values, inventories, cache lookups and number formatting.
// Interface-drawing ops become no-ops and the line-appending helper becomes a collector, so a script
// that draws its text into components yields the same lines as strings. A helper that uses an op the
// runtime lacks is left out whole; a root arm that needs it is marked unsupported in the output, so a
// panel shows nothing rather than a guess.
//
//   gameTextGen.generate({ load, paramTypes, sliceMs }) -> Promise<result>
//     load(sid)   -> Promise<string|null>  the decompiled script, null when the export has none
//     paramTypes  -> { str: [ids], int: [ids] } param ids seen holding strings / ints in the struct dump
//     sliceMs     -> work between yields to the event loop (default 8), so the page keeps drawing
//   result: text (the table), sources (every script read), translated, failed ([id, why]), report
//   (coverage lines), unsupported (per root, as the table holds it), gaps (per root: arm or path ->
//   the engine ops and unparsed scripts it comes down to), notes (argument binding notes)
const gameTextGen = (function () {
  // name, script id, per_case: per_case roots are a switch over an id whose arms are reported one by one
  const ROOTS = [
    ['buff', 11088, true],    // buff struct -> tooltip text
    ['item', 5828, false],    // item (+ hovered inventory/slot in varcs 5121/5122) -> tooltip lines, via the collector
  ];
  const MAX_LINES = 8000;     // a helper longer than this is left out
  const DEFAULT_STRING_PARAMS = [2794, 2795];
  // Engine ops that answer with a string; every other op answers with an int.
  const STRING_OPS = new Set(['inttostring', 'TOSTRING_LOCALISED', 'strconcat', 'OC_NAME', 'OC_DESC', 'GET_COL_TAG', 'TEXT_SWITCH',
                              'enum_getstring', 'ACHIEVEMENT_GETNAME']);
  // Engine builtins the runtime provides, with their JS spelling.
  const BUILTINS = new Map([
    ['inttostring', 'R.str'], ['TOSTRING_LOCALISED', 'R.strLoc'], ['strconcat', 'R.cat'], ['STRING_LENGTH', 'R.len'],
    ['MODULO', 'R.mod'], ['SCALE', 'R.scale'], ['MAX', 'R.max'], ['MIN', 'R.min'], ['POW', 'R.pow'], ['ABS', 'R.abs'],
    ['TESTBIT', 'R.testbit'], ['SETBIT', 'R.setbit'], ['CLEARBIT', 'R.clearbit'], ['MAP_LANG', 'R.lang'], ['GET_COL_TAG', 'R.colTag'],
    ['DATE_MINUTES', 'R.dateMinutes'], ['DATE_RUNEDAY', 'R.dateRuneday'], ['STAT_BASE', 'R.statBase'], ['STAT', 'R.stat'],
    ['MAP_MEMBERS', 'R.mapMembers'], ['PLAYERMEMBER', 'R.playerMember'], ['MAP_WORLD', 'R.mapWorld'],
    ['QUEST_FINISHED', 'R.questFinished'], ['QUEST_STARTED', 'R.questStarted'], ['CLIENTCLOCK', 'R.clientClock'],
    ['TEXT_SWITCH', 'R.textSwitch'], ['DATE_RUNEDAY_TODATE', 'R.dateRunedayToDate'], ['INV_TOTALPARAM', 'R.invTotalParam'],
    ['STAT_VISIBLE_XP_ACTUAL', 'R.statXp'], ['strcmp', 'R.strcmp'], ['AND', 'R.and'], ['RANDOM', 'R.random'],
    ['WORLDLIST_SPECIFIC', 'R.worldSpecific'], ['ACHIEVEMENT_REQSTATE', 'R.achievementReqState'],
    ['ACHIEVEMENT_GETNAME', 'R.achievementName'], ['STAFFMODLEVEL', 'R.ifZero'], ['STAT_BASE_ACTUAL', 'R.statBase'],
    ['VARREF_GET', 'R.varRef'],              // value of a var named by a var_reference param (domain byte, id)
    ['UNKNOWN_COMMAND_729', 'R.varRef'],     // the same op in exports made before the client named it
    ['OC_UNCERT', 'R.itemUncert'], ['INV_GETNUM', 'R.invNum'], ['INV_FREESPACE', 'R.invFree'],
    ['ENUM_GETOUTPUTCOUNT', 'R.enumCount'], ['enum_getreversecount', 'R.enumCount'], ['CC_CREATE', 'R.ifNoop'],
    ['CC_GETHEIGHT', 'R.ifZero'], ['CC_GETY', 'R.ifZero'], ['DATE_MINUTES_FROMRUNEDAY', 'R.dateMinutesFromRuneday'],
    ['INV_GETOBJ', 'R.invObj'], ['INV_TOTAL', 'R.invTotal'], ['INV_SIZE', 'R.invSize'], ['INV_GETVAR', 'R.invVar'],
    ['INVOTHER_GETVAR', 'R.invOtherVar'], ['struct_getparam', 'R.structParam'], ['item_getparam', 'R.itemParam'],
    ['OC_NAME', 'R.itemName'], ['OC_DESC', 'R.itemDesc'], ['OC_CATEGORY', 'R.itemCategory'], ['OC_MEMBERS', 'R.itemMembers'],
    ['OC_WEARPOS', 'R.itemWearpos'], ['OC_WEARPOS2', 'R.itemWearpos2'], ['OC_HASVAROBJ', 'R.itemHasVarobj'],
    ['enum_getvalue', 'R.enumValue'], ['enum_getstring', 'R.enumString'], ['enum_hasoutput', 'R.enumHas'],
    ['enum_getreverseindex', 'R.enumReverse'], ['DB_FIND', 'R.dbFind'], ['dbrow_findnext', 'R.dbNext'],
    ['dbrow_getfield', 'R.dbField'], ['DB_GETFIELDCOUNT', 'R.dbFieldCount'],
    // interface ops: the text is collected, nothing is drawn
    ['CC_DELETEALL', 'R.ifClear'], ['CC_FIND', 'R.ifNone'], ['CC_DELETE', 'R.ifNoop'], ['IF_GETPARENTLAYER', 'R.ifNeg'],
    ['IF_GETNEXTSUBID', 'R.ifZero'], ['IF_GETTOP', 'R.ifNeg'],
  ]);
  // Scripts the runtime answers itself instead of translating: 11077 is the buff's stack count, which
  // the panel already holds from the buff bar; 7238 appends one line to an interface and is the
  // collector that turns drawn text into strings.
  const SCRIPT_OVERRIDES = new Map([[11077, 'R.stackCount'], [7238, 'R.appendLine']]);

  // Interface ops set or read component geometry, graphics and objects. The text is collected and
  // nothing is drawn, so every such op is a no-op that answers 0, whatever its name.
  function builtinJs(name) {
    if (BUILTINS.has(name)) return BUILTINS.get(name);
    if (name.startsWith('CC_') || name.startsWith('IF_')) return 'R.ifNoop';
    return null;
  }

  class Unsupported extends Error {}
  class ParseError extends Error {}

  // ---- id sets ------------------------------------------------------------------------------------
  // Script id sets iterate in hash-table slot order: an open-addressing table of 8 slots and up, slot
  // id & mask, ten linear probes then a perturbed jump, grown to used*4 once 3/5 full. The coverage
  // notes list scripts in this order, and the order the helpers are reached in decides which callees a
  // left-out helper names, so the table comes out the same however often it is built.
  const EMPTY = -1, GONE = -2;
  class IdSet {
    constructor() { this.slots = new Array(8).fill(EMPTY); this.mask = 7; this.filled = 0; this.used = 0; this.members = new Set(); }
    static from(ids) { const s = new IdSet(); for (const id of ids) s.add(id); return s; }
    // a set of a table's keys is sized for all of them before the first goes in
    static fromKeys(keys) {
      const s = new IdSet();
      if ((s.filled + keys.length) * 5 >= s.mask * 3) s.resize((s.used + keys.length) * 2);
      for (const id of keys) s.add(id);
      return s;
    }
    has(id) { return this.members.has(id); }
    get size() { return this.used; }
    add(id) {
      if (this.members.has(id)) return;
      this.members.add(id);
      const mask = this.mask;
      let i = id & mask, perturb = id;
      for (;;) {
        let probes = (i + 9 <= mask) ? 9 : 0, j = i;
        do {
          if (this.slots[j] === EMPTY) {
            this.slots[j] = id; this.filled++; this.used++;
            if (this.filled * 5 >= mask * 3) this.resize(this.used > 50000 ? this.used * 2 : this.used * 4);
            return;
          }
          j++;
        } while (probes--);
        perturb = Math.floor(perturb / 32);
        i = (i * 5 + 1 + perturb) & mask;
      }
    }
    delete(id) {
      if (!this.members.delete(id)) return;
      const at = this.slots.indexOf(id);
      if (at >= 0) { this.slots[at] = GONE; this.used--; }
    }
    resize(minUsed) {
      let size = 8;
      while (size <= minUsed) size *= 2;
      const old = this.slots;
      this.slots = new Array(size).fill(EMPTY); this.mask = size - 1; this.filled = this.used;
      for (const id of old) {
        if (id < 0) continue;
        let i = id & this.mask, perturb = id;
        for (;;) {
          if (this.slots[i] === EMPTY) { this.slots[i] = id; break; }
          let placed = false;
          if (i + 9 <= this.mask) for (let j = 1; j <= 9; j++) if (this.slots[i + j] === EMPTY) { this.slots[i + j] = id; placed = true; break; }
          if (placed) break;
          perturb = Math.floor(perturb / 32);
          i = (i * 5 + 1 + perturb) & this.mask;
        }
      }
    }
    list() { return this.slots.filter(id => id >= 0); }
    [Symbol.iterator]() { return this.list()[Symbol.iterator](); }
  }

  // ---- text helpers -------------------------------------------------------------------------------
  // The export names var identifiers <prefix><id>_<name> (vb12_NAME for varbitplayer_12). Read back
  // through this, the scripts carry the decompiler's own spelling whatever names an export holds.
  const PREFIX_WORD = [['vb', 'varbitplayer'], ['vp', 'varplayer'], ['vc', 'varclient'], ['vnpc', 'varnpc'], ['vbnpc', 'varbitnpc'],
                       ['vobj', 'varobject'], ['vbobj', 'varbitobject'], ['vclan', 'varclan'], ['vbclan', 'varbitclan'],
                       ['vclansetting', 'varclansettings'], ['vbclansetting', 'varbitclansettings'], ['vgroup', 'varplayergroup']];
  const PREFIX_MAP = new Map(PREFIX_WORD);
  const NAMED_RE = new RegExp('\\b(' + PREFIX_WORD.map(p => p[0]).map((p, i) => [p, i]).sort((a, b) => b[0].length - a[0].length || a[1] - b[1])
    .map(p => p[0]).join('|') + ')(\\d+)_\\w*', 'g');
  function plainVars(text) { return text.replace(NAMED_RE, (m, pre, id) => PREFIX_MAP.get(pre) + '_' + id); }

  function quoteJs(s) { return '"' + s.replace(/\\/g, '\\\\').replace(/"/g, '\\"') + '"'; }
  function listText(a) { return '[' + a.join(', ') + ']'; }
  // a string as a diagnostic quotes it: single quotes unless it holds one and no double quote
  function reprText(s) {
    const q = s.indexOf("'") >= 0 && s.indexOf('"') < 0 ? '"' : "'";
    let out = q;
    for (const ch of s) {
      const c = ch.codePointAt(0);
      if (ch === q || ch === '\\') out += '\\' + ch;
      else if (ch === '\t') out += '\\t';
      else if (ch === '\n') out += '\\n';
      else if (ch === '\r') out += '\\r';
      else if (c < 0x20 || c === 0x7f) out += '\\x' + c.toString(16).padStart(2, '0');
      else if (c < 0x7f) out += ch;
      else if ((c >= 0x80 && c <= 0xa0) || c === 0xad || c === 0x1680 || (c >= 0x2000 && c <= 0x200f) || (c >= 0x2028 && c <= 0x202f) ||
               (c >= 0x205f && c <= 0x206f) || c === 0x3000 || (c >= 0xd800 && c <= 0xdfff) || (c >= 0xe000 && c <= 0xf8ff) ||
               c === 0xfeff || (c >= 0xfff9 && c <= 0xfffb))
        out += c <= 0xff ? '\\x' + c.toString(16).padStart(2, '0') : '\\u' + c.toString(16).padStart(4, '0');
      else out += ch;
    }
    return out + q;
  }

  // ---- tokenizer ----------------------------------------------------------------------------------
  const WS = '[\\t\\n\\x0b\\x0c\\r\\x1c-\\x1f \\x85\\xa0\\u1680\\u2000-\\u200a\\u2028\\u2029\\u202f\\u205f\\u3000]';
  const TOKEN_RE = new RegExp('(' + WS + '+)|(//[^\\n]*)|(/\\*[\\s\\S]*?\\*/)|(\\d+)|("(?:[^"\\\\]|\\\\[\\s\\S])*")|(`(?:[^`\\\\]|\\\\[\\s\\S])*`)' +
                              '|([A-Za-z_][A-Za-z0-9_]*)|(===|!==|==|!=|<=|>=|&&|\\|\\||\\+\\+|--|[-+*/%<>=(){}\\[\\];:,.!?])', 'y');
  const KINDS = [null, 'ws', 'lcomment', 'bcomment', 'num', 'str', 'tpl', 'id', 'op'];
  // a database field's declared type rides in a comment: "/* db 293.1 = (string) */"
  const HINT_RE = new RegExp('=' + WS + '*\\((string|int|struct|obj|dbrow|component|graphic|enum|[a-z_]+)\\)');

  function tok(kind, text) { return { kind, text }; }
  function tokText(t) { return t.kind + ':' + t.text; }
  const EOF = tok('eof', '');

  function tokenize(src) {
    const out = [];
    let pos = 0;
    while (pos < src.length) {
      TOKEN_RE.lastIndex = pos;
      const m = TOKEN_RE.exec(src);
      if (!m) throw new ParseError('cannot tokenize at ' + reprText(Array.from(src.slice(pos, pos + 60)).slice(0, 30).join('')));
      pos = TOKEN_RE.lastIndex;
      let g = 1;
      while (m[g] === undefined) g++;
      const k = KINDS[g];
      if (k === 'ws' || k === 'lcomment') continue;
      if (k === 'bcomment') {
        const h = HINT_RE.exec(m[g]);
        if (h) out.push(tok('hint', h[1]));
        continue;
      }
      out.push(tok(k, m[g]));
    }
    return out;
  }

  // A template literal holds nested expressions. Split it into literal chunks and expression sources.
  function splitTemplate(text) {
    const body = text.slice(1, -1);
    const parts = [];
    let i = 0, lit = '';
    while (i < body.length) {
      if (body.startsWith('${', i)) {
        let depth = 1, j = i + 2, quote = null;
        while (j < body.length && depth) {
          const c = body[j];
          if (quote) {
            if (c === '\\') j += 1;
            else if (c === quote) quote = null;
          } else if (c === '"' || c === '`') quote = c;
          else if (c === '{') depth += 1;
          else if (c === '}') depth -= 1;
          j += 1;
        }
        parts.push(['lit', lit]); lit = '';
        parts.push(['expr', body.slice(i + 2, j - 1)]);
        i = j;
      } else if (body[i] === '\\' && i + 1 < body.length) { lit += body.slice(i, i + 2); i += 2; }
      else { lit += body[i]; i += 1; }
    }
    parts.push(['lit', lit]);
    return parts;
  }

  // ---- parser -------------------------------------------------------------------------------------
  // Nodes are arrays led by their kind: ['num', value, text], ['str', text], ['tpl', parts], ['arr', items],
  // ['id', name], ['neg', e], ['not', e], ['preinc'|'postinc', name, step], ['arrop', op, index, args],
  // ['call', name, args, hint], ['bin', op, a, b]; statements likewise ('var', 'if', 'switch', ...).
  // A switch arm is ['arm', labels, body]: its labels are constants and never walked.
  const BIN = [['||'], ['&&'], ['==', '!=', '===', '!=='], ['<', '>', '<=', '>='], ['+', '-'], ['*', '/', '%']];

  function numNode(text) {
    const t = text.replace(/^0+(?=\d)/, '');
    return ['num', Number(t), t];
  }

  class Parser {
    constructor(toks) { this.t = toks; this.i = 0; }
    peek(k) { const at = this.i + (k || 0); return at < this.t.length ? this.t[at] : EOF; }
    next() { const t = this.peek(); this.i++; return t; }
    accept(text) { if (this.peek().text === text) { this.i++; return true; } return false; }
    expect(text) {
      const t = this.next();
      if (t.text !== text) throw new ParseError('expected ' + reprText(text) + ', got ' + tokText(t));
      return t;
    }
    more(what) { if (this.peek().kind === 'eof') throw new ParseError('unexpected end in ' + what); }
    // ": type" annotations: a plain name, or a bracketed tuple for multi-value returns.
    skipType() {
      if (!this.accept(':')) return null;
      if (this.accept('[')) {
        let depth = 1; const items = [];
        while (depth && this.peek().kind !== 'eof') {
          const t = this.next().text;
          if (t === '[') depth += 1;
          else if (t === ']') depth -= 1;
          else if (t !== ',') items.push(t);
        }
        return items;
      }
      return this.next().text;
    }
    fn() {
      this.expect('function');
      const name = this.next().text;
      this.expect('(');
      const params = [];
      while (!this.accept(')')) { this.more('parameters'); params.push(this.next().text); this.skipType(); this.accept(','); }
      const ret = this.skipType();
      const body = this.block();
      return { name, params, ret, body };
    }
    callArgs() {
      const args = [];
      let hint = null;
      const hints = () => { while (this.peek().kind === 'hint') hint = this.next().text; };
      for (;;) {
        hints();
        if (this.accept(')')) break;
        args.push(this.expression(0));
        hints();
        this.accept(',');
      }
      return [args, hint];
    }
    block() {
      this.expect('{');
      const stmts = [];
      while (!this.accept('}')) {
        const s = this.statement();
        if (s !== null) stmts.push(s);
      }
      return stmts;
    }
    namesList() {
      this.expect('[');
      const names = [];
      while (!this.accept(']')) { this.more('a name list'); names.push(this.next().text); this.accept(','); }
      return names;
    }
    statement() {
      const t = this.peek();
      if (t.text === ';') { this.next(); return null; }
      if (t.text === 'var') {
        this.next();
        if (this.peek().text === '[') {
          const names = this.namesList(); this.expect('='); const val = this.expression(0); this.expect(';');
          return ['mvar', names, val];
        }
        const name = this.next().text; this.skipType();
        const init = this.accept('=') ? this.expression(0) : null;
        this.expect(';');
        return ['var', name, init];
      }
      if (t.text === '[') {
        const names = this.namesList(); this.expect('='); const val = this.expression(0); this.expect(';');
        return ['massign', names, val];
      }
      if (t.text === 'if') {
        this.next(); this.expect('('); const cond = this.expression(0); this.expect(')');
        const then = this.block();
        let els = null;
        if (this.accept('else')) els = this.peek().text === 'if' ? [this.statement()] : this.block();
        this.accept(';');
        return ['if', cond, then, els];
      }
      if (t.text === 'while') {
        this.next(); this.expect('('); const cond = this.expression(0); this.expect(')');
        const body = this.block(); this.accept(';');
        return ['while', cond, body];
      }
      if (t.text === 'switch') {
        this.next(); this.expect('('); const subj = this.expression(0); this.expect(')'); this.expect('{');
        const arms = [];
        while (!this.accept('}')) {
          const labels = [];
          for (;;) {
            if (this.accept('default')) { this.expect(':'); labels.push(null); }
            else if (this.accept('case')) { labels.push(this.expression(0)); this.expect(':'); }
            else break;
          }
          if (!labels.length) throw new ParseError('switch arm without label at ' + tokText(this.peek()));
          arms.push(['arm', labels, this.block()]);
        }
        this.accept(';');
        return ['switch', subj, arms];
      }
      if (t.text === 'return') {
        this.next();
        const val = this.peek().text === ';' ? null : this.expression(0);
        this.expect(';');
        return ['return', val];
      }
      if (t.text === 'break') { this.next(); this.expect(';'); return ['break']; }
      if (t.kind === 'id' && this.peek(1).text === '=') {
        const name = this.next().text; this.next(); const val = this.expression(0); this.expect(';');
        return ['assign', name, val];
      }
      const e = this.expression(0); this.expect(';');
      return ['expr', e];
    }
    // precedence climbing
    expression(level) {
      if (level === BIN.length) return this.unary();
      let left = this.expression(level + 1);
      while (BIN[level].indexOf(this.peek().text) >= 0) {
        const op = this.next().text;
        const right = this.expression(level + 1);
        left = ['bin', op, left, right];
      }
      return left;
    }
    unary() {
      if (this.accept('-')) return ['neg', this.unary()];
      if (this.accept('!')) return ['not', this.unary()];
      if (this.peek().text === '++' || this.peek().text === '--') {
        const step = this.next().text === '++' ? 1 : -1;
        return ['preinc', this.next().text, step];
      }
      const e = this.primary();
      while (this.peek().text === 'as') { this.next(); this.next(); }   // casts carry no meaning here
      return e;
    }
    primary() {
      const t = this.next();
      if (t.kind === 'num') return numNode(t.text);
      if (t.kind === 'str') return ['str', t.text];
      if (t.kind === 'tpl') {
        const parts = [];
        for (const [kind, val] of splitTemplate(t.text)) {
          if (kind === 'lit') parts.push(['lit', val]);
          else parts.push(['expr', new Parser(tokenize(val)).expression(0)]);
        }
        return ['tpl', parts];
      }
      if (t.text === '(') { const e = this.expression(0); this.expect(')'); return e; }
      if (t.text === '[') {
        const items = [];
        while (!this.accept(']')) { items.push(this.expression(0)); this.accept(','); }
        return ['arr', items];
      }
      if (t.kind === 'id') {
        if (t.text === 'true' || t.text === 'false') return ['num', t.text === 'true' ? 1 : 0, t.text === 'true' ? '1' : '0'];
        if (this.peek().text === '[') {   // script arrays: define_array[n](size), pop_array[n](i, v), push_array[n](i)
          this.next(); const index = this.expression(0); this.expect(']'); this.expect('(');
          const [args] = this.callArgs();
          return ['arrop', t.text, index, args];
        }
        if (this.accept('(')) {
          const [args, hint] = this.callArgs();
          if (t.text === 'define_array' || t.text === 'pop_array' || t.text === 'push_array')   // array 0 when no index is given
            return ['arrop', t.text, ['num', 0, '0'], args];
          return ['call', t.text, args, hint];
        }
        if (this.peek().text === '++' || this.peek().text === '--')
          return ['postinc', t.text, this.next().text === '++' ? 1 : -1];
        return ['id', t.text];
      }
      throw new ParseError('unexpected ' + tokText(t));
    }
  }

  // ---- analysis -----------------------------------------------------------------------------------
  const VAR_RE = /^(varbitplayer|varplayer|varclient)_(\d+)$|^(vb)(\d+)_/;
  const VAR_KIND = { varbitplayer: 'vb', varplayer: 'vp', varclient: 'vc' };
  function varRef(name) {
    const m = VAR_RE.exec(name);
    if (!m) return null;
    if (m[1]) return [VAR_KIND[m[1]], parseInt(m[2], 10)];
    return ['vb', parseInt(m[4], 10)];
  }
  const SCRIPT_RE = /^script(\d+)$/;

  // Visits every node: the node first, then what it holds in order (an arm's body, not its labels).
  function walk(node, fn) {
    if (Array.isArray(node)) {
      if (typeof node[0] === 'string') {
        fn(node);
        for (let i = node[0] === 'arm' ? 2 : 1; i < node.length; i++) walk(node[i], fn);
      } else for (const x of node) walk(x, fn);
    } else if (node && typeof node === 'object' && node.body) walk(node.body, fn);
  }

  function uses(node) {
    const calls = new IdSet(), vars = new Set(), builtins = new Set(), unknown = new Set();
    walk(node, n => {
      if (n[0] === 'call') {
        const name = n[1];
        const m = SCRIPT_RE.exec(name);
        if (m) calls.add(parseInt(m[1], 10));
        else if (builtinJs(name)) builtins.add(name);
        else unknown.add(name);
      } else if (n[0] === 'id') {
        const v = varRef(n[1]);
        if (v) vars.add(v[0] + ':' + v[1]);
      }
    });
    return { calls, vars, builtins, unknown };
  }

  function sortedStrings(a) { return Array.from(a).sort((x, y) => (x < y ? -1 : x > y ? 1 : 0)); }
  function sortedNumbers(a) { return Array.from(a).sort((x, y) => x - y); }

  // ---- one run -------------------------------------------------------------------------------------
  // The scripts pass ints and strings on separate stacks. The decompiler declares every function with
  // its int parameters first and its string parameters last, but writes call sites in source order, so
  // an argument's type decides which parameter it binds to. Param ids whose values are strings come
  // from the struct dump next to the scripts; a param never seen there is of unknown type and is bound
  // by count.
  function Run(paramTypes) {
    this.paramStr = new Set(); this.paramInt = new Set();
    if (paramTypes && Array.isArray(paramTypes.str) && Array.isArray(paramTypes.int)) {
      for (const p of paramTypes.str) this.paramStr.add(p | 0);
      for (const p of paramTypes.int) this.paramInt.add(p | 0);
    } else for (const p of DEFAULT_STRING_PARAMS) this.paramStr.add(p);
    this.signatures = new Map();   // script id -> { params, ret }
    this.bindNotes = new Set();
    // Client vars come in int and string kinds and the decompiler names both "varclient_N". A string
    // one shows itself by use: compared or measured as a string, put in a template, or bound to a
    // string parameter. Collected over every parsed script before emission.
    this.varcStr = new Set();
  }

  const STRING_CONTEXT_OPS = new Set(['strcmp', 'STRING_LENGTH', 'strconcat']);
  Run.prototype.collectStringVarcs = function (asts) {
    const vcId = n => (Array.isArray(n) && n[0] === 'id' && n[1].startsWith('varclient_')) ? parseInt(n[1].slice(10), 10) : null;
    for (const ast of asts) walk(ast.body, n => {
      if (n[0] === 'call' && STRING_CONTEXT_OPS.has(n[1])) {
        for (const a of n[2]) { const v = vcId(a); if (v !== null && !isNaN(v)) this.varcStr.add(v); }
      } else if (n[0] === 'tpl') {
        for (const [kind, val] of n[1]) if (kind === 'expr') { const v = vcId(val); if (v !== null && !isNaN(v)) this.varcStr.add(v); }
      }
    });
  };

  // "S" for a string-valued expression, "I" for an int, null when it cannot be told from the text alone.
  Run.prototype.typ = function (e) {
    const k = e[0];
    if (k === 'str' || k === 'tpl') return 'S';
    if (k === 'num') return 'I';
    if (k === 'id') {
      if (e[1].startsWith('string')) return 'S';
      if (e[1].startsWith('varclient_')) return this.varcStr.has(parseInt(e[1].slice(10), 10)) ? 'S' : null;
      return 'I';
    }
    if (k === 'neg' || k === 'not' || k === 'preinc' || k === 'postinc' || k === 'bin' || k === 'arrop') return 'I';
    if (k === 'arr') return null;
    if (k === 'call') {
      const name = e[1], args = e[2], hint = e[3];
      const m = SCRIPT_RE.exec(name);
      if (m) {
        const sig = this.signatures.get(parseInt(m[1], 10));
        const ret = sig ? sig.ret : null;
        return ret === 'string' ? 'S' : ret === 'number' ? 'I' : null;
      }
      if (name === 'struct_getparam' || name === 'item_getparam') {
        if (args.length > 1 && args[1][0] === 'num')
          return this.paramStr.has(args[1][1]) ? 'S' : this.paramInt.has(args[1][1]) ? 'I' : null;
        return null;
      }
      if (name === 'enum_getvalue' && args.length > 1 && args[1][0] === 'num') return args[1][1] === 36 ? 'S' : 'I';
      if (name === 'dbrow_getfield') return hint === 'string' ? 'S' : hint ? 'I' : null;
      return STRING_OPS.has(name) ? 'S' : 'I';
    }
    return null;
  };

  // Orders a call's arguments into the callee's declared parameter order: ints in source order onto
  // the int params, strings onto the string params. An argument whose type the text cannot tell is
  // given the type that has parameters still unfilled.
  Run.prototype.bindArgs = function (callee, params, args) {
    const types = args.map(a => this.typ(a));
    const needI = params.filter(p => p.startsWith('int')).length, needS = params.length - needI;
    let ni = types.filter(t => t === 'I').length, ns = types.filter(t => t === 'S').length;
    for (let i = 0; i < types.length; i++) {
      if (types[i] !== null) continue;
      if (ni < needI && ns >= needS) { types[i] = 'I'; ni++; }
      else if (ns < needS && ni >= needI) { types[i] = 'S'; ns++; }
      else { types[i] = 'I'; ni++; }
      const a = args[i];
      if (types[i] === 'S' && a[0] === 'id' && a[1].startsWith('varclient_')) this.varcStr.add(parseInt(a[1].slice(10), 10));
    }
    const qi = args.filter((a, i) => types[i] === 'I'), qs = args.filter((a, i) => types[i] === 'S');
    const out = [];
    for (const p of params) {
      const q = p.startsWith('int') ? qi : qs;
      out.push(q.length ? q.shift() : (p.startsWith('int') ? ['num', 0, '0'] : ['str', '""']));
    }
    if (qi.length || qs.length || args.length !== params.length)
      this.bindNotes.add('script ' + callee + ': argument types ' + types.join('') + ' for parameters ' +
                         params.map(p => (p.startsWith('int') ? 'I' : 'S')).join(''));
    return out;
  };

  // ---- emitter --------------------------------------------------------------------------------------
  const ARRAY_OPS = { define_array: 'R.arrDef', pop_array: 'R.arrSet', push_array: 'R.arrGet' };
  Run.prototype.expr = function (e) {
    const k = e[0];
    if (k === 'num') return e[2];
    if (k === 'str') return e[1];
    if (k === 'tpl') {
      let out = '`';
      for (const [kind, val] of e[1]) out += kind === 'lit' ? val : '${R.s(' + this.expr(val) + ')}';
      return out + '`';
    }
    if (k === 'arr') return '[' + e[1].map(x => this.expr(x)).join(', ') + ']';
    if (k === 'id') {
      const v = varRef(e[1]);
      if (v) {
        if (v[0] === 'vc' && this.varcStr.has(v[1])) return 'R.vcs(' + v[1] + ')';
        return 'R.' + v[0] + '(' + v[1] + ')';
      }
      return e[1];
    }
    if (k === 'neg') return '(-' + this.expr(e[1]) + ' | 0)';
    if (k === 'not') return '(!' + this.expr(e[1]) + ')';
    if (k === 'preinc') return '(' + e[1] + ' = (' + e[1] + ' + (' + e[2] + ')) | 0)';
    if (k === 'postinc') return '((' + e[1] + ' = (' + e[1] + ' + (' + e[2] + ')) | 0) - (' + e[2] + '))';
    if (k === 'arrop') {
      const fn = ARRAY_OPS[e[1]];
      if (!fn) throw new Unsupported('array op ' + e[1]);
      let out = fn + '(' + this.expr(e[2]);
      for (const a of e[3]) out += ', ' + this.expr(a);
      return out + ')';
    }
    if (k === 'call') {
      const m = SCRIPT_RE.exec(e[1]);
      if (m) {
        const sid = parseInt(m[1], 10);
        const sig = this.signatures.get(sid);
        const ordered = sig ? this.bindArgs(sid, sig.params, e[2]) : e[2];
        const args = ordered.map(a => this.expr(a)).join(', ');
        if (SCRIPT_OVERRIDES.has(sid)) return SCRIPT_OVERRIDES.get(sid) + '(' + args + ')';
        return 'R.call(' + sid + ', [' + args + '])';
      }
      const args = e[2].map(a => this.expr(a)).join(', ');
      const fn = builtinJs(e[1]);
      if (!fn) return 'R.missing(' + quoteJs(e[1]) + ')';
      return fn + '(' + args + ')';
    }
    if (k === 'bin') {
      const op = e[1], a = this.expr(e[2]), b = this.expr(e[3]);
      if (op === '+') return '((' + a + ') + (' + b + ') | 0)';
      if (op === '-') return '((' + a + ') - (' + b + ') | 0)';
      if (op === '*') return 'Math.imul(' + a + ', ' + b + ')';
      if (op === '/') return 'R.idiv(' + a + ', ' + b + ')';
      if (op === '%') return 'R.mod(' + a + ', ' + b + ')';
      if (op === '==' || op === '===') return 'R.eq(' + a + ', ' + b + ')';
      if (op === '!=' || op === '!==') return '(!R.eq(' + a + ', ' + b + '))';
      return '(' + a + ' ' + op + ' ' + b + ')';
    }
    throw new Unsupported('expression ' + k);
  };

  Run.prototype.stmts = function (stmts, ind, out) {
    const pad = '  '.repeat(ind);
    for (const s of stmts) {
      const k = s[0];
      if (k === 'var') out.push(pad + 'var ' + s[1] + (s[2] !== null ? ' = ' + this.expr(s[2]) + ';' : ';'));
      else if (k === 'mvar') out.push(pad + 'var ' + s[1].join(', ') + '; [' + s[1].join(', ') + '] = ' + this.expr(s[2]) + ';');
      else if (k === 'massign') out.push(pad + '[' + s[1].join(', ') + '] = ' + this.expr(s[2]) + ';');
      else if (k === 'assign') out.push(pad + s[1] + ' = ' + this.expr(s[2]) + ';');
      else if (k === 'if') {
        out.push(pad + 'if (' + this.expr(s[1]) + ') {');
        this.stmts(s[2], ind + 1, out);
        if (s[3] !== null) { out.push(pad + '} else {'); this.stmts(s[3], ind + 1, out); }
        out.push(pad + '}');
      } else if (k === 'while') {
        out.push(pad + 'while (R.loop() && (' + this.expr(s[1]) + ')) {');
        this.stmts(s[2], ind + 1, out);
        out.push(pad + '}');
      } else if (k === 'switch') {
        out.push(pad + 'switch (R.key(' + this.expr(s[1]) + ')) {');
        for (const arm of s[2]) {
          for (const lab of arm[1]) out.push(pad + '  ' + (lab === null ? 'default:' : 'case ' + this.expr(lab) + ':'));
          out.push(pad + '  {');
          this.stmts(arm[2], ind + 2, out);
          out.push(pad + '  }');
        }
        out.push(pad + '}');
      } else if (k === 'return') out.push(pad + 'return' + (s[1] !== null ? ' ' + this.expr(s[1]) + ';' : ';'));
      else if (k === 'break') out.push(pad + 'break;');
      else if (k === 'expr') out.push(pad + this.expr(s[1]) + ';');
      else throw new Unsupported('statement ' + k);
    }
    return out;
  };

  // ---- driver -------------------------------------------------------------------------------------
  const now = () => (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
  const pause = () => new Promise(r => setTimeout(r, 0));

  async function generate(opts) {
    opts = opts || {};
    const load = opts.load;
    if (typeof load !== 'function') throw new Error('no script loader');
    const sliceMs = opts.sliceMs > 0 ? opts.sliceMs : 8;
    let sliceAt = now();
    const breathe = async () => { if (now() - sliceAt >= sliceMs) { await pause(); sliceAt = now(); } };
    const run = new Run(opts.paramTypes);

    async function parseScript(sid, isRoot) {
      const text = await load(sid);
      if (text == null) throw new Unsupported('script missing from the dump');
      const src = plainVars(String(text).replace(/\r\n?/g, '\n'));
      const lines = (src.match(/\n/g) || []).length;
      if (!isRoot && lines > MAX_LINES) throw new Unsupported(lines + ' lines, over the ' + MAX_LINES + ' line cap');
      return new Parser(tokenize(src)).fn();
    }
    const failure = e => (e instanceof Unsupported || e instanceof ParseError) ? e.message
      : (e instanceof RangeError ? 'nested too deeply to parse' : null);

    const rootIds = IdSet.from(ROOTS.map(r => r[1]));
    const parsed = new Map(), failed = new Map();      // sid -> ast | reason
    const sources = new Set();                           // every script read, for the hashes the table is built from
    // The overridden scripts are read for their signatures only, so calls to them bind the same way.
    for (const sid of SCRIPT_OVERRIDES.keys()) {
      sources.add(sid);
      let ast;
      try { ast = await parseScript(sid, true); }
      catch (e) { const why = failure(e); if (why === null) throw e; throw new Error('override script ' + sid + ' did not parse: ' + why); }
      run.signatures.set(sid, { params: ast.params, ret: ast.ret });
    }
    const usesOf = new Map();
    const usesFor = sid => { let u = usesOf.get(sid); if (!u) { u = uses(parsed.get(sid).body); usesOf.set(sid, u); } return u; };
    const queue = rootIds.list();
    while (queue.length) {
      const sid = queue.pop();
      if (parsed.has(sid) || failed.has(sid) || SCRIPT_OVERRIDES.has(sid)) continue;
      sources.add(sid);
      try {
        const ast = await parseScript(sid, rootIds.has(sid));
        run.signatures.set(sid, { params: ast.params, ret: ast.ret });
        const u = uses(ast.body);
        // A helper built on an op the runtime lacks is left out whole. A root keeps such arms and they
        // are reported below: the emitter spells the op as a runtime miss.
        if (u.unknown.size && !rootIds.has(sid)) throw new Unsupported('engine ops not in the runtime: ' + sortedStrings(u.unknown).join(', '));
        parsed.set(sid, ast); usesOf.set(sid, u);
        for (const c of u.calls) if (!parsed.has(c) && !failed.has(c)) queue.push(c);
      } catch (e) {
        const why = failure(e);
        if (why === null) throw e;
        failed.set(sid, why);
      }
      await breathe();
    }

    // A helper is usable only if everything it reaches is. Iterate to a fixed point; roots stay.
    const usable = IdSet.fromKeys(Array.from(parsed.keys()));
    for (let changed = true; changed;) {
      changed = false;
      for (const sid of usable.list()) {
        if (rootIds.has(sid)) continue;
        const bad = usesFor(sid).calls.list().filter(c => !usable.has(c) && !SCRIPT_OVERRIDES.has(c));
        if (bad.length) {
          usable.delete(sid); changed = true;
          failed.set(sid, 'needs script ' + bad.join(', '));
        }
      }
    }
    for (const [name, sid] of ROOTS) if (!parsed.has(sid)) throw new Error('root ' + name + ' (script ' + sid + ') did not parse: ' + (failed.has(sid) ? failed.get(sid) : 'None'));
    run.collectStringVarcs(parsed.values());

    function reachableFailures(sid, seen) {
      const out = new Map();
      const u = usesFor(sid);
      for (const op of sortedStrings(u.unknown)) out.set('op ' + op, 'engine op not in the runtime');
      for (const c of u.calls) {
        if (SCRIPT_OVERRIDES.has(c) || seen.has(c)) continue;
        seen.add(c);
        if (usable.has(c)) for (const [k, v] of reachableFailures(c, seen)) out.set(k, v);
        else out.set('script ' + c, failed.has(c) ? failed.get(c) : 'left out');
      }
      return out;
    }

    const coverage = new Map(), report = [];
    for (const [name, sid, perCase] of ROOTS) {
      if (perCase) {
        const sw = parsed.get(sid).body.find(s => s[0] === 'switch');
        if (!sw) throw new Error('root ' + name + ' (script ' + sid + ') has no switch');
        const supported = new Map(), unsupported = new Map();
        for (const arm of sw[2]) {
          const u = uses(arm[2]);
          const why = u.calls.list().filter(c => !usable.has(c) && !SCRIPT_OVERRIDES.has(c)).map(c => 'script ' + c + ': ' + failed.get(c));
          for (const op of sortedStrings(u.unknown)) why.push('engine op ' + op + ' not in the runtime');
          for (const lab of arm[1]) {   // keyed by the label as written, so a long constant keeps its digits
            if (lab === null || lab[0] !== 'num') continue;
            if (why.length) unsupported.set(lab[2], why.join('; '));
            else supported.set(lab[2], true);
          }
        }
        const total = supported.size + unsupported.size;
        coverage.set(name, { kind: 'cases', ok: supported.size, total, unsupported });
        report.push(name + ': ' + supported.size + ' of ' + total + ' arms have text');
        for (const k of Array.from(unsupported.keys()).sort((a, b) => Number(a) - Number(b))) report.push('  ' + name + ' ' + k + ': ' + unsupported.get(k));
      } else {
        const gaps = reachableFailures(sid, new Set());
        coverage.set(name, { kind: 'gaps', unsupported: gaps });
        report.push(name + ': translated; ' + gaps.size + ' reachable gap(s)' + (gaps.size ? ':' : ''));
        for (const k of sortedStrings(gaps.keys())) report.push('  ' + name + ' ' + k + ': ' + gaps.get(k));
      }
    }

    const lines = [];
    lines.push("// Generated from the client scripts that build the game's own descriptive text (" + ROOTS.map(r => r[0] + ': script ' + r[1]).join(', ') + ')');
    lines.push("// and the helpers they reach.");
    lines.push("// Do not edit by hand; regenerate after a game update. Each translated script becomes S[id](args);");
    lines.push("// the runtime (core/rtx-gametext-rt.js) supplies vars, inventories, cache lookups and formatting, and");
    lines.push("// throws its Pending when it needs data it does not hold yet.");
    for (const r of report) if (!r.startsWith('  ')) lines.push('// Coverage, ' + r);
    lines.push('(function () {');
    lines.push('  let R = null;   // the runtime, handed in through GAME_TEXT.bind');
    lines.push('  const S = {};');
    lines.push('  const V = {};   // script id -> { vb: [...], vp: [...], vc: [...], calls: [...] }');
    const translated = sortedNumbers(usable.list());
    for (const sid of translated) {
      const ast = parsed.get(sid);
      const u = usesFor(sid);
      const vars = { vb: [], vp: [], vc: [] };
      for (const v of u.vars) { const at = v.indexOf(':'); vars[v.slice(0, at)].push(parseInt(v.slice(at + 1), 10)); }
      const calls = sortedNumbers(u.calls.list().filter(c => !SCRIPT_OVERRIDES.has(c)));
      lines.push('  V[' + sid + '] = { vb: ' + listText(sortedNumbers(vars.vb)) + ', vp: ' + listText(sortedNumbers(vars.vp)) +
                 ', vc: ' + listText(sortedNumbers(vars.vc)) + ', calls: ' + listText(calls) + ' };');
      lines.push('  S[' + sid + '] = function (' + ast.params.join(', ') + ') {');
      run.stmts(ast.body, 2, lines);
      lines.push('  };');
      await breathe();
    }
    // Every param id the translated scripts read by literal, so the runtime can fetch their definitions
    // (defaults) in one pass instead of discovering them one miss at a time.
    const paramIds = new Set();
    for (const sid of translated) walk(parsed.get(sid).body, n => {
      if (n[0] === 'call' && (n[1] === 'struct_getparam' || n[1] === 'item_getparam') && n[2].length > 1 && n[2][1][0] === 'num') paramIds.add(n[2][1][1]);
    });
    const rootsJs = '{ ' + ROOTS.map(r => r[0] + ': ' + r[1]).join(', ') + ' }';
    const unsupJs = '{ ' + Array.from(coverage.entries()).map(([n, c]) => n + ': {' +
      Array.from(c.unsupported.entries()).sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0))
        .map(([k, v]) => quoteJs(k) + ': ' + quoteJs(typeof v === 'string' ? v : '')).join(', ') + '}').join(', ') + ' }';
    lines.push('  const PARAMS = ' + listText(sortedNumbers(paramIds)) + ';');
    lines.push('  window.GAME_TEXT = { scripts: S, vars: V, roots: ' + rootsJs + ', params: PARAMS, unsupported: ' + unsupJs + ', bind: function (rt) { R = rt; } };');
    lines.push('})();');

    // What each arm or path without text comes down to: the engine ops the runtime lacks and the
    // scripts that did not parse, followed through the helpers that need them.
    const causesOf = (sid, seen) => {
      if (seen.has(sid)) return [];
      seen.add(sid);
      const why = failed.get(sid);
      if (why === undefined) return ['script ' + sid + ' left out'];
      if (why.startsWith('engine ops not in the runtime: ')) return why.slice(31).split(', ').map(op => 'engine op ' + op);
      if (why.startsWith('needs script ')) {
        const out = [];
        for (const n of why.slice(13).split(', ')) for (const c of causesOf(parseInt(n, 10), seen)) if (out.indexOf(c) < 0) out.push(c);
        return out;
      }
      return ['script ' + sid + ': ' + why];
    };
    const unsupported = {}, gaps = {};
    for (const [name, sid, perCase] of ROOTS) {
      const c = coverage.get(name);
      unsupported[name] = {}; gaps[name] = {};
      for (const [k, v] of c.unsupported) unsupported[name][k] = v;
      if (perCase) {
        const sw = parsed.get(sid).body.find(s => s[0] === 'switch');
        for (const arm of sw[2]) {
          const keys = arm[1].filter(lab => lab !== null && lab[0] === 'num' && c.unsupported.has(lab[2])).map(lab => lab[2]);
          if (!keys.length) continue;
          const u = uses(arm[2]), why = [];
          for (const callee of u.calls.list()) if (!usable.has(callee) && !SCRIPT_OVERRIDES.has(callee))
            for (const x of causesOf(callee, new Set())) if (why.indexOf(x) < 0) why.push(x);
          for (const op of sortedStrings(u.unknown)) if (why.indexOf('engine op ' + op) < 0) why.push('engine op ' + op);
          for (const k of keys) gaps[name][k] = why;
        }
      } else {
        for (const k of c.unsupported.keys()) gaps[name][k] = k.startsWith('op ') ? ['engine op ' + k.slice(3)] : causesOf(parseInt(k.slice(7), 10), new Set());
      }
    }
    return {
      text: lines.join('\n') + '\n',
      sources: sortedNumbers(sources),
      translated,
      failed: sortedNumbers(failed.keys()).map(sid => [sid, failed.get(sid)]),
      report,
      unsupported,
      gaps,
      notes: sortedStrings(run.bindNotes),
    };
  }

  return { generate, ROOTS, SCRIPT_OVERRIDES, MAX_LINES, tokenize, plainVars, IdSet };
})();
if (typeof module !== 'undefined' && module.exports) module.exports = gameTextGen;
