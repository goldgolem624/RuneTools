#include "NpcMap.h"
#include "NpcClasses.h"
#include "BridgeUtil.h"
#include "Companion.h"
#include "Http.h"
#include "Link.h"
#include "Overlay.h"
#include "Update.h"
#include "../cache/CacheReader.h"
#include "../cache/Names.h"
#include "../cache/NpcType.h"
#include "../reader/Reader.h"
#include "../shared/Log.h"

#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace rtx::launcher::npcmap {
namespace {

using Json = JsonValue;

constexpr wchar_t kMePath[]        = L"/api/client/npcmap/me";
constexpr wchar_t kSightingsPath[] = L"/api/client/npcmap/sightings";
constexpr wchar_t kRegionsPath[]   = L"/api/client/npcmap/regions";
constexpr wchar_t kRegionPath[]    = L"/api/client/npcmap/region/";
constexpr wchar_t kExportPath[]    = L"/api/client/npcmap/export";

constexpr int         kSampleMs         = 1000;
constexpr long long   kKeepAliveMs      = 6000;         // a sample this often for an NPC that has not moved
constexpr long long   kMaxPieceMs       = 6 * 3600'000LL - 1000;   // the site takes stretches of up to 6 hours
constexpr long long   kOldestMs         = 6 * 24 * 3600'000LL;    // and times from the last 7 days: older ones are not sent
constexpr std::size_t kNameMax          = 80;
constexpr long long   kPostSpacingMs    = 16'000;       // the site takes one call per 15 s per device
constexpr long long   kPresenceFlushMs  = 60'000;       // standing in one square with nothing else to send
constexpr std::size_t kPostSamples      = 2000;         // the most one call may carry
constexpr std::size_t kPostPresence     = 500;
constexpr std::size_t kHeldSamples      = 20000;        // per session while the site cannot be reached
constexpr std::size_t kHeldPresence     = 2000;
constexpr long long   kForgetUidMs      = 10 * 60'000;  // an NPC gone this long counts as new when it is back
constexpr long long   kAccessEveryMs    = 15 * 60'000;
constexpr int         kBoxHalf          = 12;           // map squares each side of the player's, for the panel map
constexpr int         kBoxRecentre      = 5;            // the player this far from the box centre: fetch again
constexpr long long   kRefreshMs        = 20'000;       // the squares in use and the map box are read again this often
constexpr long long   kDetailGapMs      = 2000;         // between two map square reads (at most 30 a minute)
constexpr long long   kPickMs           = 10'000;       // a square picked on the panel map is kept fresh while it is asked for
constexpr long long   kFailedRetryMs    = 30'000;       // one map square or box that failed waits this long
constexpr long long   kWatchMs          = 5000;
constexpr long long   kRecheckGapMs     = 5000;
constexpr int         kMatchSlack       = 3;            // tiles past a spawn's wander radius an NPC's home still belongs to it
constexpr int         kCombatCycles     = 250;          // a hitsplat this recent (client cycles, 50 a second) is combat
constexpr long long   kCombatQuietMs    = 5000;         // and an NPC is sampled again this long after its last combat
constexpr std::size_t kHomeMax          = 600;          // positions kept per NPC for its home (an hour of keep-alives)
constexpr int         kRgbMapped = 0x3CC85A, kRgbUnmapped = 0xE0504A, kRgbPartial = 0xF0C83C, kRgbVisited = 0x8A94A6;
constexpr int         kSpawnsShown      = 40;

long long g_postSpacingMs = kPostSpacingMs;   // shortened by the command line test only
long long g_backoffBaseMs = 15'000;
long long g_backoffMaxMs  = 5 * 60'000;
long long g_detailGapMs   = kDetailGapMs;
long long g_refreshMs     = kRefreshMs;
// The command line test runs the threads' own steps with its token, its own export folder, and takes the
// layers instead of the overlay.
std::string g_testAuth;
std::function<void(std::uint32_t, const std::vector<rtx::reader::OutlineNpcReq>&, const std::vector<overlay::GuideMark>&)> g_layerSink;
std::filesystem::path g_exportDir;

long long wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
long long tick_ms() { return (long long)GetTickCount64(); }

long long rkey(int plane, int rx, int ry) {
    return ((long long)(plane & 3) << 32) | ((long long)(rx & 0xFFFF) << 16) | (long long)(ry & 0xFFFF);
}

std::filesystem::path data_dir() {
    wchar_t up[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH) > 0) {
        auto dir = std::filesystem::path(up) / L"RuneToolsX";
        std::error_code ec; std::filesystem::create_directories(dir, ec);
        return dir;
    }
    return std::filesystem::current_path();
}

// ---- switches ------------------------------------------------------------------------------------
struct Opts { bool record = false, colours = false, squares = false; };
std::mutex g_optMu;
Opts g_opts;
bool g_optLoaded = false;

void load_opts_locked() {
    if (g_optLoaded) return;
    g_optLoaded = true;
    std::ifstream f(data_dir() / L"npcmap.txt");
    int r = 0, c = 0, s = 0;
    if (f && (f >> r >> c >> s)) { g_opts.record = r != 0; g_opts.colours = c != 0; g_opts.squares = s != 0; }
}
Opts options() {
    std::lock_guard<std::mutex> lk(g_optMu);
    load_opts_locked();
    return g_opts;
}

// ---- NPCs that are no spawn of the map ----------------------------------------------------------
// The classes of NpcClasses.h: placed by a player (followers and pets, a Clan vexillum, a grave, a conjure), a
// random roamer (implings, imps), a random event or another personal NPC, made from another NPC when a player acts
// (a harvested wisp's spring, an enriched wisp and its spring), spawned by chance while a player trains (chronicle
// fragments, Guthixian butterflies, Seren spirits, fire spirits and the like). NpcClasses.h is generated from one
// rule table: the option rules and the follower params apply to the npc config read from
// the cache, the name rules to the official names, its ids to what no config field says. A multi NPC whose every
// child is in one class is in it too.
namespace nc = rtx::launcher::npcclasses;

struct ConfigFacts { nc::Class cls = nc::Class::None; std::vector<int> children; };
std::mutex g_folMu;
std::unordered_map<int, ConfigFacts> g_fol;   // NPC config id -> what its config says
long long g_folMissTick = 0;                  // the cache could not be read; asked again after a while

int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0; }

nc::Class id_rule(int id) {
    const auto* b = std::begin(nc::kIdRules);
    const auto* e = std::end(nc::kIdRules);
    const auto* it = std::lower_bound(b, e, id, [](const nc::IdRule& r, int v) { return r.id < v; });
    return it != e && it->id == id ? it->cls : nc::Class::None;
}

bool ends_with_ci(const std::string& s, const char* end) {
    const std::size_t n = std::strlen(end);
    if (n > s.size()) return false;
    for (std::size_t i = 0; i < n; ++i)
        if (std::tolower((unsigned char)s[s.size() - n + i]) != std::tolower((unsigned char)end[i])) return false;
    return true;
}

bool has_option(const rtx::cache::NpcDef& d, const char* option) {
    for (const std::string& o : d.options) if (o == option) return true;
    for (const std::string& o : d.members_options) if (o == option) return true;
    return false;
}

// The follower params, the option rules, then the ids no config field decides.
nc::Class config_rules(int id, const rtx::cache::NpcDef& d) {
    if (d.follower_obj >= 0 || d.pet_struct >= 0) return nc::Class::PlayerPlaced;
    for (const nc::OptionRule& r : nc::kOptionRules) if (has_option(d, r.option) && ends_with_ci(d.name, r.nameEnd)) return r.cls;
    return id_rule(id);
}

void decode_facts(int id, ConfigFacts& f, bool& known) {
    known = false;
    const std::string hex = rtx::cache::NpcFileHex(id);
    if (hex.empty()) {
        known = rtx::cache::MaxId("npc") >= id;   // an open cache without that record: only its ids
        f.cls = id_rule(id);
        return;
    }
    std::vector<std::uint8_t> bytes(hex.size() / 2);
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = (std::uint8_t)((hexv(hex[2 * i]) << 4) | hexv(hex[2 * i + 1]));
    const rtx::cache::NpcDef d = rtx::cache::DecodeNpc(id, std::move(bytes));
    known = true;
    f.cls = config_rules(id, d);
    // the morph's children; the decoder puts the default last, which the classes do not count
    const std::size_t n = d.transform_to.size() > 1 ? d.transform_to.size() - 1 : d.transform_to.size();
    for (std::size_t i = 0; i < n; ++i) if (d.transform_to[i] >= 0 && d.transform_to[i] != id) f.children.push_back(d.transform_to[i]);
}

