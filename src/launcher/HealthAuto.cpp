#include "HealthAuto.h"
#include "Cs2Browser.h"
#include "Process.h"
#include "../reader/Reader.h"
#include "../reader/HealthRun.h"
#include "../reader/CodeScan.h"
#include "../reader/BootLog.h"
#include "../reader/GameText.h"
#include "../cache/CacheReader.h"
#include "../shared/Log.h"

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace rtx::launcher::healthauto {
namespace {

constexpr ULONGLONG kTickMs    = 2000;      // readiness is looked at this often
constexpr ULONGLONG kSettleMs  = 10000;     // in world and booted for this long before the run
constexpr ULONGLONG kTimeoutMs = 180000;    // then the run goes ahead as incomplete
constexpr ULONGLONG kRecheckMs = 45000;     // a run with failing rows is followed by one this much later
constexpr ULONGLONG kRepeatMs  = 30000;     // a row failing again this long after its first failure repeats
constexpr int kRechecksMax     = 3;         // rechecks in a row while some failure has not repeated

struct Client {
    std::uint32_t pid = 0;
    bool fingerprinting = false, fingerprinted = false;
    std::string version, stamp, flavour;
    std::string trigger, why;         // the queued run; empty when none
    bool fresh = false;               // the queued run is for an exe or cache new to this PC
    ULONGLONG pendingMs = 0, readyMs = 0;
};

// The latest run as the user view needs it: the failing and minor rows with their features.
struct Judged {
    struct Bad { std::string id; std::vector<std::string> panels; };
    bool any = false;                 // a run with a game build
    bool complete = false;
    std::string version, stamp, cacheKey;
    std::vector<Bad> fails, minor;
};

// The recheck queued after a run with a failure that has not repeated yet.
struct Recheck { std::uint32_t pid = 0; ULONGLONG due = 0; std::string pins; int rounds = 0; };

std::mutex g_mu;
std::vector<Client> g_clients;
bool g_running = false, g_runFresh = false;
std::uint64_t g_seq = 0;
std::string g_result, g_lastTrigger;
ULONGLONG g_lastTickMs = 0;
Judged g_judged;
std::string g_origin;                                  // auto or manual: the run the latest one follows up
std::string g_streakBuild;                             // pid, version, stamp, cache of the streaks below
std::map<std::string, ULONGLONG> g_failSince;          // row -> its first failure in the current streak
std::set<std::string> g_repeated;                      // rows of the latest run whose failure repeated
Recheck g_recheck;
std::map<std::uint32_t, std::vector<std::pair<std::string, std::string>>> g_uses;   // page -> (feature, label)

Client* find_locked(std::uint32_t pid) {
    for (auto& c : g_clients) if (c.pid == pid) return &c;
    return nullptr;
}

// The first "key":"value" after `from` in a JSON text.
std::string json_field(const std::string& j, std::size_t from, const char* key) {
    const std::string k = std::string("\"") + key + "\":\"";
    const std::size_t at = j.find(k, from);
    if (at == std::string::npos) return {};
    const std::size_t b = at + k.size(), e = j.find('"', b);
    return e == std::string::npos ? std::string() : j.substr(b, e - b);
}

// The sampler's client version for a pid ("950-1"), empty until it has one.
std::string client_version(std::uint32_t pid) {
    const std::string j = rtx::reader::SamplesJson();
    const std::size_t at = j.find("\"pid\":" + std::to_string(pid) + ",");
    return at == std::string::npos ? std::string() : json_field(j, at, "client_version");
}

std::wstring exe_path(std::uint32_t pid) {
    for (const auto& p : rtx::launcher::process::ScanRsClients()) if (p.pid == pid) return p.path;
    return {};
}

// Cache revisions for the keys of a recorded fingerprint ("2/5=..,3=.."), in the order and form the
// reader records them, so the current cache can be matched against builds.txt.
std::string revs_like(const std::string& recorded) {
    std::string out;
    std::size_t at = 0;
    while (at < recorded.size()) {
        std::size_t e = recorded.find(',', at);
        if (e == std::string::npos) e = recorded.size();
        const std::string kv = recorded.substr(at, e - at);
        at = e + 1;
        const std::size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = kv.substr(0, eq);
        const std::size_t sl = key.find('/');
        int r = -1;
        if (sl == std::string::npos) {
            const rtx::cache::IndexFacts f = rtx::cache::IndexInfo(std::atoi(key.c_str()));
            r = f.open ? f.revision : -1;
        } else {
            r = rtx::cache::ArchiveRevision(std::atoi(key.substr(0, sl).c_str()), std::atoi(key.substr(sl + 1).c_str()));
        }
        out += (out.empty() ? "" : ",") + key + "=" + std::to_string(r);
    }
    return out;
}

// Exe and cache fingerprint of a client against builds.txt; queues a run when either is new or the
// build is not reviewed yet. Off the UI thread: it reads the exe on disk.
void fingerprint(std::uint32_t pid, std::string version) {
    const rtx::codescan::ExeFacts ef = rtx::codescan::Facts(exe_path(pid));
    char st[16]; std::snprintf(st, sizeof(st), "%08x", ef.stamp);
    std::string trigger, why;
    if (!ef.ok) {
        why = "exe not readable";
    } else {
        rtx::health::BuildState bs = rtx::health::BuildsLookup(version, st, ef.flavour, "");
        if (!bs.exeSeen) {
            trigger = "new exe"; why = version + " " + st + " not seen before";
        } else {
            bs = rtx::health::BuildsLookup(version, st, ef.flavour, revs_like(bs.prevRevs));
            if (!bs.known) { trigger = "cache update"; why = "cache revisions differ from the last run on " + version + " " + st; }
            else if (!bs.reviewed) { trigger = "new exe"; why = version + " " + st + " not reviewed yet (first seen " + bs.firstSeen + ")"; }
        }
    }
    const bool fresh = trigger == "cache update" || why.find("not seen before") != std::string::npos;
    std::lock_guard<std::mutex> lk(g_mu);
    Client* c = find_locked(pid);
    if (!c) return;
    c->fingerprinting = false; c->fingerprinted = true;
    c->version = version; c->stamp = st; c->flavour = ef.flavour;
    if (trigger.empty()) {
        rtx::log::Launcher("health: pid " + std::to_string(pid) + " on " + version + " " + st + (ef.ok ? " is a reviewed build, no automatic run" : ": " + why));
        return;
    }
    c->trigger = trigger; c->why = why; c->fresh = fresh; c->pendingMs = GetTickCount64(); c->readyMs = 0;
    rtx::log::Launcher("health: auto run queued (" + trigger + " " + st + "): " + why + "; runs once in world");
}

bool in_world(std::uint32_t pid) {
    for (const auto& p : rtx::reader::LastPresence()) if (p.pid == pid) return p.status == 30 && p.in_world;
    return false;
}

// The reader takes the trigger once it records it (ReaderHealthJson(pid, pins, trigger)).
template <class Reader>
std::string run_with(Reader reader, std::uint32_t pid, const std::string& pins, const std::string& trigger) {
    if constexpr (std::is_invocable_v<Reader, std::uint32_t, const std::string&, const std::string&>) return reader(pid, pins, trigger);
    else return reader(pid, pins);
}

std::string counts_of(const std::string& json) {
    rtx::health::JVal v;
    if (!rtx::health::ParseJson(json, v)) return "no result";
    const rtx::health::JVal* s = v.get("summary");
    const rtx::health::JVal* b = v.get("build");
    if (!s) return "no summary";
    return std::to_string(s->num("pass")) + " pass " + std::to_string(s->num("fail")) + " fail " + std::to_string(s->num("warn")) +
           " warn " + std::to_string(s->num("unchecked")) + " not checked" + (b ? " (" + v.str("version") + " " + b->str("stamp") + ")" : "");
}

std::string quoted(const std::string& s) { return "\"" + rtx::health::Escape(s) + "\""; }

std::string quoted_list(const std::vector<std::string>& v) {
    std::string o = "[";
    for (std::size_t i = 0; i < v.size(); ++i) o += (i ? "," : "") + quoted(v[i]);
    return o + "]";
}

std::string lower(std::string s) {
    for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    return s;
}

// The cache a run read, as a short key: its archive revisions hashed.
std::string cache_key(const rtx::health::JVal& run) {
    std::uint32_t h = 2166136261u;
    if (const rtx::health::JVal* c = run.get("cache"))
        if (const rtx::health::JVal* r = c->get("rev"))
            for (const auto& kv : r->o) for (char ch : kv.first + "=" + kv.second.s + ";") { h ^= (unsigned char)ch; h *= 16777619u; }
    char b[16]; std::snprintf(b, sizeof(b), "%08x", h);
    return b;
}

// The latest run's rows the user view reads, and whether each failure repeats: a row failing in a
// run 30 s or more after its first failure on the same build. A failure that has not repeated
// queues a recheck 45 s on. A failure the client state explains (a chatbox with no line, a region
// loading) passes or goes unchecked by then and never reaches the player.
void note_result_locked(std::uint32_t pid, const std::string& trigger, const std::string& pins, const std::string& json) {
    g_judged = Judged{};
    if (trigger != "recheck") g_origin = trigger == "manual" ? "manual" : "auto";
    rtx::health::JVal v;
    if (!rtx::health::ParseJson(json, v)) { g_repeated.clear(); g_recheck.pid = 0; return; }
    const rtx::health::JVal* b = v.get("build");
    g_judged.version = v.str("version");
    g_judged.stamp = b ? b->str("stamp") : std::string();
    g_judged.any = !g_judged.version.empty() || !g_judged.stamp.empty();
    g_judged.cacheKey = cache_key(v);
    if (const rtx::health::JVal* im = v.get("impact")) g_judged.complete = im->str("complete") == "true";
    else if (const rtx::health::JVal* cx = v.get("context")) g_judged.complete = cx->str("complete") == "true";
    if (const rtx::health::JVal* checks = v.get("checks")) {
        for (const auto& r : checks->a) {
            const long long ok = r.num("ok", 3);
            if (ok != 0 && ok != 2) continue;
            const std::string kind = r.str("kind");
            const bool minor = r.str("minor") == "true" || kind == "stale" || kind == "fallback";
            // a compiled value in use works as it is: not a break, and nothing to tell a player
            if ((ok == 2 && !minor) || kind == "fallback") continue;
            Judged::Bad bad;
            bad.id = r.str("id").empty() ? r.str("k") : r.str("id");
            if (const rtx::health::JVal* f = r.get("f"))
                for (const auto& x : f->a) {
                    const std::size_t c = x.s.find(": ");
                    const std::string p = c == std::string::npos ? x.s : x.s.substr(0, c);
                    if (!p.empty() && std::find(bad.panels.begin(), bad.panels.end(), p) == bad.panels.end()) bad.panels.push_back(p);
                }
            if (bad.panels.empty()) bad.panels.push_back("Other");
            (minor ? g_judged.minor : g_judged.fails).push_back(std::move(bad));
        }
    }
    const std::string build = std::to_string(pid) + "|" + g_judged.version + "|" + g_judged.stamp + "|" + g_judged.cacheKey;
    if (build != g_streakBuild) { g_streakBuild = build; g_failSince.clear(); g_recheck = Recheck{}; }
    const ULONGLONG now = GetTickCount64();
    std::set<std::string> failing;
    for (const auto& f : g_judged.fails) failing.insert(f.id);
    for (auto it = g_failSince.begin(); it != g_failSince.end();) it = failing.count(it->first) ? std::next(it) : g_failSince.erase(it);
    g_repeated.clear();
    std::string open;
    for (const auto& id : failing) {
        const auto ins = g_failSince.emplace(id, now);
        if (!ins.second && now - ins.first->second >= kRepeatMs) g_repeated.insert(id);
        else open += (open.empty() ? "" : ", ") + id;
    }
    if (!g_repeated.empty()) {
        std::string ids;
        for (const auto& id : g_repeated) ids += (ids.empty() ? "" : ", ") + id;
        rtx::log::Launcher("health: failing again " + std::to_string(kRepeatMs / 1000) + " s or more after the first failure: " + ids);
    }
    if (open.empty() || !g_judged.any) { g_recheck.pid = 0; g_recheck.rounds = 0; return; }
    if (g_recheck.rounds >= kRechecksMax) {
        g_recheck.pid = 0;
        rtx::log::Launcher("health: " + open + " failed once; " + std::to_string(kRechecksMax) + " rechecks made, no more on this build");
        return;
    }
    g_recheck.pid = pid; g_recheck.due = now + kRecheckMs; g_recheck.pins = pins; ++g_recheck.rounds;
    rtx::log::Launcher("health: " + open + " failed once; checking again in " + std::to_string(kRecheckMs / 1000) + " s");
}

// The label of the page use a feature name falls under, empty when no page uses it: the longest
// use name that is the feature name or its first words ("chat log" for "Chat log (packet lines)").
std::string use_label_locked(const std::string& feature) {
    const std::string n = lower(feature);
    std::size_t best = 0; std::string label;
    for (const auto& page : g_uses)
        for (const auto& u : page.second) {
            const std::string& t = u.first;
            if (t.empty() || t.size() <= best || t.size() > n.size() || n.compare(0, t.size(), t) != 0) continue;
            if (t.size() < n.size() && n[t.size()] != ' ' && n[t.size()] != ',' && n[t.size()] != '(') continue;
            best = t.size(); label = u.second.empty() ? feature : u.second;
        }
    return label;
}

// What the player is told about the latest run. state: reader (a row the whole reader stands on is
// broken: a feature named "Every..."), broken (a feature in use), quiet (broken, not in use), waiting
// (a failure that has not repeated yet), minor (older text or data only), ok. Only a repeated
// failure counts. banner: an automatic run found the reader or a feature in use broken. dot: the
// Health Check entry's mark, red for what the banner tells, amber for a break nothing uses. key: the
// game build, its cache and what the banner names, so a dismissed banner stays dismissed until one
// of them changes.
std::string user_json_locked() {
    if (!g_judged.any) return "null";
    std::vector<std::string> used, quiet, waiting, minor;
    auto add = [](std::vector<std::string>& v, const std::string& s) { if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s); };
    bool reader = false;
    for (const auto& r : g_judged.fails) {
        const bool repeated = g_repeated.count(r.id) != 0;
        for (const auto& p : r.panels) {
            if (!repeated) { add(waiting, p); continue; }
            if (p.rfind("Every", 0) == 0) { reader = true; continue; }
            const std::string label = use_label_locked(p);
            if (!label.empty()) add(used, label); else add(quiet, p);
        }
    }
    for (const auto& r : g_judged.minor) for (const auto& p : r.panels) add(minor, p);
    const char* state = reader ? "reader" : !used.empty() ? "broken" : !quiet.empty() ? "quiet" : !waiting.empty() ? "waiting" : !minor.empty() ? "minor" : "ok";
    const bool banner = g_origin == "auto" && (reader || !used.empty());
    const char* dot = reader || !used.empty() ? "red" : !quiet.empty() ? "amber" : "";
    std::vector<std::string> named = used;
    std::sort(named.begin(), named.end());
    std::string what = reader ? std::string("reader") : std::string();
    for (const auto& s : named) what += (what.empty() ? "" : ",") + s;
    const long long recheckIn = g_recheck.pid ? (long long)(g_recheck.due > GetTickCount64() ? (g_recheck.due - GetTickCount64() + 999) / 1000 : 0) : -1;
    return std::string("{\"state\":\"") + state + "\",\"origin\":" + quoted(g_origin) + ",\"banner\":" + (banner ? "true" : "false") +
           ",\"dot\":\"" + dot + "\",\"features\":" + quoted_list(used) + ",\"quiet\":" + quoted_list(quiet) +
           ",\"waiting\":" + quoted_list(waiting) + ",\"minor\":" + quoted_list(minor) +
           ",\"complete\":" + (g_judged.complete ? "true" : "false") + ",\"recheckIn\":" + std::to_string(recheckIn) +
           ",\"key\":" + quoted(g_judged.version + "|" + g_judged.stamp + "|" + g_judged.cacheKey + "|" + what) + "}";
}

// The script export game text is rebuilt from (GameText.h). Needed when no table matches the game's
// scripts and the export is behind the cache; started like the automatic run, once a client is in
// world with the companion booted and has settled (or three minutes on), at below normal priority,
// at most twice per cache generation.
struct ExportJob { std::uint64_t gen = ~0ull; int tries = 0; ULONGLONG needSince = 0, readySince = 0, lastStart = 0; };
ExportJob g_export;
constexpr ULONGLONG kExportRetryMs = 120000;

void export_tick(ULONGLONG now) {
    const rtx::gametext::State st = rtx::gametext::Latest();
    const bool need = st.judged && !st.current && !st.exportRunning && !st.exportBehind.empty();
    if (!need) { g_export.needSince = 0; g_export.readySince = 0; return; }
    if (g_export.gen != st.gen) { g_export.gen = st.gen; g_export.tries = 0; g_export.lastStart = 0; }
    if (!g_export.needSince) g_export.needSince = now;
    if (g_export.tries >= 2 || (g_export.lastStart && now - g_export.lastStart < kExportRetryMs)) return;
    bool any = false, ready = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& c : g_clients) {
            any = true;
            if (!ready && in_world(c.pid) && rtx::bootlog::Read(c.pid).found) ready = true;
        }
    }
    if (!any) return;   // no client page to translate it
    if (!ready) g_export.readySince = 0;
    else if (!g_export.readySince) g_export.readySince = now;
    const bool settled = g_export.readySince && now - g_export.readySince >= kSettleMs;
    if (!settled && now - g_export.needSince < kTimeoutMs) return;
    ++g_export.tries;
    g_export.lastStart = now;
    rtx::log::Launcher("game text: " + std::to_string(st.changed.size()) + " of " + std::to_string(st.sources) + " scripts changed under the " + st.table +
                       " table; starting the script export (" + st.exportBehind + ")" + (settled ? "" : "; not settled in world after 3 min"));
    std::thread([] {
        const std::string r = cs2browser::StartExtract(true);
        rtx::health::JVal v;
        const std::string err = rtx::health::ParseJson(r, v) ? v.str("err") : std::string();
        rtx::gametext::NoteExport(err);
        if (!err.empty()) rtx::log::Launcher("game text: the script export did not start: " + err);
    }).detach();
}

}  // namespace

