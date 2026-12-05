#include "GameText.h"
#include "Pins.h"
#include "Cs2Fresh.h"
#include "HealthRun.h"
#include "../cache/CacheReader.h"
#include "../shared/Log.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace rtx::gametext {
namespace {

using rtx::health::JVal;

constexpr ULONGLONG kRawAfterMs = 180000;   // no canonical script hashes this long: compare the raw ones
constexpr ULONGLONG kRejudgeMs  = 10000;    // a judgement that could not be made is tried again after this
constexpr ULONGLONG kLeaseMs    = 120000;   // a page's turn to rebuild, renewed while it keeps asking
constexpr std::size_t kMaxTable = 32u << 20;

std::mutex g_mu;
std::wstring g_bundled;
bool (*g_exportProbe)() = nullptr;
State g_state;                              // the last judgement
bool g_have = false, g_judging = false, g_saving = false;
std::uint64_t g_gen = ~0ull;
long long g_metaAt = -1, g_cacheStateAt = -1, g_builtAt = -1, g_translatorAt = -1;   // write times the last judgement saw
ULONGLONG g_judgedMs = 0, g_waitSince = 0;
std::string g_failExport, g_failure;        // the export a rebuild failed on, and why
std::string g_exportNote;
std::set<std::string> g_rejected;           // saved tables (stamps) that did not load in the page
std::uint32_t g_leasePid = 0;
ULONGLONG g_leaseUntil = 0;
std::string g_paramsFor, g_params;          // the struct dump's param types, and the export date they are from

std::wstring UserDir() {
    wchar_t up[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH)) return {};
    return std::wstring(up) + L"\\RuneToolsX";
}
std::wstring ExportDir() { const std::wstring u = UserDir(); return u.empty() ? u : u + L"\\cs2"; }

std::wstring ExeDir() {
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    const std::size_t sl = s.find_last_of(L"\\/");
    return sl == std::wstring::npos ? std::wstring() : s.substr(0, sl);
}