ConfigFacts facts(int id) {
    {
        std::lock_guard<std::mutex> lk(g_folMu);
        auto it = g_fol.find(id);
        if (it != g_fol.end()) return it->second;
        if (g_folMissTick && tick_ms() - g_folMissTick < 30'000) return ConfigFacts{ id_rule(id), {} };
    }
    ConfigFacts f;
    bool known = false;
    decode_facts(id, f, known);
    std::lock_guard<std::mutex> lk(g_folMu);
    if (known) g_fol[id] = f; else g_folMissTick = tick_ms();
    return f;
}

nc::Class name_rules(int id) {
    const std::string nm = rtx::names::Name("npc", id);
    if (nm.empty()) return nc::Class::None;
    for (const nc::NameRule& r : nc::kNameRules) {
        const bool hit = r.prefix ? nm.rfind(r.text, 0) == 0 : nm.find(r.text) != std::string::npos;
        if (hit && (!r.also || nm.find(r.also) != std::string::npos)) return r.cls;
    }
    return nc::Class::None;
}

nc::Class direct_class(int id, const ConfigFacts& f, bool withNames) {
    if (f.cls != nc::Class::None) return f.cls;
    return withNames ? name_rules(id) : nc::Class::None;
}

// The class of an NPC config id (None: a spawn of the map). withNames: the name rules too (the names are in).
nc::Class class_of(int id, bool withNames) {
    if (id < 0) return nc::Class::None;
    const ConfigFacts f = facts(id);
    const nc::Class c = direct_class(id, f, withNames);
    if (c != nc::Class::None || f.children.empty()) return c;
    nc::Class all = nc::Class::None;
    for (int k : f.children) {
        const nc::Class kc = direct_class(k, facts(k), withNames);
        if (kc == nc::Class::None || (all != nc::Class::None && kc != all)) return nc::Class::None;
        all = kc;
    }
    return all;
}

// What the npc config alone says (no names needed): followers and pets, what a player puts down, graves,
// implings, the ids of NpcClasses.h, and multis of them.
bool follower(int id) { return class_of(id, false) != nc::Class::None; }

int g_namesOverride = 2;   // the command line test only: -1 missing, 0 loading, 1 in; 2 = ask the names source

// 1 the names are in, 0 still loading, -1 there is no names source (then nothing extra is left out)
int names_state() {
    if (g_namesOverride != 2) return g_namesOverride;
    const rtx::names::State st = rtx::names::Status(0);
    if (!st.ready) return (st.building || st.error.empty()) ? 0 : -1;
    if (st.source.empty()) return -1;
    for (const auto& k : st.kinds) if (k.kind == "npc") return k.named > 0 ? 1 : -1;
    return -1;
}

bool player_owned(int id) { return class_of(id, true) != nc::Class::None; }

// Left out of everything (samples, boxes, counts): what the config says, and while the names are in, what the
// official names say too. An NPC is checked by what the game shows (id) and by the config the server sent (cfg).
bool not_the_maps(int id, int namesState) { return follower(id) || (namesState == 1 && player_owned(id)); }
bool not_the_maps(int id, int cfg, int namesState) {
    return not_the_maps(id, namesState) || (cfg >= 0 && cfg != id && not_the_maps(cfg, namesState));
}

// ---- reading the scene ---------------------------------------------------------------------------
// follower: a follower, a pet or another NPC that belongs to a player (not_the_maps); namesIn: the scene was
// read while the official names were in, so those were told apart already.
// target: what the NPC is attacking or facing (-1 none; facing someone to talk is no fight, so it plays no part
// in combat); bar: its head bar's fill, -1 when none shows (it shows while the NPC is being fought); splats:
// start cycles of its hitsplats; combat: set by track_pass, while it is not sampled.
// id: the NPC as the game shows it (a multi NPC's morph followed); cfg: the config id the server sent, -1 unknown.
struct Npc { int id = -1, cfg = -1, uid = -1, x = 0, y = 0, plane = 0, target = -1, bar = -1; std::string name; std::vector<int> splats; bool follower = false, combat = false; };
// clock: the client's cycle when the scene was read (-1 unknown)
struct SceneView { bool ok = false, havePlayer = false, namesIn = false; int px = 0, py = 0, plane = 0; long long clock = -1; std::vector<Npc> npcs; };

double jd(const Json* o, const char* k, double def) {
    const Json* v = o ? o->get(k) : nullptr;
    if (!v) return def;
    if (v->kind == Json::Number) return std::strtod(v->text.c_str(), nullptr);
    if (v->kind == Json::Bool) return v->flag ? 1.0 : 0.0;
    if (v->kind == Json::String && !v->text.empty()) {
        char* e = nullptr;
        const double d = std::strtod(v->text.c_str(), &e);
        if (e && *e == 0) return d;
    }
    return def;
}
long long jn(const Json* o, const char* k, long long def) {
    const double d = jd(o, k, std::nan(""));
    return std::isnan(d) ? def : (long long)std::llround(d);
}
bool jb(const Json* o, const char* k) {
    const Json* v = o ? o->get(k) : nullptr;
    if (!v) return false;
    if (v->kind == Json::Bool) return v->flag;
    if (v->kind == Json::Number) return v->text != "0";
    if (v->kind == Json::String) return v->text == "true" || v->text == "1";
    return false;
}
// The site answers {success, ...fields}; a {data: {...}} wrapper is read through as well.
const Json* root_of(const Json& d) {
    const Json* x = d.get("data");
    return (x && x->kind == Json::Object) ? x : &d;
}

bool parse_scene(const std::string& text, SceneView& v) {
    Json doc;
    if (text.empty() || !json_parse(text, doc) || doc.kind != Json::Object) return false;
    const Json* players = doc.get("players");
    const Json* npcs = doc.get("npcs");
    if (!players || players->kind != Json::Array || !npcs || npcs->kind != Json::Array) return false;
    v.ok = true;
    for (const Json& p : players->items) {
        if (!jb(&p, "self")) continue;
        v.havePlayer = true;
        v.px = (int)jn(&p, "x", 0); v.py = (int)jn(&p, "y", 0); v.plane = (int)jn(&p, "plane", 0);
        break;
    }
    if (v.px <= 0 || v.py <= 0 || v.plane < 0 || v.plane > 3) v.havePlayer = false;
    v.npcs.reserve(npcs->items.size());
    for (const Json& n : npcs->items) {
        Npc e;
        e.id = (int)jn(&n, "id", -1); e.uid = (int)jn(&n, "uid", -1);
        e.cfg = (int)jn(&n, "cfg", -1);
        e.x = (int)jn(&n, "x", 0); e.y = (int)jn(&n, "y", 0); e.plane = (int)jn(&n, "plane", 0);
        e.name = n.str("name");
        e.target = (int)jn(&n, "target", -1);
        e.bar = (int)jn(&n, "bar", -1);
        const Json* sp = n.get("splats");
        if (sp && sp->kind == Json::Array)
            for (const Json& r : sp->items)
                if (r.kind == Json::Array && r.items.size() >= 3 && r.items[2].kind == Json::Number) e.splats.push_back(std::atoi(r.items[2].text.c_str()));
        v.npcs.push_back(std::move(e));
    }
    return true;
}

// An NPC the map takes: named (nameless helper entities are no spawns), a real config, not a follower.
bool counted(const Npc& n) {
    return !n.follower && !n.name.empty() && n.id >= 0 && n.uid >= 0 && n.x > 0 && n.y > 0 && n.x <= 16383 && n.y <= 16383 &&
           n.plane >= 0 && n.plane <= 3;
}

// ---- what is sent --------------------------------------------------------------------------------
struct Sample { long long t = 0; int id = -1, uid = -1, x = 0, y = 0, plane = 0; std::string name; int cfg = -1; };
struct Presence { int rx = 0, ry = 0, plane = 0; long long from = 0, to = 0; };
struct Seen { int id = -1, cfg = -1, x = 0, y = 0, plane = 0; long long sentAt = 0, seenAt = 0; };

// One client in one world, from entering it to leaving it: NPC uids are the game's own indexes, so they
// only mean the same NPC within one of these.
struct Session {
    std::string id;
    std::uint32_t pid = 0;
    int world = 0;
    bool open = true;
    std::unordered_map<int, Seen> seen;   // by uid
    std::deque<Sample> samples;
    std::deque<Presence> presence;        // closed stretches not yet sent
    bool inSquare = false;
    Presence cur;                         // the stretch still running
    long long npcsSeen = 0, sent = 0, dropped = 0;
    long long lastTry = 0;
    bool unchecked = false;               // samples taken before the official names were in
};

std::string new_session_id() {
    std::random_device rd;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%08x%08x%08x%08x", rd(), rd(), rd(), rd());
    return buf;
}

// A stretch longer than the site takes goes in pieces.
template <class Out> void push_pieces(Out& out, Presence p) {
    while (p.to - p.from > kMaxPieceMs) { Presence a = p; a.to = p.from + kMaxPieceMs; out.push_back(a); p.from = a.to; }
    if (p.to > p.from) out.push_back(p);
}
void push_presence(Session& s, const Presence& p) {
    push_pieces(s.presence, p);
    while (s.presence.size() > kHeldPresence) s.presence.pop_front();
}
void close_presence(Session& s) {
    if (!s.inSquare) return;
    push_presence(s, s.cur);
    s.inSquare = false;
}

void feed(Session& s, const SceneView& v, long long now) {
    if (!v.namesIn) s.unchecked = true;
    const int rx = v.px >> 6, ry = v.py >> 6;
    if (s.inSquare && (s.cur.rx != rx || s.cur.ry != ry || s.cur.plane != v.plane)) { s.cur.to = now; close_presence(s); }
    if (!s.inSquare) { s.cur = Presence{ rx, ry, v.plane, now, now }; s.inSquare = true; }
    else s.cur.to = now;
    for (const Npc& n : v.npcs) {
        if (!counted(n)) continue;
        if (n.combat) {   // a chase is not where it wanders: nothing until it has been out of combat a while
            auto c = s.seen.find(n.uid);
            if (c != s.seen.end()) c->second.seenAt = now;
            continue;
        }
        auto it = s.seen.find(n.uid);
        bool send;
        if (it == s.seen.end()) { it = s.seen.emplace(n.uid, Seen{}).first; send = true; ++s.npcsSeen; }
        else send = it->second.id != n.id || it->second.cfg != n.cfg || it->second.x != n.x || it->second.y != n.y ||
                    it->second.plane != n.plane || now - it->second.sentAt >= kKeepAliveMs;
        it->second.seenAt = now;
        if (!send) continue;
        it->second.id = n.id; it->second.cfg = n.cfg; it->second.x = n.x; it->second.y = n.y; it->second.plane = n.plane; it->second.sentAt = now;
        s.samples.push_back(Sample{ now, n.id, n.uid, n.x, n.y, n.plane, n.name.substr(0, kNameMax), n.cfg });
        if (s.samples.size() > kHeldSamples) { s.samples.pop_front(); ++s.dropped; }
    }
    for (auto it = s.seen.begin(); it != s.seen.end();)
        it = now - it->second.seenAt > kForgetUidMs ? s.seen.erase(it) : std::next(it);
}

bool post_wanted(const Session& s) {
    if (!s.samples.empty() || !s.presence.empty()) return true;
    return s.inSquare && s.cur.to - s.cur.from >= kPresenceFlushMs;
}

struct Batch { std::string session; int world = 0; std::vector<Sample> samples; std::vector<Presence> presence; };

// Samples taken while the official names were loading: those of NPCs that belong to a player go now.
void purge_owned(Session& s) {
    if (!s.unchecked) return;
    s.samples.erase(std::remove_if(s.samples.begin(), s.samples.end(), [](const Sample& x) { return player_owned(x.id) || (x.cfg >= 0 && x.cfg != x.id && player_owned(x.cfg)); }), s.samples.end());
    s.unchecked = false;
}

// The oldest samples and stretches, and the running stretch up to its last reading: the next batch starts
// that stretch where this one ended, so the stretches sent never overlap. `now` is wall time: what the site
// would no longer take (held offline for days) is let go first.
bool take_batch(Session& s, long long now, std::size_t maxSamples, Batch& b) {
    b.session = s.id; b.world = s.world;
    while (!s.samples.empty() && s.samples.front().t < now - kOldestMs) { s.samples.pop_front(); ++s.dropped; }
    while (!s.presence.empty() && s.presence.front().from < now - kOldestMs) s.presence.pop_front();
    const std::size_t n = std::min(maxSamples, s.samples.size());
    b.samples.assign(s.samples.begin(), s.samples.begin() + (std::ptrdiff_t)n);
    s.samples.erase(s.samples.begin(), s.samples.begin() + (std::ptrdiff_t)n);
    const std::size_t m = std::min(kPostPresence, s.presence.size());
    b.presence.assign(s.presence.begin(), s.presence.begin() + (std::ptrdiff_t)m);
    s.presence.erase(s.presence.begin(), s.presence.begin() + (std::ptrdiff_t)m);
    if (s.inSquare && s.cur.to > s.cur.from && b.presence.size() < kPostPresence) {
        if (s.cur.from < now - kOldestMs) s.cur.from = std::min(s.cur.to, now - kOldestMs);
        push_pieces(b.presence, s.cur);
        s.cur.from = s.cur.to;
    }
    return !b.samples.empty() || !b.presence.empty();
}
void give_back(Session& s, const Batch& b) {
    for (auto it = b.samples.rbegin(); it != b.samples.rend(); ++it) s.samples.push_front(*it);
    for (auto it = b.presence.rbegin(); it != b.presence.rend(); ++it) s.presence.push_front(*it);
    while (s.samples.size() > kHeldSamples) { s.samples.pop_front(); ++s.dropped; }
    while (s.presence.size() > kHeldPresence) s.presence.pop_front();
}

std::string body_of(const Batch& b) {
    std::string o;
    o.reserve(96 + b.samples.size() * 96 + b.presence.size() * 72);
    o += "{\"v\":1,\"session\":\"" + json_escape(b.session) + "\",\"world\":" + (b.world > 0 ? std::to_string(b.world) : std::string("null")) + ",\"samples\":[";
    char buf[160];
    for (std::size_t i = 0; i < b.samples.size(); ++i) {
        const Sample& s = b.samples[i];
        char cfg[16] = "null";
        if (s.cfg >= 0) std::snprintf(cfg, sizeof(cfg), "%d", s.cfg);
        std::snprintf(buf, sizeof(buf), "%s{\"t\":%lld,\"id\":%d,\"cfg\":%s,\"uid\":%d,\"x\":%d,\"y\":%d,\"plane\":%d,\"name\":\"",
                      i ? "," : "", s.t, s.id, cfg, s.uid, s.x, s.y, s.plane);
        o += buf; o += json_escape(s.name); o += "\"}";
    }
    o += "],\"presence\":[";
    for (std::size_t i = 0; i < b.presence.size(); ++i) {
        const Presence& p = b.presence[i];
        std::snprintf(buf, sizeof(buf), "%s{\"rx\":%d,\"ry\":%d,\"plane\":%d,\"from\":%lld,\"to\":%lld}",
                      i ? "," : "", p.rx, p.ry, p.plane, p.from, p.to);
        o += buf;
    }
    o += "]}";
    return o;
}

// ---- what comes back -----------------------------------------------------------------------------
int status_of(const Json* o) {
    const Json* v = o ? o->get("status") : nullptr;
    if (v && v->kind == Json::String) return v->text == "complete" ? 2 : v->text == "partial" ? 1 : 0;
    const long long n = jn(o, "status", 0);
    return n >= 2 ? 2 : n == 1 ? 1 : 0;
}

bool parse_me(const std::string& body, bool& allowed, std::string& role) {
    Json d;
    if (!json_parse(body, d) || d.kind != Json::Object) return false;
    const Json* r = root_of(d);
    allowed = jb(r, "allowed");
    role = r->str("role");
    return true;
}

struct RegionRow { int rx = 0, ry = 0, plane = 0, status = 0, npcs = 0, mapped = 0; double watched = 0; };
bool parse_regions(const std::string& body, std::vector<RegionRow>& out) {
    Json d;
    if (!json_parse(body, d) || d.kind != Json::Object) return false;
    const Json* arr = root_of(d)->get("regions");
    if (!arr || arr->kind != Json::Array) return false;
    for (const Json& r : arr->items) {
        if (r.kind != Json::Object) continue;
        RegionRow x;
        x.rx = (int)jn(&r, "rx", -1); x.ry = (int)jn(&r, "ry", -1); x.plane = (int)jn(&r, "plane", -1);
        if (x.rx < 0 || x.ry < 0 || x.plane < 0 || x.plane > 3) continue;
        x.status = status_of(&r);
        x.npcs = (int)jn(&r, "npcs", 0); x.mapped = (int)jn(&r, "mapped", 0);
        x.watched = jd(&r, "watchedMinutes", 0);
        out.push_back(x);
    }
    return true;
}

struct Spawn { int id = -1, x = 0, y = 0, plane = 0, radius = 0; bool mapped = false; std::string name; };
struct Detail { bool ok = false; long long at = 0, staleAt = 0; int status = 0, npcs = 0, mapped = 0; double watched = 0; std::vector<Spawn> spawns; };
bool parse_detail(const std::string& body, Detail& out) {
    Json d;
    if (!json_parse(body, d) || d.kind != Json::Object) return false;
    const Json* r = root_of(d);
    out.status = status_of(r);
    out.watched = jd(r, "watchedMinutes", 0);
    out.spawns.clear();
    const Json* arr = r->get("spawns");
    if (arr && arr->kind == Json::Array)
        for (const Json& s : arr->items) {
            if (s.kind != Json::Object) continue;
            Spawn x;
            x.id = (int)jn(&s, "id", -1); x.x = (int)jn(&s, "x", 0); x.y = (int)jn(&s, "y", 0);
            x.plane = (int)jn(&s, "plane", 0); x.radius = (int)std::max(0LL, jn(&s, "radius", 0));
            x.mapped = jb(&s, "mapped"); x.name = s.str("name");
            if (x.id >= 0) out.spawns.push_back(std::move(x));
        }
    out.npcs = (int)out.spawns.size();
    out.mapped = (int)std::count_if(out.spawns.begin(), out.spawns.end(), [](const Spawn& s) { return s.mapped; });
    return true;
}

// regionsTouched: a list of squares ({rx, ry, plane} or [rx, ry, plane]); anything else is left alone.
void parse_touched(const std::string& body, std::vector<long long>& keys) {
    Json d;
    if (!json_parse(body, d) || d.kind != Json::Object) return;
    const Json* arr = root_of(d)->get("regionsTouched");
    if (!arr || arr->kind != Json::Array) return;
    for (const Json& t : arr->items) {
        long long rx = -1, ry = -1, pl = -1;
        if (t.kind == Json::Object) { rx = jn(&t, "rx", -1); ry = jn(&t, "ry", -1); pl = jn(&t, "plane", -1); }
        else if (t.kind == Json::Array && t.items.size() >= 3 && t.items[0].kind == Json::Number) {
            rx = std::atoll(t.items[0].text.c_str()); ry = std::atoll(t.items[1].text.c_str()); pl = std::atoll(t.items[2].text.c_str());
        }
        if (rx >= 0 && ry >= 0 && pl >= 0 && pl <= 3) keys.push_back(rkey((int)pl, (int)rx, (int)ry));
    }
}

// ---- the site ------------------------------------------------------------------------------------
struct Net { http::Endpoint ep{ kUpdateHost }; std::string auth; };

std::vector<http::Header> headers_of(const Net& n, bool json) {
    const std::string ver = running_version();
    std::vector<http::Header> h = { { "User-Agent", "RuneToolsX/" + ver }, { "X-RTX-Version", ver }, { "Authorization", n.auth } };
    if (json) h.push_back({ "Content-Type", "application/json" });
    return h;
}
http::Response get(const Net& n, const std::wstring& path, std::size_t cap = 1u << 20) { return http::Get(n.ep, path, headers_of(n, false), cap); }
http::Response post(const Net& n, const std::wstring& path, const std::string& body) { return http::Post(n.ep, path, headers_of(n, true), body); }

enum class Got { Ok, Offline, Unlinked, Denied, Missing, Slow, Rejected, Failed };
struct Outcome { Got got = Got::Failed; int status = 0; long long waitMs = 0; };
Outcome classify(const http::Response& r) {
    Outcome o; o.status = r.ok ? r.status : 0;
    if (!r.ok) { o.got = Got::Offline; return o; }
    if (r.status == 200 || r.status == 201) { o.got = Got::Ok; return o; }
    if (r.status == 401) { o.got = Got::Unlinked; return o; }
    if (r.status == 403) { o.got = Got::Denied; return o; }
    if (r.status == 404) { o.got = Got::Missing; return o; }
    const std::string ra = r.header("Retry-After");
    long long wait = -1;
    if (!ra.empty() && ra.size() <= 6 && std::all_of(ra.begin(), ra.end(), [](char c) { return c >= '0' && c <= '9'; }))
        wait = std::min(std::atoll(ra.c_str()), 3600LL) * 1000;
    if (r.status == 429 || (r.status == 503 && wait >= 0)) { o.got = Got::Slow; o.waitMs = wait >= 0 ? std::max(wait, 1000LL) : 30'000; return o; }
    if (r.status == 400 && r.body.find("\"bad_route\"") != std::string::npos) { o.got = Got::Missing; return o; }   // a site without the route
    if (r.status == 400 || r.status == 413 || r.status == 422) { o.got = Got::Rejected; return o; }
    o.got = Got::Failed;
    return o;
}
const char* got_name(Got g) {
    switch (g) {
    case Got::Ok: return "ok"; case Got::Offline: return "offline"; case Got::Unlinked: return "unlinked";
    case Got::Denied: return "denied"; case Got::Missing: return "missing"; case Got::Slow: return "slow";
    case Got::Rejected: return "rejected"; default: return "failed";
    }
}

// What a sightings answer means for its batch: true when the batch is done with (taken, or refused for good).
bool settle(Session& s, Batch& b, const Outcome& o, std::size_t& cap) {
    if (o.got == Got::Ok) { s.sent += (long long)b.samples.size(); return true; }
    if (o.got == Got::Rejected && o.status == 413 && b.samples.size() > 1) {   // too big: smaller batches
        cap = std::max<std::size_t>(1, b.samples.size() / 2);
        give_back(s, b);
        return false;
    }
    if (o.got == Got::Rejected || o.got == Got::Denied) return true;
    give_back(s, b);
    return false;
}

// ---- colours -------------------------------------------------------------------------------------
struct RegionInfo { int status = 0, npcs = 0, mapped = 0; double watched = 0; };
struct Box { bool ok = false; int plane = -1, x0 = 0, y0 = 0, x1 = -1, y1 = -1; long long at = 0, due = 0, tried = 0; };

// A square someone stood in that has no NPCs stays "none" on the site; it is shown apart, not as unfinished.
bool visited_empty(const RegionInfo& r) { return r.status == 0 && r.npcs == 0 && r.watched > 0; }
int rgb_of(const RegionInfo* r) {
    if (!r) return kRgbUnmapped;
    if (visited_empty(*r)) return kRgbVisited;
    return r->status == 2 ? kRgbMapped : r->status == 1 ? kRgbPartial : kRgbUnmapped;
}

// What a client knows of each NPC in view, apart from any recording: whether it is in combat, its home this
// session (the per-axis lower median of the positions it would be sampled at, as the site takes a track's
// home) and whether it has matched a mapped spawn. Forgotten when it leaves view or its uid names another NPC.
struct UidState {
    int id = -1;
    long long combatUntil = 0;
    int lastSplat = INT_MIN;
    std::deque<int> hx, hy;
    int lx = 0, ly = 0, lplane = -1;
    long long lastPos = 0;
    bool green = false;
};
struct ClientTrack { int world = -1; std::unordered_map<int, UidState> uids; };

// Marks each NPC's combat (its head bar showing, or a hitsplat on it in the last 5 s; out of combat again 5 s
// after the last of those) and adds its position to its home the way samples are taken. With no clock, a
// hitsplat not seen before on that NPC counts as a fresh one. Its target is not used: an NPC faces whoever
// talks to it as well as whoever it fights.
void track_pass(ClientTrack& t, std::vector<Npc>& npcs, long long clock, long long now) {
    std::unordered_map<int, bool> here;
    for (Npc& n : npcs) {
        if (!counted(n)) continue;
        here[n.uid] = true;
        UidState& u = t.uids[n.uid];
        if (u.id != n.id) { u = UidState{}; u.id = n.id; }
        bool hit = n.bar != -1;
        for (int sc : n.splats) {
            if (clock >= 0 ? sc >= clock - kCombatCycles : sc > u.lastSplat) hit = true;
            u.lastSplat = std::max(u.lastSplat, sc);
        }
        if (hit) u.combatUntil = now + kCombatQuietMs;
        n.combat = now < u.combatUntil;
        if (n.combat) continue;
        if (u.lplane < 0 || u.lx != n.x || u.ly != n.y || u.lplane != n.plane || now - u.lastPos >= kKeepAliveMs) {
            u.hx.push_back(n.x); u.hy.push_back(n.y);
            if (u.hx.size() > kHomeMax) { u.hx.pop_front(); u.hy.pop_front(); }
            u.lx = n.x; u.ly = n.y; u.lplane = n.plane; u.lastPos = now;
        }
    }
    for (auto it = t.uids.begin(); it != t.uids.end();) it = here.count(it->first) ? std::next(it) : t.uids.erase(it);
}

int lower_median(const std::deque<int>& v) {
    std::vector<int> c(v.begin(), v.end());
    std::nth_element(c.begin(), c.begin() + (std::ptrdiff_t)((c.size() - 1) / 2), c.end());
    return c[(c.size() - 1) / 2];
}
// The tile the NPC's colour is judged by: its home this session, or where it stands before it has one.
void home_of(const UidState& u, const Npc& n, int& x, int& y) {
    if (u.hx.empty()) { x = n.x; y = n.y; return; }
    x = lower_median(u.hx); y = lower_median(u.hy);
}

// 0 while its home's map square has not been read; green once its home has matched a mapped spawn of its id
// (and from then on while it stays in view, wherever it walks or chases); else red.
int npc_colour(UidState& u, const Npc& n, const std::function<const Detail*(long long)>& detail) {
    if (u.green) return kRgbMapped;
    int hx, hy;
    home_of(u, n, hx, hy);
    const int rx = hx >> 6, ry = hy >> 6;
    const Detail* own = detail(rkey(n.plane, rx, ry));
    if (!own || !own->ok) return 0;
    int best = INT_MAX; bool mapped = false;
    for (int dx = -1; dx <= 1; ++dx)
        for (int dy = -1; dy <= 1; ++dy) {
            const Detail* d = detail(rkey(n.plane, rx + dx, ry + dy));
            if (!d || !d->ok) continue;
            for (const Spawn& sp : d->spawns) {
                if (sp.id != n.id || sp.plane != n.plane) continue;
                const int c = std::max(std::abs(sp.x - hx), std::abs(sp.y - hy));
                if (c > sp.radius + kMatchSlack || c >= best) continue;
                best = c; mapped = sp.mapped;
            }
        }
    if (mapped) u.green = true;
    return mapped ? kRgbMapped : kRgbUnmapped;
}

// The nine map squares around the player, each a border one tile inside its own edges so two neighbours
// never share a line: green complete, yellow partial, red none, grey visited with no NPCs.
std::vector<overlay::GuideMark> squares_for(int px, int py, int plane, const Box& box,
                                            const std::function<const RegionInfo*(long long)>& region) {
    std::vector<overlay::GuideMark> out;
    if (!box.ok || box.plane != plane) return out;
    const int prx = px >> 6, pry = py >> 6;
    for (int dx = -1; dx <= 1; ++dx)
        for (int dy = -1; dy <= 1; ++dy) {
            const int rx = prx + dx, ry = pry + dy;
            if (rx < box.x0 || rx > box.x1 || ry < box.y0 || ry > box.y1 || rx < 0 || ry < 0) continue;
            const RegionInfo* r = region(rkey(plane, rx, ry));
            overlay::GuideMark m;
            m.gx = rx * 64 + 1; m.gy = ry * 64 + 1; m.gx2 = rx * 64 + 62; m.gy2 = ry * 64 + 62;
            m.plane = plane; m.rgb = rgb_of(r);
            out.push_back(std::move(m));
        }
    return out;
}

// ---- shared state --------------------------------------------------------------------------------
enum class Access { Unlinked, Checking, Allowed, Denied, Unavailable, Offline };
const char* access_name(Access a) {
    switch (a) {
    case Access::Unlinked: return "unlinked"; case Access::Checking: return "checking"; case Access::Allowed: return "allowed";
    case Access::Denied: return "denied"; case Access::Unavailable: return "unavailable"; default: return "offline";
    }
}
struct AccessState { Access a = Access::Checking; std::string role; long long checkedTick = 0, retryTick = 0; bool force = true; std::size_t token = 0; int fails = 0; };
struct NetState {
    long long retryTick = 0, lastPostTick = LLONG_MIN / 2, lastDetailTick = LLONG_MIN / 2, lastOkWall = 0, recheckTick = LLONG_MIN / 2;
    int fails = 0; bool offline = false, slow = false;
    long long posts = 0, sentSamples = 0;
    std::size_t postCap = kPostSamples;
    std::string note;
};
struct View { long long tick = 0; bool inWorld = false, instance = false; int world = 0, px = 0, py = 0, plane = 0, npcs = 0, mapped = 0, unmapped = 0, unknown = 0; };
struct ExportState { int state = 0; bool want = false; std::string path; long long bytes = 0, spawns = 0; };   // 0 idle 1 working 2 done 3 failed

std::mutex g_mu;
AccessState g_access;
NetState g_net;
std::map<std::string, Session> g_sessions;
std::map<std::uint32_t, std::string> g_active;       // pid -> the session it records into
std::map<std::uint32_t, View> g_views;
std::map<std::uint32_t, long long> g_watch;          // pid -> when the panel last asked while on screen
struct Pick { long long key = 0, tick = 0; };
std::map<std::uint32_t, Pick> g_picks;               // pid -> the square picked on the panel map
std::map<std::uint32_t, ClientTrack> g_tracks;       // pid -> what it knows of the NPCs in view
std::map<std::uint32_t, Box> g_boxes;
std::unordered_map<long long, RegionInfo> g_regions;
std::unordered_map<long long, Detail> g_details;
std::vector<long long> g_wanted;                     // map squares whose spawns a client needs, most wanted first
std::map<std::uint32_t, std::size_t> g_layerSig;     // what each client was last given to draw
int g_names = 0;                                     // names_state() at the last reading pass
ExportState g_export;
std::atomic<bool> g_started{ false };

const Detail* detail_locked(long long k) { auto it = g_details.find(k); return it == g_details.end() ? nullptr : &it->second; }
const RegionInfo* region_locked(long long k) { auto it = g_regions.find(k); return it == g_regions.end() ? nullptr : &it->second; }

void end_session_locked(std::uint32_t pid) {
    auto a = g_active.find(pid);
    if (a == g_active.end()) return;
    auto s = g_sessions.find(a->second);
    if (s != g_sessions.end()) { close_presence(s->second); s->second.open = false; }
    g_active.erase(a);
}
void drop_all_locked() {
    g_sessions.clear(); g_active.clear();
}

void ok_locked() { g_net.fails = 0; g_net.offline = false; g_net.slow = false; g_net.lastOkWall = wall_ms(); g_net.note.clear(); }
// A failed call. Network trouble backs off (15 s doubling to 5 min) and is shown as a plain state; the
// account answers change what the panel offers.
bool fail_locked(const Outcome& o, long long now, const char* what) {
    bool verify = false;
    switch (o.got) {
    case Got::Unlinked:
        g_access.force = true; g_access.retryTick = now + 60'000; verify = true;
        g_net.note = "The site did not accept this PC's link";
        break;
    case Got::Denied:
        if (g_access.a != Access::Denied) rtx::log::Launcher(std::string("npcmap: ") + what + ": not allowed for this account");
        g_access.a = Access::Denied; g_access.checkedTick = now;
        drop_all_locked();
        break;
    case Got::Slow:
        g_net.slow = true; g_net.retryTick = now + o.waitMs;
        g_net.note = "The site asked to wait";
        break;
    default: {
        ++g_net.fails;
        const long long d = std::min(g_backoffMaxMs, g_backoffBaseMs << std::min(g_net.fails - 1, 5));
        g_net.retryTick = now + d;
        g_net.offline = o.got == Got::Offline;
        g_net.note = o.got == Got::Offline ? "No connection to runetools.io" : "runetools.io did not answer properly";
        if (g_net.fails == 1 || g_net.fails % 10 == 0)
            rtx::log::Launcher(std::string("npcmap: ") + what + " " + got_name(o.got) + " (status " + std::to_string(o.status) + "), retry in " + std::to_string(d / 1000) + " s");
    } }
    return verify;
}

void set_layer(std::uint32_t pid, const std::vector<rtx::reader::OutlineNpcReq>& npcs, const std::vector<overlay::GuideMark>& areas) {
    std::size_t sig = npcs.size() * 1315423911u + areas.size();
    for (const auto& r : npcs) sig = sig * 31 + (std::size_t)r.uid * 131 + (std::size_t)r.rgb;
    for (const auto& a : areas) sig = sig * 31 + (std::size_t)a.gx * 7 + (std::size_t)a.gy * 13 + (std::size_t)a.rgb + (std::size_t)a.plane;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_layerSig.find(pid);
        if (npcs.empty() && areas.empty()) { if (it == g_layerSig.end()) return; g_layerSig.erase(it); }
        else { if (it != g_layerSig.end() && it->second == sig) return; g_layerSig[pid] = sig; }
    }
    if (g_layerSink) g_layerSink(pid, npcs, areas);
    else overlay::SetNpcMapLayer(pid, npcs, areas);
}

// ---- the reading thread --------------------------------------------------------------------------
struct ClientRow { std::uint32_t pid = 0; int world = 0; bool inGame = false; };
std::vector<ClientRow> clients_now() {
    std::vector<ClientRow> out;
    Json d;
    if (!json_parse(rtx::reader::SamplesJson(), d) || d.kind != Json::Array) return out;
    for (const Json& c : d.items) {
        ClientRow r;
        r.pid = (std::uint32_t)jn(&c, "pid", 0);
        r.world = (int)jn(&c, "world", 0);
        r.inGame = jn(&c, "status", -1) == 30 && jb(&c, "in_world");   // 30 = in game
        if (r.pid) out.push_back(r);
    }
    return out;
}

// One client's scene: its session, its view for the panel, the map squares it needs and what it draws.
void process_client(const ClientRow& row, SceneView v, bool inst, const Opts& o, long long tick, long long wall,
                    std::vector<long long>& wanted) {
    std::vector<rtx::reader::OutlineNpcReq> boxes;
    std::vector<overlay::GuideMark> areas;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ClientTrack& ct = g_tracks[row.pid];
        if (ct.world != row.world) { ct = ClientTrack{}; ct.world = row.world; }   // uids name other NPCs in another world
        if (v.ok && !inst) track_pass(ct, v.npcs, v.clock, wall);
        View& cv = g_views[row.pid];
        cv.tick = tick; cv.world = row.world; cv.instance = inst;
        cv.inWorld = v.ok && v.havePlayer;
        if (cv.inWorld) { cv.px = v.px; cv.py = v.py; cv.plane = v.plane; }
        // recording: one session per client and world
        if (o.record && cv.inWorld && !inst) {
            auto act = g_active.find(row.pid);
            if (act != g_active.end()) {
                auto s = g_sessions.find(act->second);
                if (s == g_sessions.end() || s->second.world != row.world) { end_session_locked(row.pid); act = g_active.end(); }
            }
            if (act == g_active.end()) {
                Session s; s.id = new_session_id(); s.pid = row.pid; s.world = row.world;
                g_active[row.pid] = s.id;
                rtx::log::Launcher("npcmap: recording client " + std::to_string(row.pid) + " on world " + std::to_string(row.world));
                act = g_active.find(row.pid);
                g_sessions.emplace(s.id, std::move(s));
            }
            feed(g_sessions[act->second], v, wall);
        } else if (o.record) {
            auto act = g_active.find(row.pid);   // loading, an instance: the stretch in the square ends here
            if (act != g_active.end()) { auto s = g_sessions.find(act->second); if (s != g_sessions.end()) close_presence(s->second); }
        } else end_session_locked(row.pid);
        if (cv.inWorld && !inst) {
            const long long here = rkey(v.plane, v.px >> 6, v.py >> 6);
            if (std::find(wanted.begin(), wanted.end(), here) == wanted.end()) wanted.insert(wanted.begin(), here);
            auto pk = g_picks.find(row.pid);
            if (pk != g_picks.end() && tick - pk->second.tick < kPickMs && (int)(pk->second.key >> 32) == v.plane &&
                std::find(wanted.begin(), wanted.end(), pk->second.key) == wanted.end())
                wanted.insert(wanted.begin() + 1, pk->second.key);
            cv.npcs = cv.mapped = cv.unmapped = cv.unknown = 0;
            for (const Npc& n : v.npcs) {
                if (!counted(n)) continue;
                UidState& u = ct.uids[n.uid];
                int hx, hy;
                home_of(u, n, hx, hy);
                for (const long long k : { rkey(n.plane, hx >> 6, hy >> 6), rkey(n.plane, n.x >> 6, n.y >> 6) })
                    if (std::find(wanted.begin(), wanted.end(), k) == wanted.end()) wanted.push_back(k);
                const int rgb = npc_colour(u, n, detail_locked);
                ++cv.npcs;
                if (rgb == kRgbMapped) ++cv.mapped; else if (rgb) ++cv.unmapped; else ++cv.unknown;
                if (o.colours && rgb) boxes.push_back({ n.uid, rgb });
            }
            if (o.squares) {
                auto b = g_boxes.find(row.pid);
                if (b != g_boxes.end()) areas = squares_for(v.px, v.py, v.plane, b->second, region_locked);
            }
        }
    }
    set_layer(row.pid, boxes, areas);
}