void ClientAttached(std::uint32_t pid) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (find_locked(pid)) return;
    Client c; c.pid = pid;
    g_clients.push_back(c);
}

void ClientGone(std::uint32_t pid) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_uses.erase(pid);
    if (g_recheck.pid == pid) g_recheck.pid = 0;
    for (auto it = g_clients.begin(); it != g_clients.end(); ++it)
        if (it->pid == pid) { g_clients.erase(it); return; }
}

void CacheChanged(std::uint64_t generation) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& c : g_clients) {
        if (!c.fingerprinted) continue;   // the fingerprint, once done, sees the new cache
        c.trigger = "cache update"; c.why = "cache generation " + std::to_string(generation); c.fresh = true;
        c.pendingMs = GetTickCount64(); c.readyMs = 0;
        rtx::log::Launcher("health: auto run queued (cache update " + c.stamp + "): " + c.why + "; runs once in world");
    }
}

void Tick() {
    const ULONGLONG now = GetTickCount64();
    if (now - g_lastTickMs < kTickMs) return;
    g_lastTickMs = now;
    export_tick(now);
    std::vector<std::pair<std::uint32_t, std::string>> toFingerprint;
    std::uint32_t duePid = 0;
    std::string dueTrigger, dueWhy, duePins = "{}";
    bool dueFresh = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_running) return;
        for (auto& c : g_clients) {
            if (!c.fingerprinted) {
                if (c.fingerprinting) continue;
                const std::string v = client_version(c.pid);
                if (v.empty()) continue;
                c.fingerprinting = true;
                toFingerprint.emplace_back(c.pid, v);
                continue;
            }
            if (c.trigger.empty() || duePid) continue;
            // in world with the companion booted, then a settle so the live rows are not unchecked
            bool ready = in_world(c.pid) && rtx::bootlog::Read(c.pid).found;
            if (!ready) c.readyMs = 0;
            else if (!c.readyMs) c.readyMs = now;
            const bool settled = c.readyMs && now - c.readyMs >= kSettleMs;
            const bool timedOut = now - c.pendingMs >= kTimeoutMs;
            if (!settled && !timedOut) continue;
            duePid = c.pid; dueTrigger = c.trigger; dueFresh = c.fresh;
            dueWhy = c.why + (settled ? "" : "; not in world after 3 min, run incomplete");
            c.trigger.clear(); c.why.clear(); c.fresh = false; c.readyMs = 0;
        }
        // the recheck: due 45 s after the run, once the client is in world with the companion booted
        // (a logged-out client leaves its live rows unchecked: that clears a failure, never confirms it)
        if (!duePid && g_recheck.pid && now >= g_recheck.due) {
            const bool ready = in_world(g_recheck.pid) && rtx::bootlog::Read(g_recheck.pid).found;
            if (ready || now - g_recheck.due >= kTimeoutMs) {
                duePid = g_recheck.pid; dueTrigger = "recheck"; duePins = g_recheck.pins;
                dueWhy = std::string("rows that failed once") + (ready ? "" : "; not in world");
                g_recheck.pid = 0;
            }
        }
    }
    for (const auto& f : toFingerprint) std::thread(fingerprint, f.first, f.second).detach();
    if (duePid) {
        rtx::log::Launcher("health: auto run (" + dueTrigger + "): " + dueWhy);
        Start(duePid, duePins, dueTrigger, dueFresh);
    }
}

