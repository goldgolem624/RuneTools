// RuneToolsX client companion module: in-process scene reader publishing to shared sections.

#include <winsock2.h>   // must precede windows.h
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <mutex>
#include <atomic>
#include <utility>
#include <vector>
#include <string>
#include <fstream>

#include "SceneOffsets.h"
#include "Signatures.h"
#include "MainDataOffsets.h"
#include "CompOffsets.h"
#include "VarStoreCode.h"
#include "PacketIds.h"
#include "CodeFind.h"
#include "SceneHover.h"
#include "ScenePlayer.h"
#include "TooltipHook.h"
#include "EngineMarkers.h"
#include "EngineComponents.h"
#include "EngineOps.h"
#include "EngineHighlight.h"
#include "EngineIface.h"
#include <cstdio>
#include <cstdarg>
#include <unordered_map>
#include <unordered_set>
#include <detours.h>
#include "SceneShare.h"
#include "VarcShare.h"
#include "RenderShare.h"
#include "SpecialShare.h"
#include "GroundShare.h"
#include "NetShare.h"       // raw inbound socket bytes
#include "NetProbeShare.h"  // decoded server->client packets from the inbound framer
#include "OutboundShare.h"  // decoded client->server packets from the outbound builder
#include "WireShare.h"      // whole packets in both directions, in order
#include "EventShare.h"
#include "ServerOps.h"
#include "Present.h"
#include "VkPresent.h"
#include "SoundFilter.h"
#include "ChatFilter.h"
#include "MenuProbe.h"