// After every client was read: sessions of clients that left (or with recording off) end, their views and
// layers go, and the squares wanted are the ones this pass named.
void end_pass(const std::set<std::uint32_t>& live, const Opts& o, Access a, long long tick, std::vector<long long> wanted) {
    std::vector<std::uint32_t> clear;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto it = g_active.begin(); it != g_active.end();) {
            if (live.count(it->first) && o.record && a == Access::Allowed) { ++it; continue; }
            auto s = g_sessions.find(it->second);
            if (s != g_sessions.end()) { close_presence(s->second); s->second.open = false; }
            it = g_active.erase(it);
        }
        for (auto it = g_views.begin(); it != g_views.end();) it = live.count(it->first) ? std::next(it) : g_views.erase(it);
        for (auto it = g_boxes.begin(); it != g_boxes.end();) it = live.count(it->first) ? std::next(it) : g_boxes.erase(it);
        for (auto it = g_tracks.begin(); it != g_tracks.end();) it = live.count(it->first) ? std::next(it) : g_tracks.erase(it);
        for (auto it = g_watch.begin(); it != g_watch.end();) it = tick - it->second > 60'000 ? g_watch.erase(it) : std::next(it);
        for (auto it = g_picks.begin(); it != g_picks.end();) it = tick - it->second.tick > 60'000 ? g_picks.erase(it) : std::next(it);
        for (const auto& l : g_layerSig) if (!live.count(l.first)) clear.push_back(l.first);
        g_wanted = std::move(wanted);
    }
    for (std::uint32_t pid : clear) set_layer(pid, {}, {});
}