std::uint64_t Start(std::uint32_t pid, const std::string& pinsJson, const std::string& trigger, bool fresh) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_running) return g_seq;
        g_running = true; g_runFresh = fresh && trigger != "manual" && trigger != "recheck";
        g_lastTrigger = trigger;
        if (trigger != "recheck" && g_recheck.pid == pid) g_recheck.pid = 0;   // this run reads the rows again
    }
    std::thread([pid, pinsJson, trigger] {
        std::string out;
        try {
            out = run_with([](auto&&... a) -> decltype(rtx::reader::ReaderHealthJson(a...)) { return rtx::reader::ReaderHealthJson(a...); },
                           pid, pinsJson, trigger);
        } catch (const std::exception& e) { rtx::log::Launcher(std::string("[health] ") + e.what()); }
        rtx::log::Launcher("health: " + trigger + " run done: " + counts_of(out));
        std::lock_guard<std::mutex> lk(g_mu);
        g_result = std::move(out);
        ++g_seq;
        g_running = false; g_runFresh = false;
        note_result_locked(pid, trigger, pinsJson, g_result);
    }).detach();
    std::lock_guard<std::mutex> lk(g_mu);
    return g_seq;
}

std::string PollJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    return std::string("{\"running\":") + (g_running ? "true" : "false") + ",\"seq\":" + std::to_string(g_seq) +
           ",\"run\":" + (g_result.empty() ? std::string("null") : g_result) + "}";
}