bool Exists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::string ReadAll(const std::wstring& p) {
    if (p.empty()) return {};
    std::ifstream f(p.c_str(), std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

long long WriteTime(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (p.empty() || !GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return 0;
    return ((long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
}

bool WriteAtomic(const std::wstring& p, const std::string& body) {
    const std::wstring tmp = p + L".tmp";
    {
        std::ofstream f(tmp.c_str(), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(body.data(), (std::streamsize)body.size());
        if (!f.flush()) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

std::string StampOf(const std::string& js) {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : js) { h ^= c; h *= 16777619u; }
    char b[48];
    std::snprintf(b, sizeof(b), "%08x-%zu", h, js.size());
    return b;
}

std::string Quoted(const std::string& s) { return "\"" + rtx::health::Escape(s) + "\""; }

std::string IntList(const std::vector<int>& v) {
    std::string o = "[";
    for (std::size_t i = 0; i < v.size(); ++i) o += (i ? "," : "") + std::to_string(v[i]);
    return o + "]";
}

std::string NowIso() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_s(&tm, &t);
    char b[32];
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return b;
}

std::wstring BundledPath() {
    std::wstring p;
    { std::lock_guard<std::mutex> lk(g_mu); p = g_bundled; }
    if (!p.empty() && Exists(p)) return p;
    const std::wstring dir = ExeDir();
    if (Exists(dir + L"\\core\\rtx-gametext.js")) return dir + L"\\core\\rtx-gametext.js";
    if (Exists(dir + L"\\..\\..\\ui-assets\\core\\rtx-gametext.js")) return dir + L"\\..\\..\\ui-assets\\core\\rtx-gametext.js";
    return {};
}

// The translator beside the bundled table (core/rtx-gametext-gen.js): a table it did not build is
// rebuilt, so ops a newer one handles are not left out by an older table that still matches the
// scripts. Empty when it cannot be read (no check then).
std::wstring TranslatorPath() {
    const std::wstring b = BundledPath();
    const std::size_t sl = b.find_last_of(L"\\/");
    return sl == std::wstring::npos ? std::wstring() : b.substr(0, sl) + L"\\rtx-gametext-gen.js";
}
std::string TranslatorStamp() {
    const std::string gen = ReadAll(TranslatorPath());
    return gen.empty() ? std::string() : StampOf(gen);
}

// One script against the fingerprint a table was built from: the canonical hash when both carry one
// (it ignores the opcode renumbering of every build), else the raw one when `raw` allows it.
enum Cmp { kSame, kDiffers, kUnknown };
Cmp Compare(const std::string& rec, const std::string& now, bool raw) {
    if (rec.empty() || now.empty()) return rec == now ? kSame : kDiffers;   // absent both times, or added or gone
    const std::string rc = rtx::pins::Field(rec, "c"), nc = rtx::pins::Field(now, "c");
    if (!rc.empty() && !nc.empty()) return rc == nc ? kSame : kDiffers;
    if (!rc.empty() && !raw) return kUnknown;
    return rtx::pins::Field(rec, "h") == rtx::pins::Field(now, "h") ? kSame : kDiffers;
}

struct Table {
    bool ok = false;
    std::string why, made, from, stamp;
    std::map<int, std::string> sources;    // script id -> fingerprint when built
    std::vector<std::string> coverage;
    std::vector<Gap> gaps;
};

Table ReadSaved() {
    Table t;
    const std::wstring dir = Dir();
    const std::string mj = ReadAll(dir.empty() ? dir : dir + L"\\built.json");
    if (mj.empty()) { t.why = "none built yet"; return t; }
    JVal v;
    if (!rtx::health::ParseJson(mj, v) || v.t != JVal::Obj || v.num("v") != 1) { t.why = "built.json not readable"; return t; }
    const std::string js = ReadAll(dir + L"\\rtx-gametext.js");
    t.stamp = StampOf(js);
    if (js.empty() || t.stamp != v.str("stamp")) { t.why = "the table file does not match built.json"; return t; }
    const std::string translator = TranslatorStamp();
    if (!translator.empty() && v.str("translator") != translator) { t.why = "another version of the translator built it"; return t; }
    t.made = v.str("made");
    t.from = v.str("export");
    if (const JVal* s = v.get("sources")) for (const auto& kv : s->o) t.sources[std::atoi(kv.first.c_str())] = kv.second.s;
    if (t.sources.empty()) { t.why = "built.json names no scripts"; return t; }
    if (const JVal* c = v.get("coverage")) for (const auto& x : c->a) t.coverage.push_back(x.s);
    if (const JVal* g = v.get("gaps")) {
        for (const auto& root : g->o) {
            for (const auto& k : root.second.o) {
                Gap gp; gp.root = root.first; gp.key = k.first;
                for (const auto& c : k.second.a) gp.causes.push_back(c.s);
                t.gaps.push_back(std::move(gp));
            }
        }
    }
    t.ok = true;
    return t;
}

// The table's own record of what has no text: "unsupported: { buff: {...}, item: {...} }".
void ParseUnsupported(const std::string& js, std::vector<Gap>& out) {
    static const std::string key = "unsupported: {";
    std::size_t at = js.rfind(key);
    if (at == std::string::npos) return;
    at += key.size();
    for (;;) {
        while (at < js.size() && (js[at] == ' ' || js[at] == ',')) ++at;
        if (at >= js.size() || js[at] == '}') return;
        const std::size_t colon = js.find(':', at), open = js.find('{', at);
        if (colon == std::string::npos || open == std::string::npos || open < colon) return;
        std::string root = js.substr(at, colon - at);
        while (!root.empty() && root.back() == ' ') root.pop_back();
        std::size_t e = open;
        int depth = 0;
        bool str = false;
        for (; e < js.size(); ++e) {
            const char c = js[e];
            if (str) { if (c == '\\') ++e; else if (c == '"') str = false; }
            else if (c == '"') str = true;
            else if (c == '{') ++depth;
            else if (c == '}' && --depth == 0) break;
        }
        if (e >= js.size()) return;
        JVal v;
        if (rtx::health::ParseJson(js.substr(open, e - open + 1), v))
            for (const auto& kv : v.o) { Gap g; g.root = root; g.key = kv.first; g.why = kv.second.s; out.push_back(std::move(g)); }
        at = e + 1;
    }
}

// The bundled table: built from the scripts its pins record.
Table ReadBundled() {
    Table t;
    for (const auto& l : *rtx::pins::Lines())
        if (l.kind == "script" && l.features.find("rtx-gametext.js") != std::string::npos) t.sources[std::atoi(l.key.c_str())] = l.expect;
    const std::string js = ReadAll(BundledPath());
    std::size_t at = 0;
    while ((at = js.find("// Coverage, ", at)) != std::string::npos) {
        const std::size_t e = js.find('\n', at);
        t.coverage.push_back(js.substr(at + 13, (e == std::string::npos ? js.size() : e) - at - 13));
        at = e == std::string::npos ? js.size() : e;
    }
    ParseUnsupported(js, t.gaps);
    if (t.sources.empty()) t.why = "the pins record none of its scripts";
    t.ok = !t.sources.empty();
    return t;
}

// Asked outside the module's lock; the probe itself never waits.
bool ExportRunning() {
    bool (*probe)() = nullptr;
    { std::lock_guard<std::mutex> lk(g_mu); probe = g_exportProbe; }
    return probe && probe();
}

// known.json: the gaps accepted as they are (root -> key -> causes), written when a table is rebuilt
// while the bundled one still matches the scripts (the gaps it shipped with) and when a build is
// marked reviewed.
using Known = std::map<std::string, std::map<std::string, std::vector<std::string>>>;
Known ReadKnown() {
    Known k;
    const std::wstring dir = Dir();
    JVal v;
    if (dir.empty() || !rtx::health::ParseJson(ReadAll(dir + L"\\known.json"), v) || v.t != JVal::Obj) return k;
    if (const JVal* g = v.get("gaps"))
        for (const auto& root : g->o)
            for (const auto& key : root.second.o) {
                auto& c = k[root.first][key.first];
                for (const auto& x : key.second.a) c.push_back(x.s);
                std::sort(c.begin(), c.end());
            }
    return k;
}

bool WriteKnown(const State& s, const char* from) {
    std::map<std::string, std::string> roots;   // root -> "key":[causes],...
    for (const auto& g : s.gaps) {
        if (g.causes.empty()) continue;   // a table that names no causes cannot be the reference
        std::string causes;
        for (const auto& c : g.causes) causes += (causes.empty() ? "" : ",") + Quoted(c);
        std::string& r = roots[g.root];
        r += (r.empty() ? "" : ",") + Quoted(g.key) + ":[" + causes + "]";
    }
    for (const auto& line : s.coverage) {   // a root with no gaps is recorded empty
        const std::size_t c = line.find(": ");
        if (c != std::string::npos) roots.emplace(line.substr(0, c), std::string());
    }
    std::string gaps;
    for (const auto& kv : roots) gaps += (gaps.empty() ? "" : ",") + Quoted(kv.first) + ":{" + kv.second + "}";
    const std::wstring dir = Dir();
    if (dir.empty()) return false;
    CreateDirectoryW(UserDir().c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    return WriteAtomic(dir + L"\\known.json", "{\"v\":1,\"from\":" + Quoted(from) + ",\"date\":" + Quoted(NowIso()) + ",\"gaps\":{" + gaps + "}}\n");
}

void ExportFacts(State& s) {
    const std::wstring dir = ExportDir();
    if (ExportRunning()) { s.exportRunning = true; s.exportBehind = "the script export is running"; }
    const std::string meta = ReadAll(dir.empty() ? dir : dir + L"\\meta.json");
    JVal mv;
    if (meta.empty() || !rtx::health::ParseJson(meta, mv) || mv.t != JVal::Obj) { if (s.exportBehind.empty()) s.exportBehind = "no script export yet"; return; }
    s.exportOk = true;
    s.exportDate = mv.str("date");
    if (const JVal* f = mv.get("failed")) for (const auto& x : f->a) s.exportFailed.push_back(std::atoi(x.s.c_str()));
    if (s.exportRunning) return;
    const rtx::cs2fresh::Fresh fr = rtx::cs2fresh::Check(s.exportDate, ReadAll(dir + L"\\cache_state.json"));
    s.exportBehind = fr.cacheScripts < 0 ? std::string("the cache is not readable") : rtx::cs2fresh::Why(fr, std::atoi(mv.str("total").c_str()));
}

// The struct dump's param ids by the kind of value they hold, {"str":[..],"int":[..]}; "null" without a dump.
std::string ParamTypes() {
    const std::wstring dir = ExportDir();
    const std::string text = ReadAll(dir.empty() ? dir : dir + L"\\structs.json");
    if (text.empty()) return "null";
    std::set<int> strs, ints;
    const std::size_t n = text.size();
    std::size_t i = 0;
    auto ws = [&] { while (i < n && (text[i] == ' ' || text[i] == '\n' || text[i] == '\r' || text[i] == '\t')) ++i; };
    auto skipString = [&](std::string* out) {   // at the opening quote; false when it does not close
        ++i;
        while (i < n && text[i] != '"') {
            if (text[i] == '\\') ++i;
            if (out && i < n) out->push_back(text[i]);
            ++i;
        }
        if (i >= n) return false;
        ++i;
        return true;
    };
    while (i < n) {
        if (text[i] != '"') { ++i; continue; }
        std::string key;
        if (!skipString(&key)) break;
        if (key != "ints" && key != "strs") continue;
        ws();
        if (i >= n || text[i] != ':') continue;
        ++i; ws();
        if (i >= n || text[i] != '[') continue;
        ++i;
        std::set<int>& into = key == "strs" ? strs : ints;
        for (;;) {   // [[param, value], ...]
            ws();
            if (i >= n) break;
            if (text[i] == ']') { ++i; break; }
            if (text[i] == ',') { ++i; continue; }
            if (text[i] != '[') break;
            ++i; ws();
            char* end = nullptr;
            const long k = std::strtol(text.c_str() + i, &end, 10);
            if (end == text.c_str() + i) break;
            into.insert((int)k);
            i = (std::size_t)(end - text.c_str());
            ws();
            if (i < n && text[i] == ',') ++i;
            ws();
            if (i < n && text[i] == '"') { if (!skipString(nullptr)) break; }
            else while (i < n && text[i] != ']') ++i;
            ws();
            if (i < n && text[i] == ']') ++i;
        }
    }
    auto list = [](const std::set<int>& s) {
        std::string o = "[";
        for (int v : s) o += (o.size() > 1 ? "," : "") + std::to_string(v);
        return o + "]";
    };
    return "{\"str\":" + list(strs) + ",\"int\":" + list(ints) + "}";
}

// Writes a rebuilt table and what it was built from; empty when written, else why not.
std::string Write(const std::string& js, const std::string& exportDate, const std::vector<int>& sources, const std::string& stamp,
                  const std::string& coverage, const std::string& gaps, int translated) {
    State e;
    ExportFacts(e);
    if (!e.exportOk || e.exportDate != exportDate) return "the script export changed while the page translated it";
    if (!e.exportBehind.empty()) return "the script export is behind the cache (" + e.exportBehind + ")";
    std::string src;
    for (int id : sources) {
        const std::string fp = rtx::cache::PinFingerprint("script", std::to_string(id), "");
        if (fp == "?") return "the cache is not readable";
        src += (src.empty() ? "" : ",") + Quoted(std::to_string(id)) + ":" + Quoted(fp);
    }
    const std::wstring dir = Dir();
    if (dir.empty()) return "no user folder";
    CreateDirectoryW(UserDir().c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    if (!WriteAtomic(dir + L"\\rtx-gametext.js", js)) return "the table could not be written";
    const std::string built = "{\"v\":1,\"made\":" + Quoted(NowIso()) + ",\"export\":" + Quoted(exportDate) + ",\"stamp\":" + Quoted(stamp) +
                              ",\"translator\":" + Quoted(TranslatorStamp()) +
                              ",\"translated\":" + std::to_string(translated) + ",\"coverage\":" + coverage + ",\"gaps\":" + gaps +
                              ",\n\"sources\":{" + src + "}}\n";
    if (!WriteAtomic(dir + L"\\built.json", built)) return "built.json could not be written";
    return {};
}

// What the launcher did about the table, from the module's memory.
void AddRuntime(State& s) {
    std::lock_guard<std::mutex> lk(g_mu);
    s.failure = (!g_failure.empty() && g_failExport == s.exportDate) ? g_failure : std::string();
    s.exportNote = g_exportNote;
    s.saving = g_saving;
}

std::string GapsText(const std::vector<Gap>& gaps, const std::string& root, bool known, int max) {
    std::string out;
    int n = 0, more = 0;
    for (const auto& g : gaps) {
        if (g.root != root || g.known != known) continue;
        if (n >= max) { ++more; continue; }
        std::string why;
        for (const auto& c : g.causes) why += (why.empty() ? "" : ", ") + c;
        if (why.empty()) why = g.why;
        const bool arm = !g.key.empty() && g.key[0] >= '0' && g.key[0] <= '9';
        out += (n++ ? "; " : "") + std::string(arm ? "arm " : "") + g.key + (why.empty() ? "" : " (" + why + ")");
    }
    if (more) out += "; +" + std::to_string(more) + " more";
    return out;
}

}  // namespace

std::wstring Dir() { const std::wstring u = UserDir(); return u.empty() ? u : u + L"\\gametext"; }

void SetBundled(const std::wstring& path) { std::lock_guard<std::mutex> lk(g_mu); g_bundled = path; }
void SetExportProbe(bool (*running)()) { std::lock_guard<std::mutex> lk(g_mu); g_exportProbe = running; }

State Judge(bool rawNow) {
    State s;
    s.gen = rtx::cache::CacheGeneration();
    ExportFacts(s);
    AddRuntime(s);
    const Table saved = ReadSaved(), bundled = ReadBundled();
    std::map<int, std::string> now;
    bool anyC = false;
    for (const Table* t : { &saved, &bundled }) {
        if (!t->ok) continue;
        for (const auto& kv : t->sources) {
            if (now.count(kv.first)) continue;
            const std::string fp = rtx::cache::PinFingerprint("script", std::to_string(kv.first), "");
            if (fp == "?") { s.waitWhy = "the cache is not readable"; return s; }
            if (!rtx::pins::Field(fp, "c").empty()) anyC = true;
            now[kv.first] = fp;
        }
    }
    bool raw = rawNow || anyC;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const ULONGLONG t = GetTickCount64();
        if (anyC) g_waitSince = 0;
        else if (!g_waitSince) g_waitSince = t;
        else if (t - g_waitSince >= kRawAfterMs) raw = true;
    }
    bool unknown = false;
    auto diff = [&](const Table& t, std::vector<int>& out) {
        for (const auto& kv : t.sources) {
            const Cmp c = Compare(kv.second, now[kv.first], raw);
            if (c == kUnknown) unknown = true;
            else if (c == kDiffers) out.push_back(kv.first);
        }
    };
    std::vector<int> savedChanged, bundledChanged;
    if (saved.ok) diff(saved, savedChanged);
    if (bundled.ok) diff(bundled, bundledChanged);
    if (unknown) { s.waitWhy = "the client's script operands are not known yet"; return s; }
    s.judged = true;
    bool rejected = false;
    { std::lock_guard<std::mutex> lk(g_mu); rejected = saved.ok && g_rejected.count(saved.stamp) > 0; }
    const bool savedUsable = saved.ok && !rejected;
    s.savedCurrent = savedUsable && savedChanged.empty();
    const bool bundledCurrent = bundled.ok && bundledChanged.empty();
    // the bundled table runs while it matches the scripts: a rebuild of the same scripts by an older
    // decompiler is no better than the table the app ships; else the rebuilt one, with the paths
    // through what changed off
    const bool useSaved = !bundledCurrent && savedUsable;
    const Table& t = useSaved ? saved : bundled;
    s.table = useSaved ? "saved" : "bundled";
    s.current = useSaved ? s.savedCurrent : bundledCurrent;
    s.changed = useSaved ? savedChanged : bundledChanged;
    s.bundledCurrent = bundledCurrent;
    s.sources = (int)t.sources.size();
    s.coverage = t.coverage;
    s.gaps = t.gaps;
    // a gap is known when known.json holds it for the same causes, else when the bundled table ships it
    const Known known = ReadKnown();
    std::set<std::string> shipped;
    for (const auto& g : bundled.gaps) shipped.insert(g.root + "\t" + g.key);
    for (auto& g : s.gaps) {
        g.known = shipped.count(g.root + "\t" + g.key) > 0;
        const auto r = known.find(g.root);
        if (r == known.end()) continue;
        const auto k = r->second.find(g.key);
        if (k == r->second.end()) continue;
        std::vector<std::string> c = g.causes;
        std::sort(c.begin(), c.end());
        g.known = c.empty() || c == k->second;   // the same path for another reason is new
    }
    s.made = saved.made;
    s.builtFrom = saved.from;
    s.stamp = saved.ok ? saved.stamp : std::string();
    if (!useSaved) s.savedWhy = !saved.ok ? saved.why : rejected ? "it did not load in the page" :
                                std::to_string(savedChanged.size()) + " of its scripts changed";
    return s;
}

State Latest() {
    const std::uint64_t gen = rtx::cache::CacheGeneration();
    const std::wstring ed = ExportDir(), gd = Dir();
    const long long metaAt = WriteTime(ed.empty() ? ed : ed + L"\\meta.json");
    const long long stateAt = WriteTime(ed.empty() ? ed : ed + L"\\cache_state.json");
    const long long builtAt = WriteTime(gd.empty() ? gd : gd + L"\\built.json");
    const long long translatorAt = WriteTime(TranslatorPath());
    const bool running = ExportRunning();
    State out;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const ULONGLONG t = GetTickCount64();
        const bool moved = !g_have || gen != g_gen || metaAt != g_metaAt || stateAt != g_cacheStateAt || builtAt != g_builtAt ||
                           translatorAt != g_translatorAt || running != g_state.exportRunning || (!g_state.judged && t - g_judgedMs >= kRejudgeMs);
        if (moved && !g_judging && !g_saving) {
            g_judging = true;
            std::thread([gen, metaAt, stateAt, builtAt, translatorAt] {
                State s = Judge(false);
                // the param types the page translates with, once a rebuild from this export is next
                std::string params;
                bool wantParams = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    wantParams = s.judged && !s.savedCurrent && s.exportOk && s.exportBehind.empty() && g_paramsFor != s.exportDate;
                }
                if (wantParams) params = ParamTypes();
                std::lock_guard<std::mutex> lk(g_mu);
                if (wantParams) { g_params = params; g_paramsFor = s.exportDate; }
                g_state = std::move(s);
                g_have = true; g_gen = gen; g_metaAt = metaAt; g_cacheStateAt = stateAt; g_builtAt = builtAt; g_translatorAt = translatorAt;
                g_judgedMs = GetTickCount64();
                g_judging = false;
            }).detach();
        }
        if (g_have) out = g_state;
    }
    AddRuntime(out);
    return out;
}

std::string PageJson(std::uint32_t pid) {
    const State s = Latest();
    bool translate = false, judging = false;
    std::string params = "null";
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const ULONGLONG t = GetTickCount64();
        judging = g_judging;
        if (pid && s.judged && !s.savedCurrent && s.exportOk && s.exportBehind.empty() && s.failure.empty() && !s.saving && !g_judging &&
            g_paramsFor == s.exportDate && (!g_leasePid || g_leasePid == pid || t >= g_leaseUntil)) {
            g_leasePid = pid; g_leaseUntil = t + kLeaseMs;
            translate = true;
            params = g_params.empty() ? std::string("null") : g_params;
        }
    }
    std::string o = "{\"judged\":" + std::string(s.judged ? "true" : "false") + ",\"judging\":" + (judging ? "true" : "false") +
                    ",\"wait\":" + Quoted(s.waitWhy) +
                    ",\"gen\":" + std::to_string(s.gen) + ",\"table\":" + Quoted(s.table) + ",\"current\":" + (s.current ? "true" : "false") +
                    ",\"stamp\":" + Quoted(s.table == "saved" ? s.stamp : std::string()) + ",\"changed\":" + IntList(s.changed) +
                    ",\"saving\":" + (s.saving ? "true" : "false") + ",\"failure\":" + Quoted(s.failure) +
                    ",\"export\":{\"ok\":" + (s.exportOk ? "true" : "false") + ",\"date\":" + Quoted(s.exportDate) +
                    ",\"behind\":" + Quoted(s.exportBehind) + ",\"running\":" + (s.exportRunning ? "true" : "false") +
                    ",\"failed\":" + IntList(s.exportFailed) + "}" +
                    ",\"translate\":" + (translate ? "true" : "false") + ",\"params\":" + params + "}";
    return o;
}

std::string SavedText() {
    const std::wstring dir = Dir();
    if (dir.empty()) return {};
    JVal v;
    if (!rtx::health::ParseJson(ReadAll(dir + L"\\built.json"), v) || v.t != JVal::Obj) return {};
    std::string js = ReadAll(dir + L"\\rtx-gametext.js");
    if (js.empty() || StampOf(js) != v.str("stamp")) return {};
    return js;
}

bool ExportScript(int id, std::string& text) {
    const std::wstring dir = ExportDir();
    if (dir.empty() || id < 0) return false;
    const std::wstring p = dir + L"\\scripts\\clientscript-" + std::to_wstring(id) + L".ts";
    if (!Exists(p)) return false;
    text = ReadAll(p);
    return true;
}

std::string Save(const std::string& js, const std::string& facts) {
    JVal f;
    if (!rtx::health::ParseJson(facts, f) || f.t != JVal::Obj) return "{\"err\":\"facts not readable\"}";
    const std::string exportDate = f.str("export");
    if (js.empty()) {
        const std::string err = f.str("error"), reject = f.str("reject");
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (!reject.empty()) g_rejected.insert(reject);
            if (!err.empty()) { g_failExport = exportDate; g_failure = err.substr(0, 400); }
            g_leasePid = 0;
            g_gen = ~0ull;   // judge again
        }
        rtx::log::Launcher("game text: " + (reject.empty() ? std::string() : "the rebuilt table " + reject + " did not load; ") +
                           (err.empty() ? std::string() : "rebuild from the export of " + exportDate + " failed: " + err));
        return "{\"ok\":true}";
    }
    if (js.size() > kMaxTable || js.find("window.GAME_TEXT") == std::string::npos) return "{\"err\":\"not a game text table\"}";
    std::vector<int> sources;
    if (const JVal* s = f.get("sources")) for (const auto& x : s->a) sources.push_back(std::atoi(x.s.c_str()));
    if (sources.empty() || sources.size() > 50000) return "{\"err\":\"no source scripts\"}";
    std::string coverage = "[";
    if (const JVal* c = f.get("report")) for (const auto& x : c->a) if (x.s.rfind("  ", 0) != 0) coverage += (coverage.size() > 1 ? "," : "") + Quoted(x.s);
    coverage += "]";
    std::string gaps = "{";
    if (const JVal* g = f.get("gaps")) {
        for (const auto& root : g->o) {
            std::string r;
            for (const auto& k : root.second.o) {
                std::string causes;
                for (const auto& c : k.second.a) causes += (causes.empty() ? "" : ",") + Quoted(c.s);
                r += (r.empty() ? "" : ",") + Quoted(k.first) + ":[" + causes + "]";
            }
            gaps += (gaps.size() > 1 ? "," : "") + Quoted(root.first) + ":{" + r + "}";
        }
    }
    gaps += "}";
    const int translated = (int)f.num("translated");
    const std::string stamp = StampOf(js);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_saving) return "{\"err\":\"a table is being written\"}";
        g_saving = true;
        g_leasePid = 0;
    }
    std::thread([js, exportDate, sources, stamp, coverage, gaps, translated] {
        const std::string why = Write(js, exportDate, sources, stamp, coverage, gaps, translated);
        rtx::log::Launcher(why.empty() ? "game text: table rebuilt from the script export of " + exportDate + " (" + std::to_string(sources.size()) +
                                             " scripts, " + stamp + ")"
                                       : "game text: rebuilt table not kept: " + why);
        if (why.empty()) {   // rebuilt while the bundled table still matches: its gaps are the ones the app shipped with
            const State j = Judge(true);
            if (j.judged && j.bundledCurrent && j.savedCurrent && WriteKnown(j, "bundled"))
                rtx::log::Launcher("game text: known gaps recorded from the bundled table's scripts");
        }
        std::lock_guard<std::mutex> lk(g_mu);
        g_saving = false;
        g_gen = ~0ull;   // judge again
    }).detach();
    return "{\"ok\":true,\"stamp\":" + Quoted(stamp) + "}";
}