// The names state for this pass, kept for the panel.
int names_seen() {
    const int names = names_state();
    std::lock_guard<std::mutex> lk(g_mu);
    g_names = names;
    return names;
}

void sample_step() {
    const long long tick = tick_ms(), wall = wall_ms();
    const Opts o = options();
    Access a;
    std::set<std::uint32_t> watched;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        a = g_access.a;
        for (const auto& w : g_watch) if (tick - w.second < kWatchMs) watched.insert(w.first);
    }
    const bool any = o.record || o.colours || o.squares;
    std::set<std::uint32_t> live;
    std::vector<long long> wanted;
    const int names = names_seen();
    if (a == Access::Allowed && (any || !watched.empty())) {
        for (const ClientRow& row : clients_now()) {
            if (!row.inGame || (!any && !watched.count(row.pid))) continue;
            live.insert(row.pid);
            rtx::launcher::companion::EnsureLoaded(row.pid);
            SceneView v;
            parse_scene(rtx::reader::SceneJson(row.pid, 1), v);
            {
                std::uint32_t clock = 0; int anim = -1, target = -1;
                if (v.ok && rtx::reader::CombatReadLocal(row.pid, clock, anim, target)) v.clock = clock;
            }
            v.namesIn = names == 1;
            for (Npc& n : v.npcs) n.follower = not_the_maps(n.id, n.cfg, names);
            const bool inst = v.ok && rtx::reader::InInstance(row.pid);
            process_client(row, v, inst, o, tick, wall, wanted);
        }
    }
    end_pass(live, o, a, tick, std::move(wanted));
}