std::string LatestJson(std::uint64_t since) {
    std::lock_guard<std::mutex> lk(g_mu);
    std::string pending = "null";
    for (const auto& c : g_clients) {
        if (c.trigger.empty()) continue;
        pending = "{\"pid\":" + std::to_string(c.pid) + ",\"trigger\":" + quoted(c.trigger) + ",\"why\":" + quoted(c.why) +
                  ",\"version\":" + quoted(c.version) + ",\"stamp\":" + quoted(c.stamp) + ",\"fresh\":" + (c.fresh ? "true" : "false") + "}";
        break;
    }
    return "{\"seq\":" + std::to_string(g_seq) + ",\"running\":" + (g_running ? "true" : "false") +
           ",\"trigger\":" + quoted(g_lastTrigger) + ",\"fresh\":" + (g_runFresh ? "true" : "false") + ",\"pending\":" + pending +
           ",\"user\":" + user_json_locked() +
           ",\"run\":" + ((g_seq != since && !g_result.empty()) ? g_result : std::string("null")) + "}";
}

void SetUses(std::uint32_t pid, const std::string& usesJson) {
    rtx::health::JVal v;
    std::vector<std::pair<std::string, std::string>> uses;
    if (rtx::health::ParseJson(usesJson, v) && v.t == rtx::health::JVal::Obj)
        for (const auto& kv : v.o) {
            if (uses.size() >= 800) break;
            if (kv.first.empty() || kv.first.size() > 120 || kv.second.s.size() > 120) continue;
            uses.emplace_back(lower(kv.first), kv.second.s);
        }
    std::lock_guard<std::mutex> lk(g_mu);
    g_uses[pid] = std::move(uses);
}

std::string SummaryText(const std::string& name) {
    std::string json;
    if (name.empty()) { std::lock_guard<std::mutex> lk(g_mu); json = g_result; }
    else json = rtx::health::HistoryRead(name);
    if (json.empty()) return "no health run yet\n";
    return rtx::health::SummaryText(json);
}

}  // namespace rtx::launcher::healthauto