namespace {

using rtx::scene::Share;
using rtx::scene::Object;

constexpr int kMaxMgrs = rtx::scene::kMaxObjects;
std::uint64_t g_base = 0;     // game module base
std::uint64_t g_size = 0;

std::mutex g_ringLogMu;
constexpr std::uint64_t kRingLogMaxBytes = 16ull * 1024 * 1024;


void RingLog(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_ringLogMu);
    char path[MAX_PATH] = "C:\\rtx_ring.log";
    char home[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("USERPROFILE", home, sizeof(home));
    if (n > 0 && n < sizeof(home)) std::snprintf(path, sizeof(path), "%s\\rtx_ring.log", home);
    // Bounded: past kRingLogMaxBytes the file is rolled to <name>.1 and a new
    // one starts, so a long session cannot fill the profile while the previous
    // run stays readable. Every client writes to this one file, so the roll is
    // best effort: if another process has it open the rename fails and the next
    // call tries again.
    {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa) &&
            (((std::uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) >= kRingLogMaxBytes) {
            char prev[MAX_PATH];
            std::snprintf(prev, sizeof(prev), "%s.1", path);
            MoveFileExA(path, prev, MOVEFILE_REPLACE_EXISTING);
        }
    }

    FILE* f = nullptr;
    if (fopen_s(&f, path, "a") != 0 || !f) return;
    char buf[1024];   // a check line carries its detail whole
    va_list ap; va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(f, "[%llu pid=%lu] %s\n", (unsigned long long)GetTickCount64(), (unsigned long)GetCurrentProcessId(), buf);
    std::fclose(f);
}

std::uint64_t g_mgrs[kMaxMgrs] = {0};   // distinct scene-object containers near the player
int           g_mgrCount = 0;

template <class T>
bool TryRead(std::uint64_t addr, T& out) {
    if (addr < 0x10000) return false;
    __try { out = *reinterpret_cast<const T*>(addr); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Boot record: every hook in one grammar, under the names the update check uses.
int g_hooksAttached = 0, g_hooksMissing = 0;
void HookLine(const char* name, std::uint64_t at, bool attached) {
    if (!at) { ++g_hooksMissing; RingLog("hook: %s NOT FOUND", name); return; }
    if (!attached) { ++g_hooksMissing; RingLog("hook: %s attach FAILED", name); return; }
    ++g_hooksAttached;
    RingLog("hook: %s ATTACHED rva=0x%llx", name, (unsigned long long)(at - g_base));
}
void HookState(const char* name, bool attached) {
    if (attached) { ++g_hooksAttached; RingLog("hook: %s ATTACHED", name); }
    else { ++g_hooksMissing; RingLog("hook: %s NOT FOUND", name); }
}
// Self-check lines beside the hook lines (grammar in Signatures.h, kCheckNames): status OK, FAIL or
// SKIP, the kind word, expected and found values without spaces, the panels the check guards, what
// would let a SKIP judge, then the detail after " ; ".
void CheckLine(const char* name, const char* status, const char* kind, const char* exp, const char* got,
               const char* features, const char* need, const char* detail) {
    RingLog("check: %s %s kind=%s exp=%s got=%s features=%s need=%s ; %s", name, status,
            kind && kind[0] ? kind : "-", exp && exp[0] ? exp : "-", got && got[0] ? got : "-",
            features && features[0] ? features : "-", need && need[0] ? need : "-", detail ? detail : "");
}
std::uint64_t R64(std::uint64_t a) { std::uint64_t v = 0; return TryRead(a, v) ? v : 0; }
std::int32_t  R32(std::uint64_t a) { std::int32_t  v = 0; return TryRead(a, v) ? v : 0; }
float         RF (std::uint64_t a) { float         v = 0; return TryRead(a, v) ? v : 0.f; }
std::uint8_t  R8 (std::uint64_t a) { std::uint8_t  v = 0; return TryRead(a, v) ? v : 0; }

bool InModule(std::uint64_t a) { return a >= g_base && a < g_base + (g_size ? g_size : 0x2000000); }
bool IsHeap(std::uint64_t a)   { return a > 0x10000 && a < 0x7FFFFFFFFFFFull && !InModule(a); }

// ---- anchors: the second route to each hook site (CodeFind.h, Signatures.h kAnchors) ----
// Resolved once at boot from the image: the server packet descriptor vector (and the framer it
// names) and the entity vtable family. A hook whose signature misses is attached by its anchor and
// the hook line says so; one whose signature hits records whether the anchor agrees.
rtx::codefind::Image     g_im;      bool g_imOk = false;
rtx::codefind::ProtTable g_prot;    bool g_protOk = false;
rtx::codefind::Family    g_family;  bool g_familyOk = false;
bool GuardedProt() { __try { return rtx::codefind::FindProtTable(g_im, g_prot); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool GuardedProtInto(rtx::codefind::ProtTable& t) { __try { return rtx::codefind::FindProtTable(g_im, t); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool GuardedFamily() { __try { return rtx::codefind::EntityFamily(g_im, g_family); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool GuardedStringUser(const char* text, std::uint64_t& out, int& fns) { __try { out = rtx::codefind::StringUser(g_im, text, &fns); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
std::uint64_t GuardedProtHandler(int op) { __try { return rtx::codefind::ProtHandler(g_im, g_prot, op); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; } }
void ResolveAnchors() {
    g_imOk = rtx::codefind::OpenImage(g_base, g_base, g_im);
    if (!g_imOk) { RingLog("anchors: image sections not found"); return; }
    g_protOk = GuardedProt();
    g_familyOk = GuardedFamily();
    RingLog("anchors: descriptor vector %s (%d descriptors, capacity %d, framer 0x%llx), entity family %s (%zu classes)",
            g_protOk ? "found" : "NOT FOUND", g_prot.count, g_prot.capacity, (unsigned long long)(g_prot.framer ? g_prot.framer - g_base : 0),
            g_familyOk ? "found" : "NOT FOUND", g_family.members.size());
}
// The descriptors are there to compare against: the vector was found and the game has filled it.
bool ProtReady() { return g_protOk && g_prot.count > 0; }
void PacketsCheck();
// A companion that boots before the game registers its packets finds the vector empty. Looked up
// again from the check loop until it holds descriptors; the framer reads the count, so it goes last.
void RefreshProt() {
    static int s_tries = 0;
    if (!g_imOk || ProtReady() || s_tries >= 30) return;
    ++s_tries;
    rtx::codefind::ProtTable t;
    if (!GuardedProtInto(t) || t.count <= 0) return;
    g_prot.vec = t.vec; g_prot.begin = t.begin; g_prot.capacity = t.capacity; g_prot.framer = t.framer;
    g_protOk = true;
    MemoryBarrier();
    g_prot.count = t.count;
    RingLog("anchors: descriptor vector filled after boot (%d descriptors, capacity %d, framer 0x%llx)",
            t.count, t.capacity, (unsigned long long)(t.framer ? t.framer - g_base : 0));
    PacketsCheck();
}
// What the anchor behind `name` offers: one function (at), several candidates (n > 1), or nothing.
struct AnchorHit { std::uint64_t at = 0; std::uint64_t cands[24] = {}; int n = 0; };
AnchorHit AnchorFor(const char* name) {
    AnchorHit h;
    const rtx::sig::Anchor* a = rtx::sig::AnchorOf(name);
    if (!a || !g_imOk) return h;
    switch (a->kind) {
        case rtx::sig::kAnchorString: { int fns = 0; std::uint64_t f = 0; if (GuardedStringUser(a->text, f, fns)) { h.at = f; h.n = f ? 1 : fns; } break; }
        case rtx::sig::kAnchorFamily:
            if (g_familyOk) { h.n = rtx::codefind::FamilySlot7(g_family, a->slots, h.cands, 24); if (h.n == 1) h.at = h.cands[0]; }
            break;
        case rtx::sig::kAnchorProt: if (g_protOk) { h.at = GuardedProtHandler(a->op); h.n = h.at ? 1 : 0; } break;
        case rtx::sig::kAnchorFramer: if (g_protOk) { h.at = g_prot.framer; h.n = h.at ? 1 : 0; } break;
        default: break;
    }
    if (h.n == 1 && !h.cands[0]) h.cands[0] = h.at;
    return h;
}
// The site to hook: the signature's function when it hit, else the anchor's when it names one.
struct Located { std::uint64_t use = 0, sig = 0; const char* via = "sig"; char note[64] = {}; };
Located Locate(const char* name, std::uint64_t sigAt) {
    Located L;
    L.sig = sigAt;
    const AnchorHit a = AnchorFor(name);
    bool among = false;
    for (int i = 0; i < a.n && i < 24; ++i) if (a.cands[i] == sigAt) among = true;
    if (sigAt) {
        L.use = sigAt; L.via = "sig";
        if (a.n == 0) std::snprintf(L.note, sizeof(L.note), "anchor=none");
        else if (a.n == 1) std::snprintf(L.note, sizeof(L.note), a.at == sigAt ? "anchor=agrees" : "anchor=0x%llx (differs)", (unsigned long long)(a.at - g_base));
        else std::snprintf(L.note, sizeof(L.note), among ? "anchor=among(%d)" : "anchor=ambiguous(%d)", a.n);
    } else if (a.at) {
        L.use = a.at; L.via = "anchor";
        std::snprintf(L.note, sizeof(L.note), "anchor=0x%llx", (unsigned long long)(a.at - g_base));
    } else {
        std::snprintf(L.note, sizeof(L.note), a.n > 1 ? "anchor=ambiguous(%d)" : "anchor=none", a.n);
    }
    return L;
}
void HookLineL(const char* name, const Located& L, bool attached) {
    if (!L.use) { ++g_hooksMissing; RingLog("hook: %s NOT FOUND sig=0x0 %s", name, L.note); return; }
    if (!attached) { ++g_hooksMissing; RingLog("hook: %s attach FAILED rva=0x%llx via=%s %s", name, (unsigned long long)(L.use - g_base), L.via, L.note); return; }
    ++g_hooksAttached;
    RingLog("hook: %s ATTACHED rva=0x%llx via=%s sig=0x%llx %s", name, (unsigned long long)(L.use - g_base), L.via,
            (unsigned long long)(L.sig ? L.sig - g_base : 0), L.note);
}

std::uint64_t g_rootGlobal = 0;   // address of the global; deref for the root
std::uint32_t g_rootMethod = 0;   // 0 = unresolved, 1 = byte anchor, 2 = structural scan

// ---- the root's layout, validated by anchor rather than trusted from the compiled offsets ----
// The root fields are the ones the client's own code reads (CompOffsets.h, from the calibration
// rules at boot). The player var store is embedded in the root at coff::varpMgr; its var map is
// where the store's own lookup reads it (VarStoreCode.h). When the chain still fails and the store
// is found at another offset, that delta is adopted for every root field this module reads (the
// fallback for a build whose rules found nothing).
std::int64_t g_mdShift = 0;
std::uint64_t OffPlayerData() { return rtx::coff::account + g_mdShift; }
std::uint64_t OffContainer()  { return rtx::coff::sceneViews + g_mdShift; }
std::uint64_t OffPlayers()    { return rtx::coff::players + g_mdShift; }
std::uint64_t OffStatus()     { return rtx::coff::status + g_mdShift; }
std::uint64_t OffVarpMgr()    { return rtx::coff::varpMgr + g_mdShift; }
// The var map's bucket offset in a store of class `vt`, from the class's own lookup; 0 when it is not
// a var store. Classes are few; the answer is kept per vtable.
std::uint32_t StoreBuckets(std::uint64_t vt) {
    static std::uint64_t s_vt[16]; static std::uint32_t s_b[16]; static int s_n = 0;
    for (int i = 0; i < s_n; ++i) if (s_vt[i] == vt) return s_b[i];
    auto read = [](std::uint64_t a, void* out, std::size_t n) {
        if (!InModule(a) || !InModule(a + n - 1)) return false;
        std::memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    };
    std::uint32_t b = 0, next = 0;
    __try { if (!rtx::varcode::StoreMaps(read, vt, b, next) || next != 0x28) b = 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { b = 0; }
    if (s_n < 16) { s_vt[s_n] = vt; s_b[s_n] = b; ++s_n; }
    return b;
}
// How many vtables in .rdata share `fn` in one slot (the four var store classes share GetVarbit).
int VtableSlotUsers(std::uint64_t fn) {
    if (!g_imOk) return -1;
    int n = 0;
    for (std::uint64_t p = g_im.rdataLo; p + 8 <= g_im.rdataHi && n < 64; p += 8) if (R64(p) == fn) ++n;
    return n;
}
// Does root+off hold the player var store: a vtable in the image whose slot 3 (GetVarbit) is code
// shared by the other var store classes (four on 950-1), and a hash map at +kVarpHashFromMgr
// {buckets +8, divisor +0x10, count +0x18} that is either empty (before login) or holds nodes with
// var ids. 0 no, 1 store with an empty map, 2 store with live vars.
int VarStoreAt(std::uint64_t root, std::uint64_t off, int* countOut = nullptr, int* sharedOut = nullptr) {
    const std::uint64_t vt = R64(root + off);
    if (!InModule(vt) || !g_imOk || !g_im.InRdata(vt)) return 0;
    const std::uint64_t slot3 = R64(vt + 24);
    if (!g_im.InText(slot3)) return 0;
    const std::uint32_t mapAt = StoreBuckets(vt);
    if (mapAt < 8) return 0;
    const std::uint64_t hash = root + off + mapAt - 8;
    const std::uint64_t buckets = R64(hash + 8);
    const std::int32_t divisor = R32(hash + 0x10), count = R32(hash + 0x18);
    int score = 0;
    if (!buckets && divisor == 0 && count == 0) score = 1;
    else if (IsHeap(buckets) && divisor > 0 && divisor <= (1 << 20) && count >= 0 && count <= 200000) {
        int nodes = 0, bad = 0;
        for (std::int32_t b = 0; b < divisor && b < 256 && nodes < 8; ++b) {
            const std::uint64_t node = R64(buckets + (std::uint64_t)b * 8);
            if (!node) continue;
            if (!IsHeap(node)) { ++bad; break; }
            const std::int32_t id = R32(node);
            const std::uint64_t next = R64(node + 0x28);
            if (id < 0 || id > 0xFFFF || (next && !IsHeap(next))) { ++bad; break; }
            ++nodes;
        }
        if (!bad) score = 2;
    }
    if (!score) return 0;
    // the shared GetVarbit is what tells a var store from any other embedded object with a vtable
    static std::uint64_t s_fn[8]; static int s_users[8]; static int s_n = 0;
    int shared = -1;
    for (int i = 0; i < s_n; ++i) if (s_fn[i] == slot3) shared = s_users[i];
    if (shared < 0) { shared = VtableSlotUsers(slot3); if (s_n < 8) { s_fn[s_n] = slot3; s_users[s_n] = shared; ++s_n; } }
    if (shared < 2 || shared > 8) return 0;
    if (countOut) *countOut = count;
    if (sharedOut) *sharedOut = shared;
    return score;
}
// The one offset in the MainData block holding the player var store, 0 when none or several.
std::uint64_t FindVarStore(std::uint64_t root, int* found) {
    std::uint64_t hit = 0; int n = 0;
    for (std::uint64_t off = 0x18000; off < 0x1C000; off += 8)
        if (VarStoreAt(root, off)) { if (!n) hit = off; ++n; }
    if (found) *found = n;
    return n == 1 ? hit : 0;
}

// `anchor`: the global is the one the client's own constructor publishes to. Its root is judged by
// structure alone (the player var store, the local-player block, the scene view chain). What the
// scene holds says nothing about it: a place with few pieces of scenery in the list failed the count
// below and the root was dropped and found again every few seconds. The count stays for a global
// found by scanning, where it is what tells a root from loose data.
bool RootGlobalValid(std::uint64_t globalAddr, bool anchor = false) {
    std::uint64_t root = R64(globalAddr);
    if (!IsHeap(root)) return false;
    // A real root is a class instance (vtable in the image) that owns the local-player block. Loose data
    // can pass the scenery walk below by chance; a text buffer did on 950-1 and pinned the scene at zero.
    if (!InModule(R64(root))) return false;
    if (!IsHeap(R64(root + OffPlayerData()))) return false;
    std::uint64_t cont = R64(root + OffContainer());
    if (!IsHeap(cont)) return false;
    std::int32_t idx = R32(cont + rtx::scn::kActiveIdx);
    std::uint64_t arr = R64(cont + rtx::scn::kEntryArr);
    if (idx < 0 || idx > 64 || !IsHeap(arr)) return false;
    std::uint64_t W = R64(arr + (std::uint64_t)idx * 0x10 + rtx::scn::kEntryWv);
    if (!IsHeap(W)) return false;
    if (anchor) return VarStoreAt(root, OffVarpMgr()) != 0;
    for (std::uint32_t wo = 0x10000; wo < 0x10400; wo += 8) {
        std::uint64_t wk = W + wo;
        std::uint64_t vb = R64(wk + rtx::scn::kVecBegin), ve = R64(wk + rtx::scn::kVecEnd);
        if (!IsHeap(vb) || ve <= vb || ((ve - vb) & 7)) continue;
        std::uint64_t n = (ve - vb) / 8;
        if (!n || n > 30000) continue;
        int scenery = 0;
        for (std::uint64_t i = 0; i < n && i < 512 && scenery < 4; ++i) {
            std::uint64_t ep = R64(vb + i * 8);
            if (!IsHeap(ep)) continue;
            std::uint64_t sub = R64(ep + rtx::scn::kSecPtr);
            if (!IsHeap(sub)) continue;
            std::uint8_t t = R8(sub + rtx::scn::kType);
            if (t == 0 || t == 12) ++scenery;
        }
        if (scenery >= 4) return true;
    }
    return false;
}

std::uint64_t g_anchorGlobal = 0;   // the global the MainData constructor publishes to, once decoded
bool          g_anchorSearched = false;

std::uint64_t ScanRootGlobal() {
    const std::uint8_t* img = reinterpret_cast<const std::uint8_t*>(g_base);
    std::uint64_t n = (g_size ? g_size : 0x2000000);
    if (n < 0x1300) return 0;
    constexpr const auto& kAnchor = rtx::sig::kMainAnchor;
    if (!g_anchorSearched) {
        g_anchorSearched = true;
        __try {
            for (std::uint64_t i = 0x1000; i + 0x220 < n && !g_anchorGlobal; ++i) {
                if (std::memcmp(img + i, kAnchor, sizeof(kAnchor)) != 0) continue;
                const std::uint8_t* fn = img + i - 32;   // anchor sits 32 bytes into the fn
                for (int j = 0; j + 7 <= 0x200; ++j) {
                    if (fn[j] == 0x48 && fn[j + 1] == 0x89 && fn[j + 2] == 0x05) {
                        std::int32_t disp = 0;
                        std::memcpy(&disp, fn + j + 3, 4);
                        g_anchorGlobal = (std::uint64_t)(fn + j + 7) + (std::int64_t)disp;
                        break;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (g_anchorGlobal) RingLog("scene root: anchor global at exe+0x%llX", (unsigned long long)(g_anchorGlobal - g_base));
    }
    // With the anchor decoded, that global is the root; before the scene loads it is simply not valid
    // yet. Guessing another global in the meantime is how a wrong one got pinned for a whole session.
    if (g_anchorGlobal) {
        if (RootGlobalValid(g_anchorGlobal, true)) { g_rootMethod = 1; return g_anchorGlobal; }
        // The compiled chain failed on a root that is an object: look for the player var store at
        // another offset and, when it sits alone and the chain holds with that delta, adopt it.
        const std::uint64_t root = R64(g_anchorGlobal);
        if (IsHeap(root) && InModule(R64(root)) && !VarStoreAt(root, OffVarpMgr())) {
            int found = 0;
            const std::uint64_t at = FindVarStore(root, &found);
            if (at && at != OffVarpMgr()) {
                const std::int64_t was = g_mdShift;
                g_mdShift = (std::int64_t)at - (std::int64_t)rtx::coff::varpMgr;
                if (RootGlobalValid(g_anchorGlobal, true)) {
                    RingLog("scene root: player vars at +0x%llx, expected +0x%x: MainData shift %+lld adopted", (unsigned long long)at, rtx::coff::varpMgr, (long long)g_mdShift);
                    g_rootMethod = 1;
                    return g_anchorGlobal;
                }
                g_mdShift = was;
            }
        }
        g_rootMethod = 0;
        return 0;
    }
    __try {
        for (std::uint64_t o = 0; o + 8 <= n; o += 8) {
            std::uint64_t cand = g_base + o;
            std::uint64_t v = R64(cand);
            if (!IsHeap(v)) continue;
            if (RootGlobalValid(cand)) {
                g_rootMethod = 2;
                RingLog("scene root: structural global at exe+0x%llX", (unsigned long long)o);
                return cand;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_rootMethod = 0;
    return 0;
}
std::uint64_t Root() {
    static ULONGLONG s_nextCheck = 0;
    const ULONGLONG now = GetTickCount64();
    if (g_rootGlobal && now >= s_nextCheck) {
        s_nextCheck = now + 2000;
        if (!RootGlobalValid(g_rootGlobal, g_rootMethod == 1)) { g_rootGlobal = 0; g_rootMethod = 0; }
    }
    // Not found yet: look again at most every 2 s. Without the anchor that look walks the whole image, and
    // Root() is asked several times a tick.
    static ULONGLONG s_nextScan = 0;
    if (!g_rootGlobal && now >= s_nextScan) {
        g_rootGlobal = ScanRootGlobal();
        if (!g_rootGlobal) s_nextScan = now + 2000;
    }
    return g_rootGlobal ? R64(g_rootGlobal) : 0;
}

constexpr std::uint64_t kSecPtr   = rtx::scn::kSecPtr;    // entity -> object-data (sub)
constexpr std::uint64_t kType     = rtx::scn::kType;      // sub: type byte (0/12 = scenery)
constexpr std::uint64_t kFloor    = rtx::scn::kPlane;     // sub: plane
constexpr std::uint64_t kEntPosX  = 0x30;                 // entity: float X (fine, companion-only)
constexpr std::uint64_t kEntPosY  = 0x38;                 // entity: float Y (fine, companion-only)
constexpr std::uint64_t kVecBegin = rtx::scn::kVecBegin;  // worker: entity vector begin
constexpr std::uint64_t kVecEnd   = rtx::scn::kVecEnd;    // worker: entity vector end

// worldView -> scene-worker offset, runtime-resolved (0x10150 -> 0x10170 on 949); worker thread only.
std::uint32_t g_workerOff = rtx::scn::kWorkerOffDefault;
std::uint64_t g_workerScanMs = 0;
bool WorkerWalks(std::uint64_t wk) {
    if (!IsHeap(wk)) return false;
    std::uint64_t vb = R64(wk + kVecBegin), ve = R64(wk + kVecEnd);
    if (!IsHeap(vb) || ve < vb || (ve - vb) % 8) return false;
    std::uint64_t n = (ve - vb) / 8;
    if (n < 4 || n > 100000) return false;
    int typed = 0;
    for (std::uint64_t i = 0; i < n && i < 48 && typed < 4; ++i) {
        std::uint64_t ep = R64(vb + i * 8);
        if (!IsHeap(ep)) continue;
        std::uint64_t sub = R64(ep + kSecPtr);
        if (!IsHeap(sub)) continue;
        int t = R8(sub + kType);
        if (t <= 5 || (t >= 10 && t <= 13)) ++typed;
    }
    return typed >= 4;
}
std::uint64_t SceneWorker(std::uint64_t W) {
    if (!IsHeap(W)) return 0;
    std::uint64_t wk = R64(W + g_workerOff);
    if (WorkerWalks(wk)) return wk;
    std::uint64_t now = GetTickCount64();
    if (now - g_workerScanMs < 3000) return 0;
    g_workerScanMs = now;
    for (std::uint32_t o = 0; o < 0x14000; o += 8) {
        wk = R64(W + o);
        if (WorkerWalks(wk)) {
            g_workerOff = o;
            RingLog("scene worker offset moved: worldView+0x%X", o);
            return wk;
        }
    }
    return 0;
}
// sub -> config id (0xa8 through 949-5): type 0 stores the loc id inline, type 12 a loc-def pointer (id at def+0x28).
constexpr std::uint64_t kConfigId = 0xb0;

constexpr std::uint64_t kDefLocId = 0x28;

constexpr std::uint64_t kModelLo = 0x28, kModelMid = 0x30, kModelHi = 0x40;   // live-model block, zero unless rendered this frame; 950-1: was 0x18/0x20/0x30

std::int32_t ReadConfig(std::uint64_t sub) {
    std::uint64_t v = R64(sub + kConfigId);
    if (IsHeap(v)) {                                   // def-pointer form
        std::int32_t id = 0;
        if (TryRead(v + kDefLocId, id) && id >= 1 && id <= 200000) return id;
    }
    std::int32_t lo = R32(sub + kConfigId);            // inline form
    return (lo >= 1 && lo <= 200000) ? lo : 0;
}

// Entity world AABB, stored (X=east, Y=up, Z=north).
constexpr std::uint64_t kBoxMinX = 0x40, kBoxMinY = 0x44, kBoxMinZ = 0x48;
constexpr std::uint64_t kBoxMaxX = 0x50, kBoxMaxY = 0x54, kBoxMaxZ = 0x58;

bool IsFin(float v) { return v == v && v > -3.0e38f && v < 3.0e38f; }

void ReadBox(std::uint64_t ep, Object& o) {
    float mnx = RF(ep + kBoxMinX), mny = RF(ep + kBoxMinY), mnz = RF(ep + kBoxMinZ);
    float mxx = RF(ep + kBoxMaxX), mxy = RF(ep + kBoxMaxY), mxz = RF(ep + kBoxMaxZ);
    const float kLim = 60.f * 512.f;
    bool ok = IsFin(mnx) && IsFin(mny) && IsFin(mnz) && IsFin(mxx) && IsFin(mxy) && IsFin(mxz) &&
              mxx > mnx && mxz > mnz && mxy >= mny &&
              (mxx - mnx) < kLim && (mxz - mnz) < kLim && (mxy - mny) < kLim;
    if (ok) {
        o.bmin[0] = mnx; o.bmin[1] = mnz; o.bmin[2] = mny;   // east, north, up
        o.bmax[0] = mxx; o.bmax[1] = mxz; o.bmax[2] = mxy;
    } else {
        o.bmin[0] = o.bmin[1] = o.bmin[2] = 0.f;
        o.bmax[0] = o.bmax[1] = o.bmax[2] = 0.f;
    }
}

bool IsScenery(int t) { return t == 0 || t == 12; }

bool ValidSceneryEntity(std::uint64_t ep, int& typeOut, int& txOut, int& tyOut) {
    if (!IsHeap(ep)) return false;
    std::uint64_t sub = R64(ep + kSecPtr);
    if (!IsHeap(sub)) return false;
    int t = R8(sub + kType);
    if (!IsScenery(t)) return false;
    float fx = RF(ep + kEntPosX), fy = RF(ep + kEntPosY);
    int tx = (int)(fx / 512.f), ty = (int)(fy / 512.f);
    if (tx <= 0 || ty <= 0 || tx > 16384 || ty > 16384) return false;
    typeOut = t; txOut = tx; tyOut = ty;
    return true;
}

int ScoreContainer(std::uint64_t mgr, int& total) {
    total = 0;
    std::uint64_t vb = R64(mgr + kVecBegin), ve = R64(mgr + kVecEnd);
    if (!IsHeap(vb) || ve <= vb) return 0;
    std::uint64_t n = (ve - vb) / 8;
    if (n == 0 || n > 30000) return 0;
    total = (int)n;
    int scen = 0, sampled = 0;
    for (std::uint64_t i = 0; i < n && sampled < 80; ++i) {
        std::uint64_t ep = R64(vb + i * 8);
        if (ep == 0) continue;
        ++sampled;
        int t, tx, ty;
        if (ValidSceneryEntity(ep, t, tx, ty)) ++scen;
    }
    return scen;
}

constexpr std::uint64_t kEntMgr = 0x130;

bool PlayerFine(float& px, float& py) {
    std::uint64_t root = Root();
    std::uint64_t cont = R64(root + OffContainer());
    int idx = R32(cont + rtx::scn::kActiveIdx);
    std::uint64_t arr = R64(cont + rtx::scn::kEntryArr);
    if (!IsHeap(arr) || idx < 0) return false;
    std::uint64_t W = R64(arr + (std::uint64_t)idx * 0x10 + rtx::scn::kEntryWv);
    std::uint64_t wk = SceneWorker(W);
    std::uint64_t vb = R64(wk + kVecBegin), ve = R64(wk + kVecEnd);
    if (!IsHeap(vb) || ve <= vb) return false;
    std::uint64_t pdata = R64(root + OffPlayerData());
    int luid = IsHeap(pdata) ? R32(pdata + rtx::scn::kLocalUid) : -1;
    std::uint64_t n = (ve - vb) / 8; if (n > 30000) n = 30000;
    for (std::uint64_t i = 0; i < n; ++i) {
        std::uint64_t ep = R64(vb + i * 8);
        if (!IsHeap(ep)) continue;
        std::uint64_t sub = R64(ep + kSecPtr);
        if (!IsHeap(sub)) continue;
        if (R8(sub + kType) == 2 && R32(sub + rtx::scn::kUid) == luid) {
            px = RF(sub + rtx::scn::kPosX); py = RF(sub + rtx::scn::kPosY);
            return px != 0.f && py != 0.f;
        }
    }
    return false;
}

float g_lastPlayerX = 0.f, g_lastPlayerY = 0.f;
bool  g_havePlayerPos = false;
int   g_posSource = 0;             // 0 = none, 1 = live, 2 = remembered (diag[11])
std::atomic<int> g_tileX{ 0 }, g_tileY{ 0 };        // the player's tile, last read live (ScenePlayer.h)
std::atomic<ULONGLONG> g_tileAtMs{ 0 };

bool PlayerFineOrLast(float& px, float& py) {
    if (PlayerFine(px, py)) {
        g_lastPlayerX = px; g_lastPlayerY = py; g_havePlayerPos = true; g_posSource = 1;
        return true;
    }
    if (g_havePlayerPos) { px = g_lastPlayerX; py = g_lastPlayerY; g_posSource = 2; return true; }
    g_posSource = 0;
    return false;
}

void AddMgr(std::uint64_t mgr) {
    for (int i = 0; i < g_mgrCount; ++i) if (g_mgrs[i] == mgr) return;
    if (g_mgrCount < kMaxMgrs) g_mgrs[g_mgrCount++] = mgr;
}

void ScanRegionForManagers(std::uint64_t rbase, std::uint64_t rsize, float px, float py, float rng) {
    __try {
        const float* f = reinterpret_cast<const float*>(rbase);
        std::uint64_t fn = rsize / 4;
        for (std::uint64_t i = 0; i + 3 < fn && g_mgrCount < kMaxMgrs; ++i) {
            float fx = f[i];
            if (fx <= px - rng || fx >= px + rng) continue;
            float fy = f[i + 2];
            if (fy <= py - rng || fy >= py + rng) continue;
            std::uint64_t ent = rbase + i * 4 - kEntPosX;
            if (!IsHeap(ent)) continue;
            std::uint64_t sub = R64(ent + kSecPtr);
            if (!IsHeap(sub) || !IsScenery(R8(sub + kType))) continue;
            if (R64(sub + rtx::scn::kBack) != ent) continue;
            std::uint64_t mgr = R64(ent + kEntMgr);
            int total = 0;
            if (IsHeap(mgr) && ScoreContainer(mgr, total) >= 1) AddMgr(mgr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int FindContainersFromTracked();

void FindContainers(bool deep) {
    float px = 0, py = 0;
    if (!PlayerFineOrLast(px, py)) return;
    if (FindContainersFromTracked() > 0 && !deep) return;
    const float rng = 64.f * 512.f;                     // ~64 tiles (>= the panel's max range)
    MEMORY_BASIC_INFORMATION mbi;
    std::uint64_t addr = 0x10000;
    while (addr < 0x7FFFFFFFFFFFull && g_mgrCount < kMaxMgrs) {
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) break;
        std::uint64_t rbase = (std::uint64_t)mbi.BaseAddress, rsize = (std::uint64_t)mbi.RegionSize;
        if (mbi.State == MEM_COMMIT &&
            (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_EXECUTE_READWRITE) &&
            rsize <= 64ull * 1024 * 1024) {
            ScanRegionForManagers(rbase, rsize, px, py, rng);
        }
        addr = rbase + rsize;
        if (addr <= rbase) break;
    }
}

// Drops containers that are malformed or no longer hold scenery (freed or reused after the player left
// the area); the list only ever grew before, so a long session filled it with dead entries.
void PruneInvalid() {
    int w = 0;
    for (int i = 0; i < g_mgrCount; ++i) {
        std::uint64_t mgr = g_mgrs[i];
        std::uint64_t vb = R64(mgr + kVecBegin), ve = R64(mgr + kVecEnd);
        int total = 0;
        if (IsHeap(vb) && ve >= vb && ((ve - vb) & 7) == 0 && (ve - vb) / 8 <= 30000 &&
            ScoreContainer(mgr, total) >= 1)
            g_mgrs[w++] = mgr;
    }
    g_mgrCount = w;
}

// The var push handlers (pushvar, pushvarbit) run on a script state (vm_ctx): int stack +0x100, count
// +0x10A0, pc u16 +0x24, script object +0x10, dot flag +0x20, domain -> store tables +0xC008 and
// +0xC1D8. The script's constant map (object +0x58 buckets, +0x60 count) is keyed by the pc: node
// {u16 pc, constant +8 (object +0x10), variant byte +0x20, next +0x28}; variant 4 is a var config of
// any domain {id u32 +8, domain +0x38 -> id u32 +8}, 5 a varbit config. The pc names the instruction,
// not the var, so the var id and domain are read from the config and the cache is keyed by them.

constexpr std::uint64_t kVmPc = 0x24;
constexpr std::uint8_t  kConstVar = 4;           // constant variant: var config
constexpr std::uint32_t kDomainPlayer = 0, kDomainClient = 2, kDomainMax = 15;
inline std::uint32_t VarKey(std::uint32_t domain, std::uint32_t varId) { return (domain << 16) | varId; }

// Read by the var detours on the game's script thread and replaced by the worker on a session
// rebind, so it is never null once set and each user loads it once.
std::atomic<rtx::varc::Share*> g_varcShare{ nullptr };
typedef void* (*VarOp_t)(std::uint64_t, std::uint64_t);
VarOp_t g_origVarp = nullptr;     // pushvar (op 1495): a var of any domain
VarOp_t g_origVarc = nullptr;     // pushvarbit (op 1564): a varbit

struct VarContext {
    std::uint64_t registry, bucket_table; std::uint32_t bucket_count;
    std::uint64_t inst_table_0; std::uint32_t inst_count_0;
    std::uint64_t inst_table_1; std::uint32_t inst_count_1; std::uint8_t flag20;
};
typedef void* (__fastcall *GetStorage_t)(void*, void*);

std::mutex g_scopeMu;
std::vector<VarContext> g_verifiedScopes;
std::vector<std::pair<VarContext, std::uint16_t>> g_candidates;  // hot-path snapshots awaiting verify
std::atomic<std::uint64_t> g_lastReg{0};         // last registry the hot path snapshotted

std::atomic<std::uint64_t> g_lastPanelResolveMs{0};
constexpr std::uint64_t    kPanelResolveMinMs = 250;

std::mutex g_varMu;
std::unordered_map<std::uint32_t, std::uint64_t> g_storageCache;  // VarKey(domain, var id) -> storage ptr
std::unordered_map<std::uint32_t, int>           g_walkAttempts;  // VarKey(domain, var id) -> failed getStorage attempts
static constexpr int kWalkMaxAttempts = 6;
std::atomic<std::uint32_t> g_varKeyBad{ 0 };     // var constants whose config read an id or domain out of range

static inline bool CanonPtr(std::uint64_t p) { return p >= 0x10000ull && p <= 0x00007FFFFFFFFFFFull; }

// The var a constant names: false for another variant, a fault, or an id or domain out of range.
bool ConstVar(std::uint64_t entry, std::uint32_t& varId, std::uint32_t& domain) {
    std::uint32_t id = 0, dom = 0;
    __try {
        if (*(std::uint8_t*)(entry + 0x20) != kConstVar) return false;
        const std::uint64_t cfg = *(std::uint64_t*)(entry + 0x10);
        if (!CanonPtr(cfg)) return false;
        const std::uint64_t domObj = *(std::uint64_t*)(cfg + 0x38);
        if (!CanonPtr(domObj)) return false;
        id = *(std::uint32_t*)(cfg + 8);
        dom = *(std::uint32_t*)(domObj + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (id > 0xFFFF || dom > kDomainMax) { g_varKeyBad.fetch_add(1, std::memory_order_relaxed); return false; }
    varId = id; domain = dom;
    return true;
}

bool ReadVarContext(std::uint64_t vm_ctx, VarContext& out) {
    VarContext c{};
    __try {
        c.registry = *(std::uint64_t*)(vm_ctx + 0x10);
        if (!c.registry) return false;
        c.bucket_table = *(std::uint64_t*)(c.registry + 0x58);
        c.bucket_count = *(std::uint32_t*)(c.registry + 0x60);
        c.inst_table_0 = *(std::uint64_t*)(vm_ctx + 0xc010);
        c.inst_count_0 = *(std::uint32_t*)(vm_ctx + 0xc018);
        c.inst_table_1 = *(std::uint64_t*)(vm_ctx + 0xc1e0);
        c.inst_count_1 = *(std::uint32_t*)(vm_ctx + 0xc1e8);
        c.flag20       = *(std::uint8_t*)(vm_ctx + 0x20);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    out = c;
    return c.bucket_table != 0 && c.bucket_count != 0;
}

std::uint64_t LookupInstEntry(std::uint64_t inst_table, std::uint32_t inst_count, std::uint32_t inst_id) {
    if (!inst_table || !inst_count) return 0;
    __try {
        std::uint64_t e = *(std::uint64_t*)(inst_table + (inst_id % inst_count) * 8);
        for (int s = 0; e && s < 256; ++s) {
            if (*(std::uint32_t*)(e + 0) == inst_id) return e;
            e = *(std::uint64_t*)(e + 0x10);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

// entry -> var config -> domain, the state's store for that domain, its GetVar (vtable +8) on the
// config; 0 on any fault.
std::uint64_t ResolveStorage(std::uint64_t entry, const VarContext& ctx) {
    __try {
        if (*(std::uint8_t*)(entry + 0x20) != kConstVar) return 0;   // var configs only, not varbits
        std::uint64_t type_holder = *(std::uint64_t*)(entry + 0x10);
        if (!type_holder) return 0;
        std::uint64_t sub_holder = *(std::uint64_t*)(type_holder + 0x38);
        if (!sub_holder) return 0;
        std::uint32_t inst_id = *(std::uint32_t*)(sub_holder + 8);
        std::uint64_t inst_entry = 0;
        if (ctx.flag20 == 0) {
            inst_entry = LookupInstEntry(ctx.inst_table_0, ctx.inst_count_0, inst_id);
            if (!inst_entry) inst_entry = LookupInstEntry(ctx.inst_table_1, ctx.inst_count_1, inst_id);
        } else {
            inst_entry = LookupInstEntry(ctx.inst_table_1, ctx.inst_count_1, inst_id);
            if (!inst_entry) inst_entry = LookupInstEntry(ctx.inst_table_0, ctx.inst_count_0, inst_id);
        }
        if (!inst_entry) return 0;
        std::uint64_t holder = *(std::uint64_t*)(inst_entry + 8);
        if (!CanonPtr(holder)) return 0;
        std::uint64_t vtable = *(std::uint64_t*)holder;
        if (!CanonPtr(vtable)) return 0;
        GetStorage_t getStorage = (GetStorage_t)*(std::uint64_t*)(vtable + 8);
        if (!getStorage) return 0;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery((LPCVOID)getStorage, &mbi, sizeof(mbi)) == 0) return 0;
        const DWORD execMask = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (mbi.State != MEM_COMMIT || !(mbi.Protect & execMask) || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return 0;
        return (std::uint64_t)getStorage((void*)holder, (void*)(entry + 8));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// pc -> the constant that instruction uses (bucket hash + chain at entry+0x28).
std::uint64_t FindEntry(const VarContext& ctx, std::uint16_t pc) {
    if (!ctx.bucket_table || !ctx.bucket_count || !CanonPtr(ctx.bucket_table)) return 0;
    __try {
        std::uint64_t e = *(std::uint64_t*)(ctx.bucket_table + (pc % ctx.bucket_count) * 8);
        for (int s = 0; e && s < 256; ++s) {
            if (!CanonPtr(e)) return 0;
            if (*(std::uint16_t*)(e + 0) == pc) return e;
            e = *(std::uint64_t*)(e + 0x28);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

bool ScopeStillLive(const VarContext& sc) {
    if (!CanonPtr(sc.registry) || !sc.bucket_table || !sc.bucket_count) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery((LPCVOID)(sc.registry + 0x58), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & readable) || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    __try {
        return *(std::uint64_t*)(sc.registry + 0x58) == sc.bucket_table && *(std::uint32_t*)(sc.registry + 0x60) == sc.bucket_count;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

__declspec(noinline) void PushCandidate(const VarContext& ctx, std::uint16_t pc) {
    std::lock_guard<std::mutex> lk(g_scopeMu);
    for (auto& e : g_verifiedScopes) if (e.registry == ctx.registry) return;
    for (auto& c : g_candidates) if (c.first.registry == ctx.registry) return;
    if (g_candidates.size() < 64) g_candidates.emplace_back(ctx, pc);
}

// Panel position client vars (domain 2): origin x, y and size w, h of each window.
struct PanelGroup { std::uint16_t x, y, w, h; };
static const PanelGroup kPanelGroups[] = {
    { 9102, 9103, 9104, 9105 },  // dialogues (Choose/NPC/Player/Clue/Server/Input)
    { 9121, 9122, 0, 0 },           // bank pin / material storage / select item / teleports / tool / pause
    { 9596, 9597, 9598, 9599 },     // bank
    { 10128, 10129, 10130, 10131 }, // quest
    { 10394, 10395, 0, 0 },         // lodestone / smithing
    { 10071, 10072, 0, 0 },         // dxp timer
    { 8969, 8970, 8971, 8972 },     // all chat
    { 9292, 9293, 9294, 9295 },     // emote
    { 9387, 9388, 9389, 9390 },     // notes
    { 9368, 9369, 9370, 9371 },     // music
    { 8988, 8989, 8990, 8991 },     // inventory
    { 9083, 9084, 9085, 9086 },     // equipment
    { 9311, 9312, 9313, 9314 },     // skills
    { 10318, 10319, 10320, 10321 }, // achievement paths
    { 10166, 10167, 10168, 10169 }, // activity tracker
    { 8931, 8932, 8933, 8934 },     // minimap
    { 9539, 9540, 9541, 9542 },     // friends chat list
    { 9026, 9027, 9028, 9029 },     // private chat
    { 9406, 9407, 9408, 9409 },     // friends list
    { 9045, 9046, 9047, 9048 },     // friends chat
    { 9064, 9065, 9066, 9067 },     // clan chat
    { 9425, 9426, 9427, 9428 },     // clan chat list
    { 9349, 9350, 9351, 9352 },     // guest clan chat
    { 9653, 9654, 9655, 9656 },     // requests
    { 9748, 9749, 9750, 9751 },     // group chat
    { 9786, 9787, 9788, 9789 },     // group chat list
    { 9900, 9901, 9902, 9903 },     // loot panel
    { 9444, 9445, 9446, 9447 },     // buff bar
    { 10147, 10148, 10149, 10150 }, // debuff bar
};

// The var the current instruction pushes: its constant by pc, then its storage, cached under the
// var id and domain the config carries.
__declspec(noinline) void ResolveCurrentVarLive(std::uint64_t vm_ctx, std::uint16_t pc) {
    VarContext ctx{};
    if (!ReadVarContext(vm_ctx, ctx)) return;
    const std::uint64_t e = FindEntry(ctx, pc);
    std::uint32_t varId = 0, domain = 0;
    if (!e || !ConstVar(e, varId, domain)) return;       // a varbit push, or not a var constant
    const std::uint32_t key = VarKey(domain, varId);
    {
        std::lock_guard<std::mutex> lk(g_varMu);
        if (g_storageCache.find(key) != g_storageCache.end()) return;
        if (g_walkAttempts[key] >= kWalkMaxAttempts) return;
    }
    const std::uint64_t storage = ResolveStorage(e, ctx);
    std::lock_guard<std::mutex> lk(g_varMu);
    if (storage) { g_storageCache[key] = storage; g_walkAttempts.erase(key); if (auto* vs = g_varcShare.load(std::memory_order_acquire)) vs->diag[3]++; }
    else         { g_walkAttempts[key]++; }
}

std::int32_t ReadIntSafe(std::uint64_t storage);

constexpr int kPanelGroupCount = (int)(sizeof(kPanelGroups) / sizeof(kPanelGroups[0]));
// The panel vars among this script's constants: every var constant is read for its id and domain and
// matched against the groups (x, y, w, h per group). No lookups by pc. Returns how many were found.
__declspec(noinline) int ScanPanelConsts(const VarContext& ctx, std::uint64_t (*found)[4]) {
    const std::uint64_t bt = ctx.bucket_table; const std::uint32_t bc = ctx.bucket_count;
    if (!bt || !bc || bc > 1000000 || !CanonPtr(bt)) return 0;
    int hits = 0;
    for (std::uint32_t b = 0; b < bc; ++b) {
        std::uint64_t entry = 0;
        __try { entry = *(std::uint64_t*)(bt + (std::uint64_t)b * 8); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return hits; }
        for (int chain = 0; entry && chain < 256; ++chain) {
            if (!CanonPtr(entry)) break;
            std::uint32_t id = 0, domain = 0;
            if (ConstVar(entry, id, domain) && domain == kDomainClient) {
                for (int g = 0; g < kPanelGroupCount; ++g) {
                    const PanelGroup& grp = kPanelGroups[g];
                    const std::uint16_t ids[4] = { grp.x, grp.y, grp.w, grp.h };
                    for (int k = 0; k < 4; ++k) if (ids[k] && ids[k] == id && !found[g][k]) { found[g][k] = entry; ++hits; }
                }
            }
            __try { entry = *(std::uint64_t*)(entry + 0x28); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return hits; }
        }
    }
    return hits;
}

__declspec(noinline) void ResolvePanelGroupsFromLive(std::uint64_t vm_ctx) {
    VarContext ctx{};
    if (!ReadVarContext(vm_ctx, ctx)) return;
    std::uint64_t found[kPanelGroupCount][4] = {};
    if (!ScanPanelConsts(ctx, found)) return;
    for (int g = 0; g < kPanelGroupCount; ++g) {
        const PanelGroup& grp = kPanelGroups[g];
        const std::uint64_t ex = found[g][0], ey = found[g][1], ew = found[g][2], eh = found[g][3];
        if (!ex || !ey) continue;
        std::uint64_t sx = ResolveStorage(ex, ctx), sy = ResolveStorage(ey, ctx);
        if (!sx || !sy) continue;
        int X = ReadIntSafe(sx), Y = ReadIntSafe(sy);
        if (X < 0 || X >= 6000 || Y < 0 || Y >= 6000) continue;
        std::uint64_t sw = 0, sh = 0;
        if (grp.w || grp.h) {
            if ((grp.w && !ew) || (grp.h && !eh)) continue;
            if (ew) { std::uint64_t s = ResolveStorage(ew, ctx); int v = s ? ReadIntSafe(s) : 0; if (v <= 0 || v >= 5000) continue; sw = s; }
            if (eh) { std::uint64_t s = ResolveStorage(eh, ctx); int v = s ? ReadIntSafe(s) : 0; if (v <= 0 || v >= 5000) continue; sh = s; }
        }
        std::lock_guard<std::mutex> lk(g_varMu);
        g_storageCache[VarKey(kDomainClient, grp.x)] = sx; g_storageCache[VarKey(kDomainClient, grp.y)] = sy;
        if (sw) g_storageCache[VarKey(kDomainClient, grp.w)] = sw;
        if (sh) g_storageCache[VarKey(kDomainClient, grp.h)] = sh;
        if (auto* vs = g_varcShare.load(std::memory_order_acquire)) vs->diag[3]++;
    }
}

// Var push capture (game thread, thousands/sec). Panel resolver is always on; per-var capture is gated.
inline void* VarOpObserve(VarOp_t orig, std::uint64_t a, std::uint64_t vm_ctx) {
    if (auto* vs = g_varcShare.load(std::memory_order_acquire)) {
        std::uint64_t reg = 0; std::uint16_t pc = 0; bool ok = false;
        __try { pc = *(std::uint16_t*)(vm_ctx + kVmPc); reg = *(std::uint64_t*)(vm_ctx + 0x10); ok = true; }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (ok && reg && reg != g_lastReg.load(std::memory_order_relaxed)) {
            g_lastReg.store(reg, std::memory_order_relaxed);
            std::uint64_t now = GetTickCount64();
            if (now - g_lastPanelResolveMs.load(std::memory_order_relaxed) >= kPanelResolveMinMs) {
                g_lastPanelResolveMs.store(now, std::memory_order_relaxed);
                ResolvePanelGroupsFromLive(vm_ctx);
            }
        }
        if (ok && vs->enable) ResolveCurrentVarLive(vm_ctx, pc);
    }
    return orig(a, vm_ctx);
}
void* Detour_Varp(std::uint64_t a, std::uint64_t vm_ctx) { if (auto* vs = g_varcShare.load(std::memory_order_acquire)) vs->diag[0]++; return VarOpObserve(g_origVarp, a, vm_ctx); }
void* Detour_Varc(std::uint64_t a, std::uint64_t vm_ctx) { if (auto* vs = g_varcShare.load(std::memory_order_acquire)) vs->diag[1]++; return VarOpObserve(g_origVarc, a, vm_ctx); }

typedef void* (*CcOp_t)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
CcOp_t g_origCcDrag = nullptr;

void* Detour_CcIfSetDraggable(std::uint64_t p1, std::uint64_t p2, std::uint64_t p3, std::uint64_t p4) {
    void* r = g_origCcDrag(p1, p2, p3, p4);
    if (auto* vs = g_varcShare.load(std::memory_order_acquire)) vs->diag[2]++;
    return r;
}

// Unique body-byte match in .text, mapped back to the true entry via .pdata. Re-derive bytes per build.
std::uint64_t FindVarOp(const unsigned char* body, std::size_t blen) {
    auto dos = (const IMAGE_DOS_HEADER*)g_base;
    auto nt  = (const IMAGE_NT_HEADERS*)(g_base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    std::uint64_t tb = 0, ts = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s)
        if (sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) { tb = g_base + sec[s].VirtualAddress; ts = sec[s].Misc.VirtualSize; break; }
    if (!tb || !ts) return 0;
    __try {
        const unsigned char* b = (const unsigned char*)tb;
        std::uint64_t body_va = 0;
        for (std::uint64_t i = 0; i + blen < ts; ++i) {
            bool ok = true;
            for (std::uint64_t j = 0; j < blen; ++j) if (b[i + j] != body[j]) { ok = false; break; }
            if (ok) { if (body_va) return 0; body_va = tb + i; }   // must match exactly once
        }
        if (!body_va) return 0;
        std::uint32_t body_rva = (std::uint32_t)(body_va - g_base);
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (dir.VirtualAddress && dir.Size) {
            auto rf = (const RUNTIME_FUNCTION*)(g_base + dir.VirtualAddress);
            std::uint32_t n = dir.Size / sizeof(RUNTIME_FUNCTION);
            for (std::uint32_t i = 0; i < n; ++i)
                if (rf[i].BeginAddress <= body_rva && body_rva < rf[i].EndAddress)
                    return g_base + rf[i].BeginAddress;
        }
        return body_va;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

// As FindVarOp; mask[j]==0 wildcards that byte (e.g. a rel32 operand).
std::uint64_t FindVarOpWild(const unsigned char* body, const unsigned char* mask, std::size_t blen) {
    auto dos = (const IMAGE_DOS_HEADER*)g_base;
    auto nt  = (const IMAGE_NT_HEADERS*)(g_base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    std::uint64_t tb = 0, ts = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s)
        if (sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) { tb = g_base + sec[s].VirtualAddress; ts = sec[s].Misc.VirtualSize; break; }
    if (!tb || !ts) return 0;
    __try {
        const unsigned char* b = (const unsigned char*)tb;
        std::uint64_t body_va = 0;
        for (std::uint64_t i = 0; i + blen < ts; ++i) {
            bool ok = true;
            for (std::uint64_t j = 0; j < blen; ++j) if (mask[j] && b[i + j] != body[j]) { ok = false; break; }
            if (ok) { if (body_va) return 0; body_va = tb + i; }   // must match exactly once
        }
        if (!body_va) return 0;
        std::uint32_t body_rva = (std::uint32_t)(body_va - g_base);
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (dir.VirtualAddress && dir.Size) {
            auto rf = (const RUNTIME_FUNCTION*)(g_base + dir.VirtualAddress);
            std::uint32_t n = dir.Size / sizeof(RUNTIME_FUNCTION);
            for (std::uint32_t i = 0; i < n; ++i)
                if (rf[i].BeginAddress <= body_rva && body_rva < rf[i].EndAddress)
                    return g_base + rf[i].BeginAddress;
        }
        return body_va;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return 0;
}

rtx::varc::Share* MapVarcShare() {
    wchar_t name[rtx::ipc::kNameChars];
    rtx::varc::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        (DWORD)(sizeof(rtx::varc::Share) >> 32), (DWORD)(sizeof(rtx::varc::Share) & 0xFFFFFFFF), name);
    if (!h) return nullptr;
    return (rtx::varc::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(rtx::varc::Share));
}

rtx::varc::Entry g_varcbuf[rtx::varc::kMaxVars];

struct EnumEntry { std::uint64_t entry; std::uint16_t pc; std::uint8_t type; };

void EnumerateScope(const VarContext& sc, std::vector<EnumEntry>& out) {
    std::uint64_t bt = sc.bucket_table; std::uint32_t bc = sc.bucket_count;
    if (!bt || !bc || bc > 1000000 || !CanonPtr(bt)) return;
    { volatile std::uint64_t probe = 0; (void)probe; bool f = false;
      __try { probe = *(std::uint64_t*)(bt + (std::uint64_t)(bc - 1) * 8); }
      __except (EXCEPTION_EXECUTE_HANDLER) { f = true; }
      if (f) return; }
    int consec = 0;
    for (std::uint32_t b = 0; b < bc; ++b) {
        std::uint64_t entry = 0; bool f = false;
        __try { entry = *(std::uint64_t*)(bt + (std::uint64_t)b * 8); }
        __except (EXCEPTION_EXECUTE_HANDLER) { f = true; }
        if (f) { if (++consec >= 8) return; continue; }
        consec = 0;
        if (out.size() > 200000) return;
        for (int chain = 0; entry && chain < 256; ++chain) {
            if (!CanonPtr(entry)) break;
            EnumEntry e{}; e.entry = entry;
            __try { e.pc = *(std::uint16_t*)(entry + 0); e.type = *(std::uint8_t*)(entry + 0x20); }
            __except (EXCEPTION_EXECUTE_HANDLER) { break; }
            out.push_back(e);
            __try { entry = *(std::uint64_t*)(entry + 0x28); }
            __except (EXCEPTION_EXECUTE_HANDLER) { break; }
        }
    }
}

std::int32_t ReadIntSafe(std::uint64_t storage) {
    __try { return *(std::int32_t*)storage; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
bool IsPanelVar(std::uint16_t id) {
    for (const auto& g : kPanelGroups) if (id == g.x || id == g.y || (g.w && id == g.w) || (g.h && id == g.h)) return true;
    return false;
}

__declspec(noinline) void DiscoverStorage() {
    std::vector<VarContext> scopes;
    { std::lock_guard<std::mutex> lk(g_scopeMu); scopes = g_verifiedScopes; }
    int live = 0;
    std::vector<EnumEntry> ents;
    for (auto& sc : scopes) {
        if (!ScopeStillLive(sc)) continue;
        ++live;
        ents.clear(); EnumerateScope(sc, ents);
        std::lock_guard<std::mutex> lk(g_varMu);
        for (auto& e : ents) {
            std::uint32_t varId = 0, domain = 0;
            if (e.type != kConstVar || !ConstVar(e.entry, varId, domain)) continue;
            const std::uint32_t key = VarKey(domain, varId);
            if (g_storageCache.find(key) != g_storageCache.end()) continue;
            std::uint64_t storage = ResolveStorage(e.entry, sc);
            if (storage) g_storageCache[key] = storage;
        }
    }
    if (live == 0 && !scopes.empty()) {            // all scopes dead (relog / world hop)
        { std::lock_guard<std::mutex> lk(g_scopeMu); g_verifiedScopes.clear(); }
        { std::lock_guard<std::mutex> lk(g_varMu);   g_storageCache.clear(); }
        g_lastReg.store(0, std::memory_order_relaxed);
    }
}

int g_pubTick = 0;
__declspec(noinline) void VerifyCandidates() {
    std::vector<std::pair<VarContext, std::uint16_t>> cands;
    { std::lock_guard<std::mutex> lk(g_scopeMu); cands.swap(g_candidates); }
    for (auto& c : cands) {
        if (!ScopeStillLive(c.first)) continue;
        std::uint64_t entry = FindEntry(c.first, c.second);
        if (!entry) continue;
        if (!ResolveStorage(entry, c.first)) continue;
        std::lock_guard<std::mutex> lk(g_scopeMu);
        bool dup = false;
        for (auto& e : g_verifiedScopes) if (e.registry == c.first.registry && e.bucket_table == c.first.bucket_table) { dup = true; break; }
        if (!dup && g_verifiedScopes.size() < 64) g_verifiedScopes.push_back(c.first);
    }
}
void PublishVarcs(rtx::varc::Share* vsh) {
    if ((g_pubTick++ % 8) == 0) {
        std::lock_guard<std::mutex> lk(g_varMu);
        for (auto it = g_storageCache.begin(); it != g_storageCache.end(); ) {
            MEMORY_BASIC_INFORMATION mbi{};
            bool live = VirtualQuery((LPCVOID)it->second, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
                        !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
            if (live) { ++it; }
            else { g_walkAttempts.erase(it->first); it = g_storageCache.erase(it); }
        }
    }
    // Published as (scope, id): scope 4 for player vars (domain 0), 5 for client vars (domain 2),
    // 16 + domain for the rest.
    std::uint32_t c = 0;
    { std::lock_guard<std::mutex> lk(g_varMu);
      for (auto& kv : g_storageCache) {
          if (c >= (std::uint32_t)rtx::varc::kMaxVars) break;
          const std::uint32_t domain = kv.first >> 16;
          const std::uint16_t id = (std::uint16_t)(kv.first & 0xffff);
          g_varcbuf[c].id    = id;
          g_varcbuf[c].scope = (std::uint8_t)(domain == kDomainPlayer ? 4 : domain == kDomainClient ? 5 : 16 + domain);
          g_varcbuf[c]._pad  = 0;
          g_varcbuf[c].value = ReadIntSafe(kv.second);
          ++c;
      }
    }
    vsh->seq++;                                   // odd: mid-update
    MemoryBarrier();
    std::memcpy(vsh->entries, g_varcbuf, (std::size_t)c * sizeof(rtx::varc::Entry));
    vsh->count = c;
    vsh->strCount = 0;
    MemoryBarrier();
    vsh->seq++;                                   // even: complete
}

Share* MapShare() {
    wchar_t name[rtx::ipc::kNameChars];
    rtx::scene::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                     (DWORD)(sizeof(Share) >> 32), (DWORD)(sizeof(Share) & 0xFFFFFFFF),
                                     name);
    if (!hMap) return nullptr;
    auto* p = reinterpret_cast<Share*>(MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Share)));
    return p;
}

// Staging buffer: game-memory reads happen outside the seqlock, which is held only for the memcpy.
Object g_pubbuf[rtx::scene::kMaxObjects];

// Where each published object lives, for the hover mark. Written by the walk, read by the render
// thread; the sequence is odd while it is being rewritten.
struct HoverRef { std::uint64_t sub; std::int32_t x, y, id; };
HoverRef g_hoverRefs[rtx::scene::kMaxObjects];
HoverRef g_hoverStage[rtx::scene::kMaxObjects];
std::atomic<std::uint32_t> g_hoverSeq{ 0 };
std::atomic<std::uint32_t> g_hoverCount{ 0 };

std::unordered_set<std::uint64_t> DeadSnapshot();

void Publish(Share* sh, bool wantDiag) {
    std::uint32_t c = 0;
    bool got0 = false, got12 = false;            // dumped a type-0 / type-12 sub yet
    const std::unordered_set<std::uint64_t> dead = DeadSnapshot();
    for (int mi = 0; mi < g_mgrCount && c < rtx::scene::kMaxObjects; ++mi) {
        std::uint64_t mgr = g_mgrs[mi];
        std::uint64_t vb = R64(mgr + kVecBegin), ve = R64(mgr + kVecEnd);
        std::uint64_t n = (IsHeap(vb) && ve > vb) ? (ve - vb) / 8 : 0;
        if (n > 30000) n = 30000;
        for (std::uint64_t i = 0; i < n && c < rtx::scene::kMaxObjects; ++i) {
            std::uint64_t ep = R64(vb + i * 8);
            if (dead.count(ep)) continue;
            int t, tx, ty;
            if (!ValidSceneryEntity(ep, t, tx, ty)) continue;
            std::uint64_t sub = R64(ep + kSecPtr);
            Object& o = g_pubbuf[c++];
            o.config_id = ReadConfig(sub);
            o.x = tx; o.y = ty;
            g_hoverStage[c - 1] = HoverRef{ sub, tx, ty, o.config_id };
            o.plane = (std::int16_t)R32(sub + kFloor);
            o.kind = (std::int16_t)t;
            if (R32(sub + rtx::scn::kLocFlags) & rtx::scn::kLocHidden) o.kind |= rtx::scene::kHiddenBit;   // depleted tree / dormant stump
            if (t == 0 && R64(sub + rtx::scn::kLocTypeCur) == 0) o.kind |= rtx::scene::kHiddenBit;   // multiloc resolved to nothing: no model is drawn
            ReadBox(ep, o);
            if ((R32(sub + kModelLo) | R32(sub + kModelMid) | R32(sub + kModelHi)) == 0) {
                o.bmin[0] = o.bmin[1] = o.bmin[2] = 0.f;
                o.bmax[0] = o.bmax[1] = o.bmax[2] = 0.f;
            }
            if (wantDiag) {                       // dump one sub per type for offset pinning
                int slot = (t == 0 && !got0) ? 0 : (t == 12 && !got12) ? 1 : -1;
                if (slot == 0) got0 = true; else if (slot == 1) got12 = true;
                if (slot >= 0) {
                    for (int b = 0; b < 0x130; ++b) sh->diag[slot * 0x130 + b] = R8(sub + b);
                    std::uint32_t want = (std::uint32_t)((slot + 1) * 0x130);
                    if (want > sh->diag_len) sh->diag_len = want;
                }
            }
        }
    }
    sh->seq++;                                    // odd: mid-update
    MemoryBarrier();
    std::memcpy(sh->objects, g_pubbuf, (std::size_t)c * sizeof(Object));
    sh->count = c;
    MemoryBarrier();
    sh->seq++;                                    // even: complete

    g_hoverSeq.fetch_add(1);                      // odd: mid-update
    std::memcpy(g_hoverRefs, g_hoverStage, (std::size_t)c * sizeof(HoverRef));
    g_hoverCount.store(c);
    g_hoverSeq.fetch_add(1);
}

// Display detours skip the draw call; scene blank flips one Jcc byte in the render thread.
rtx::render::Share* g_renderShare = nullptr;
std::atomic<std::uint64_t> g_localPlayerSub{ 0 };

typedef void* (*PlDis_t)(std::uint64_t a1, void* a2, void* a3, void* a4, void* a5, void* a6);
typedef void  (*NpcDis_t)(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4, std::uint64_t a5, std::uint64_t a6);
PlDis_t  g_origPlDis  = nullptr;
NpcDis_t g_origNpcDis = nullptr;

// The launcher's exception list, copied off the share by the companion's own loop into the buffer the
// display detours are not reading, then switched in: the detours never see a list half written.
struct ExceptList { std::uint32_t count = 0; std::uint64_t at[rtx::render::kMaxExcept] = {}; };
ExceptList g_except[2];
std::atomic<int> g_exceptUse{ 0 };
std::uint32_t g_exceptSeq = ~0u;
void TakeExceptions() {
    rtx::render::Share* sh = g_renderShare;
    if (!sh) return;
    const std::uint32_t s = sh->exceptSeq;
    if (s == g_exceptSeq || (s & 1u)) return;
    ExceptList& to = g_except[1 - g_exceptUse.load(std::memory_order_relaxed)];
    std::uint32_t n = sh->exceptCount;
    if (n > (std::uint32_t)rtx::render::kMaxExcept) n = rtx::render::kMaxExcept;
    std::memcpy(to.at, sh->except, (std::size_t)n * sizeof(std::uint64_t));
    if (sh->exceptSeq != s) return;                   // changed underneath: the next pass takes it
    to.count = n;
    g_exceptSeq = s;
    g_exceptUse.store(1 - g_exceptUse.load(std::memory_order_relaxed), std::memory_order_release);
}
bool Excepted(std::uint64_t actor) {
    const ExceptList& l = g_except[g_exceptUse.load(std::memory_order_acquire)];
    std::uint32_t lo = 0, hi = l.count;
    if (hi > (std::uint32_t)rtx::render::kMaxExcept) return false;
    while (lo < hi) {
        const std::uint32_t mid = (lo + hi) / 2;
        if (l.at[mid] == actor) return true;
        if (l.at[mid] < actor) lo = mid + 1; else hi = mid;
    }
    return false;
}

// NPC actor display vtable method, once per NPC per frame; a1 = actor sub. Visual only.
void Detour_NpcDis(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4, std::uint64_t a5, std::uint64_t a6) {
    __try {
        if (g_renderShare && IsHeap(a1) && R8(a1 + kType) == 1 && ((g_renderShare->hideNpcs != 0) != Excepted(a1))) return;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_origNpcDis(a1, a2, a3, a4, a5, a6);
}
void* Detour_PlDis(std::uint64_t a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    __try {
        // a1 = player sub; keep the local player.
        if (g_renderShare && IsHeap(a1)) {
            std::uint64_t self = g_localPlayerSub.load(std::memory_order_relaxed);
            if (a1 != self && R8(a1 + kType) == 2 && ((g_renderShare->hidePlayers != 0) != Excepted(a1))) return nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origPlDis(a1, a2, a3, a4, a5, a6);
}

// Of the actors standing still on one tile the game draws one. An actor we leave out must not be
// the one it picks, or the whole tile goes empty: it is kept out of both of the game's passes, so
// the pick is made among the ones that are drawn.
typedef void (*StackPass_t)(std::uint64_t ctx, std::uint64_t ref, std::uint64_t level, std::uint64_t origin);
StackPass_t g_origStackCount = nullptr, g_origStackMark = nullptr;
bool StackLeftOut(std::uint64_t ref) {
    __try {
        rtx::render::Share* sh = g_renderShare;
        if (!sh || !IsHeap(ref)) return false;
        const std::uint64_t a = *reinterpret_cast<const std::uint64_t*>(ref + 8);
        if (!IsHeap(a)) return false;
        const std::uint8_t t = R8(a + kType);
        if (t == 2) return a != g_localPlayerSub.load(std::memory_order_relaxed) && ((sh->hidePlayers != 0) != Excepted(a));
        if (t == 1) return (sh->hideNpcs != 0) != Excepted(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}
void Detour_StackCount(std::uint64_t ctx, std::uint64_t ref, std::uint64_t level, std::uint64_t origin) {
    if (StackLeftOut(ref)) return;
    g_origStackCount(ctx, ref, level, origin);
}
void Detour_StackMark(std::uint64_t ctx, std::uint64_t ref, std::uint64_t level, std::uint64_t origin) {
    if (StackLeftOut(ref)) return;
    g_origStackMark(ctx, ref, level, origin);
}

std::uint64_t g_sceneBlankAddr = 0;     // address of the Jcc byte (0 = unavailable)
std::uint8_t  g_sceneBlankOrig = 0;     // original Jcc opcode
bool          g_sceneBlankPatched = false;
void SceneBlankSet(bool on) {
    if (!g_sceneBlankAddr) return;
    DWORD oldp = 0;
    if (!VirtualProtect((void*)g_sceneBlankAddr, 1, PAGE_EXECUTE_READWRITE, &oldp)) return;
    *(volatile std::uint8_t*)g_sceneBlankAddr = on ? (std::uint8_t)0x74 : g_sceneBlankOrig;
    FlushInstructionCache(GetCurrentProcess(), (void*)g_sceneBlankAddr, 1);
    VirtualProtect((void*)g_sceneBlankAddr, 1, oldp, &oldp);
    g_sceneBlankPatched = on;
}

rtx::render::Share* MapRenderShare() {
    wchar_t name[rtx::ipc::kNameChars]; rtx::render::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::render::Share), name);
    if (!h) return nullptr;
    return (rtx::render::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(rtx::render::Share));
}

void ResolveRenderHooks() {
    g_renderShare = MapRenderShare();
    if (g_renderShare) {
        g_renderShare->magic = rtx::render::kMagic; g_renderShare->version = rtx::render::kVersion;
        g_renderShare->pid = GetCurrentProcessId();
        g_renderShare->hideNpcs = 0; g_renderShare->hidePlayers = 0; g_renderShare->hideAll = 0;
        g_renderShare->exceptCount = 0; g_renderShare->exceptSeq = 0;
        g_renderShare->keepFocused = 0;
        g_renderShare->installed = 0;
    }
    // npc-display: mov rax,[rcx]; mov rdi,r9; mov rsi,r8; mov rbp,rdx; mov rbx,rcx; call [rax+0x110]
    // player-vis : mov rax,[rcx+0x1088]; mov rbp,r9 (the field's low byte open; 0x1078 on 950-1, the pattern's bytes)
    // render-thr : mov rax,[rcx+8]; mov r15,rcx; mov r14,[rip+..]
    using rtx::sig::kNpcDisBody;
    using rtx::sig::kPlDisBody;
    using rtx::sig::kPlDisMask;
    using rtx::sig::kRenderBody;
    static_assert(sizeof(kPlDisBody) == sizeof(kPlDisMask), "player-display pattern/mask length mismatch");
    const Located lNpc = Locate("npc-display", FindVarOp(kNpcDisBody, sizeof(kNpcDisBody)));
    const Located lDis = Locate("player-display", FindVarOpWild(kPlDisBody, kPlDisMask, sizeof(kPlDisBody)));
    const std::uint64_t pNpc = lNpc.use, pDis = lDis.use;
    // both passes or neither: one alone would leave the game's count and its marks disagreeing
    std::uint64_t pCount = FindVarOpWild(rtx::sig::kStackCount, rtx::sig::kStackCountMask, sizeof(rtx::sig::kStackCount));
    std::uint64_t pMark  = FindVarOpWild(rtx::sig::kStackMark, rtx::sig::kStackMarkMask, sizeof(rtx::sig::kStackMark));
    if (!pCount || !pMark || pCount == pMark) { pCount = 0; pMark = 0; }
    bool renderCommitted = false;
    if (pNpc || pDis) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        if (pNpc) { g_origNpcDis = (NpcDis_t)pNpc; DetourAttach(&(PVOID&)g_origNpcDis, (PVOID)Detour_NpcDis); }
        if (pDis) { g_origPlDis  = (PlDis_t)pDis;  DetourAttach(&(PVOID&)g_origPlDis,  (PVOID)Detour_PlDis); }
        if (pCount) {
            g_origStackCount = (StackPass_t)pCount; DetourAttach(&(PVOID&)g_origStackCount, (PVOID)Detour_StackCount);
            g_origStackMark  = (StackPass_t)pMark;  DetourAttach(&(PVOID&)g_origStackMark,  (PVOID)Detour_StackMark);
        }
        renderCommitted = DetourTransactionCommit() == NO_ERROR;
        if (renderCommitted && g_renderShare) {
            if (pNpc) g_renderShare->installed |= 1;   // bit0: hide NPCs
            if (pDis) g_renderShare->installed |= 2;   // bit1: hide other players
        }
    }
    HookLineL("npc-display", lNpc, renderCommitted);
    HookLineL("player-display", lDis, renderCommitted);
    HookLine("stack-count", pCount, renderCommitted && pCount != 0);
    HookLine("stack-mark", pMark, renderCommitted && pMark != 0);
    // the render function is in the OpenGL client only; the Vulkan client hides the scene in VkPresent
    const std::uint64_t pRender = FindVarOp(kRenderBody, sizeof(kRenderBody));
    if (pRender) {
        // the switch by its shape in the function, never a fixed place in it
        const int off = rtx::sig::SceneSwitch(reinterpret_cast<const unsigned char*>(pRender), 0x800);
        const std::uint64_t spot = off >= 0 ? pRender + (std::uint64_t)off : 0;
        const std::uint8_t op = spot ? R8(spot) : 0;
        if (op == 0x75) {     // only ever patch the jne itself
            g_sceneBlankAddr = spot; g_sceneBlankOrig = op;
            if (g_renderShare) g_renderShare->installed |= 4;
        }
    }
    if (!pRender) RingLog("hook: scene-blank REFUSED no OpenGL render function in this client");
    else if (!g_sceneBlankAddr) RingLog("hook: scene-blank REFUSED the scene switch not found in the render function");
    else HookLine("scene-blank", pRender, g_sceneBlankAddr != 0);
}

rtx::special::Share* g_specialShare = nullptr;
constexpr int kHiRingCap = 128;
rtx::special::Highlight g_hiRing[kHiRingCap] = {};
std::atomic<std::uint32_t> g_hiIdx{ 0 };
std::atomic<bool> g_specialOn{ false };   // worker decays this from the launcher's enable stamp
std::mutex g_renderMu;
std::unordered_set<std::uint64_t> g_renderSet;
std::unordered_set<std::uint64_t> g_deadSet;
constexpr std::size_t kDeadSetCap = 100000;
std::atomic<std::uint64_t> g_SceneWorkerRoot{ 0 };
std::uint64_t g_hookInstallMs = 0;

// Capture points are __try functions: anything with a destructor lives in these helpers (C2712).
static inline void RenderInsert(std::uint64_t p) { std::lock_guard<std::mutex> lk(g_renderMu); g_renderSet.insert(p); }

static inline void SpawnMark(std::uint64_t p) {
    std::lock_guard<std::mutex> lk(g_renderMu);
    g_renderSet.insert(p);
    g_deadSet.erase(p);
}
static inline void DeadMark(std::uint64_t p) {
    std::lock_guard<std::mutex> lk(g_renderMu);
    g_renderSet.erase(p);
    if (g_deadSet.size() >= kDeadSetCap) g_deadSet.clear();
    g_deadSet.insert(p);
}

std::unordered_set<std::uint64_t> DeadSnapshot() {
    std::lock_guard<std::mutex> lk(g_renderMu);
    return g_deadSet;
}

int FindContainersFromTracked() {
    std::vector<std::uint64_t> snap;
    { std::lock_guard<std::mutex> lk(g_renderMu); snap.assign(g_renderSet.begin(), g_renderSet.end()); }
    int added = 0;
    for (std::uint64_t ent : snap) {
        if (!IsHeap(ent)) continue;
        std::uint64_t sub = R64(ent + kSecPtr);
        if (!IsHeap(sub) || !IsScenery(R8(sub + kType))) continue;
        if (R64(sub + rtx::scn::kBack) != ent) continue;
        std::uint64_t mgr = R64(ent + kEntMgr);
        int total = 0;
        if (IsHeap(mgr) && ScoreContainer(mgr, total) >= 1) {
            const int before = g_mgrCount;
            AddMgr(mgr);
            if (g_mgrCount > before) ++added;
        }
    }
    return added;
}

typedef void* (*ObjSubmit_t)(std::uint64_t a1, std::uint64_t a2);   // a1 = scene worker, a2 = entity
ObjSubmit_t g_origObjSubmit = nullptr;
typedef void* (*ObjDel_t)(std::uint64_t a1, std::uint64_t a2);
ObjDel_t g_origObjDel = nullptr;

// Object-submit capture (rs2client+0x50A8B0); fires before the entity's sub is linked, so record every a2.
void* Detour_ObjSubmit(std::uint64_t a1, std::uint64_t a2) {
    __try {
        if (a1 > 0xfffff && a1 < g_base) { std::uint64_t e = 0; g_SceneWorkerRoot.compare_exchange_strong(e, a1); }
        if (a2 > 0xfffff && a2 < g_base) SpawnMark(a2);
        if (g_specialOn.load(std::memory_order_relaxed) && g_specialShare) g_specialShare->diag[0]++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origObjSubmit(a1, a2);
}

// Per-type display hooks, reached only via each type's vtable, so the arrival IS that type: type 4 -> vtable 0xB73A50 slot 7 -> 0x326690 (graphic highlights), type 13 -> vtable 0xB5E878 slot 7 -> 0x1ABBB0 (world markers).
// rcx = sub. Callees read stack args 5 and 6 (type 13 @0x1ABBE4/0x1ABCC3, type 4 @0x3266FB/0x32675F), so the detour forwards >= 6 args; 8 are declared. No xmm args. Render thread, per entity per frame.
typedef void* (*Display_t)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t,
                           std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
Display_t g_origT4Display = nullptr;
Display_t g_origT13Display = nullptr;

static inline void RecordDisplay(std::uint64_t sub, int type) {
    if (sub <= 0xfffff || sub >= g_base) return;
    auto& s = g_hiRing[g_hiIdx.fetch_add(1, std::memory_order_relaxed) % kHiRingCap];
    s.gfx   = (type == 4) ? R32(sub + rtx::scn::kT4Gfx) : -1;    // a gfx id for type 4 only
    s.uid   = R32(sub + 0x88);
    s.plane = (std::int16_t)R32(sub + kFloor);
    s.type  = (std::int16_t)type;
    std::uint64_t ent = R64(sub + rtx::scn::kBack);
    float nx = 0.f, ny = 0.f;
    if (ent > 0xfffff && ent < g_base) { nx = RF(ent + kEntPosX); ny = RF(ent + kEntPosY); }
    s.x = (nx > 0.f && nx < 1e9f) ? (std::int32_t)(nx / 512.f) : 0;
    s.y = (ny > 0.f && ny < 1e9f) ? (std::int32_t)(ny / 512.f) : 0;
    s.kind = rtx::special::kKindUnknown;
    if (type == 13) {
        // Clue-scan marker stores its own tile as a fine destination at sub+0x74/+0x7C; walk marker leaves 0/NaN.
        float dx = RF(sub + 0x74), dy = RF(sub + 0x7C);
        bool hasDest = dx > 0.f && dx < 1e9f && dy > 0.f && dy < 1e9f;
        s.kind = (hasDest && (std::int32_t)(dx / 512.f) == s.x && (std::int32_t)(dy / 512.f) == s.y)
                 ? rtx::special::kKindScan : rtx::special::kKindDest;
    } else if (type == 4) {
        std::uint64_t osec = (ent > 0xfffff && ent < g_base) ? R64(ent + kSecPtr) : 0;
        std::uint8_t  ot   = (osec > 0xfffff && osec < g_base) ? R8(osec + kType) : 0xff;
        s.kind = (ot == 1 || ot == 2) ? rtx::special::kKindAdorn : rtx::special::kKindEffect;
    }
    s.stamp = (std::uint32_t)GetTickCount64();
    if (g_specialShare) {
        g_specialShare->diag[1]++;
        std::uint32_t prev = g_specialShare->diag[2];
        if (type == 4 && ((s.gfx >= 6841 && s.gfx <= 6843) || !(prev >= 6841 && prev <= 6843)))
            g_specialShare->diag[2] = (std::uint32_t)s.gfx;   // prefer a ring gfx
    }
}

void* Detour_T4Display(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                       std::uint64_t a5, std::uint64_t a6, std::uint64_t a7, std::uint64_t a8) {
    __try {
        if (g_specialOn.load(std::memory_order_relaxed)) RecordDisplay(a1, 4);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origT4Display(a1, a2, a3, a4, a5, a6, a7, a8);
}
void* Detour_T13Display(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                        std::uint64_t a5, std::uint64_t a6, std::uint64_t a7, std::uint64_t a8) {
    __try {
        if (g_specialOn.load(std::memory_order_relaxed)) RecordDisplay(a1, 13);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origT13Display(a1, a2, a3, a4, a5, a6, a7, a8);
}

// Object-delete capture (rs2client+0x50AA40).
void* Detour_ObjDel(std::uint64_t a1, std::uint64_t a2) {
    __try {
        if (a2 > 0xfffff && a2 < g_base) DeadMark(a2);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origObjDel(a1, a2);
}

static int WalkVecTrack(std::uint64_t wk) {
    if (!IsHeap(wk)) return 0;
    int cnt = 0;
    __try {
        std::uint64_t vb = R64(wk + rtx::scn::kVecBegin), ve = R64(wk + rtx::scn::kVecEnd);
        if (!IsHeap(vb) || ve < vb) return 0;
        std::uint64_t n = (ve - vb) / 8;
        if (n > 20000) n = 20000;
        for (std::uint64_t i = 0; i < n; ++i) {
            std::uint64_t ent = R64(vb + i * 8);
            if (IsHeap(ent)) { RenderInsert(ent); cnt++; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return cnt;
}

// Re-read one tracked entity live; record it if it holds the scan ring (type 4, gfx 6841..6843).
static void ScanOneEnt(std::uint64_t ent) {
    __try {
        std::uint64_t sub = R64(ent + kSecPtr);
        if (!IsHeap(sub)) return;
        int type = R8(sub + kType);
        if (g_specialShare) g_specialShare->diag[4] |= (1u << (type & 31));
        if (type != 4) return;
        int gfx = R32(sub + rtx::scn::kT4Gfx);
        if (g_specialShare) {
            g_specialShare->diag[1]++;
            std::uint32_t prev = g_specialShare->diag[2];
            if ((gfx >= 6841 && gfx <= 6843) || !(prev >= 6841 && prev <= 6843))
                g_specialShare->diag[2] = (std::uint32_t)gfx;      // prefer a ring gfx
        }
        if (gfx < 6841 || gfx > 6843) return;
        auto& s = g_hiRing[g_hiIdx.fetch_add(1, std::memory_order_relaxed) % kHiRingCap];
        s.gfx   = gfx;
        s.uid   = R32(sub + 0x88);
        // Position from the scene node floats, not sub+0x7c/+0x80 (those are projection fields).
        {
            float nx = RF(ent + kEntPosX), ny = RF(ent + kEntPosY);
            s.x = (nx > 0.f && nx < 1e9f) ? (std::int32_t)(nx / 512.f) : 0;
            s.y = (ny > 0.f && ny < 1e9f) ? (std::int32_t)(ny / 512.f) : 0;
        }
        s.plane = (std::int16_t)R8(sub + kFloor);
        s.stamp = (std::uint32_t)GetTickCount64();
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// diag[1]/diag[4] reset each pass; diag[2] holds the live ring gfx if present.
void ScanTrackedForRing() {
    if (g_specialShare) { g_specialShare->diag[1] = 0; g_specialShare->diag[4] = 0; }
    std::vector<std::uint64_t> snap;
    { std::lock_guard<std::mutex> lk(g_renderMu); snap.assign(g_renderSet.begin(), g_renderSet.end()); }
    for (std::uint64_t ent : snap) if (IsHeap(ent)) ScanOneEnt(ent);
    if (g_specialShare) g_specialShare->diag[6] = (std::uint32_t)snap.size();
}

rtx::special::Share* MapSpecialShare() {
    wchar_t name[rtx::ipc::kNameChars]; rtx::special::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::special::Share), name);
    if (!h) return nullptr;
    return (rtx::special::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(rtx::special::Share));
}

// ===== Ground items (scene entity type 3), sourced from g_renderSet, not g_mgrs.
// OBJG stack sub-array: sub+0x70/0x78 = [begin,end), 0x90 stride, item id at element+0.
rtx::ground::Share* g_groundShare = nullptr;

rtx::ground::Share* MapGroundShare() {
    wchar_t name[rtx::ipc::kNameChars]; rtx::ground::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::ground::Share), name);
    if (!h) return nullptr;
    return (rtx::ground::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(rtx::ground::Share));
}

static rtx::ground::Item g_groundBuf[rtx::ground::kMaxItems];

// ground-stacks self-check counters: type-3 entities seen, stack arrays that did not read as one,
// stack ids in and out of the item id range.
std::atomic<std::uint32_t> g_groundType3{ 0 }, g_groundNoStacks{ 0 }, g_groundIdOk{ 0 }, g_groundIdBad{ 0 };

// Appends this entity's item stacks to g_groundBuf; returns the new count. Own function for C2712.
static std::uint32_t ScanGroundEnt(std::uint64_t ent, std::uint32_t c) {
    __try {
        if (!IsHeap(ent)) return c;
        std::uint64_t sub = R64(ent + kSecPtr);
        if (!IsHeap(sub)) return c;
        if (R8(sub + kType) != 3) return c;
        g_groundType3.fetch_add(1, std::memory_order_relaxed);
        float ex = (RF(ent + kBoxMinX) + RF(ent + kBoxMaxX)) * 0.5f;   // east centre
        float nz = (RF(ent + kBoxMinZ) + RF(ent + kBoxMaxZ)) * 0.5f;   // north centre
        int tx = (int)(ex / 512.f), ty = (int)(nz / 512.f);
        if (tx <= 0 || ty <= 0 || tx > 16384 || ty > 16384) {
            float fx = RF(ent + kEntPosX), fy = RF(ent + kEntPosY);
            tx = (int)(fx / 512.f); ty = (int)(fy / 512.f);
            if (tx <= 0 || ty <= 0 || tx > 16384 || ty > 16384) return c;
        }
        std::int32_t plane = R32(sub + kFloor);
        std::uint64_t beg = R64(sub + 0x70), end = R64(sub + 0x78);
        if (!IsHeap(beg) || end <= beg) { g_groundNoStacks.fetch_add(1, std::memory_order_relaxed); return c; }
        std::uint64_t stacks = (end - beg) / 0x90;
        if (stacks == 0 || stacks > 256 || (end - beg) % 0x90) { g_groundNoStacks.fetch_add(1, std::memory_order_relaxed); return c; }
        for (std::uint64_t s = 0; s < stacks && c < (std::uint32_t)rtx::ground::kMaxItems; ++s) {
            std::int32_t id = R32(beg + s * 0x90);
            if (id <= 0 || id > 300000) { g_groundIdBad.fetch_add(1, std::memory_order_relaxed); continue; }
            g_groundIdOk.fetch_add(1, std::memory_order_relaxed);
            g_groundBuf[c].id = id; g_groundBuf[c].x = tx; g_groundBuf[c].y = ty; g_groundBuf[c].plane = plane;
            ++c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return c;
}

void PublishGround(rtx::ground::Share* sh) {
    if (!sh) return;
    std::vector<std::uint64_t> snap;
    { std::lock_guard<std::mutex> lk(g_renderMu); snap.assign(g_renderSet.begin(), g_renderSet.end()); }
    std::uint32_t c = 0;
    for (std::uint64_t ent : snap) {
        if (c >= (std::uint32_t)rtx::ground::kMaxItems) break;
        c = ScanGroundEnt(ent, c);
    }
    sh->seq++;                                    // odd: mid-update
    MemoryBarrier();
    std::memcpy(sh->items, g_groundBuf, (std::size_t)c * sizeof(rtx::ground::Item));
    sh->count = c;
    MemoryBarrier();
    sh->seq++;                                    // even: complete
}

rtx::net::Share* g_netShare = nullptr;

typedef int (WSAAPI* Recv_t)(SOCKET, char*, int, int);
typedef int (WSAAPI* WSARecv_t)(SOCKET, LPWSABUF, DWORD, LPDWORD, LPDWORD,
                                LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
static Recv_t    g_origRecv    = nullptr;
static WSARecv_t g_origWsaRecv = nullptr;

// written is published last so a reader observing N can trust records [0, N).
static void NetRecord(SOCKET s, const char* buf, int n, std::uint32_t api) {
    auto* sh = g_netShare;
    if (!sh || !sh->enable || n <= 0 || !buf) return;
    rtx::net::Record& r = sh->recs[sh->written % rtx::net::kMaxRecords];
    r.tick = GetTickCount64();
    r.sock = (std::uint64_t)s;
    r.ret  = n;
    r.api  = api;
    r.kept = (std::uint32_t)(n < rtx::net::kSnip ? n : rtx::net::kSnip);
    std::memcpy(r.data, buf, r.kept);
    sh->bytesTotal += (std::uint64_t)n;
    ++sh->written;
}

static int WSAAPI Detour_Recv(SOCKET s, char* buf, int len, int flags) {
    const int n = g_origRecv(s, buf, len, flags);
    NetRecord(s, buf, n, 1);
    return n;
}

static int WSAAPI Detour_WSARecv(SOCKET s, LPWSABUF bufs, DWORD count, LPDWORD got,
                                 LPDWORD flags, LPWSAOVERLAPPED ov,
                                 LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    const int rc = g_origWsaRecv(s, bufs, count, got, flags, ov, cr);
    if (rc == 0 && !ov && !cr && got && bufs && count) {
        const DWORD n = (*got < bufs[0].len) ? *got : bufs[0].len;
        NetRecord(s, bufs[0].buf, (int)n, 2);
    }
    return rc;
}

static rtx::net::Share* MapNetShare() {
    wchar_t name[128];
    rtx::net::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::net::Share), name);
    if (!h) return nullptr;
    return (rtx::net::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0,
                                           sizeof(rtx::net::Share));
}

void ResolveNetCapture() {
    g_netShare = MapNetShare();
    if (!g_netShare) { RingLog("net: share map FAILED"); return; }
    g_netShare->magic   = rtx::net::kMagic;
    g_netShare->version = rtx::net::kVersion;
    g_netShare->pid     = GetCurrentProcessId();
    g_netShare->written = 0;
    g_netShare->bytesTotal = 0;
    g_netShare->flags   = 0;
    g_netShare->enable  = 1;
    HMODULE ws2 = LoadLibraryW(L"ws2_32.dll");
    if (!ws2) { RingLog("net: ws2_32 unavailable"); return; }
    auto pRecv = (Recv_t)GetProcAddress(ws2, "recv");
    auto pWsa  = (WSARecv_t)GetProcAddress(ws2, "WSARecv");
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    if (pRecv) { g_origRecv = pRecv; DetourAttach(&(PVOID&)g_origRecv, (PVOID)Detour_Recv); }
    if (pWsa)  { g_origWsaRecv = pWsa; DetourAttach(&(PVOID&)g_origWsaRecv, (PVOID)Detour_WSARecv); }
    if (DetourTransactionCommit() == NO_ERROR) {
        if (pRecv) g_netShare->flags |= 1;
        if (pWsa)  g_netShare->flags |= 2;
        RingLog("net: inbound capture ATTACHED recv=%d wsarecv=%d",
                pRecv ? 1 : 0, pWsa ? 1 : 0);
    } else {
        RingLog("net: inbound capture attach FAILED");
    }
}

// Hooked at the inbound framer (the function the descriptor vector anchor names), which deciphers the opcode and looks it up in the
// descriptor table (ServerOps.h: the fixed-capacity vector, one descriptor per opcode 0..kOpMax).
// Connection object fields (g_conn, read from the framer's code at boot): int opcode (-1 = none), int length, payload ptr,
// cumulative inbound byte counter.
constexpr int kOpMessageGame = rtx::sops::kMessageGame;
rtx::netprobe::Share* g_netProbeShare = nullptr;
rtx::events::Share*   g_eventShare    = nullptr;
rtx::codefind::ConnFields g_conn;
typedef std::uint64_t* (*Framer_t)(std::uint64_t conn, std::uint64_t* out);
static Framer_t g_origFramer = nullptr;

// ---- the wire ring (WireShare.h): whole packets in both directions, one order across them ----
rtx::wire::Share* g_wireShare = nullptr;
static SRWLOCK g_wireLock = SRWLOCK_INIT;
static volatile LONG64 g_wireOrder = 0;

static bool WireArmed() {
    const auto* w = g_wireShare;
    if (!w) return false;
    const std::uint32_t e = w->enable;
    return e != 0 && (std::uint32_t)((std::uint32_t)GetTickCount64() - e) <= rtx::wire::kArmMs;
}

static std::uint64_t WireStamp(std::uint64_t& qpc) {
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    qpc = (std::uint64_t)q.QuadPart;
    return (std::uint64_t)InterlockedIncrement64(&g_wireOrder);
}

static bool WireCopy(std::uint8_t* dst, const std::uint8_t* src, std::uint32_t n) {
    __try { std::memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void WireWrite(std::uint8_t dir, std::uint8_t site, std::int32_t op, std::int32_t len, const std::uint8_t* p,
                      std::uint64_t order, std::uint64_t qpc) {
    auto* w = g_wireShare;
    if (!w) return;
    rtx::wire::Record h{};
    h.dir = dir; h.site = site; h.order = order; h.qpc = qpc; h.opcode = op; h.length = len;
    std::uint32_t kept = p && len > 0 ? (std::uint32_t)len : 0;
    const bool over = kept > rtx::wire::kMaxPayload;
    if (over) kept = rtx::wire::kMaxPayload;
    AcquireSRWLockExclusive(&g_wireLock);
    rtx::wire::Append(w, h, kept, [&](std::uint8_t* dst) { return WireCopy(dst, p, kept); });
    ++w->diag[dir == rtx::wire::kIn ? 0 : 1];
    if (over) ++w->diag[3];
    ReleaseSRWLockExclusive(&g_wireLock);
}

static void EventRecord(std::int32_t op, std::int32_t len, const std::uint8_t* p) {
    auto* ev = g_eventShare;
    if (!ev) return;
    ev->inbound++;
    if (op == kOpMessageGame) return;                         // chat ring owns message_game
    if (op < 0 || op > 0xFF) return;                          // no reference id: nothing asks for it
    if (!((ev->mask[(op >> 5) & 7] >> (op & 31)) & 1u)) return;
    const std::uint64_t i = ev->written;
    rtx::events::Record& r = ev->recs[i % rtx::events::kMaxRecords];
    const std::uint32_t pub = (std::uint32_t)((i + 1) * 2);
    r.seq = pub | 1u;                                         // odd: body in flux
    MemoryBarrier();
    r.tick   = GetTickCount();
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    const std::uint64_t ft64 = ((std::uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    r.wallMs = (std::uint32_t)((ft64 - 116444736000000000ULL) / 10000ULL);
    r.opcode = op;
    r.length = len;
    if (p && len > 0) {
        const std::uint32_t kept =
            (std::uint32_t)(len < rtx::events::kPayload ? len : rtx::events::kPayload);
        std::memcpy(r.payload, p, kept);
    }
    if (len > rtx::events::kPayload) ev->truncated++;
    MemoryBarrier();
    r.seq = pub;                                              // even: published
    MemoryBarrier();
    ev->written = i + 1;
}

// framer-conn self-check counters (hot path): packets seen, opcodes outside the descriptor table,
// fixed wire lengths disagreeing with the descriptor; the first disagreement as (op, len, descriptor).
std::atomic<std::uint32_t> g_connSeen{ 0 }, g_connBadOp{ 0 }, g_connBadLen{ 0 };
std::atomic<std::uint64_t> g_connFirstBad{ 0 };

static void NetProbeRecord(std::uint64_t conn, std::uint64_t* out) {
    auto* sh = g_netProbeShare;
    if (!sh && !g_wireShare) return;
    if (!out || out[0] == 0) return;
    const std::uint32_t now = (std::uint32_t)GetTickCount64();
    const bool armed = sh && sh->enable != 0 && (std::uint32_t)(now - sh->enable) <= 3000;
    __try {
        const std::int32_t op = *(const std::int32_t*)(conn + g_conn.op);
        g_connSeen.fetch_add(1, std::memory_order_relaxed);
        // the table in this image bounds the opcodes; the compiled bound only when it was not found
        const int bound = g_protOk && g_prot.count > 0 ? g_prot.count - 1 : rtx::sops::kOpMax;
        if (op < 0 || op > bound) { g_connBadOp.fetch_add(1, std::memory_order_relaxed); if (armed) sh->diag[2]++; return; }
        const std::int32_t  len = *(const std::int32_t*)(conn + g_conn.len);
        if (ProtReady()) {
            const int dl = rtx::codefind::ProtLength(g_im, g_prot, op);
            if (dl >= 0 && dl != 0x7FFF && dl != len) {       // 0x7FFF: no descriptor for this opcode, nothing to compare
                g_connBadLen.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t none = 0;
                g_connFirstBad.compare_exchange_strong(none, ((std::uint64_t)(std::uint32_t)op << 32) | ((std::uint64_t)((std::uint32_t)len & 0xFFFF) << 16) | ((std::uint32_t)dl & 0xFFFF));
            }
        }
        // a frame handed out again while its handler waits keeps its received count: recorded once
        const std::uint32_t rx  = *(const std::uint32_t*)(conn + g_conn.rx);
        static std::uint32_t s_lastRx = 0xFFFFFFFFu; static std::int32_t s_lastOp = -1;
        if (rx == s_lastRx && op == s_lastOp) { if (armed) sh->diag[3]++; return; }
        s_lastRx = rx; s_lastOp = op;
        const std::uint8_t* p =
            len > 0 ? *(const std::uint8_t* const*)(conn + g_conn.payload) : nullptr;
        if (WireArmed()) {
            std::uint64_t qpc = 0;
            const std::uint64_t order = WireStamp(qpc);
            WireWrite(rtx::wire::kIn, 0, op, len, p, order, qpc);
        }
        if (!sh) return;
        // from here on the packet goes by its reference id (ServerOps.h numbering, PacketIds.h)
        const std::int32_t ref = rtx::pktid::RefOf(op);

        EventRecord(ref, len, p);

        if (ref == kOpMessageGame) {
            rtx::netprobe::ChatRecord& c =
                sh->chat[sh->chatWritten % rtx::netprobe::kChatRecords];
            c.tick   = GetTickCount64();
            c.seq    = sh->chatWritten + 1;
            c.length = len;
            std::uint32_t ck = 0;
            if (p) {
                ck = (std::uint32_t)(len < rtx::netprobe::kChatSnip
                                     ? len : rtx::netprobe::kChatSnip);
                std::memcpy(c.data, p, ck);
            }
            c.kept = ck;
            sh->chatSeen++;
            ++sh->chatWritten;                                // publish last
        }

        if (!armed) return;
        sh->diag[0]++;
        rtx::netprobe::Record& r = sh->recs[sh->written % rtx::netprobe::kMaxRecords];
        r.tick   = GetTickCount64();
        r.seq    = sh->written + 1;
        r.opcode = ref;
        r.length = len;
        r.gtick  = 0;
        std::uint32_t kept = 0;
        if (p) {
            kept = (std::uint32_t)(len < rtx::netprobe::kSnip ? len : rtx::netprobe::kSnip);
            std::memcpy(r.data, p, kept);
        }
        r.kept = kept;
        sh->seen++;
        ++sh->written;                                        // publish last
        sh->diag[1]++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static std::uint64_t* Detour_Framer(std::uint64_t conn, std::uint64_t* out) {
    std::uint64_t* r = g_origFramer(conn, out);
    NetProbeRecord(conn, out);
    return r;
}

// ---- outbound (client->server) capture at the packet builder (MakePacket) ----
// MakePacket returns a 16-byte SharedRef<OutPacket> by hidden pointer: rcx = return slot, then the
// three argument references. The payload is written by the caller AFTER MakePacket returns, so each
// call records the PREVIOUS packet, whose pool block is still intact (the pool reallocates it only
// inside this same call, after the flush). OutPacket: +0x00 opcode, +0x18 buffer.data, +0x20 buffer.pos.
rtx::outbound::Share* g_outboundShare = nullptr;
typedef void* (*MakePacket_t)(void* retSlot, void* descRef, void* sizeRef, void* isaacRef);
// The game and lobby packet builders are the same OutPacket template over different pools, so the
// prologue signature hits both. Each needs its own trampoline; both feed one capture. Up to 4 slots.
static constexpr int kMaxBuilders = 4;
static MakePacket_t g_origMakePacket[kMaxBuilders] = {};
// The payload is written by the caller AFTER MakePacket returns, so we record the PREVIOUS packet on
// the next build. To keep it alive and complete across that gap (the caller's SharedRef is released
// when its scope ends, which would reset/free the packet) we hold our own reference and release it
// after reading. RefCount: uses @ +0x08, weaks @ +0x0C; vtable Dispose @ +0x08, Destroy @ +0x10.
static volatile LONG64 g_pendingObj = 0;   // OutPacket* we hold a ref to
static volatile LONG64 g_pendingCtr = 0;   // its PacketRefCount* (to release our held ref)
static std::uint64_t g_pendingOrder = 0, g_pendingQpc = 0;   // its wire order and time, taken when it was built
static std::uint8_t  g_pendingSite = 0;                      // the builder that made it
static std::uint64_t g_outHits[kMaxBuilders] = {};   // resolved builder entries (attached lazily)
static int  g_outCount = 0;
static bool g_outboundAttached = false;    // off by default; the toggle (share->enable) drives attach/detach

static inline void RefRelease(void* counter) {   // mirror RefCount::Release
    if (!counter) return;
    __try {
        if (_InterlockedDecrement((long*)((char*)counter + 0x08)) == 0) {
            void** vt = *(void***)counter;
            ((void (*)(void*))vt[1])(counter);                    // Dispose (vtable + 0x08)
            if (_InterlockedDecrement((long*)((char*)counter + 0x0C)) == 0)
                ((void (*)(void*))vt[2])(counter);                // Destroy (vtable + 0x10)
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void OutboundFlush() {
    auto* sh = g_outboundShare;
    LONG64 obj = InterlockedExchange64(&g_pendingObj, 0);
    LONG64 ctr = InterlockedExchange64(&g_pendingCtr, 0);
    if (!obj) return;
    const std::uint64_t order = g_pendingOrder, qpc = g_pendingQpc;
    const std::uint8_t site = g_pendingSite;
    const bool ring = sh && sh->enable, wire = WireArmed();
    if (ring || wire) {
        if (ring) sh->diag[3]++;                                                   // had a pending packet to flush
        __try {
            const std::uint64_t base = (std::uint64_t)obj;
            const std::int32_t  opcode = *(const std::int32_t*)(base + 0x00);
            const std::uint8_t* data   = *(const std::uint8_t* const*)(base + 0x18);   // buffer.data
            // Send finalises the wire length at OutPacket+0x28 and zeroes buffer.pos (+0x20), so by the
            // deferred read the length lives at +0x28, not pos.
            const std::int32_t  len    = *(const std::int32_t*)(base + 0x28);          // total wire bytes (opcode + payload)
            if (data && len > 0 && len <= 0x10000) {
                const std::uint32_t payload = (std::uint32_t)(len - 1);                // after the opcode byte
                if (ring) {
                    rtx::outbound::Record& r = sh->recs[sh->written % rtx::outbound::kMaxRecords];
                    r.seq    = sh->written + 1;
                    r.tick   = GetTickCount64();
                    r.opcode = opcode;
                    r.length = (std::int32_t)payload;
                    std::uint32_t kept = payload < (std::uint32_t)rtx::outbound::kSnip ? payload : (std::uint32_t)rtx::outbound::kSnip;
                    if (kept) std::memcpy(r.data, data + 1, kept);
                    r.kept = kept;
                    sh->seen++;
                    ++sh->written;                                                     // publish last
                    sh->diag[0]++;
                }
                if (wire) WireWrite(rtx::wire::kOut, site, opcode, (std::int32_t)payload, data + 1, order, qpc);
            } else {
                if (ring) { sh->diag[4]++; sh->diag[5] = (std::uint32_t)len; }
                if (wire) ++g_wireShare->diag[2];
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { if (ring) sh->diag[4]++; }
    }
    RefRelease((void*)ctr);                                                        // drop our held ref
}

static inline void* MakePacketCommon(int idx, void* retSlot, void* descRef, void* sizeRef, void* isaacRef) {
    if (g_outboundShare) g_outboundShare->diag[2]++;                               // detour fired
    OutboundFlush();                                                               // record + release the previous
    void* ret = g_origMakePacket[idx](retSlot, descRef, sizeRef, isaacRef);
    __try {
        void* ctr = *(void* const*)((const char*)retSlot + 0x00);                  // SharedRef.counter
        void* obj = *(void* const*)((const char*)retSlot + 0x08);                  // SharedRef.object (OutPacket*)
        if (obj && ctr) {
            _InterlockedIncrement((long*)((char*)ctr + 0x08));                     // hold a ref until the next flush
            g_pendingCtr = (LONG64)ctr;
            g_pendingOrder = WireStamp(g_pendingQpc);                              // the opcode took its cipher word here
            g_pendingSite = (std::uint8_t)idx;
            g_pendingObj = (LONG64)obj;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_pendingObj = 0; g_pendingCtr = 0; }
    return ret;
}
static void* Detour_MakePacket0(void* r, void* d, void* s, void* i) { return MakePacketCommon(0, r, d, s, i); }
static void* Detour_MakePacket1(void* r, void* d, void* s, void* i) { return MakePacketCommon(1, r, d, s, i); }
static void* Detour_MakePacket2(void* r, void* d, void* s, void* i) { return MakePacketCommon(2, r, d, s, i); }
static void* Detour_MakePacket3(void* r, void* d, void* s, void* i) { return MakePacketCommon(3, r, d, s, i); }
static void* (*const g_makePacketDetours[kMaxBuilders])(void*, void*, void*, void*) = {
    Detour_MakePacket0, Detour_MakePacket1, Detour_MakePacket2, Detour_MakePacket3 };

// Every .text match of the builder prologue, mapped to its .pdata entry (up to kMaxBuilders).
static int FindMakePacketAll(std::uint64_t* out) {
    auto dos = (const IMAGE_DOS_HEADER*)g_base;
    auto nt  = (const IMAGE_NT_HEADERS*)(g_base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    std::uint64_t tb = 0, ts = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s)
        if (sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) { tb = g_base + sec[s].VirtualAddress; ts = sec[s].Misc.VirtualSize; break; }
    if (!tb || !ts) return 0;
    const unsigned char* body = rtx::sig::kMakePacketBody;
    const unsigned char* mask = rtx::sig::kMakePacketMask;
    const std::size_t blen = sizeof(rtx::sig::kMakePacketBody);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const RUNTIME_FUNCTION* rf = (dir.VirtualAddress && dir.Size) ? (const RUNTIME_FUNCTION*)(g_base + dir.VirtualAddress) : nullptr;
    const std::uint32_t rfn = rf ? dir.Size / sizeof(RUNTIME_FUNCTION) : 0;
    int n = 0;
    __try {
        const unsigned char* b = (const unsigned char*)tb;
        for (std::uint64_t i = 0; i + blen < ts && n < kMaxBuilders; ++i) {
            bool ok = true;
            for (std::uint64_t j = 0; j < blen; ++j) if (mask[j] && b[i + j] != body[j]) { ok = false; break; }
            if (!ok) continue;
            std::uint64_t entry = tb + i;
            std::uint32_t rva = (std::uint32_t)(entry - g_base);
            for (std::uint32_t k = 0; k < rfn; ++k)
                if (rf[k].BeginAddress <= rva && rva < rf[k].EndAddress) { entry = g_base + rf[k].BeginAddress; break; }
            out[n++] = entry;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return n;
}

// The wire lengths ServerOps.h compiles against the descriptors this image carries, once at boot.
void PacketsCheck() {
    const char* F = "Chat capture|Events channel|Zone events|Var updates|GE offers|Engine markers";
    if (!g_protOk || g_prot.count <= 0) {
        CheckLine("packets", "SKIP", "unverified", "descriptors", "-", F, "a descriptor vector in the image",
                  "UNVERIFIED: descriptor vector not found in the image, wire lengths not compared");
        return;
    }
    // each packet the decoders know, at the opcode it carries in this exe (PacketIds.h)
    const auto& P = rtx::pktid::Current();
    char detail[600]; std::size_t at = 0; int n = 0, bad = 0, lost = 0;
    auto one = [&](int ref, int want, const char* name) {
        ++n;
        const int op = rtx::pktid::LiveOf(ref);
        if (op < 0) {
            ++lost;
            if (at < sizeof(detail) - 64)
                at += (std::size_t)std::snprintf(detail + at, sizeof(detail) - at, "%s%s (0x%02x on the reference build) not found in this exe", at ? "; " : "GONE: ", name, ref);
            return;
        }
        const int dl = rtx::codefind::ProtLength(g_im, g_prot, op);
        if (dl == want) return;
        ++bad;
        if (at < sizeof(detail) - 64)
            at += (std::size_t)std::snprintf(detail + at, sizeof(detail) - at, "%s%s 0x%02x length %d, expected %d", at ? "; " : "FORMAT: ", name, op, dl, want);
    };
    for (const auto& e : rtx::sops::kExpected) one(e.op, e.len, e.name);
    one(rtx::sops::kTileTrail, -2, "tile_trail");
    char exp[32], got[32];
    std::snprintf(exp, sizeof(exp), "%d", n);
    std::snprintf(got, sizeof(got), "%d/%d", n - bad - lost, g_prot.count);
    if (bad || lost) { CheckLine("packets", "FAIL", bad ? "format" : "gone", exp, got, F, "", detail); return; }
    if (P.ok) std::snprintf(detail, sizeof(detail), "%d descriptors; the %d known packets found by identity (%d of %d reference packets: %d by name, %d by order, %d by length) and their wire lengths agree",
                            g_prot.count, n, P.c.byName + P.c.byOrder + P.c.byLength, P.c.refCount, P.c.byName, P.c.byOrder, P.c.byLength);
    else std::snprintf(detail, sizeof(detail), "%d descriptors, %d wire lengths agree with the compiled numbering (packet identity not read: %s)", g_prot.count, n, P.why.c_str());
    CheckLine("packets", "OK", P.ok ? "" : "fallback", exp, got, F, "", detail);
}

static rtx::events::Share* MapEventShare() {
    wchar_t name[128];
    rtx::events::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::events::Share), name);
    if (!h) return nullptr;
    return (rtx::events::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0,
                                              sizeof(rtx::events::Share));
}

static rtx::netprobe::Share* MapNetProbeShare() {
    wchar_t name[rtx::ipc::kNameChars];
    rtx::netprobe::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::netprobe::Share), name);
    if (!h) return nullptr;
    return (rtx::netprobe::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0,
                                                sizeof(rtx::netprobe::Share));
}

static rtx::wire::Share* MapWireShare() {
    wchar_t name[rtx::ipc::kNameChars];
    rtx::wire::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::wire::Share), name);
    if (!h) return nullptr;
    return (rtx::wire::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0,
                                            sizeof(rtx::wire::Share));
}

bool GuardedConnFields(std::uint64_t framer, rtx::codefind::ConnFields& f) {
    __try { return g_imOk && rtx::codefind::FramerFields(g_im, framer, f); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static rtx::outbound::Share* MapOutboundShare() {
    wchar_t name[rtx::ipc::kNameChars];
    rtx::outbound::MakeSectionName(GetCurrentProcessId(), name);
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(rtx::outbound::Share), name);
    if (!h) return nullptr;
    return (rtx::outbound::Share*)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0,
                                                sizeof(rtx::outbound::Share));
}

// Resolve MakePacket by signature and attach the outbound capture detour. Self-calibrating (no fixed
// offset); a miss leaves the feature off and records a hook line. Called from ResolveNetProbe.
void ResolveOutbound() {
    g_outboundShare = MapOutboundShare();
    if (!g_outboundShare) { RingLog("outbound: share map FAILED"); return; }
    auto* os = g_outboundShare;
    os->magic = rtx::outbound::kMagic; os->version = rtx::outbound::kVersion;
    os->pid = GetCurrentProcessId(); os->enable = 0; os->written = 0; os->seen = 0;
    os->flags = 0; os->builderRva = 0;
    for (int i = 0; i < 8; ++i) os->diag[i] = 0;
    // Resolve both outbound builders (game + lobby) but DO NOT attach: the hook is off by default and
    // installed only when the developer panel toggles it on (share->enable), via OutboundPoll below.
    g_outCount = FindMakePacketAll(g_outHits);
    g_outboundAttached = false;
    if (g_outCount <= 0) { RingLog("outbound: builder NOT FOUND (hook unavailable)"); return; }
    os->builderRva = (std::uint32_t)(g_outHits[0] - g_base);
    os->diag[1] = (std::uint32_t)g_outCount;
    if (g_wireShare) {
        g_wireShare->builders = (std::uint32_t)g_outCount;
        for (int i = 0; i < g_outCount && i < 4; ++i) g_wireShare->builderRva[i] = (std::uint32_t)(g_outHits[i] - g_base);
    }
    RingLog("outbound: builder resolved (%d site(s)) rva=0x%llx; hook OFF by default (toggle in dev panel)",
            g_outCount, (unsigned long long)(g_outHits[0] - g_base));
}

// Attach/detach the outbound capture to match the toggle (share->enable) or an armed wire ring. Called
// from the Worker poll loop. Attaches the deferred capture to every resolved builder when first enabled;
// detaches when off.
void OutboundPoll() {
    auto* sh = g_outboundShare;
    if (!sh || g_outCount <= 0) return;
    const bool want = sh->enable != 0 || WireArmed();
    if (want == g_outboundAttached) return;
    int done = 0;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    for (int i = 0; i < g_outCount; ++i) {
        if (want) {
            g_origMakePacket[i] = (MakePacket_t)g_outHits[i];
            if (DetourAttach(&(PVOID&)g_origMakePacket[i], (PVOID)g_makePacketDetours[i]) == NO_ERROR) ++done;
        } else {
            if (DetourDetach(&(PVOID&)g_origMakePacket[i], (PVOID)g_makePacketDetours[i]) == NO_ERROR) ++done;
        }
    }
    const bool ok = (DetourTransactionCommit() == NO_ERROR) && done == g_outCount;
    if (want) {
        g_outboundAttached = ok;
        if (ok) { sh->flags |= 1; if (g_wireShare) g_wireShare->flags |= 2; RingLog("outbound: hook attached (%d site(s)) on toggle", g_outCount); }
        else    { sh->flags &= ~1u; RingLog("outbound: hook attach FAILED on toggle (%d/%d)", done, g_outCount); }
    } else {
        // Leave any held ref in place: it is released on the packet-build thread by the first flush of
        // the next capture session, avoiding a cross-thread Dispose from the Worker here.
        if (ok) { g_outboundAttached = false; sh->flags &= ~1u; if (g_wireShare) g_wireShare->flags &= ~2u; RingLog("outbound: hook detached on toggle"); }
    }
}

void ResolveNetProbe() {
    g_netProbeShare = MapNetProbeShare();
    if (!g_netProbeShare) { RingLog("netprobe: share map FAILED"); return; }
    auto* sh = g_netProbeShare;
    sh->magic = rtx::netprobe::kMagic; sh->version = rtx::netprobe::kVersion;
    sh->pid = GetCurrentProcessId(); sh->enable = 0; sh->written = 0; sh->seen = 0;
    sh->flags = 0; sh->framerRva = 0;
    sh->chatWritten = 0; sh->chatSeen = 0;
    for (int i = 0; i < 8; ++i) sh->diag[i] = 0;
    g_eventShare = MapEventShare();
    if (g_eventShare) {
        auto* ev = g_eventShare;
        if (ev->magic != rtx::events::kMagic || ev->version != rtx::events::kVersion || !ev->maskSet)
            for (int i = 0; i < 8; ++i) ev->mask[i] = rtx::events::kDefaultMask[i];
        ev->magic = rtx::events::kMagic; ev->version = rtx::events::kVersion;
        ev->pid = GetCurrentProcessId(); ev->flags = 0;
        ev->written = 0; ev->truncated = 0; ev->inbound = 0;
    } else {
        RingLog("events: share map FAILED");
    }
    g_wireShare = MapWireShare();
    if (g_wireShare) {
        auto* w = g_wireShare;
        w->version = rtx::wire::kVersion; w->pid = GetCurrentProcessId();
        w->enable = 0; w->written = 0; w->oldest = 0; w->records = 0;
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); w->qpcFreq = (std::uint64_t)f.QuadPart;
        w->ringBytes = rtx::wire::kRingBytes; w->flags = 0; w->framerRva = 0; w->builders = 0; w->connFromCode = 0;
        for (int i = 0; i < 4; ++i) { w->builderRva[i] = 0; w->conn[i] = 0; }
        for (int i = 0; i < 8; ++i) w->diag[i] = 0;
        MemoryBarrier();
        w->magic = rtx::wire::kMagic;
    } else {
        RingLog("wire: share map FAILED");
    }
    // Framer entry prologue; the `test rcx,rcx; jz; cmp dword[rcx],2` tail makes it unique, jz rel32 wildcarded.
    // The anchor is the function the descriptor vector names (the one comparing against its count).
    const Located lf = Locate("framer", FindVarOpWild(rtx::sig::kFramerBody, rtx::sig::kFramerMask, sizeof(rtx::sig::kFramerBody)));
    PacketsCheck();
    const std::uint64_t p = lf.use;
    if (!p) { HookLineL("framer", lf, false); return; }
    sh->framerRva = (std::uint32_t)(p - g_base);
    {
        rtx::codefind::ConnFields f;
        const bool read = GuardedConnFields(p, f);
        if (read) g_conn = f;
        const int n = ((g_conn.fromCode & 1) != 0) + ((g_conn.fromCode & 2) != 0) + ((g_conn.fromCode & 4) != 0) + ((g_conn.fromCode & 8) != 0);
        RingLog("framer fields: opcode +0x%x length +0x%x payload +0x%x received +0x%x, %d of 4 from the framer's code (compiled +0x%x +0x%x +0x%x +0x%x)",
                g_conn.op, g_conn.len, g_conn.payload, g_conn.rx, n,
                rtx::sops::kConnOp, rtx::sops::kConnLen, rtx::sops::kConnPayload, rtx::sops::kConnRx);
        if (g_wireShare) {
            g_wireShare->framerRva = sh->framerRva;
            g_wireShare->conn[0] = g_conn.op; g_wireShare->conn[1] = g_conn.len;
            g_wireShare->conn[2] = g_conn.payload; g_wireShare->conn[3] = g_conn.rx;
            g_wireShare->connFromCode = g_conn.fromCode;
        }
    }
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    g_origFramer = (Framer_t)p;
    DetourAttach(&(PVOID&)g_origFramer, (PVOID)Detour_Framer);
    const bool framerOk = DetourTransactionCommit() == NO_ERROR;
    if (framerOk) {
        sh->flags |= 1;
        if (g_eventShare) g_eventShare->flags |= 1;
        if (g_wireShare) g_wireShare->flags |= 1;
    }
    HookLineL("framer", lf, framerOk);

    ResolveOutbound();
}

void ResolveSpecialObserver() {
    g_specialShare = MapSpecialShare();
    if (g_specialShare) {
        g_specialShare->magic = rtx::special::kMagic; g_specialShare->version = rtx::special::kVersion;
        g_specialShare->pid = GetCurrentProcessId();
        g_specialShare->enable = 0; g_specialShare->count = 0; g_specialShare->seq = 0; g_specialShare->flags = 0;
        g_specialShare->diag[0] = g_specialShare->diag[1] = g_specialShare->diag[2] = 0;
        g_specialShare->diag[3] = g_specialShare->diag[4] = g_specialShare->diag[5] = 0;
        g_specialShare->diag[6] = g_specialShare->diag[7] = 0;
        g_specialShare->diag[8] = g_specialShare->diag[9] = g_specialShare->diag[10] = g_specialShare->diag[11] = 0;
    }
    // Object-submit fn: mov rcx,rdx; mov r8d,0x47; mov r14,rdx; call <rel32>; mov rcx,[rbx+0x140]; cmp rcx,[rbx+0x148]
    std::uint64_t p = FindVarOpWild(rtx::sig::kObjSubmitBody, rtx::sig::kObjSubmitMask, sizeof(rtx::sig::kObjSubmitBody));
    if (p) {
        if (g_specialShare) g_specialShare->diag[5] = (std::uint32_t)(p - g_base);   // resolved fn RVA
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        g_origObjSubmit = (ObjSubmit_t)p;
        DetourAttach(&(PVOID&)g_origObjSubmit, (PVOID)Detour_ObjSubmit);
        const bool ok = DetourTransactionCommit() == NO_ERROR;
        if (ok && g_specialShare) { g_specialShare->flags |= 1; g_specialShare->diag[3] = 1; g_hookInstallMs = GetTickCount64(); }
        HookLine("spawn-hook", p, ok);
    } else HookLine("spawn-hook", 0, false);

    // Object-delete fn (rs2client+0x50AA40): prologue + rcx+0x140 / rdi+0x138 worker-vec compare.
    std::uint64_t pd = FindVarOp(rtx::sig::kObjDelBody, sizeof(rtx::sig::kObjDelBody));
    if (pd) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        g_origObjDel = (ObjDel_t)pd;
        DetourAttach(&(PVOID&)g_origObjDel, (PVOID)Detour_ObjDel);
        HookLine("del-hook", pd, DetourTransactionCommit() == NO_ERROR);
    } else HookLine("del-hook", 0, false);

    // Per-type display hooks (vtable slot 7). The type-4 pattern starts mid-function at the flag
    // byte test; the hook goes on the function start. The family anchor offers every 36-slot
    // class, so it can only confirm a hit here, never choose one.
    const Located l4 = Locate("t4-display", FindVarOp(rtx::sig::kT4DisplayBody, sizeof(rtx::sig::kT4DisplayBody)));
    if (l4.use) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        g_origT4Display = (Display_t)l4.use;
        DetourAttach(&(PVOID&)g_origT4Display, (PVOID)Detour_T4Display);
        HookLineL("t4-display", l4, DetourTransactionCommit() == NO_ERROR);
    } else HookLineL("t4-display", l4, false);

    const Located l13 = Locate("t13-display", FindVarOp(rtx::sig::kT13DisplayBody, sizeof(rtx::sig::kT13DisplayBody)));
    if (l13.use) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        g_origT13Display = (Display_t)l13.use;
        DetourAttach(&(PVOID&)g_origT13Display, (PVOID)Detour_T13Display);
        HookLineL("t13-display", l13, DetourTransactionCommit() == NO_ERROR);
    } else HookLineL("t13-display", l13, false);

}

void PublishSpecials(rtx::special::Share* sh) {
    if (!sh) return;
    std::uint32_t now = (std::uint32_t)GetTickCount64();
    g_specialOn.store(sh->enable != 0 && (std::uint32_t)(now - sh->enable) < 3000, std::memory_order_relaxed);
    if (!g_specialOn.load(std::memory_order_relaxed)) { sh->seq++; MemoryBarrier(); sh->count = 0; MemoryBarrier(); sh->seq++; return; }
    rtx::special::Highlight out[rtx::special::kMaxHighlights];
    std::uint32_t c = 0;
    for (int pass = 0; pass < 2; ++pass)
    for (int i = 0; i < kHiRingCap && c < (std::uint32_t)rtx::special::kMaxHighlights; ++i) {
        rtx::special::Highlight hh = g_hiRing[i];                 // racy POD copy, range-guarded
        if (hh.stamp == 0 || (std::uint32_t)(now - hh.stamp) > rtx::special::kStaleMs) continue;
        if ((hh.kind == rtx::special::kKindAdorn) != (pass == 1)) continue;
        bool dup = false;
        for (std::uint32_t j = 0; j < c; ++j) {
            bool same = hh.uid ? (out[j].uid == hh.uid)
                              : (out[j].uid == 0 && out[j].type == hh.type && out[j].gfx == hh.gfx &&
                                 out[j].x == hh.x && out[j].y == hh.y && out[j].plane == hh.plane);
            if (same) { if (hh.stamp > out[j].stamp) out[j] = hh; dup = true; break; }
        }
        if (!dup) out[c++] = hh;
    }
    sh->seq++;                                    // odd: mid-update
    MemoryBarrier();
    std::memcpy(sh->items, out, (std::size_t)c * sizeof(rtx::special::Highlight));
    sh->count = c;
    MemoryBarrier();
    sh->seq++;                                    // even: complete
}

std::uint64_t FindLocalPlayerSub() {
    std::uint64_t root = Root();
    std::uint64_t cont = R64(root + OffContainer());
    int idx = R32(cont + rtx::scn::kActiveIdx);
    std::uint64_t arr = R64(cont + rtx::scn::kEntryArr);
    if (!IsHeap(arr) || idx < 0) return 0;
    std::uint64_t W = R64(arr + (std::uint64_t)idx * 0x10 + rtx::scn::kEntryWv);
    std::uint64_t wk = SceneWorker(W);
    std::uint64_t vb = R64(wk + kVecBegin), ve = R64(wk + kVecEnd);
    if (!IsHeap(vb) || ve <= vb) return 0;
    std::uint64_t pdata = R64(root + OffPlayerData());
    int luid = IsHeap(pdata) ? R32(pdata + rtx::scn::kLocalUid) : -1;
    std::uint64_t n = (ve - vb) / 8; if (n > 30000) n = 30000;
    for (std::uint64_t i = 0; i < n; ++i) {
        std::uint64_t ep = R64(vb + i * 8);
        if (!IsHeap(ep)) continue;
        std::uint64_t sub = R64(ep + kSecPtr);
        if (IsHeap(sub) && R8(sub + kType) == 2 && R32(sub + rtx::scn::kUid) == luid) return sub;
    }
    return 0;
}

// ---- live self-checks: boot record lines written once and again when a state changes ----
struct CheckState { int state = -1; };
bool Transition(CheckState& c, int state) { if (c.state == state) return false; c.state = state; return true; }

// The root's layout: the player var store at its compiled offset (or the adopted one), the game
// state and the scene view chain behind it.
void RootCheck() {
    static CheckState s;
    static ULONGLONG s_objectSince = 0;
    const char* F = "Scene objects|Ground items|Specials|Hover outline|In-frame labels|Overhead anchors";
    char exp[24], got[24], detail[400];
    std::snprintf(exp, sizeof(exp), "0x%x", rtx::coff::varpMgr);
    std::snprintf(got, sizeof(got), "0x%llx", (unsigned long long)OffVarpMgr());
    const std::uint64_t global = g_rootGlobal ? g_rootGlobal : g_anchorGlobal;
    const std::uint64_t root = global ? R64(global) : 0;
    if (!root || !IsHeap(root) || !InModule(R64(root))) {
        s_objectSince = 0;
        if (Transition(s, 0)) CheckLine("scene-root", "SKIP", "", exp, "-", F, "log in", g_anchorGlobal ? "root global holds no object yet" : "root global not decoded from the image");
        return;
    }
    if (g_rootGlobal && g_rootMethod == 2) {
        if (Transition(s, 3)) CheckLine("scene-root", "OK", "unverified", exp, got, F, "", "UNVERIFIED: root found by a structural scan; the anchor global did not validate");
        return;
    }
    int count = 0, shared = 0;
    const int store = VarStoreAt(root, OffVarpMgr(), &count, &shared);
    const std::int32_t status = R32(root + OffStatus());
    if (g_rootGlobal && g_rootMethod == 1 && store) {
        if (g_mdShift) {
            if (Transition(s, 2)) {
                std::snprintf(detail, sizeof(detail), "MOVED: player vars at 0x%llx, the client's code 0x%x, adopted (shift %+lld for every root field; status %d, %d vars, store vtable shared by %d classes)",
                              (unsigned long long)OffVarpMgr(), rtx::coff::varpMgr, (long long)g_mdShift, status, count, shared);
                CheckLine("scene-root", "OK", "moved", exp, got, F, "", detail);
            }
        } else if (Transition(s, 1)) {
            std::snprintf(detail, sizeof(detail), "player vars at 0x%x (store vtable shared by %d classes, %d vars), status %d, player data and scene view on the heap",
                          rtx::coff::varpMgr, shared, count, status);
            CheckLine("scene-root", "OK", "", exp, got, F, "", detail);
        }
        return;
    }
    // an object sits in the root global but the chain does not validate: before login that is the
    // scene not being loaded; in the world it is a layout this module does not know
    if (!s_objectSince) s_objectSince = GetTickCount64();
    if (store && status != 30) {
        if (Transition(s, 4)) {
            std::snprintf(detail, sizeof(detail), "root object present, game state %d (30 = in the world), scene not loaded", status);
            CheckLine("scene-root", "SKIP", "", exp, got, F, "log in", detail);
        }
        return;
    }
    if (GetTickCount64() - s_objectSince < 20000) {
        if (Transition(s, 5)) CheckLine("scene-root", "SKIP", "", exp, "-", F, "log in", "root object present, waiting for the scene");
        return;
    }
    if (Transition(s, 6)) {
        int found = 0;
        FindVarStore(root, &found);
        std::snprintf(detail, sizeof(detail), "GONE: root never validated: player vars %s 0x%llx (%d store candidates in the block), status at 0x%llx reads %d, player data at 0x%llx %s, scene view at 0x%llx %s",
                      store ? "at" : "not at", (unsigned long long)OffVarpMgr(), found, (unsigned long long)OffStatus(), status,
                      (unsigned long long)OffPlayerData(), IsHeap(R64(root + OffPlayerData())) ? "a pointer" : "not a pointer",
                      (unsigned long long)OffContainer(), IsHeap(R64(root + OffContainer())) ? "a pointer" : "not a pointer");
        CheckLine("scene-root", "FAIL", "gone", exp, got, F, "", detail);
    }
}

// The player registry: root -> registry +0x10 array, index * 8, entry +0x38 names the local
// player found by uid in the scene worker's vector (the route the engine ops and labels take).
void PlayerEntityCheck(std::uint64_t root, std::uint64_t lps) {
    static CheckState s;
    const char* F = "In-frame labels|Overhead anchors|Hide players";
    if (!root || !lps) {
        if (Transition(s, 0)) CheckLine("player-entity", "SKIP", "", "-", "-", F, "log in", "local player not found in the scene yet");
        return;
    }
    const std::uint64_t pdata = R64(root + OffPlayerData());
    const int luid = IsHeap(pdata) ? R32(pdata + rtx::scn::kLocalUid) : -1;
    const std::uint64_t reg = R64(root + OffPlayers());
    const std::uint64_t arr = IsHeap(reg) ? R64(reg + 0x10) : 0;
    const std::uint64_t entry = (IsHeap(arr) && luid >= 0 && luid < 0x10000) ? R64(arr + (std::uint64_t)luid * 8) : 0;
    const std::uint64_t ent = IsHeap(entry) ? R64(entry + 0x38) : 0;
    char exp[24], got[24], detail[300];
    std::snprintf(exp, sizeof(exp), "0x%llx", (unsigned long long)lps);
    std::snprintf(got, sizeof(got), "0x%llx", (unsigned long long)ent);
    if (ent == lps) {
        if (Transition(s, 1)) {
            std::snprintf(detail, sizeof(detail), "registry at 0x%llx, entry %d +0x38 names the local player", (unsigned long long)OffPlayers(), luid);
            CheckLine("player-entity", "OK", "", exp, got, F, "", detail);
        }
        return;
    }
    if (Transition(s, 2)) {
        std::snprintf(detail, sizeof(detail), "FORMAT: player registry at 0x%llx (+0x10 array, index %d, entry +0x38) %s; the local player by uid is 0x%llx",
                      (unsigned long long)OffPlayers(), luid, !IsHeap(reg) ? "is not a pointer" : !IsHeap(arr) ? "has no array" : !IsHeap(entry) ? "has no entry for the local index" : "names another object",
                      (unsigned long long)lps);
        CheckLine("player-entity", "FAIL", "format", exp, got, F, "", detail);
    }
}

// Ground item stacks: sub +0x70/+0x78 bound stacks of 0x90 bytes with the item id first.
void GroundCheck() {
    static CheckState s;
    const char* F = "Ground items|Loot";
    const std::uint32_t t3 = g_groundType3.load(std::memory_order_relaxed), none = g_groundNoStacks.load(std::memory_order_relaxed);
    const std::uint32_t ok = g_groundIdOk.load(std::memory_order_relaxed), bad = g_groundIdBad.load(std::memory_order_relaxed);
    if (!t3) {
        if (Transition(s, 0)) CheckLine("ground-stacks", "SKIP", "", "-", "-", F, "stand near a ground item", "no ground item entity seen yet");
        return;
    }
    char exp[24], got[32], detail[300];
    std::snprintf(exp, sizeof(exp), "ids");
    std::snprintf(got, sizeof(got), "%u/%u", ok, ok + bad);
    if (ok && bad * 20 <= ok && none * 4 <= t3) {
        if (Transition(s, 1)) {
            std::snprintf(detail, sizeof(detail), "%u ground item entities, %u stack ids in the item range, %u out of it", t3, ok, bad);
            CheckLine("ground-stacks", "OK", "", exp, got, F, "", detail);
        }
        return;
    }
    if (Transition(s, 2)) {
        std::snprintf(detail, sizeof(detail), "FORMAT: ground item stacks at sub+0x70/+0x78 x 0x90: %u entities, %u without a readable stack array, %u ids in the item range, %u out of it",
                      t3, none, ok, bad);
        CheckLine("ground-stacks", "FAIL", "format", exp, got, F, "", detail);
    }
}

// The framer's connection object: the opcode field (g_conn) within the descriptor table, fixed
// lengths in the length field equal to the descriptor's.
void ConnCheck() {
    static CheckState s;
    const char* F = "Chat capture|Events channel|Zone events|Var updates|GE offers|Packet feed";
    RefreshProt();
    const std::uint32_t seen = g_connSeen.load(std::memory_order_relaxed);
    if (seen < 50) {
        if (Transition(s, 0)) CheckLine("framer-conn", "SKIP", "", "-", "-", F, "in the world with packets flowing", "fewer than 50 packets framed so far");
        return;
    }
    const std::uint32_t badOp = g_connBadOp.load(std::memory_order_relaxed), badLen = g_connBadLen.load(std::memory_order_relaxed);
    const int bound = g_protOk && g_prot.count > 0 ? g_prot.count - 1 : rtx::sops::kOpMax;
    char exp[24], got[32], detail[300];
    std::snprintf(exp, sizeof(exp), "+0x%x/+0x%x", g_conn.op, g_conn.len);
    std::snprintf(got, sizeof(got), "%u/%u", seen - badOp - badLen, seen);
    if (badLen) {
        if (Transition(s, 2)) {
            const std::uint64_t first = g_connFirstBad.load(std::memory_order_relaxed);
            std::snprintf(detail, sizeof(detail), "FORMAT: connection +0x30 length %d disagrees with descriptor %d on opcode 0x%02x (%u of %u packets)",
                          (int)(std::int16_t)((first >> 16) & 0xFFFF), (int)(std::int16_t)(first & 0xFFFF), (unsigned)(first >> 32), badLen, seen);
            CheckLine("framer-conn", "FAIL", "format", exp, got, F, "", detail);
        }
        return;
    }
    if (badOp * 100 > seen) {
        if (Transition(s, 3)) {
            std::snprintf(detail, sizeof(detail), "FORMAT: %u of %u opcodes at connection +0x2c lie outside 0..0x%x", badOp, seen, bound);
            CheckLine("framer-conn", "FAIL", "format", exp, got, F, "", detail);
        }
        return;
    }
    if (Transition(s, ProtReady() ? 1 : 4)) {
        std::snprintf(detail, sizeof(detail), "%u packets, opcodes within 0..0x%x, fixed lengths agree with the descriptors%s", seen, bound,
                      ProtReady() ? "" : " (lengths not compared: no descriptor vector)");
        CheckLine("framer-conn", "OK", ProtReady() ? "" : "unverified", exp, got, F, "", detail);
    }
}

// The var cache: entries keyed by the var id and domain read from the script constants (config id
// +8, domain +0x38 -> +8), the panel position varcs among them.
void VarCacheCheck() {
    static CheckState s;
    const char* F = "Live variable changes|Panel positions";
    std::size_t n = 0, player = 0, client = 0, panel = 0;
    {
        std::lock_guard<std::mutex> lk(g_varMu);
        for (const auto& kv : g_storageCache) {
            ++n;
            const std::uint32_t domain = kv.first >> 16;
            if (domain == kDomainPlayer) ++player;
            else if (domain == kDomainClient) { ++client; if (IsPanelVar((std::uint16_t)(kv.first & 0xFFFF))) ++panel; }
        }
    }
    const std::uint32_t bad = g_varKeyBad.load(std::memory_order_relaxed);
    char exp[24], got[32], detail[300];
    std::snprintf(exp, sizeof(exp), "id,domain");
    std::snprintf(got, sizeof(got), "%zu/%u", n, bad);
    if (!n && !bad) {
        if (Transition(s, 0)) CheckLine("var-cache", "SKIP", "", exp, "-", F, "scripts pushing vars", "no var constant resolved yet");
        return;
    }
    if (bad >= 4 && bad * 10 > n) {   // a few rejects are a torn read of a script on its way out, not a layout change
        if (Transition(s, 2)) {
            std::snprintf(detail, sizeof(detail), "FORMAT: %u var constants read an id above 0xffff or a domain above %u at config +8 / +0x38 -> +8; %zu resolved", bad, kDomainMax, n);
            CheckLine("var-cache", "FAIL", "format", exp, got, F, "", detail);
        }
        return;
    }
    if (Transition(s, 1)) {
        std::snprintf(detail, sizeof(detail), "%zu vars cached by id and domain: %zu player, %zu client (%zu panel position vars), %zu other; %u constants rejected",
                      n, player, client, panel, n - player - client, bad);
        CheckLine("var-cache", "OK", "", exp, got, F, "", detail);
    }
}

// The chat store's second index (the tree at +0x20, size +0x40): the unlink leaves it alone, which
// holds as long as chat lines do not enter it. Watched on the lines the notify hook sees.
void ChatTreeCheck() {
    static CheckState s;
    const char* F = "Chat mute";
    std::uint32_t lines = 0, changes = 0; std::int64_t first = 0, last = 0;
    rtx::chatfilter::TreeStats(lines, changes, first, last);
    char exp[24], got[32], detail[300];
    std::snprintf(exp, sizeof(exp), "static");
    std::snprintf(got, sizeof(got), "%lld/%u", (long long)last, changes);
    if (lines < 40) {   // the tree fills over the first lines of a session (8 entries seen live)
        if (Transition(s, 0)) CheckLine("chat-tree", "SKIP", "", exp, "-", F, "40 chat lines", "fewer than 40 chat lines seen by the notify hook");
        return;
    }
    if (changes * 2 >= lines) {
        if (Transition(s, 2)) {
            std::snprintf(detail, sizeof(detail), "FORMAT: the tree at chat store +0x20 changed size on %u of %u lines (%lld -> %lld): chat lines enter it, so the unlink is refused and a muted line is skipped instead",
                          changes, lines, (long long)first, (long long)last);
            CheckLine("chat-tree", "FAIL", "format", exp, got, F, "", detail);
        }
        return;
    }
    if (Transition(s, 1)) {
        std::snprintf(detail, sizeof(detail), "tree size %lld held across %u lines (%u changes): chat lines do not enter the tree at +0x20, the records map at +0x878 is the only index to unlink from",
                      (long long)last, lines, changes);
        CheckLine("chat-tree", "OK", "", exp, got, F, "", detail);
    }
}

void LiveChecks(std::uint64_t root, std::uint64_t localPlayerSub) {
    static ULONGLONG s_next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < s_next) return;
    s_next = now + 2000;
    RootCheck();
    PlayerEntityCheck(root, localPlayerSub);
    GroundCheck();
    ConnCheck();
    VarCacheCheck();
    ChatTreeCheck();
}

// ---- Session rebind --------------------------------------------------
// The channels this module publishes are created once while the hooks go in.
// When the launcher issues a new session the names change, so each one is
// re-created here and its header re-initialised. Called from the worker loop,
// where it costs a pointer test per tick until a session actually changes.
//
// Old views are left mapped. Detours on other threads write through these
// pointers, and a rebind cannot know when they are between instructions, so
// the previous view stays valid for the life of the process. The cost is a few
// kilobytes per rebind, and a rebind only happens when the launcher restarts.
//
// State that came from installing the hooks is carried across, because the
// hooks are installed once and are deliberately not touched here.
std::uint32_t g_varcFlagsSticky      = 0;
std::uint32_t g_renderInstalledStick = 0;
std::uint32_t g_eventFlagsSticky     = 0;
std::uint32_t g_netProbeFlagsSticky  = 0;
std::uint32_t g_netProbeFramerRva    = 0;
std::uint32_t g_specialFlagsSticky   = 0;
std::uint32_t g_specialHookSticky    = 0;   // diag[3], installed marker
std::uint32_t g_specialRvaSticky     = 0;   // diag[5], resolved fn RVA

void EnsureProducers(Share*& sh) {
    static std::uint32_t s_gen = 0;
    static bool s_varcStale = false;            // the var view in use still has the previous session's name
    if (rtx::ipc::SessionChanged(s_gen)) {
        if (auto* vs = g_varcShare.load(std::memory_order_relaxed)) g_varcFlagsSticky = vs->flags;
        if (g_renderShare) g_renderInstalledStick = g_renderShare->installed;
        if (g_eventShare)  g_eventFlagsSticky     = g_eventShare->flags;
        if (g_specialShare) {
            g_specialFlagsSticky = g_specialShare->flags;
            g_specialHookSticky  = g_specialShare->diag[3];
            g_specialRvaSticky   = g_specialShare->diag[5];
        }
        if (g_netProbeShare) {
            g_netProbeFlagsSticky = g_netProbeShare->flags;
            g_netProbeFramerRva   = g_netProbeShare->framerRva;
        }

        sh                = nullptr;
        g_groundShare     = nullptr;
        s_varcStale       = true;     // replaced below, never nulled: the var detours read it at any moment
        g_renderShare     = nullptr;
        g_specialShare    = nullptr;
        g_eventShare      = nullptr;
        g_netProbeShare   = nullptr;
        RingLog("session: producer channels rebinding");
    }

    const std::uint32_t pid = GetCurrentProcessId();

    if (!sh) {
        sh = MapShare();
        if (sh) {
            sh->magic = rtx::scene::kMagic;
            sh->version = rtx::scene::kVersion;
            sh->pid = pid;
            sh->count = 0; sh->diag_len = 0; sh->seq = 0;
        }
    }

    if (!g_groundShare) {
        g_groundShare = MapGroundShare();
        if (g_groundShare) {
            g_groundShare->magic = rtx::ground::kMagic; g_groundShare->version = rtx::ground::kVersion;
            g_groundShare->pid = pid;
            g_groundShare->count = 0; g_groundShare->seq = 0; g_groundShare->flags = 0;
        }
    }

    if (s_varcStale || !g_varcShare.load(std::memory_order_relaxed)) {
        if (auto* vs = MapVarcShare()) {
            vs->magic = rtx::varc::kMagic; vs->version = rtx::varc::kVersion;
            vs->pid = pid; vs->count = 0; vs->strCount = 0;
            vs->enable = 0; vs->seq = 0;
            vs->flags = g_varcFlagsSticky;               // observers are still attached
            for (int i = 0; i < 8; ++i) vs->diag[i] = 0;
            g_varcShare.store(vs, std::memory_order_release);   // published whole, in one store
            s_varcStale = false;
        }
    }

    if (!g_renderShare) {
        g_renderShare = MapRenderShare();
        if (g_renderShare) {
            g_renderShare->magic = rtx::render::kMagic; g_renderShare->version = rtx::render::kVersion;
            g_renderShare->pid = pid;
            g_renderShare->hideNpcs = 0; g_renderShare->hidePlayers = 0; g_renderShare->hideAll = 0;
            g_renderShare->keepFocused = 0;
            g_renderShare->installed = g_renderInstalledStick;   // hooks are still attached
        }
    }

    if (!g_specialShare) {
        g_specialShare = MapSpecialShare();
        if (g_specialShare) {
            g_specialShare->magic = rtx::special::kMagic; g_specialShare->version = rtx::special::kVersion;
            g_specialShare->pid = pid;
            g_specialShare->enable = 0; g_specialShare->count = 0; g_specialShare->seq = 0;
            g_specialShare->flags = g_specialFlagsSticky;   // the spawn observer is still attached
            for (int i = 0; i < 12; ++i) g_specialShare->diag[i] = 0;
            g_specialShare->diag[3] = g_specialHookSticky;
            g_specialShare->diag[5] = g_specialRvaSticky;
        }
    }

    if (!g_eventShare) {
        g_eventShare = MapEventShare();
        if (g_eventShare) {
            auto* ev = g_eventShare;
            if (ev->magic != rtx::events::kMagic || ev->version != rtx::events::kVersion || !ev->maskSet)
                for (int i = 0; i < 8; ++i) ev->mask[i] = rtx::events::kDefaultMask[i];
            ev->magic = rtx::events::kMagic; ev->version = rtx::events::kVersion;
            ev->pid = pid;
            ev->flags = g_eventFlagsSticky;      // framer hook is still attached
            ev->written = 0; ev->truncated = 0; ev->inbound = 0;
        }
    }

    if (!g_netProbeShare) {
        g_netProbeShare = MapNetProbeShare();
        if (g_netProbeShare) {
            auto* np = g_netProbeShare;
            np->magic = rtx::netprobe::kMagic; np->version = rtx::netprobe::kVersion;
            np->pid = pid; np->enable = 0; np->written = 0; np->seen = 0;
            np->flags = g_netProbeFlagsSticky;   // framer hook is still attached
            np->framerRva = g_netProbeFramerRva;
            np->chatWritten = 0; np->chatSeen = 0;
            for (int i = 0; i < 8; ++i) np->diag[i] = 0;
        }
    }

    rtx::menuprobe::Rebind();
    rtx::soundfilter::Rebind();
    rtx::chatfilter::Rebind();
}

DWORD WINAPI Worker(LPVOID) {
    HMODULE gm = GetModuleHandleW(L"rs2client.exe");
    if (!gm) return 0;
    g_base = (std::uint64_t)gm;
    RingLog("=== BOOT: companion worker thread running (DLL loaded), base=0x%llx ===", (unsigned long long)g_base);
    {
        auto dos = (const IMAGE_DOS_HEADER*)g_base;
        auto nt  = (const IMAGE_NT_HEADERS*)(g_base + dos->e_lfanew);
        g_size = nt->OptionalHeader.SizeOfImage;
    }
    // the root and script state offsets from the client's own code, before anything reads them
    rtx::coff::Load();
    RingLog("%s", rtx::coff::Summary().c_str());

    Share* sh = MapShare();
    if (!sh) return 0;
    sh->magic = rtx::scene::kMagic;
    sh->version = rtx::scene::kVersion;
    sh->pid = GetCurrentProcessId();
    sh->count = 0; sh->diag_len = 0; sh->seq = 0;

    ResolveAnchors();

    g_groundShare = MapGroundShare();
    if (g_groundShare) {
        g_groundShare->magic = rtx::ground::kMagic; g_groundShare->version = rtx::ground::kVersion;
        g_groundShare->pid = GetCurrentProcessId();
        g_groundShare->count = 0; g_groundShare->seq = 0; g_groundShare->flags = 0;
    }

    // Live var values: observe the var and varbit push handlers (pushvar, pushvarbit). flags bit0 = observers installed.
    if (auto* vs = MapVarcShare()) {
        vs->magic = rtx::varc::kMagic; vs->version = rtx::varc::kVersion;
        vs->pid = GetCurrentProcessId(); vs->count = 0; vs->strCount = 0;
        vs->enable = 0; vs->flags = 0; vs->seq = 0;
        for (int i = 0; i < 8; ++i) vs->diag[i] = 0;
        g_varcShare.store(vs, std::memory_order_release);
        // Same body up to the final bucket-load register: pushvar ends ...49 8B 0C C2, pushvarbit ...49 8B 04 C2.
        using rtx::sig::kVarpBody;
        using rtx::sig::kVarcBody;
        const Located lVarp = Locate("varp-observer", FindVarOp(kVarpBody, sizeof(kVarpBody)));
        const Located lVarc = Locate("varc-observer", FindVarOp(kVarcBody, sizeof(kVarcBody)));
        const std::uint64_t pVarp = lVarp.use, pVarc = lVarc.use;
        if (pVarp || pVarc) {
            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            if (pVarp) { g_origVarp = (VarOp_t)pVarp; DetourAttach(&(PVOID&)g_origVarp, (PVOID)Detour_Varp); }
            if (pVarc) { g_origVarc = (VarOp_t)pVarc; DetourAttach(&(PVOID&)g_origVarc, (PVOID)Detour_Varc); }
            const bool ok = DetourTransactionCommit() == NO_ERROR;
            if (ok) vs->flags = 1;
            HookLineL("varp-observer", lVarp, ok);
            HookLineL("varc-observer", lVarc, ok);
        } else {
            HookLineL("varp-observer", lVarp, false);
            HookLineL("varc-observer", lVarc, false);
        }
        // cc_if_setdraggable body: add dword [r9+0x10A0],-2; mov rbp,rcx; mov eax,[r9+..]
        using rtx::sig::kCcDragBody;
        const Located lCc = Locate("ccdrag-observer", FindVarOp(kCcDragBody, sizeof(kCcDragBody)));
        if (lCc.use) {
            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            g_origCcDrag = (CcOp_t)lCc.use; DetourAttach(&(PVOID&)g_origCcDrag, (PVOID)Detour_CcIfSetDraggable);
            const bool ok = DetourTransactionCommit() == NO_ERROR;
            if (ok) vs->flags |= 2;   // bit1 = cc_if_setdraggable observed
            HookLineL("ccdrag-observer", lCc, ok);
        } else HookLineL("ccdrag-observer", lCc, false);
    }

    ResolveRenderHooks();

    ResolveSpecialObserver();

    ResolveNetProbe();

    // ResolveNetCapture();

    {
        // installed first, described second: as two arguments of one call the order was not fixed
        const bool up = rtx::present::Install();
        RingLog(up ? "compositor: %s" : "compositor: present entry not found (off)", rtx::present::Mode());
    }

    HookState("sound-synth", rtx::soundfilter::Install());
    HookState("chat-notify", rtx::chatfilter::Install());
    // Menu probe dump only runs with RTX_MENU_PROBE=1 set.
    HookState("menu-init", rtx::menuprobe::Install());
    HookState("tooltip-stub", rtx::tooltip::Install());
    HookState("arrow-frame", rtx::enginemark::Install());
    RingLog("hooks: %d attached, %d missing", g_hooksAttached, g_hooksMissing);

    constexpr ULONGLONG kRescanMs = 12000;               // base deep-sweep period
    constexpr ULONGLONG kRescanMaxMs = 300000;           // backoff ceiling (5 min)
    ULONGLONG lastScanMs = 0, rescanMs = kRescanMs;
    float scanPx = 0, scanPy = 0; bool haveScanPos = false;
    int emptyTicks = 0;
    ULONGLONG noPosSinceMs = 0;                          // root resolved but the local player not found since
    for (;;) {
        { char said[400]; if (rtx::enginemark::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        { char said[400]; if (rtx::enginecc::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        { char said[400]; if (rtx::engineops::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        { char said[600]; if (rtx::enginehl::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        { char said[900]; if (rtx::engineiface::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        { char said[600]; if (rtx::menuprobe::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        { char said[400]; if (rtx::tooltip::TakeLog(said, sizeof(said))) RingLog("%s", said); }
        EnsureProducers(sh);
        if (!sh) { Sleep(250); continue; }
        float cpx = 0, cpy = 0;
        bool havePos = PlayerFineOrLast(cpx, cpy);
        if (havePos && g_posSource == 1) {
            g_tileX.store((int)(cpx / 512.f)); g_tileY.store((int)(cpy / 512.f)); g_tileAtMs.store(GetTickCount64());
        }
        // Logged in with a root but no local player among the worker's entities for 10 s: the worker offset
        // or the root is wrong. Start both over rather than keep reading the wrong list for the session.
        // only in the world: the lobby has a root and no player, and would start over every 10 s for good
        if (g_posSource == 1 || !g_rootGlobal || R32(R64(g_rootGlobal) + OffStatus()) != 30) noPosSinceMs = 0;
        else if (!noPosSinceMs) noPosSinceMs = GetTickCount64();
        else if (GetTickCount64() - noPosSinceMs > 10000) {
            RingLog("scene: no local player for 10 s (root exe+0x%llX, worker +0x%X); resolving again",
                    (unsigned long long)(g_rootGlobal - g_base), g_workerOff);
            g_rootGlobal = 0; g_rootMethod = 0;
            g_workerOff = rtx::scn::kWorkerOffDefault;
            noPosSinceMs = 0;
        }
        PruneInvalid();
        rtx::menuprobe::Poll();
        rtx::present::Poll();
        OutboundPoll();                      // attach/detach the outbound hook to match the dev-panel toggle
        const float kMoveArm = 32.f * 512.f;
        const bool moved = havePos && haveScanPos &&
            (std::fabs(cpx - scanPx) > kMoveArm || std::fabs(cpy - scanPy) > kMoveArm);
        FindContainersFromTracked();                     // spawn-tracked entities need no player position
        // The memory sweep is the fallback and costs about a second of a core, so it runs only while the player
        // is seen live (a remembered position after logout would sweep the lobby forever) and backs off when it
        // finds nothing, containers or not. A fresh sighting starts the cadence over, first sweep at once.
        const bool livePos = havePos && g_posSource == 1;
        if (!livePos) { lastScanMs = 0; rescanMs = kRescanMs; }
        const bool due = lastScanMs == 0 || moved || GetTickCount64() - lastScanMs > rescanMs;
        if (livePos && due) {
            const int before = g_mgrCount;
            FindContainers(true);
            lastScanMs = GetTickCount64();
            scanPx = cpx; scanPy = cpy; haveScanPos = true;
            if (g_mgrCount > before || moved) rescanMs = kRescanMs;
            else rescanMs = rescanMs >= kRescanMaxMs ? kRescanMaxMs : rescanMs * 2;
        }
        if (g_mgrCount > 0) {
            Publish(sh, sh->diag_len < 0x260);           // keep dumping until a sub of each type captured
            emptyTicks = 0;
        } else if (++emptyTicks >= 8) {
            sh->seq++; MemoryBarrier(); sh->count = 0; MemoryBarrier(); sh->seq++;
        }
        if (auto* vs = g_varcShare.load(std::memory_order_acquire)) PublishVarcs(vs);
        std::uint64_t root = g_SceneWorkerRoot.load(std::memory_order_relaxed);
        int entN = WalkVecTrack(root);
        if (g_specialShare) {
            g_specialShare->diag[7] = (std::uint32_t)entN;
            g_specialShare->diag[8] = g_hookInstallMs ? (std::uint32_t)((GetTickCount64() - g_hookInstallMs) / 1000) : 0;
            g_specialShare->diag[9]  = g_rootMethod;                  // 0 none / 1 anchor / 2 structural
            g_specialShare->diag[10] = (std::uint32_t)g_mgrCount;
            g_specialShare->diag[11] = (std::uint32_t)g_posSource;    // 0 none / 1 live / 2 remembered
        }
        if (g_specialOn.load(std::memory_order_relaxed)) ScanTrackedForRing();
        if (g_specialShare) PublishSpecials(g_specialShare);
        if (g_groundShare) PublishGround(g_groundShare);
        {   // heartbeat
            static int s_logCnt = 0;
            if (g_specialShare && (++s_logCnt % 120) == 0)      // ~30 s
                RingLog("diag: uptime=%us armed=%d fires=%u tracked=%u type4=%u gfx=%u workervec=%u root=0x%llx",
                        g_specialShare->diag[8], g_specialOn.load(std::memory_order_relaxed) ? 1 : 0,
                        g_specialShare->diag[0], g_specialShare->diag[6], g_specialShare->diag[1],
                        g_specialShare->diag[2], g_specialShare->diag[7], (unsigned long long)root);
        }

        {
            std::uint64_t lps = FindLocalPlayerSub();
            if (lps) g_localPlayerSub.store(lps, std::memory_order_relaxed);
            TakeExceptions();
            if (g_renderShare) {
                bool wantBlank = g_renderShare->hideAll != 0;
                if (wantBlank != g_sceneBlankPatched) SceneBlankSet(wantBlank);
                rtx::vkpresent::SetHideScene(wantBlank);
                if (rtx::vkpresent::HideSceneAvailable()) g_renderShare->installed |= 4;
            }
            rtx::engineops::SetRootShift(g_mdShift);
            LiveChecks(g_rootGlobal ? R64(g_rootGlobal) : 0, g_rootGlobal ? lps : 0);
        }
        Sleep(250);
    }
}

}  // namespace

// Whether the display detours are leaving this NPC or player out right now, for the menu row that
// offers the opposite.
namespace rtx::renderhide {
bool Hidden(std::uint64_t actor, bool player) {
    rtx::render::Share* sh = g_renderShare;
    if (!sh || !actor) return false;
    return ((player ? sh->hidePlayers : sh->hideNpcs) != 0) != Excepted(actor);
}
}  // namespace rtx::renderhide

bool rtx::sceneplayer::Tile(int& x, int& y) {
    const ULONGLONG at = g_tileAtMs.load();
    if (!at || GetTickCount64() - at > 5000) return false;
    x = g_tileX.load(); y = g_tileY.load();
    return x > 0 && y > 0;
}

// The game keeps the same small interface on everything it can outline: slot 31 of the object's
// method table is "hovered this frame", taking the frame number the highlight settings count in.
// The game calls it for what is under the cursor, except for scenery whose definition opts out,
// and that is the call made here. The method is checked by how it starts before it is trusted:
//   mov rax, [rcx+18h] ; test rax, rax ; je ; mov rax, [rax+130h]
namespace {
using rtx::sig::kHoverSlot;
using rtx::sig::kKeepSlot;
using rtx::sig::kHoverProlog;
constexpr std::uint64_t kHlOwner = 0x60, kHlSettings = 0x20, kHlFrame = 0xBC;

// The game's own sequence for something under the cursor: "hovered" once, which also starts the
// short pulse a fresh hover gets, then the plain setter every frame to keep it lit. Repeating
// "hovered" instead holds the pulse at its start, and it then plays as a flash when the cursor
// leaves. Both methods begin the same way, which is what is checked before either is called.
constexpr std::uint64_t kHlId = 0x10C;

bool LooksLikeHoverMethod(std::uint64_t fn) {
    if (!InModule(fn)) return false;
    for (std::size_t i = 0; i < sizeof(kHoverProlog); ++i)
        if (R8(fn + i) != kHoverProlog[i]) return false;
    return true;
}

// The "hovered" method does two things: it stamps the object with the frame number, which is what
// keeps the outline lit, and it restarts the outline's pulse (a time stamp at +0x110, the bright
// start of the highlight). The plain setter only stamps the frame. The game calls "hovered" every
// frame while a right-click menu is open on the object, which holds the pulse at its bright start
// for as long as the menu is up, and lets it play out as a flash once the menu closes. Here a
// "hovered" call on an object that was lit in the previous frame is turned into the plain setter,
// so a highlight that merely continues keeps its pulse where it is. A fresh hover still pulses.
using HoverFn = void (*)(std::uint64_t, std::int32_t);
HoverFn g_realHovered = nullptr;
// The "hovered" method hooked below. Its first bytes are the hook's jump from then on, so it no
// longer starts the way LooksLikeHoverMethod checks; it was checked before it was hooked.
std::uint64_t g_hookedHover = 0;
std::atomic<bool> g_pulseHold{ false };
void HookHovered(std::uint64_t obj, std::int32_t frame) {
    if (g_pulseHold.load(std::memory_order_relaxed)) {
        __try {
            const std::int32_t id = R32(obj + kHlId);
            if (id == frame || id == frame - 1) {
                const std::uint64_t vt = R64(obj);
                const std::uint64_t keep = InModule(vt) ? R64(vt + kKeepSlot) : 0;
                if (LooksLikeHoverMethod(keep)) { reinterpret_cast<HoverFn>(keep)(obj, frame); return; }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    g_realHovered(obj, frame);
}
void InstallPulseHold(std::uint64_t hover) {
    static bool s_tried = false;
    if (s_tried) return;
    s_tried = true;
    g_realHovered = reinterpret_cast<HoverFn>(hover);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&)g_realHovered, (PVOID)HookHovered);
    const LONG rc = DetourTransactionCommit();
    RingLog("hover pulse: %s (method at exe+%llx)", rc == NO_ERROR ? "a continuing highlight keeps its pulse" : "hook failed", (unsigned long long)(hover - g_base));
    if (rc != NO_ERROR) g_realHovered = nullptr;
    else g_hookedHover = hover;
}

bool MarkSub(std::uint64_t sub) {
    static std::uint64_t s_sub = 0;        // what this marked last, and with which frame number
    static std::int32_t  s_frame = 0;
    static std::uint32_t s_said = 0;
    __try {
        if (!IsScenery(R8(sub + kType))) return false;            // freed and reused since the walk
        const std::uint64_t vt = R64(sub);
        if (!InModule(vt)) return false;
        const std::uint64_t hover = R64(vt + kHoverSlot), keep = R64(vt + kKeepSlot);
        const bool hooked = g_hookedHover != 0 && hover == g_hookedHover;
        if ((!hooked && !LooksLikeHoverMethod(hover)) || !LooksLikeHoverMethod(keep)) return false;
        InstallPulseHold(hover);
        const std::uint64_t owner = R64(sub + kHlOwner);
        const std::uint64_t settings = IsHeap(owner) ? R64(owner + kHlSettings) : 0;
        if (!IsHeap(settings)) return false;
        const std::int32_t frame = R32(settings + kHlFrame);
        if (frame <= 0) return false;

        const std::int32_t id = R32(sub + kHlId);
        const bool fresh = id < frame - 1 || id > frame;             // nobody marked it lately
        // this did, last time round. A few frames may have gone by without a mark (a present that
        // was skipped, a stall): that is still the same hover, and saying "hovered" again would
        // start the pulse over, which shows as the outline flashing white.
        const bool ours = sub == s_sub && id == s_frame && frame - id <= 30;
        int path;
        if (id == frame && ours) {
            path = 0;                                                // already done for this frame
        } else if (ours) {
            reinterpret_cast<void (*)(std::uint64_t, std::int32_t)>(keep)(sub, frame);
            path = 1;
        } else if (fresh) {
            reinterpret_cast<void (*)(std::uint64_t, std::int32_t)>(hover)(sub, frame);
            path = 2;
        } else {
            path = 3;                                                // the game is marking it itself: leave it be
        }
        if (path == 1 || path == 2) { s_sub = sub; s_frame = frame; }
        if (path >= 2 && s_said < 60) {
            ++s_said;
            RingLog("hover mark: obj %llx frame %d id %d -> %s", (unsigned long long)sub, frame, id,
                    path == 2 ? "started" : "left to the game");
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}  // namespace

namespace {
std::uint64_t g_traceSub = 0, g_traceNode = 0; ULONGLONG g_traceUntil = 0; int g_traceOff = -1;
constexpr int kTraceBytes = 96;
std::uint8_t g_traceLast[kTraceBytes]; bool g_traceHave = false;
// The object's render node: the field that points at a heap object holding the outline colour
// (four floats 0..1 at +0x100, the alpha near 0.85 or 0) and a width float at +0x110.
// The object's render node, looked for while the outline is on: the heap object, one or two pointers
// down from the scene object, that holds the outline colour at +0x100 (rgb not all zero, alpha
// above a half) and a width at +0x110. The owner at +0x60 has zeros there and is passed over.
bool NodeLike(std::uint64_t p) {
    if (!IsHeap(p) || !InModule(R64(p))) return false;
    float c[5];
    for (int i = 0; i < 5; ++i) { std::uint32_t u = R32(p + 0x100 + 4 * i); std::memcpy(&c[i], &u, 4); if (!(c[i] >= 0.f && c[i] <= 64.f)) return false; }
    if (c[0] > 1.f || c[1] > 1.f || c[2] > 1.f || c[3] > 1.f) return false;
    return c[3] > 0.5f && (c[0] > 0.f || c[1] > 0.f || c[2] > 0.f);
}
std::uint64_t FindNode(std::uint64_t sub) {
    for (std::uint64_t off = 0; off < 0x1800; off += 8) {
        const std::uint64_t p = R64(sub + off);
        if (NodeLike(p)) { g_traceOff = (int)off; return p; }
    }
    for (std::uint64_t off = 0; off < 0x1800; off += 8) {
        const std::uint64_t p = R64(sub + off);
        if (!IsHeap(p) || !InModule(R64(p))) continue;
        for (std::uint64_t o2 = 0; o2 < 0x800; o2 += 8) {
            const std::uint64_t q = R64(p + o2);
            if (NodeLike(q)) { g_traceOff = (int)(off | (o2 << 16)); return q; }
        }
    }
    return 0;
}
}  // namespace

void rtx::scenehover::Trace() {
    // Whatever the game has lit right now, whoever asked for it: the scene object whose highlight
    // id is the current frame. Looked for among the objects the scene walk knows.
    if (!g_traceSub || GetTickCount64() > g_traceUntil) {
        __try {
            const std::uint32_t n = g_hoverCount.load();
            std::int32_t frame = -1;
            for (std::uint32_t i = 0; i < n && i < (std::uint32_t)rtx::scene::kMaxObjects && i < 4096; ++i) {
                const std::uint64_t sub = g_hoverRefs[i].sub;
                if (!IsHeap(sub)) continue;
                if (frame < 0) {
                    const std::uint64_t owner = R64(sub + kHlOwner);
                    const std::uint64_t settings = IsHeap(owner) ? R64(owner + kHlSettings) : 0;
                    if (IsHeap(settings)) frame = R32(settings + kHlFrame);
                    if (frame <= 0) return;
                }
                const std::int32_t id = R32(sub + kHlId);
                if (id == frame || id == frame - 1) {
                    if (sub != g_traceSub) { g_traceSub = sub; g_traceNode = 0; g_traceHave = false; RingLog("trace: lit obj %llx (frame %d)", (unsigned long long)sub, frame); }
                    g_traceUntil = GetTickCount64() + 4000;
                    break;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
        if (!g_traceSub || GetTickCount64() > g_traceUntil) return;
    }
    __try {
        if (!IsScenery(R8(g_traceSub + kType))) { g_traceSub = 0; return; }
        if (!g_traceNode) { g_traceNode = FindNode(g_traceSub); if (!g_traceNode) return; RingLog("trace: obj %llx node %llx at +0x%x (two levels when above 0xffff)", (unsigned long long)g_traceSub, (unsigned long long)g_traceNode, g_traceOff); }
        // The whole highlight block of the lit object, not a handful of fields: every field we had
        // guessed at reads the same whether it draws or not, so print the lot and diff two states.
        std::uint8_t cur[kTraceBytes];
        for (int i = 0; i < kTraceBytes; i += 4) { std::uint32_t u = R32(g_traceNode + 0x100 + i); std::memcpy(cur + i, &u, 4); }
        if (g_traceHave && std::memcmp(cur, g_traceLast, kTraceBytes) == 0) return;
        std::memcpy(g_traceLast, cur, kTraceBytes); g_traceHave = true;
        char hex[kTraceBytes * 2 + kTraceBytes / 16 + 8]; int at = 0;
        for (int i = 0; i < kTraceBytes && at + 4 < (int)sizeof(hex); ++i) {
            if (i && (i % 16) == 0) hex[at++] = ' ';
            at += std::snprintf(hex + at, sizeof(hex) - at, "%02x", cur[i]);
        }
        hex[at] = 0;
        RingLog("trace: id %d node+0x100 %s", R32(g_traceSub + kHlId), hex);
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_traceSub = 0; }
}

void rtx::scenehover::SetPulseHold(bool on) { g_pulseHold.store(on, std::memory_order_relaxed); }

bool rtx::scenehover::Mark(int x, int y, int id) {
    std::uint64_t sub = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const std::uint32_t s1 = g_hoverSeq.load();
        if (s1 & 1u) continue;
        const std::uint32_t n = g_hoverCount.load();
        std::uint64_t exact = 0, tile = 0;
        for (std::uint32_t i = 0; i < n && i < (std::uint32_t)rtx::scene::kMaxObjects; ++i) {
            const HoverRef& r = g_hoverRefs[i];
            if (r.x != x || r.y != y) continue;
            if (r.id == id) { exact = r.sub; break; }
            if (!tile) tile = r.sub;
        }
        if (g_hoverSeq.load() != s1) continue;
        sub = exact ? exact : tile;
        break;
    }
    if (IsHeap(sub)) { if (sub != g_traceSub) { g_traceSub = sub; g_traceNode = 0; g_traceHave = false; } g_traceUntil = GetTickCount64() + 4000; }
    return IsHeap(sub) && MarkSub(sub);
}

// Entry point the launcher calls through a remote thread to hand this module
// the session it should use. Called once after load and again whenever the
// launcher opens a new session for this client, so a launcher restart while
// the game keeps running is an ordinary rebind rather than a special case.
//
// param points at a SessionBlob the launcher allocated in this process. It is
// read once and not retained.
extern "C" __declspec(dllexport) DWORD WINAPI RtxSetSession(LPVOID param) {
    if (!param) return 1;

    rtx::ipc::SessionBlob blob{};
    __try {
        blob = *reinterpret_cast<const rtx::ipc::SessionBlob*>(param);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 2;
    }

    if (blob.version != rtx::ipc::kSessionBlobVersion) return 3;
    if (blob.pid != GetCurrentProcessId()) return 4;

    rtx::ipc::SetSessionKey(GetCurrentProcessId(), blob.key, sizeof(blob.key));
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    }
    return TRUE;
}