// ---- the talking thread --------------------------------------------------------------------------
void check_access(const Net& net, long long now) {
    const http::Response r = get(net, kMePath);
    const Outcome o = classify(r);
    bool verify = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_access.force = false;
        bool allowed = false; std::string role;
        if (o.got == Got::Ok && parse_me(r.body, allowed, role)) {
            const Access was = g_access.a;
            g_access.a = allowed ? Access::Allowed : Access::Denied;
            g_access.role = role; g_access.checkedTick = now; g_access.fails = 0; g_access.retryTick = 0;
            ok_locked();
            if (!allowed) drop_all_locked();
            if (was != g_access.a) rtx::log::Launcher(std::string("npcmap: account ") + (allowed ? "allowed (" + role + ")" : std::string("not allowed")));
        } else if (o.got == Got::Unlinked) {
            g_access.a = Access::Unlinked; g_access.checkedTick = now; g_access.retryTick = now + 60'000; verify = true;
        } else if (o.got == Got::Denied) {
            g_access.a = Access::Denied; g_access.checkedTick = now; drop_all_locked();
        } else if (o.got == Got::Missing) {
            g_access.a = Access::Unavailable; g_access.checkedTick = now;
        } else {
            ++g_access.fails;
            g_access.retryTick = now + std::min(g_backoffMaxMs, g_backoffBaseMs << std::min(g_access.fails - 1, 5));
            if (g_access.a != Access::Allowed) g_access.a = Access::Offline;   // a developer already in keeps recording
            fail_locked(o, now, "access");
        }
    }
    if (verify && g_testAuth.empty()) link::Verify();
}

void do_post(const Net& net, long long now) {
    Batch b;
    std::size_t cap;
    const int names = names_state();
    if (names == 0) return;   // what belongs to a player cannot be told apart yet: the batch waits
    {
        std::lock_guard<std::mutex> lk(g_mu);
        Session* best = nullptr;
        for (auto& kv : g_sessions) if (post_wanted(kv.second) && (!best || kv.second.lastTry < best->lastTry)) best = &kv.second;
        if (!best) return;
        if (names == 1) purge_owned(*best);
        cap = g_net.postCap;
        best->lastTry = now;
        g_net.lastPostTick = now;
        if (!take_batch(*best, wall_ms(), cap, b)) return;
    }
    const http::Response r = post(net, kSightingsPath, body_of(b));
    const Outcome o = classify(r);
    bool verify = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_sessions.find(b.session);
        if (it == g_sessions.end()) return;   // dropped meanwhile (account no longer allowed)
        std::size_t newCap = g_net.postCap;
        settle(it->second, b, o, newCap);
        g_net.postCap = newCap;
        if (o.got == Got::Ok) {
            ok_locked();
            ++g_net.posts; g_net.sentSamples += (long long)b.samples.size();
            if (g_net.postCap < kPostSamples) g_net.postCap = std::min(kPostSamples, g_net.postCap * 2);
            // what was just sent may have changed spawns and squares: the squares it touched and every square in
            // use (the player's, the picked one, those with NPCs in view) and the map box are read again now
            std::vector<long long> touched(g_wanted.begin(), g_wanted.end());
            for (const Sample& s : b.samples) touched.push_back(rkey(s.plane, s.x >> 6, s.y >> 6));
            for (const Presence& q : b.presence) touched.push_back(rkey(q.plane, q.rx, q.ry));
            parse_touched(r.body, touched);
            for (long long k : touched) {
                auto d = g_details.find(k);
                if (d != g_details.end()) d->second.staleAt = std::min(d->second.staleAt, now);
            }
            for (auto& bx : g_boxes) bx.second.due = std::min(bx.second.due, now);
        } else {
            if (o.got == Got::Rejected)
                rtx::log::Launcher("npcmap: sightings refused (status " + std::to_string(o.status) + ", " + std::to_string(b.samples.size()) + " samples)" +
                                   (o.status == 413 && b.samples.size() > 1 ? ", sending smaller batches" : ", dropped"));
            else verify = fail_locked(o, now, "sightings");
        }
        for (auto s = g_sessions.begin(); s != g_sessions.end();)   // finished and fully sent
            s = (!s->second.open && !s->second.inSquare && s->second.samples.empty() && s->second.presence.empty()) ? g_sessions.erase(s) : std::next(s);
    }
    if (verify && g_testAuth.empty()) link::Verify();
}

void do_box(const Net& net, std::uint32_t pid, int plane, int cx, int cy, long long now) {
    const int x0 = std::max(0, cx - kBoxHalf), x1 = cx + kBoxHalf, y0 = std::max(0, cy - kBoxHalf), y1 = cy + kBoxHalf;
    const std::wstring path = std::wstring(kRegionsPath) + L"?plane=" + std::to_wstring(plane) + L"&x0=" + std::to_wstring(x0) +
                              L"&y0=" + std::to_wstring(y0) + L"&x1=" + std::to_wstring(x1) + L"&y1=" + std::to_wstring(y1);
    const http::Response r = get(net, path);
    const Outcome o = classify(r);
    std::vector<RegionRow> rows;
    const bool ok = o.got == Got::Ok && parse_regions(r.body, rows);
    bool verify = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        Box& b = g_boxes[pid];
        if (ok) {
            for (int rx = x0; rx <= x1; ++rx) for (int ry = y0; ry <= y1; ++ry) g_regions.erase(rkey(plane, rx, ry));
            for (const RegionRow& x : rows)
                if (x.plane == plane) g_regions[rkey(x.plane, x.rx, x.ry)] = RegionInfo{ x.status, x.npcs, x.mapped, x.watched };
            b.ok = true; b.plane = plane; b.x0 = x0; b.y0 = y0; b.x1 = x1; b.y1 = y1; b.at = now; b.due = now + g_refreshMs;
            ok_locked();
        } else {
            b.due = now + kFailedRetryMs;
            if (o.got == Got::Ok) { g_net.note = "runetools.io sent an unexpected map"; rtx::log::Launcher("npcmap: regions answer not understood"); }
            else verify = fail_locked(o, now, "regions");
        }
    }
    if (verify && g_testAuth.empty()) link::Verify();
}

void do_detail(const Net& net, long long key, long long now) {
    const int plane = (int)(key >> 32), rx = (int)((key >> 16) & 0xFFFF), ry = (int)(key & 0xFFFF);
    const std::wstring path = std::wstring(kRegionPath) + std::to_wstring(rx) + L"/" + std::to_wstring(ry) + L"/" + std::to_wstring(plane);
    const http::Response r = get(net, path);
    const Outcome o = classify(r);
    Detail d;
    const bool ok = (o.got == Got::Ok && parse_detail(r.body, d)) || o.got == Got::Missing;   // missing = nothing known there
    bool verify = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        Detail& slot = g_details[key];
        if (ok) {
            d.ok = true; d.at = now; d.staleAt = now + g_refreshMs;
            slot = std::move(d);
            auto reg = g_regions.find(key);
            if (reg != g_regions.end() || slot.status || slot.npcs) g_regions[key] = RegionInfo{ slot.status, slot.npcs, slot.mapped, slot.watched };
            if (o.got == Got::Ok) ok_locked();
        } else {
            slot.staleAt = now + kFailedRetryMs;   // what was read before stays in use meanwhile
            if (o.got == Got::Ok) g_net.note = "runetools.io sent an unexpected map square";
            else verify = fail_locked(o, now, "region");
        }
    }
    if (verify && g_testAuth.empty()) link::Verify();
}

std::string stamp_now() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

void do_export(const Net& net, long long now) {
    const http::Response r = get(net, kExportPath, 64u << 20);
    const Outcome o = classify(r);
    bool verify = false;
    std::string path; long long spawns = 0;
    bool saved = false;
    if (o.got == Got::Ok) {
        const auto dir = g_exportDir.empty() ? data_dir() / L"npcmap" : g_exportDir;
        std::error_code ec; std::filesystem::create_directories(dir, ec);
        const auto file = dir / (L"export-" + std::filesystem::path(stamp_now()).wstring() + L".json");
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        if (f) { f.write(r.body.data(), (std::streamsize)r.body.size()); saved = (bool)f; }
        path = wide_to_utf8(file.wstring());
        for (std::size_t p = r.body.find("\"key\""); p != std::string::npos; p = r.body.find("\"key\"", p + 5)) ++spawns;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_export.want = false;
        if (saved) {
            g_export.state = 2; g_export.path = path; g_export.bytes = (long long)r.body.size(); g_export.spawns = spawns;
            ok_locked();
            rtx::log::Launcher("npcmap: export saved, " + std::to_string(r.body.size()) + " bytes, " + std::to_string(spawns) + " spawns");
        } else {
            g_export.state = 3; g_export.path.clear();
            if (o.got != Got::Ok) verify = fail_locked(o, now, "export");
        }
    }
    if (verify && g_testAuth.empty()) link::Verify();
}

void net_step(Net& net) {
    const long long now = tick_ms();
    const std::string auth = g_testAuth.empty() ? link::AuthHeader() : g_testAuth;
    const std::size_t th = std::hash<std::string>{}(auth);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auth.empty()) {
            if (g_access.a != Access::Unlinked) { g_access.a = Access::Unlinked; g_access.token = 0; drop_all_locked(); }
            return;
        }
        if (th != g_access.token) {   // linked now, or to another account
            if (g_access.token) drop_all_locked();
            g_access.token = th; g_access.a = Access::Checking; g_access.force = true; g_access.retryTick = 0; g_access.fails = 0;
        }
    }
    net.auth = auth;
    bool me;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        me = (g_access.force || now - g_access.checkedTick >= kAccessEveryMs) && now >= g_access.retryTick;
    }
    if (me) { check_access(net, now); return; }

    enum { None, Export, Post, BoxFetch, DetailFetch } what = None;
    std::uint32_t boxPid = 0; int boxPlane = 0, boxCx = 0, boxCy = 0;
    long long detailKey = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_access.a != Access::Allowed || now < g_net.retryTick) return;
        g_net.slow = false;
        if (g_export.want) what = Export;
        if (what == None && now - g_net.lastPostTick >= g_postSpacingMs)
            for (const auto& kv : g_sessions) if (post_wanted(kv.second)) { what = Post; break; }
        if (what == None)
            for (const auto& kv : g_views) {
                const View& v = kv.second;
                if (!v.inWorld || v.instance) continue;
                Box& b = g_boxes[kv.first];
                const int prx = v.px >> 6, pry = v.py >> 6;
                // due on its timer, or at once (but not twice within a few seconds) for another floor or a long walk
                const bool moved = b.ok && (b.plane != v.plane || std::abs(prx - (b.x0 + b.x1) / 2) > kBoxRecentre ||
                                            std::abs(pry - (b.y0 + b.y1) / 2) > kBoxRecentre);
                if (now < b.due && !(moved && now - b.tried >= kDetailGapMs)) continue;
                b.tried = now;
                what = BoxFetch; boxPid = kv.first; boxPlane = v.plane; boxCx = prx; boxCy = pry;
                break;
            }
        if (what == None && now - g_net.lastDetailTick >= g_detailGapMs)
            for (long long k : g_wanted) {
                const Detail* d = detail_locked(k);
                if (d && now < d->staleAt) continue;
                what = DetailFetch; detailKey = k; g_net.lastDetailTick = now;
                break;
            }
    }
    switch (what) {
    case Export: do_export(net, now); break;
    case Post: do_post(net, now); break;
    case BoxFetch: do_box(net, boxPid, boxPlane, boxCx, boxCy, now); break;
    case DetailFetch: do_detail(net, detailKey, now); break;
    default: break;
    }
}