void NoteExport(const std::string& err) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_exportNote = err;
}

void AcceptGaps() {
    std::thread([] {
        const State j = Judge(true);
        if (!j.judged || !WriteKnown(j, "review")) return;
        int n = 0;
        for (const auto& g : j.gaps) if (!g.causes.empty()) ++n;
        rtx::log::Launcher("game text: " + std::to_string(n) + " gaps of the " + j.table + " table accepted as known (build marked reviewed)");
        std::lock_guard<std::mutex> lk(g_mu);
        g_gen = ~0ull;   // judge again
    }).detach();
}

void Report(rtx::health::Run& run, const State& s) {
    using namespace rtx::health;
    const char* G = "Content";
    const std::string feats = "Game text: tooltip scripts";
    if (!s.judged) {
        Row& r = run.Add(G, "content.gametext", "Game text: table", kUnchecked, "UNVERIFIED: " + s.waitWhy, feats);
        r.need = s.waitWhy.find("operand") != std::string::npos ? "the game client attached" : "an open cache";
        return;
    }
    const std::string which = s.table == "saved" ? "rebuilt table (script export of " + s.builtFrom.substr(0, 10) + ")" : std::string("bundled table");
    run.Fact("gametext.table", s.table + (s.current ? "" : ", stale"));
    run.Fact("gametext.changed", IntList(s.changed));
    if (s.table == "saved") run.Fact("gametext.built", s.made + " " + s.stamp);
    if (s.current) {
        std::string d = which + " matches the game's scripts: " + std::to_string(s.sources) + " scripts unchanged";
        run.Add(G, "content.gametext", "Game text: table", kPass, d, feats, "the scripts it was built from", std::to_string(s.sources) + " unchanged");
    } else {
        std::string ids;
        for (std::size_t i = 0; i < s.changed.size() && i < 6; ++i) ids += (i ? ", " : "") + std::to_string(s.changed[i]);
        if (s.changed.size() > 6) ids += " and " + std::to_string(s.changed.size() - 6) + " more";
        std::string d = "FORMAT: " + std::to_string(s.changed.size()) + " of " + std::to_string(s.sources) + " scripts changed since the " + which +
                        " was built" + (ids.empty() ? "" : " (script " + ids + ")") + "; text through them is off until the table is rebuilt: ";
        if (!s.failure.empty()) d += "the rebuild from the script export of " + s.exportDate.substr(0, 10) + " failed: " + s.failure;
        else if (!s.exportNote.empty()) d += "the script export could not start: " + s.exportNote;
        else if (s.exportRunning) d += "the script export is running";
        else if (!s.exportBehind.empty()) d += "the script export is behind the cache (" + s.exportBehind + "); it runs once the client has settled in world";
        else if (s.saving) d += "writing the rebuilt table";
        else d += "translating the new scripts";
        Row& r = run.Add(G, "content.gametext", "Game text: table", kWarn, d, feats, "the scripts it was built from", std::to_string(s.changed.size()) + " changed");
        r.kind = "stale";
    }
    // per root: what has no text, and the engine op or script it comes down to
    for (const auto& line : s.coverage) {
        const std::size_t c = line.find(": ");
        if (c == std::string::npos) continue;
        const std::string root = line.substr(0, c);
        std::string cov = line.substr(c + 2);
        while (!cov.empty() && (cov.back() == ':' || cov.back() == ' ')) cov.pop_back();
        int known = 0, fresh = 0;
        for (const auto& g : s.gaps) if (g.root == root) ++(g.known ? known : fresh);
        const std::string label = "Game text: " + root + " tooltips";
        // "95 of 95 arms have text" stays; "translated; 2 reachable gap(s)" says itself in the lists
        const bool paths = cov.rfind("translated", 0) == 0;
        auto count = [&](int n) { return std::to_string(n) + (paths ? (n == 1 ? " path" : " paths") : (n == 1 ? " arm" : " arms")); };
        const std::string note = known ? count(known) + " without text as when the table was bundled or last reviewed: " + GapsText(s.gaps, root, true, 6) : std::string();
        if (!fresh) {
            run.Add(G, "content.gametext." + root, label, kPass, (paths ? std::string() : cov) + (note.empty() ? (paths ? "translated; no gaps" : "") : (paths ? "" : "; ") + note), label);
            continue;
        }
        const std::string d = "FORMAT: " + (paths ? std::string() : cov + "; ") + count(fresh) + " without text since the table was bundled or last reviewed: " +
                              GapsText(s.gaps, root, false, 6) + (note.empty() ? "" : "; " + note);
        run.Add(G, "content.gametext." + root, label, kWarn, d, label).minor = true;   // text the rebuilt table lacks, nothing broken
    }
}

}  // namespace rtx::gametext