// ---- the panel's view ----------------------------------------------------------------------------
void spawn_summary(const Detail& d, std::string& out) {
    std::map<std::string, std::pair<int, int>> by;   // name -> mapped, total
    for (const Spawn& s : d.spawns) { auto& e = by[s.name.empty() ? ("NPC " + std::to_string(s.id)) : s.name]; e.second += 1; if (s.mapped) e.first += 1; }
    std::vector<std::pair<std::string, std::pair<int, int>>> rows(by.begin(), by.end());
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return (a.second.second - a.second.first) > (b.second.second - b.second.first); });
    out += "[";
    for (std::size_t i = 0; i < rows.size() && i < (std::size_t)kSpawnsShown; ++i) {
        if (i) out += ",";
        out += "[\"" + json_escape(rows[i].first) + "\"," + std::to_string(rows[i].second.first) + "," + std::to_string(rows[i].second.second) + "]";
    }
    out += "]";
}

bool loopback_endpoint(const std::wstring& base, http::Endpoint& ep) {
    std::wstring b = base;
    while (!b.empty() && b.back() == L'/') b.pop_back();
    if (b.rfind(L"http://", 0) != 0) return false;
    b = b.substr(7);
    const std::size_t c = b.rfind(L':');
    if (c == std::wstring::npos) return false;
    const std::wstring host = b.substr(0, c);
    const int port = _wtoi(b.substr(c + 1).c_str());
    if ((host != L"127.0.0.1" && host != L"localhost") || port <= 0 || port > 65535) return false;
    ep = http::Endpoint{ host, (unsigned short)port, false };
    return true;
}

}  // namespace

void Start() {
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true)) return;
    std::thread([] {
        guarded("npcmap reader", [] {
            std::this_thread::sleep_for(std::chrono::seconds(12));   // let the readers attach first
            while (true) {
                const long long t0 = tick_ms();
                sample_step();
                const long long left = kSampleMs - (tick_ms() - t0);
                std::this_thread::sleep_for(std::chrono::milliseconds(std::max(200LL, left)));
            }
        });
    }).detach();
    std::thread([] {
        guarded("npcmap site", [] {
            std::this_thread::sleep_for(std::chrono::seconds(6));
            Net net;
            while (true) {
                net_step(net);
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }).detach();
}

std::string StateJson(std::uint32_t pid, bool watching, const std::string& pick) {
    const Opts o = options();
    const long long now = tick_ms();
    int pickRx = -1, pickRy = -1;
    if (std::sscanf(pick.c_str(), "%d,%d", &pickRx, &pickRy) != 2 || pickRx < 0 || pickRy < 0 || pickRx > 255 || pickRy > 255) pickRx = pickRy = -1;
    std::lock_guard<std::mutex> lk(g_mu);
    if (watching && pid) g_watch[pid] = now;
    std::string out = std::string("{\"access\":\"") + access_name(g_access.a) + "\",\"role\":\"" + json_escape(g_access.role) + "\"";
    out += std::string(",\"record\":") + (o.record ? "true" : "false") + ",\"colours\":" + (o.colours ? "true" : "false") +
           ",\"squares\":" + (o.squares ? "true" : "false");
    const char* ns = g_net.offline ? "offline" : (now < g_net.retryTick || g_net.slow) ? "waiting" : g_net.lastOkWall ? "ok" : "idle";
    const long long retryIn = now < g_net.retryTick ? (g_net.retryTick - now + 999) / 1000 : 0;
    out += std::string(",\"net\":{\"state\":\"") + ns + "\",\"retryIn\":" + std::to_string(retryIn) + ",\"lastOk\":" + std::to_string(g_net.lastOkWall) +
           ",\"note\":\"" + json_escape(g_net.note) + "\"}";
    long long pending = 0, pres = 0;
    for (const auto& kv : g_sessions) { pending += (long long)kv.second.samples.size(); pres += (long long)kv.second.presence.size() + (kv.second.inSquare ? 1 : 0); }
    out += ",\"sent\":{\"samples\":" + std::to_string(g_net.sentSamples) + ",\"posts\":" + std::to_string(g_net.posts) +
           ",\"pending\":" + std::to_string(pending) + ",\"presence\":" + std::to_string(pres) + "}";
    auto v = g_views.find(pid);
    if (v != g_views.end()) {
        const View& c = v->second;
        out += std::string(",\"client\":{\"inWorld\":") + (c.inWorld ? "true" : "false") + ",\"instance\":" + (c.instance ? "true" : "false") +
               ",\"world\":" + std::to_string(c.world) + ",\"x\":" + std::to_string(c.px) + ",\"y\":" + std::to_string(c.py) +
               ",\"plane\":" + std::to_string(c.plane) + ",\"npcs\":" + std::to_string(c.npcs) + ",\"mapped\":" + std::to_string(c.mapped) +
               ",\"unmapped\":" + std::to_string(c.unmapped) + ",\"unknown\":" + std::to_string(c.unknown) + "}";
        auto b = g_boxes.find(pid);
        if (b != g_boxes.end() && b->second.ok) {
            const Box& x = b->second;
            out += ",\"box\":{\"plane\":" + std::to_string(x.plane) + ",\"x0\":" + std::to_string(x.x0) + ",\"y0\":" + std::to_string(x.y0) +
                   ",\"x1\":" + std::to_string(x.x1) + ",\"y1\":" + std::to_string(x.y1) + ",\"age\":" + std::to_string((now - x.at) / 1000) + ",\"regions\":[";
            bool first = true;
            char buf[96];
            for (int rx = x.x0; rx <= x.x1; ++rx)
                for (int ry = x.y0; ry <= x.y1; ++ry) {
                    const RegionInfo* r = region_locked(rkey(x.plane, rx, ry));
                    if (!r) continue;
                    std::snprintf(buf, sizeof(buf), "%s[%d,%d,%d,%d,%d,%.1f]", first ? "" : ",", rx, ry, r->status, r->npcs, r->mapped, r->watched);
                    out += buf; first = false;
                }
            out += "]}";
        }
        if (c.inWorld && !c.instance) {
            const int rx = c.px >> 6, ry = c.py >> 6;
            const Detail* d = detail_locked(rkey(c.plane, rx, ry));
            if (d && d->ok) {
                char buf[128];
                std::snprintf(buf, sizeof(buf), ",\"here\":{\"rx\":%d,\"ry\":%d,\"plane\":%d,\"status\":%d,\"watched\":%.1f,\"age\":%lld,\"spawns\":",
                              rx, ry, c.plane, d->status, d->watched, (now - d->at) / 1000);
                out += buf;
                spawn_summary(*d, out);
                out += "}";
            }
            // the square picked on the panel map, on the client's floor: kept fresh while the panel asks for it
            if (pickRx >= 0 && watching) {
                const long long pk = rkey(c.plane, pickRx, pickRy);
                g_picks[pid] = Pick{ pk, now };
                const Detail* pd = detail_locked(pk);
                if (pd && pd->ok) {
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), ",\"pick\":{\"rx\":%d,\"ry\":%d,\"plane\":%d,\"status\":%d,\"watched\":%.1f,\"age\":%lld,\"spawns\":",
                                  pickRx, pickRy, c.plane, pd->status, pd->watched, (now - pd->at) / 1000);
                    out += buf;
                    spawn_summary(*pd, out);
                    out += "}";
                }
            } else if (watching) g_picks.erase(pid);
        }
    }
    out += std::string(",\"names\":\"") + (g_names == 1 ? "ready" : g_names == 0 ? "loading" : "missing") + "\"";
    static const char* kExp[] = { "idle", "working", "done", "failed" };
    out += std::string(",\"export\":{\"state\":\"") + kExp[g_export.state & 3] + "\",\"path\":\"" + json_escape(g_export.path) +
           "\",\"bytes\":" + std::to_string(g_export.bytes) + ",\"spawns\":" + std::to_string(g_export.spawns) + "}}";
    return out;
}

void SetOption(const std::string& key, bool on) {
    {
        std::lock_guard<std::mutex> lk(g_optMu);
        load_opts_locked();
        if (key == "record") g_opts.record = on;
        else if (key == "colours") g_opts.colours = on;
        else if (key == "squares") g_opts.squares = on;
        else return;
        std::ofstream f(data_dir() / L"npcmap.txt", std::ios::trunc);
        if (f) f << (g_opts.record ? 1 : 0) << ' ' << (g_opts.colours ? 1 : 0) << ' ' << (g_opts.squares ? 1 : 0);
    }
    rtx::log::Launcher("npcmap: " + key + (on ? " on" : " off"));
}

void Recheck() {
    const long long now = tick_ms();
    std::lock_guard<std::mutex> lk(g_mu);
    if (now - g_net.recheckTick < kRecheckGapMs) return;
    g_net.recheckTick = now;
    g_access.force = true; g_access.retryTick = 0; g_access.fails = 0;
    g_net.retryTick = 0; g_net.fails = 0;
    for (auto& b : g_boxes) b.second.due = 0;
    for (auto& d : g_details) d.second.staleAt = 0;
}

void Export() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_export.state == 1) return;
    g_export.want = true; g_export.state = 1;
}

void OpenExportFolder() {
    const auto dir = data_dir() / L"npcmap";
    std::error_code ec; std::filesystem::create_directories(dir, ec);
    ShellExecuteW(nullptr, L"explore", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// ---- command line test ---------------------------------------------------------------------------
int CliTest(const std::wstring& base_url, const std::wstring& script_path, std::string& report) {
    http::Endpoint ep;
    if (!loopback_endpoint(base_url, ep)) { report = "{\"error\":\"the base url must be http://127.0.0.1:<port> or http://localhost:<port>\"}"; return 2; }
    wchar_t tok[512] = {};
    if (!GetEnvironmentVariableW(L"RTX_DEV_TOKEN", tok, 512) || !tok[0]) { report = "{\"error\":\"RTX_DEV_TOKEN is not set\"}"; return 2; }
    std::string scriptText;
    { std::ifstream f(script_path, std::ios::binary); scriptText.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }
    Json script;
    if (!json_parse(scriptText, script) || script.kind != Json::Object) { report = "{\"error\":\"the script is not a JSON object\"}"; return 2; }
    g_postSpacingMs = jn(&script, "postSpacingMs", 300);
    g_backoffBaseMs = jn(&script, "backoffMs", 200);
    g_backoffMaxMs = g_backoffBaseMs * 4;
    const long long stepSleep = jn(&script, "stepSleepMs", 25);
    const int world = (int)jn(&script, "world", 0);
    Net net{ ep, "Bearer " + wide_to_utf8(tok) };
    bool good = true;
    std::string rep = "{";

    // 1. access
    {
        const http::Response r = get(net, kMePath);
        bool allowed = false; std::string role;
        const bool parsed = r.ok && r.status == 200 && parse_me(r.body, allowed, role);
        rep += "\"me\":{\"status\":" + std::to_string(r.ok ? r.status : 0) + ",\"parsed\":" + (parsed ? "true" : "false") +
               ",\"allowed\":" + (allowed ? "true" : "false") + ",\"role\":\"" + json_escape(role) + "\",\"got\":\"" + got_name(classify(r).got) + "\"}";
        if (!parsed || !allowed) { report = rep + ",\"ok\":false}"; return 1; }   // as the threads: nothing more without access
    }

    // 2. followers and pets in the cache, and one of them put in every scene below (it must never be sent)
    int injected = -1, p75 = 0, p5051 = 0, scanned = 0, only75 = 0;
    std::string examples, names75;
    {
        const int maxId = std::min(rtx::cache::MaxId("npc"), 300000);
        for (int id = 0; id <= maxId; ++id) {
            const std::string hex = rtx::cache::NpcFileHex(id);
            if (hex.empty()) continue;
            ++scanned;
            std::vector<std::uint8_t> bytes(hex.size() / 2);
            for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = (std::uint8_t)((hexv(hex[2 * i]) << 4) | hexv(hex[2 * i + 1]));
            const rtx::cache::NpcDef d = rtx::cache::DecodeNpc(id, std::move(bytes));
            if (d.follower_obj >= 0) ++p75;
            if (d.pet_struct >= 0) ++p5051;
            if (d.follower_obj >= 0 && d.pet_struct < 0 && only75 < 60) {   // what the follower param alone takes out
                ++only75;
                names75 += std::string(names75.empty() ? "" : ",") + "[" + std::to_string(id) + ",\"" + json_escape(d.name) + "\"]";
            }
            if ((d.follower_obj >= 0 || d.pet_struct >= 0) && p75 + p5051 <= 12) {
                examples += std::string(examples.empty() ? "" : ",") + "[" + std::to_string(id) + ",\"" + json_escape(d.name) + "\"," +
                            std::to_string(d.follower_obj) + "," + std::to_string(d.pet_struct) + "]";
                if (injected < 0 && !d.name.empty()) injected = id;
            }
        }
        rep += ",\"cache\":{\"npcRecords\":" + std::to_string(scanned) + ",\"param75\":" + std::to_string(p75) + ",\"param5051\":" + std::to_string(p5051) +
               ",\"examples\":[" + examples + "],\"only75\":[" + names75 + "],\"injected\":" + std::to_string(injected) +
               ",\"injectedIsFollower\":" + (injected >= 0 && follower(injected) ? "true" : "false") + "}";
    }

    // 2b. the official names: NPCs that belong to a player (a conjure, a transformation form, the revive helper)
    //     are put in every scene below and must never be sent or boxed; a COMBATV2_SHOP_ keeper must be
    struct Planted { int id = -1, uid = 0, x = 0, y = 0; bool keep = false; std::string name, official; };
    std::vector<Planted> planted;
    {
        const rtx::names::State ns = rtx::names::Status(180'000);   // loaded from its file, or built from the cache
        Json names;
        std::map<int, std::string> npcNames;
        if (json_parse(rtx::names::Json("npc"), names) && names.kind == Json::Object) {
            const Json* k = names.get("npc");
            if (k && k->kind == Json::Object)
                for (std::size_t i = 0; i < k->keys.size(); ++i) if (k->items[i].kind == Json::String) npcNames[std::atoi(k->keys[i].c_str())] = k->items[i].text;
        }
        auto first = [&](const char* prefix, int prefer) {
            auto pi = npcNames.find(prefer);
            if (pi != npcNames.end() && pi->second.rfind(prefix, 0) == 0) return prefer;
            for (const auto& kv : npcNames) if (kv.second.rfind(prefix, 0) == 0) return kv.first;
            return -1;
        };
        const int ids[4] = { first("COMBATV2_NECROMANCY_", 30267), first("COMBATV2_METAMORPHOSIS_", -1), first("COMBATV2_REVIVE_", -1), first("COMBATV2_SHOP_", -1) };
        for (int i = 0; i < 4; ++i) {
            if (ids[i] < 0) continue;
            Planted x;
            x.id = ids[i]; x.uid = 32001 + i; x.x = 3290 + 2 * i; x.y = 3222; x.keep = i == 3;
            x.official = npcNames[ids[i]];
            x.name = rtx::cache::GetNpc(ids[i]).name;
            if (x.name.empty()) x.name = "NPC " + std::to_string(ids[i]);
            planted.push_back(x);
        }
        std::string pl;
        for (const Planted& x : planted)
            pl += std::string(pl.empty() ? "" : ",") + "{\"id\":" + std::to_string(x.id) + ",\"uid\":" + std::to_string(x.uid) + ",\"keep\":" +
                  (x.keep ? "true" : "false") + ",\"name\":\"" + json_escape(x.name) + "\",\"official\":\"" + json_escape(x.official) + "\"}";
        rep += std::string(",\"names\":{\"state\":") + std::to_string(names_state()) + ",\"source\":\"" + json_escape(ns.source) + "\",\"npcNames\":" +
               std::to_string(npcNames.size()) + ",\"planted\":[" + pl + "]";

        // no names source: nothing extra is left out
        const int conj = planted.empty() || planted[0].keep ? -1 : planted[0].id;
        g_namesOverride = -1;
        const bool missingKeeps = conj >= 0 && !not_the_maps(conj, names_state());
        // still loading: kept for now, uploads wait, and the batch leaves it out once the names are in
        g_namesOverride = 0;
        Session t; t.id = new_session_id();
        SceneView lv; lv.ok = lv.havePlayer = true; lv.px = 3270; lv.py = 3215; lv.namesIn = names_state() == 1;
        if (conj >= 0) { Npc c; c.id = conj; c.uid = 31000; c.x = 3271; c.y = 3215; c.name = "Conjure"; c.follower = not_the_maps(c.id, names_state()); lv.npcs.push_back(c); }
        { Npc m; m.id = 3078; m.uid = 31001; m.x = 3272; m.y = 3215; m.name = "Man"; m.follower = not_the_maps(m.id, names_state()); lv.npcs.push_back(m); }
        feed(t, lv, wall_ms());
        const std::size_t heldLoading = t.samples.size();
        const bool uploadsWait = names_state() == 0;
        g_namesOverride = 2;
        if (names_state() == 1) purge_owned(t);
        Batch lb;
        take_batch(t, wall_ms(), kPostSamples, lb);
        int conjSent = 0, manSent = 0;
        for (const Sample& x : lb.samples) { if (x.uid == 31000) ++conjSent; if (x.uid == 31001) ++manSent; }
        rep += std::string(",\"missingKeeps\":") + (missingKeeps ? "true" : "false") + ",\"loading\":{\"held\":" + std::to_string(heldLoading) +
               ",\"uploadsWait\":" + (uploadsWait ? "true" : "false") + ",\"conjureSent\":" + std::to_string(conjSent) + ",\"manSent\":" + std::to_string(manSent) + "}}";
    }

    // 3. the script of scenes, sampled and sent as the reading and talking threads do
    const Json* steps = script.get("steps");
    if (!steps || steps->kind != Json::Array || steps->items.empty()) { report = rep + ",\"error\":\"no steps\"}"; return 2; }
    long long lastT = 0;
    for (const Json& st : steps->items) lastT = std::max(lastT, jn(&st, "t", 0));
    const long long base = wall_ms() - lastT - 5000;
    Session s; s.id = new_session_id(); s.world = world;
    std::size_t cap = kPostSamples;
    std::string posts;
    int postN = 0, postFail = 0;
    long long lastPost = LLONG_MIN / 2;
    SceneView last;
    auto send = [&]() {
        Batch b;
        if (!take_batch(s, wall_ms(), cap, b)) return;
        lastPost = tick_ms();
        const http::Response r = post(net, kSightingsPath, body_of(b));
        const Outcome o = classify(r);
        const std::size_t n = b.samples.size(), m = b.presence.size();
        const bool done = settle(s, b, o, cap);
        if (o.got != Got::Ok) ++postFail;
        if (o.got == Got::Slow) Sleep((DWORD)std::min(o.waitMs, 5000LL));
        else if (o.got != Got::Ok && !done) Sleep((DWORD)g_backoffBaseMs);
        posts += std::string(postN++ ? "," : "") + "{\"status\":" + std::to_string(o.status) + ",\"got\":\"" + got_name(o.got) +
                 "\",\"samples\":" + std::to_string(n) + ",\"presence\":" + std::to_string(m) + ",\"kept\":" + (done ? "false" : "true") + "}";
    };
    auto scene_of = [&](const Json& st, bool threads) {
        SceneView v;
        v.ok = true; v.havePlayer = true;
        v.clock = jn(&st, "clock", -1);
        const Json* pl = st.get("player");
        if (pl && pl->kind == Json::Array && pl->items.size() >= 3) {
            v.px = std::atoi(pl->items[0].text.c_str()); v.py = std::atoi(pl->items[1].text.c_str()); v.plane = std::atoi(pl->items[2].text.c_str());
        }
        const Json* ns = st.get("npcs");
        if (ns && ns->kind == Json::Array)
            for (const Json& n : ns->items) {
                if (n.kind != Json::Array || n.items.size() < 6) continue;
                Npc e;
                e.id = std::atoi(n.items[0].text.c_str()); e.uid = std::atoi(n.items[1].text.c_str());
                e.x = std::atoi(n.items[2].text.c_str()); e.y = std::atoi(n.items[3].text.c_str()); e.plane = std::atoi(n.items[4].text.c_str());
                e.name = n.items[5].text;
                if (n.items.size() >= 7) e.target = std::atoi(n.items[6].text.c_str());
                if (n.items.size() >= 8 && n.items[7].kind == Json::Array)
                    for (const Json& c : n.items[7].items) e.splats.push_back(std::atoi(c.text.c_str()));
                if (n.items.size() >= 9) e.bar = std::atoi(n.items[8].text.c_str());
                v.npcs.push_back(std::move(e));
            }
        const Json* mv = threads ? st.get("threadMoves") : nullptr;   // where NPCs go in the threads' run only
        if (mv && mv->kind == Json::Object)
            for (std::size_t i = 0; i < mv->keys.size(); ++i) {
                const Json& to = mv->items[i];
                if (to.kind != Json::Array || to.items.size() < 2) continue;
                for (Npc& e : v.npcs) if (e.uid == std::atoi(mv->keys[i].c_str())) { e.x = std::atoi(to.items[0].text.c_str()); e.y = std::atoi(to.items[1].text.c_str()); }
            }
        if (injected >= 0) { Npc f; f.id = injected; f.uid = 32000; f.x = v.px + 1; f.y = v.py; f.plane = v.plane; f.name = "Follower"; v.npcs.push_back(f); }
        for (const Planted& x : planted) { Npc e; e.id = x.id; e.uid = x.uid; e.x = x.x; e.y = x.y; e.plane = 0; e.name = x.name; v.npcs.push_back(e); }
        v.namesIn = names_state() == 1;
        for (Npc& n : v.npcs) n.follower = not_the_maps(n.id, n.cfg, names_state());
        return v;
    };
    ClientTrack track1;   // what the reading thread knows of each NPC: combat, home, colour
    for (const Json& st : steps->items) {
        SceneView v = scene_of(st, false);
        if (jb(&st, "instance")) close_presence(s);
        else { track_pass(track1, v.npcs, v.clock, base + jn(&st, "t", 0)); feed(s, v, base + jn(&st, "t", 0)); }
        last = v;
        if (tick_ms() - lastPost >= g_postSpacingMs && post_wanted(s)) send();
        Sleep((DWORD)stepSleep);
    }
    close_presence(s); s.open = false;
    for (int guard = 0; guard < 200 && post_wanted(s); ++guard) {
        const long long wait = g_postSpacingMs - (tick_ms() - lastPost);
        if (wait > 0) Sleep((DWORD)wait);
        send();
    }
    rep += ",\"session\":\"" + s.id + "\",\"posts\":[" + posts + "],\"left\":{\"samples\":" + std::to_string(s.samples.size()) +
           ",\"presence\":" + std::to_string(s.presence.size()) + ",\"dropped\":" + std::to_string(s.dropped) + "},\"sent\":" + std::to_string(s.sent) +
           ",\"npcsSeen\":" + std::to_string(s.npcsSeen);
    if (!s.samples.empty() || !s.presence.empty()) good = false;

    // 4. the map around the last scene, the colours and the ground squares it gives
    const int prx = last.px >> 6, pry = last.py >> 6;
    Box box;
    std::unordered_map<long long, RegionInfo> regions;
    std::unordered_map<long long, Detail> details;
    {
        const int x0 = std::max(0, prx - kBoxHalf), x1 = prx + kBoxHalf, y0 = std::max(0, pry - kBoxHalf), y1 = pry + kBoxHalf;
        const std::wstring path = std::wstring(kRegionsPath) + L"?plane=" + std::to_wstring(last.plane) + L"&x0=" + std::to_wstring(x0) +
                                  L"&y0=" + std::to_wstring(y0) + L"&x1=" + std::to_wstring(x1) + L"&y1=" + std::to_wstring(y1);
        const http::Response r = get(net, path);
        std::vector<RegionRow> rows;
        const bool ok = r.ok && r.status == 200 && parse_regions(r.body, rows);
        if (ok) {
            box.ok = true; box.plane = last.plane; box.x0 = x0; box.y0 = y0; box.x1 = x1; box.y1 = y1;
            for (const RegionRow& x : rows) if (x.plane == last.plane) regions[rkey(x.plane, x.rx, x.ry)] = RegionInfo{ x.status, x.npcs, x.mapped, x.watched };
        } else good = false;
        std::string rr;
        for (const RegionRow& x : rows) rr += std::string(rr.empty() ? "" : ",") + "[" + std::to_string(x.rx) + "," + std::to_string(x.ry) + "," + std::to_string(x.status) +
                                             "," + std::to_string(x.npcs) + "," + std::to_string(x.mapped) + "]";
        rep += ",\"regions\":{\"status\":" + std::to_string(r.ok ? r.status : 0) + ",\"parsed\":" + (ok ? "true" : "false") + ",\"rows\":[" + rr + "]}";
    }
    {
        std::vector<long long> keys{ rkey(last.plane, prx, pry) };
        for (const Npc& n : last.npcs) {
            if (!counted(n)) continue;
            const long long k = rkey(n.plane, n.x >> 6, n.y >> 6);
            if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
        }
        std::string dd;
        for (long long k : keys) {
            const int plane = (int)(k >> 32), rx = (int)((k >> 16) & 0xFFFF), ry = (int)(k & 0xFFFF);
            const http::Response r = get(net, std::wstring(kRegionPath) + std::to_wstring(rx) + L"/" + std::to_wstring(ry) + L"/" + std::to_wstring(plane));
            Detail d;
            const bool ok = r.ok && ((r.status == 200 && parse_detail(r.body, d)) || r.status == 404);
            if (ok) { d.ok = true; details[k] = d; } else good = false;
            dd += std::string(dd.empty() ? "" : ",") + "{\"rx\":" + std::to_string(rx) + ",\"ry\":" + std::to_string(ry) + ",\"plane\":" + std::to_string(plane) +
                  ",\"status\":" + std::to_string(r.ok ? r.status : 0) + ",\"spawns\":" + std::to_string(d.spawns.size()) + ",\"mapped\":" + std::to_string(d.mapped) + "}";
        }
        rep += ",\"details\":[" + dd + "]";
        auto dl = [&](long long k) -> const Detail* { auto it = details.find(k); return it == details.end() ? nullptr : &it->second; };
        auto rl = [&](long long k) -> const RegionInfo* { auto it = regions.find(k); return it == regions.end() ? nullptr : &it->second; };
        std::string cols;
        for (const Npc& n : last.npcs) {
            const int rgb = counted(n) ? npc_colour(track1.uids[n.uid], n, dl) : -1;   // -1: left out (a follower or nameless)
            cols += std::string(cols.empty() ? "" : ",") + "[" + std::to_string(n.uid) + "," + std::to_string(n.id) + "," + std::to_string(rgb) + "]";
        }
        std::string sq;
        for (const auto& m : squares_for(last.px, last.py, last.plane, box, rl))
            sq += std::string(sq.empty() ? "" : ",") + "[" + std::to_string(m.gx) + "," + std::to_string(m.gy) + "," + std::to_string(m.gx2) + "," +
                  std::to_string(m.gy2) + "," + std::to_string(m.plane) + "," + std::to_string(m.rgb) + "]";
        rep += ",\"colours\":[" + cols + "],\"squares\":[" + sq + "]";
    }

    // 5. the export for the server import
    {
        const http::Response r = get(net, kExportPath, 64u << 20);
        long long spawns = 0;
        for (std::size_t p = r.body.find("\"key\""); p != std::string::npos; p = r.body.find("\"key\"", p + 5)) ++spawns;
        rep += ",\"export\":{\"status\":" + std::to_string(r.ok ? r.status : 0) + ",\"bytes\":" + std::to_string(r.body.size()) + ",\"spawns\":" + std::to_string(spawns) + "}";
        if (!r.ok || r.status != 200) good = false;
    }

    // 6. an account without the role: the site's answer as the access check reads it
    {
        const std::string other = script.str("deniedToken");
        if (!other.empty()) {
            Net n2{ ep, "Bearer " + other };
            const http::Response r = get(n2, kMePath);
            bool allowed = true; std::string role;
            const bool parsed = r.ok && r.status == 200 && parse_me(r.body, allowed, role);
            const Outcome o = classify(r);
            rep += ",\"denied\":{\"status\":" + std::to_string(r.ok ? r.status : 0) + ",\"got\":\"" + got_name(o.got) + "\",\"allowed\":" +
                   (parsed && allowed ? "true" : "false") + "}";
            if (parsed && allowed) good = false;
        }
    }

    // 7. the threads' own steps on a client of the test's own: the access check, the batches, the map around
    //    the client, the squares in view, the export, the layers handed to the overlay and the panel's state,
    //    fed the script's last 40 scenes as they come. Two parts, each with its own token so the stand-in can
    //    change its answers under it: A records with a square picked on the panel map and leans on the reads
    //    after each batch (its timer is long); B has recording off and only its timer to go by.
    {
        const std::uint32_t pid = 4242;
        std::vector<rtx::reader::OutlineNpcReq> lastBoxes;
        std::vector<overlay::GuideMark> lastAreas;
        int layerCalls = 0;
        std::map<int, int> colourNow;   // uid -> box colour last handed over (0 none)
        std::string timeline;           // [unix ms, uid, colour] for the watched uids, ["A"|"B", unix ms] at each part's start
        const std::string tokA = script.str("tokenA"), tokB = script.str("tokenB");
        const std::string pick = script.str("pick");
        g_testAuth = tokA.empty() ? net.auth : "Bearer " + tokA;
        g_layerSink = [&](std::uint32_t p, const std::vector<rtx::reader::OutlineNpcReq>& n, const std::vector<overlay::GuideMark>& a) {
            if (p != pid) return;
            lastBoxes = n; lastAreas = a; ++layerCalls;
            for (int uid : { 10, 14, 16 }) {
                int rgb = 0;
                for (const auto& b : n) if (b.uid == uid) rgb = b.rgb;
                if (colourNow[uid] == rgb) continue;
                colourNow[uid] = rgb;
                timeline += std::string(timeline.empty() ? "" : ",") + "[" + std::to_string(wall_ms()) + "," + std::to_string(uid) + "," + std::to_string(rgb) + "]";
            }
        };
        auto mark = [&](const char* part) { timeline += std::string(timeline.empty() ? "" : ",") + "[\"" + part + "\"," + std::to_string(wall_ms()) + "]"; };
        g_exportDir = std::filesystem::current_path() / L"npcmap-export";
        g_detailGapMs = 100;
        g_refreshMs = jn(&script, "refreshPartA", 5000);
        { std::lock_guard<std::mutex> lk(g_optMu); g_optLoaded = true; g_opts = Opts{ true, true, true }; }
        { std::lock_guard<std::mutex> lk(g_mu); g_net.lastPostTick = lastPost; }   // one sender per PC, as in the launcher
        Net tnet{ ep };
        auto access_now = [&]() {
            for (int i = 0; i < 20; ++i) {
                net_step(tnet);
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_access.a != Access::Checking) break;
            }
            std::lock_guard<std::mutex> lk(g_mu);
            return g_access.a;
        };
        const Access a = access_now();
        const std::size_t from = steps->items.size() > 40 ? steps->items.size() - 40 : 0;
        std::string askPick = pick;   // what the panel would send with each read
        auto pass_view = [&](const SceneView& v, bool inst) {
            (void)names_seen();                    // as the reading thread's pass
            (void)StateJson(pid, true, askPick);   // the panel asks once a second while it is on screen
            std::vector<long long> wanted;
            const long long tick = tick_ms();
            process_client(ClientRow{ pid, world, true }, v, inst, options(), tick, wall_ms(), wanted);
            end_pass({ pid }, options(), a, tick, std::move(wanted));
        };
        auto pass = [&](const Json& st) { pass_view(scene_of(st, true), jb(&st, "instance")); };
        auto colour = [&](int uid) { auto it = colourNow.find(uid); return it == colourNow.end() ? 0 : it->second; };

        // A: recording, the picked square fixed; the site turns the chicken's spawn mapped a while in
        mark("A");
        bool redA = false;
        for (std::size_t i = from; i < steps->items.size(); ++i) { pass(steps->items[i]); net_step(tnet); Sleep((DWORD)stepSleep); }
        for (int i = 0; i < 400; ++i) {   // standing on the last scene: up to 20 s
            if (i % 4 == 0) pass(steps->items.back());
            net_step(tnet);
            if (colour(14) == kRgbUnmapped) redA = true;
            if (redA && colour(14) == kRgbMapped && i > 20) break;
            Sleep(50);
        }
        Export();
        for (int i = 0; i < 60; ++i) {
            net_step(tnet);
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_export.state != 1) break;
        }
        pass(steps->items.back());
        const std::string stateA = StateJson(pid, true, askPick);
        std::string boxes, areas;
        for (const auto& b : lastBoxes) boxes += std::string(boxes.empty() ? "" : ",") + "[" + std::to_string(b.uid) + "," + std::to_string(b.rgb) + "]";
        for (const auto& m : lastAreas)
            areas += std::string(areas.empty() ? "" : ",") + "[" + std::to_string(m.gx) + "," + std::to_string(m.gy) + "," + std::to_string(m.gx2) + "," +
                     std::to_string(m.gy2) + "," + std::to_string(m.plane) + "," + std::to_string(m.rgb) + "]";

        // B: recording off, nothing picked; the site turns every spawn unmapped and only the timer reads again.
        //    The squares' data follows; NPCs that matched a mapped spawn stay green while they stay in view, and
        //    one that leaves view and comes back is judged afresh.
        g_refreshMs = jn(&script, "refreshPartB", 1500);
        { std::lock_guard<std::mutex> lk(g_optMu); g_opts = Opts{ false, true, true }; }
        askPick.clear();
        if (!tokB.empty()) g_testAuth = "Bearer " + tokB;
        const Access b = access_now();
        mark("B");
        const long long bStart = tick_ms(), bFor = jn(&script, "partBMs", 6000);
        while (tick_ms() - bStart < bFor) {
            pass(steps->items.back());
            for (int k = 0; k < 4; ++k) { net_step(tnet); Sleep(50); }
        }
        const std::string stateB0 = StateJson(pid, true, askPick);
        SceneView gone = scene_of(steps->items.back(), true);
        gone.npcs.erase(std::remove_if(gone.npcs.begin(), gone.npcs.end(), [](const Npc& n) { return n.uid == 14; }), gone.npcs.end());
        mark("gone");
        for (int k = 0; k < 2; ++k) { pass_view(gone, false); net_step(tnet); Sleep(50); }
        mark("back");
        for (int k = 0; k < 10; ++k) { pass(steps->items.back()); net_step(tnet); Sleep(50); }
        const std::string stateB = StateJson(pid, true, askPick);
        rep += std::string(",\"threads\":{\"access\":\"") + access_name(a) + "\",\"accessB\":\"" + access_name(b) + "\",\"layerCalls\":" + std::to_string(layerCalls) +
               ",\"boxes\":[" + boxes + "],\"areas\":[" + areas + "],\"state\":" + stateA + ",\"stateB0\":" + stateB0 + ",\"stateB\":" + stateB +
               ",\"timeline\":[" + timeline + "]}";
        // the client leaves: its layer is cleared and its session ends
        end_pass({}, options(), a, tick_ms(), {});
        rep += std::string(",\"afterLeave\":{\"boxes\":") + std::to_string(lastBoxes.size()) + ",\"areas\":" + std::to_string(lastAreas.size()) + "}";
        g_testAuth.clear(); g_layerSink = nullptr;
        if (a != Access::Allowed || b != Access::Allowed) good = false;
    }
    rep += ",\"postFailures\":" + std::to_string(postFail) + ",\"ok\":" + (good ? "true" : "false") + "}";
    report = rep;
    return good ? 0 : 1;
}

}  // namespace rtx::launcher::npcmap
