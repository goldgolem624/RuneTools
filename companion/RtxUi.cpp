// The native interface: reads frames from the shared region the interface process publishes and draws
// them through the overlay backend. Everything read from the region is checked before use: the writer is
// another process.
#include "RtxUi.h"
#include "RtxWire.h"
#include "Present.h"
#include "VkComposite.h"

#include <windowsx.h>
#include <aclapi.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>

#pragma comment(lib, "advapi32.lib")

namespace rtx::rtxui {
namespace {

HANDLE        g_map = nullptr;
HANDLE        g_wake = nullptr;
RtxRegion*    g_reg = nullptr;   // written by the present thread under the exclusive lock

// What the window thread routes by: the input-taking windows and their hit regions of the frame being
// drawn, copied when the present thread takes a new frame.
struct InWin { std::int16_t rect[4]; std::uint32_t id; std::uint16_t index; std::uint8_t layer; };
struct InHit { std::int16_t rect[4]; std::uint32_t id; std::uint16_t window; std::uint8_t cursor; std::uint8_t flags; };
SRWLOCK       g_lock = SRWLOCK_INIT;
InWin         g_wins[RTX_MAX_WINDOWS];
InHit         g_hits[RTX_MAX_HITS];
std::uint32_t g_nwins = 0, g_nhits = 0;
bool          g_modal = false;
int           g_fbw = 0, g_fbh = 0;

// A value out of the region, read once. The writer can change the region at any time, so a value is copied out
// first, and what was checked is what is used.
template <typename T>
T Take(const T& from) {
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % alignof(T) == 0);
    using Unit = std::conditional_t<alignof(T) >= 4, std::uint32_t, std::conditional_t<alignof(T) == 2, std::uint16_t, std::uint8_t>>;
    Unit raw[sizeof(T) / sizeof(Unit)];
    const volatile Unit* p = reinterpret_cast<const volatile Unit*>(&from);
    for (std::size_t i = 0; i < sizeof(T) / sizeof(Unit); ++i) raw[i] = p[i];
    T out;
    std::memcpy(&out, raw, sizeof(T));
    return out;
}
std::uint32_t Count(const std::uint32_t& from, std::uint32_t max) { const std::uint32_t n = Take(from); return n < max ? n : max; }

// The path of a file beside this module.
bool Beside(const wchar_t* file, wchar_t (&path)[MAX_PATH]) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&Beside), &self)) return false;
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash || (size_t)(slash + 1 - path) + wcslen(file) >= MAX_PATH) return false;
    return wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), file) == 0;
}

// The interface takes the keyboard and the mouse and its names can be worked out from the pid, so it is only
// looked for where rtx_native_dev.txt sits beside this module. An installed copy has no such file.
bool Enabled() {
    static const bool on = [] {
        wchar_t path[MAX_PATH];
        return Beside(L"rtx_native_dev.txt", path) && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    }();
    return on;
}

// Whether the object was made by a program at the usual trust level or above. One made by a sandboxed program
// carries a lower label, which that program cannot raise.
bool Trusted(HANDLE object) {
    PACL sacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(object, SE_KERNEL_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, &sacl, &sd) != ERROR_SUCCESS) return false;
    bool ok = true;   // no label means the usual level
    for (DWORD i = 0; sacl && i < sacl->AceCount; ++i) {
        ACE_HEADER* ace = nullptr;
        if (!GetAce(sacl, i, reinterpret_cast<void**>(&ace))) { ok = false; break; }
        if (ace->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
        PSID sid = &reinterpret_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace)->SidStart;
        if (*GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1) < SECURITY_MANDATORY_MEDIUM_RID) ok = false;
    }
    LocalFree(sd);
    return ok;
}

// The in-game reader: loaded from beside this module once the interface attaches, then run every frame.
void Say(const char* s);
typedef int  (*ProbeStart_t)();
typedef void (*ProbeFrame_t)();
ProbeFrame_t  g_probeFrame = nullptr;
bool          g_probeTried = false;

void StartProbe() {
    if (g_probeTried) return;
    g_probeTried = true;
    wchar_t path[MAX_PATH];
    if (!Beside(L"rtx_probe.dll", path)) return;
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) { Say("RuneToolsX: in-game reader not found"); return; }
    auto start = reinterpret_cast<ProbeStart_t>(GetProcAddress(m, "rtx_probe_start"));
    auto frame = reinterpret_cast<ProbeFrame_t>(GetProcAddress(m, "rtx_probe_frame"));
    if (!start || !frame || !start()) { Say("RuneToolsX: in-game reader did not start"); return; }
    g_probeFrame = frame;
    Say("RuneToolsX: in-game reader started");
}

// Window thread only.
unsigned      g_buttons = 0;     // buttons pressed on the interface: their release goes there too
int           g_lastX = 0, g_lastY = 0;
bool          g_eatChar = false; // the character the hotkey's own press produces
std::uint32_t g_tracked = 0;      // the tracked region the pointer was last reported over, see RTX_HIT_TRACK
ULONGLONG     g_nextOpen = 0, g_nextAlive = 0;
std::uint32_t g_slot = 2;
std::uint32_t g_logSeq = 0, g_logReset = 0;
bool          g_logStarted = false;
struct LogFollow { std::uint32_t seq = 0, reset = 0; bool started = false; };
LogFollow     g_icon, g_canvas;     // colour atlases already uploaded: icons and the page canvas

constexpr float kQ = 1.0f / RTX_SUBPX;

void Say(const char* s) { OutputDebugStringA(s); rtx::vkcomposite::Note(s); }

void Close() {
    AcquireSRWLockExclusive(&g_lock);
    RtxRegion* r = g_reg;
    g_reg = nullptr;
    g_nwins = g_nhits = 0;
    g_modal = false;
    ReleaseSRWLockExclusive(&g_lock);
    if (r) UnmapViewOfFile(r);
    if (g_map) CloseHandle(g_map);
    if (g_wake) CloseHandle(g_wake);
    g_map = nullptr; g_wake = nullptr;
    g_logStarted = false;
    g_icon.started = false;
    g_canvas.started = false;
}

void Snapshot(const RtxSlot& f, int fbw, int fbh) {
    const std::uint32_t nwin = Count(f.head.windows, RTX_MAX_WINDOWS);
    const std::uint32_t nhits = Count(f.head.hits, RTX_MAX_HITS);
    AcquireSRWLockExclusive(&g_lock);
    g_fbw = fbw; g_fbh = fbh;
    g_nwins = 0; g_nhits = 0; g_modal = false;
    std::uint64_t takes[(RTX_MAX_WINDOWS + 63) / 64] = {};
    for (std::uint32_t i = 0; i < nwin; ++i) {
        const RtxWindow w = Take(f.windows[i]);
        if (!(w.flags & RTX_WFLAG_TAKES_INPUT)) continue;
        g_wins[g_nwins++] = InWin{ { w.rect[0], w.rect[1], w.rect[2], w.rect[3] }, w.id, (std::uint16_t)i, w.layer };
        if (w.flags & RTX_WFLAG_MODAL) g_modal = true;
        takes[i / 64] |= 1ull << (i % 64);
    }
    for (std::uint32_t i = 0; i < nhits; ++i) {
        const RtxHit h = Take(f.hits[i]);
        if (h.window >= nwin || !(takes[h.window / 64] & (1ull << (h.window % 64)))) continue;
        g_hits[g_nhits++] = InHit{ { h.rect[0], h.rect[1], h.rect[2], h.rect[3] }, h.id, h.window, h.cursor, h.flags };
    }
    ReleaseSRWLockExclusive(&g_lock);
}

bool WriterAlive(std::uint32_t pid) {
    if (!pid) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;   // there, but not ours to open
    const DWORD w = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return w == WAIT_TIMEOUT;
}

bool Open() {
    if (!Enabled()) return false;
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextOpen) return false;
    g_nextOpen = now + 1000;
    wchar_t name[48];
    swprintf(name, 48, L"Local\\RtxUi-%lu", (unsigned long)GetCurrentProcessId());
    HANDLE m = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE | READ_CONTROL, FALSE, name);
    if (!m) return false;
    if (!Trusted(m)) { CloseHandle(m); return false; }
    // A section smaller than the region fails to map at this size.
    void* v = MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(RtxRegion));
    if (!v) { CloseHandle(m); return false; }
    RtxRegion* r = static_cast<RtxRegion*>(v);
    if (r->magic != RTX_MAGIC || r->version != RTX_VERSION || !WriterAlive(r->writer_pid)) {
        UnmapViewOfFile(v); CloseHandle(m);
        return false;
    }
    swprintf(name, 48, L"Local\\RtxUiIn-%lu", (unsigned long)GetCurrentProcessId());
    g_wake = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    AcquireSRWLockExclusive(&g_lock);
    g_map = m; g_reg = r;
    ReleaseSRWLockExclusive(&g_lock);
    const std::uint32_t slot = r->reader_slot;
    g_slot = slot < 3 ? slot : 2;
    r->reader_pid = GetCurrentProcessId();
    g_logStarted = false;
    g_icon.started = false;
    g_canvas.started = false;
    g_nextAlive = now + 1000;
    Say("RuneToolsX: native interface attached");
    StartProbe();
    return true;
}

struct Box { float x0, y0, x1, y1; };

Box FromQ(const std::int16_t* q) { return { q[0] * kQ, q[1] * kQ, q[2] * kQ, q[3] * kQ }; }
Box Meet(Box a, Box b) { return { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 }; }
bool Empty(const Box& b) { return b.x1 <= b.x0 || b.y1 <= b.y0; }
bool Inside(const Box& in, const Box& out) { return in.x0 >= out.x0 && in.y0 >= out.y0 && in.x1 <= out.x1 && in.y1 <= out.y1; }

struct Col { float r, g, b, a; };
Col Unpack(std::uint32_t c, float opacity) {
    return { (c & 255) / 255.f, ((c >> 8) & 255) / 255.f, ((c >> 16) & 255) / 255.f, (c >> 24) / 255.f * opacity };
}

// Hover lightens, a press darkens: the same rule the reference renderer follows.
Col Tint(Col c, const RtxCmd& k, std::uint32_t hover, bool pressed) {
    if (!k.hit || k.hit != hover) return c;
    if ((k.flags & RTX_FLAG_PRESS) && pressed) return { c.r * 0.85f, c.g * 0.85f, c.b * 0.85f, c.a };
    if (k.flags & RTX_FLAG_HOVER) {
        const float m = 0.10f;
        return { c.r + (1 - c.r) * m, c.g + (1 - c.g) * m, c.b + (1 - c.b) * m, c.a > 0.10f ? c.a : 0.10f };
    }
    return c;
}

void UploadGlyphs(const rtx::present::Backend& b, RtxRegion* r) {
    const std::uint32_t reset = r->glyph_log.reset;
    const std::uint32_t seq = r->glyph_log.seq;
    MemoryBarrier();
    const auto full = [&] { b.UploadCoverage(r->glyph_px, RTX_GLYPH_ATLAS, RTX_GLYPH_ATLAS, 0, 0, RTX_GLYPH_ATLAS, RTX_GLYPH_ATLAS, RTX_GLYPH_ATLAS); };
    if (!g_logStarted || reset != g_logReset) {
        g_logStarted = true; g_logReset = reset; g_logSeq = seq;
        full();
        return;
    }
    const std::uint32_t behind = seq - g_logSeq;
    if (behind == 0) return;
    if (behind > RTX_ATLAS_LOG) { g_logSeq = seq; full(); return; }
    for (std::uint32_t i = 0; i < behind; ++i) {
        const std::uint16_t* rc = r->glyph_log.rects[(g_logSeq + i) % RTX_ATLAS_LOG];
        const int x0 = rc[0], y0 = rc[1], x1 = rc[2], y1 = rc[3];
        if (x1 > x0 && y1 > y0)
            b.UploadCoverage(r->glyph_px, RTX_GLYPH_ATLAS, RTX_GLYPH_ATLAS, x0, y0, x1 - x0, y1 - y0, RTX_GLYPH_ATLAS);
    }
    MemoryBarrier();
    if (r->glyph_log.seq - g_logSeq > RTX_ATLAS_LOG) full();   // overwritten while being read
    g_logSeq = seq;
}

using UploadRgbaFn = void (*)(const void*, int, int, int, int, int, int, int);

// Follows one colour atlas's change log: the rectangles written since the last frame, or all of it
// after a reset or when the log wrapped past what this side had read.
void UploadRgba(UploadRgbaFn up, const RtxAtlasLog& log, const std::uint8_t* px, int size, LogFollow& f) {
    const std::uint32_t reset = log.reset;
    const std::uint32_t seq = log.seq;
    MemoryBarrier();
    const int stride = size * 4;
    const auto full = [&] { up(px, size, size, 0, 0, size, size, stride); };
    if (!f.started || reset != f.reset) {
        f.started = true; f.reset = reset; f.seq = seq;
        full();
        return;
    }
    const std::uint32_t behind = seq - f.seq;
    if (behind == 0) return;
    if (behind > RTX_ATLAS_LOG) { f.seq = seq; full(); return; }
    for (std::uint32_t i = 0; i < behind; ++i) {
        const std::uint16_t* rc = log.rects[(f.seq + i) % RTX_ATLAS_LOG];
        const int x0 = rc[0], y0 = rc[1], x1 = rc[2], y1 = rc[3];
        if (x1 > x0 && y1 > y0) up(px, size, size, x0, y0, x1 - x0, y1 - y0, stride);
    }
    MemoryBarrier();
    if (log.seq - f.seq > RTX_ATLAS_LOG) full();
    f.seq = seq;
}

void UploadIcons(const rtx::present::Backend& b, RtxRegion* r) {
    if (b.UploadImage) UploadRgba(b.UploadImage, r->icon_log, r->icon_px, RTX_ICON_ATLAS, g_icon);
    if (b.UploadCanvas) UploadRgba(b.UploadCanvas, r->canvas_log, r->canvas_px, RTX_CANVAS, g_canvas);
}

void Shadow(const rtx::present::Backend& b, Box q, float rad, float blur, Col c) {
    // Layers from the outer edge inwards, each a part of the alpha: the edge fades over twice the blur.
    constexpr int kLayers = 6;
    const float part = c.a / kLayers;
    for (int k = 0; k < kLayers; ++k) {
        const float d = 2.f * blur * (float)k / (float)kLayers;
        const float w = q.x1 - q.x0 - 2 * d, h = q.y1 - q.y0 - 2 * d;
        if (w <= 0 || h <= 0) break;
        b.DrawFlatRoundRect(q.x0 + d, q.y0 + d, w, h, rad > d ? rad - d : 0.f, c.r, c.g, c.b, part);
    }
}

void DrawCmd(const rtx::present::Backend& b, const RtxSlot& f, std::uint32_t nclips, const RtxCmd& k,
             Box win, float opacity, std::uint32_t hover, bool pressed) {
    Box q = FromQ(k.rect);
    if (Empty(q)) return;
    Box clip = win;
    if (k.clip != 0 && k.clip < nclips) clip = Meet(clip, FromQ(Take(f.clips[k.clip]).rect));
    Col c = Tint(Unpack(k.color, opacity), k, hover, pressed);
    switch (k.kind) {
    case RTX_KIND_RECT: {
        const float rad = k.a[0] * kQ, bw = k.a[1] * kQ;
        if (!Inside(q, clip)) {
            // Cut by a clip: square corners are what is left of it.
            const Box m = Meet(q, clip);
            if (!Empty(m) && c.a > 0.f) b.DrawFlatRoundRect(m.x0, m.y0, m.x1 - m.x0, m.y1 - m.y0, 0.f, c.r, c.g, c.b, c.a);
            return;
        }
        const float w = q.x1 - q.x0, h = q.y1 - q.y0;
        if (bw > 0.f) {
            if (c.a > 0.f)
                b.DrawFlatRoundRect(q.x0 + bw, q.y0 + bw, w - 2 * bw, h - 2 * bw, rad > bw ? rad - bw : 0.f, c.r, c.g, c.b, c.a);
            const Col line = Unpack(k.b, opacity);
            if (line.a > 0.f) b.DrawRoundRing(q.x0, q.y0, w, h, rad, bw, line.r, line.g, line.b, line.a);
        } else if (c.a > 0.f) {
            b.DrawFlatRoundRect(q.x0, q.y0, w, h, rad, c.r, c.g, c.b, c.a);
        }
        return;
    }
    case RTX_KIND_SHADOW:
        if (c.a > 0.f) Shadow(b, q, k.a[0] * kQ, k.a[1] * kQ, c);
        return;
    case RTX_KIND_GLYPH: {
        const float u0 = k.a[0], v0 = k.a[1], u1 = k.a[2], v1 = k.a[3];
        if (u1 <= u0 || v1 <= v0 || u1 > RTX_GLYPH_ATLAS || v1 > RTX_GLYPH_ATLAS) return;
        const Box m = Meet(q, clip);
        if (Empty(m)) return;
        const float su = (u1 - u0) / (q.x1 - q.x0), sv = (v1 - v0) / (q.y1 - q.y0);
        const float n = 1.f / RTX_GLYPH_ATLAS;
        b.DrawCoverage(m.x0, m.y0, m.x1, m.y1,
                       (u0 + (m.x0 - q.x0) * su) * n, (v0 + (m.y0 - q.y0) * sv) * n,
                       (u0 + (m.x1 - q.x0) * su) * n, (v0 + (m.y1 - q.y0) * sv) * n,
                       c.r, c.g, c.b, c.a);
        return;
    }
    case RTX_KIND_IMAGE:
    case RTX_KIND_CANVAS: {
        const bool canvas = k.kind == RTX_KIND_CANVAS;
        const auto draw = canvas ? b.DrawCanvas : b.DrawImage;
        const float size = canvas ? (float)RTX_CANVAS : (float)RTX_ICON_ATLAS;
        const float u0 = k.a[0], v0 = k.a[1], u1 = k.a[2], v1 = k.a[3];
        if (!draw || u1 <= u0 || v1 <= v0 || u1 > size || v1 > size) return;
        const Box m = Meet(q, clip);
        if (Empty(m)) return;
        const float su = (u1 - u0) / (q.x1 - q.x0), sv = (v1 - v0) / (q.y1 - q.y0);
        const float n = 1.f / size;
        draw(m.x0, m.y0, m.x1, m.y1,
                    (u0 + (m.x0 - q.x0) * su) * n, (v0 + (m.y0 - q.y0) * sv) * n,
                    (u0 + (m.x1 - q.x0) * su) * n, (v0 + (m.y1 - q.y0) * sv) * n,
                    c.r, c.g, c.b, c.a);
        return;
    }
    default:
        return;
    }
}

// The topmost hit region under the pointer, with the client area scaled to the target when they differ.
std::uint32_t Hover(const RtxSlot& f, std::uint32_t nhits, HWND hwnd, int fbw, int fbh, bool* pressed) {
    *pressed = false;
    if (!hwnd) return 0;
    POINT p; RECT rc;
    if (!GetCursorPos(&p) || !ScreenToClient(hwnd, &p) || !GetClientRect(hwnd, &rc)) return 0;
    const int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return 0;
    const float x = (float)p.x * fbw / cw, y = (float)p.y * fbh / ch;
    const std::int32_t qx = (std::int32_t)(x * RTX_SUBPX), qy = (std::int32_t)(y * RTX_SUBPX);
    for (std::uint32_t i = nhits; i-- > 0;) {
        const RtxHit h = Take(f.hits[i]);
        if (qx >= h.rect[0] && qx < h.rect[2] && qy >= h.rect[1] && qy < h.rect[3]) {
            *pressed = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            return h.id;
        }
    }
    return 0;
}

}  // namespace

bool Prepare(const rtx::present::Backend& b, int fbw, int fbh) {
    if (!b.UploadCoverage || !b.DrawCoverage || !b.DrawFlatRoundRect || !b.DrawRoundRing) return false;
    if (!g_reg && !Open()) return false;
    RtxRegion* r = g_reg;
    const ULONGLONG now = GetTickCount64();
    if (now >= g_nextAlive) {
        g_nextAlive = now + 1000;
        if (r->magic != RTX_MAGIC || r->version != RTX_VERSION || !WriterAlive(r->writer_pid)) {
            Close();
            Say("RuneToolsX: native interface detached");
            return false;
        }
    }
    r->target = (std::uint32_t)(fbw & 0xFFFF) | ((std::uint32_t)(fbh & 0xFFFF) << 16);
    if (g_probeFrame) g_probeFrame();
    if (r->latest & RTX_FRESH) {
        const std::uint32_t prev = (std::uint32_t)InterlockedExchange(reinterpret_cast<volatile LONG*>(&r->latest), (LONG)g_slot);
        if ((prev & 3) > 2) { Close(); return false; }
        g_slot = prev & 3;
        r->reader_slot = g_slot;
        Snapshot(r->slots[g_slot], fbw, fbh);
    } else if (fbw != g_fbw || fbh != g_fbh) {
        Snapshot(r->slots[g_slot], fbw, fbh);
    }
    const RtxSlotHead& h = r->slots[g_slot].head;
    return h.windows != 0;
}

void Draw(const rtx::present::Backend& b, HWND hwnd, int fbw, int fbh) {
    RtxRegion* r = g_reg;
    if (!r) return;
    UploadGlyphs(b, r);
    UploadIcons(b, r);
    const RtxSlot& f = r->slots[g_slot];
    const std::uint32_t ncmds = Count(f.head.cmds, RTX_MAX_CMDS);
    const std::uint32_t nclips = Count(f.head.clips, RTX_MAX_CLIPS);
    const std::uint32_t nhits = Count(f.head.hits, RTX_MAX_HITS);
    const std::uint32_t nwin = Count(f.head.windows, RTX_MAX_WINDOWS);
    bool pressed = false;
    const std::uint32_t hover = Hover(f, nhits, hwnd, fbw, fbh, &pressed);
    const Box screen = { 0.f, 0.f, (float)fbw, (float)fbh };
    // Both layers at present time for now: windows meant to sit under the game's interface draw over it.
    for (int layer = RTX_LAYER_UNDER_GAME_UI; layer <= RTX_LAYER_OVER_GAME_UI; ++layer) {
        for (std::uint32_t wi = 0; wi < nwin; ++wi) {
            const RtxWindow w = Take(f.windows[wi]);
            if (w.layer != layer || w.first >= ncmds || w.count > ncmds - w.first) continue;
            const Box win = Meet(FromQ(w.rect), screen);
            const float opacity = w.opacity / 255.f;
            for (std::uint32_t i = 0; i < w.count; ++i) {
                const RtxCmd k = Take(f.cmds[w.first + i]);
                // A shadow spills past its window, never past the screen.
                DrawCmd(b, f, nclips, k, k.kind == RTX_KIND_SHADOW ? screen : win, opacity, hover, pressed);
            }
        }
    }
    r->drawn = f.head.frame;
}

namespace {

std::uint16_t Mods() {
    std::uint16_t m = 0;
    if (GetKeyState(VK_SHIFT) < 0) m |= RTX_MOD_SHIFT;
    if (GetKeyState(VK_CONTROL) < 0) m |= RTX_MOD_CTRL;
    if (GetKeyState(VK_MENU) < 0) m |= RTX_MOD_ALT;
    return m;
}

void Push(RtxRegion* r, std::uint8_t kind, std::uint8_t button, int x, int y, std::uint32_t window,
          std::uint32_t hit, std::uint32_t key, int wheel) {
    const std::uint32_t head = r->input.head;
    const std::uint32_t tail = r->input.tail;
    MemoryBarrier();
    if (head - tail >= RTX_INPUT_RING) return;
    RtxInputEvent& e = r->input.items[head % RTX_INPUT_RING];
    e.kind = kind; e.button = button; e.mods = Mods();
    e.x = (std::int16_t)x; e.y = (std::int16_t)y;
    e.hit = hit; e.window = window; e.key = key;
    e.wheel = (std::int16_t)wheel; e._pad = 0;
    e.time_ms = GetTickCount();
    MemoryBarrier();
    r->input.head = head + 1;
    if (g_wake) SetEvent(g_wake);
}

// Client pixels to the frame's quarter pixels; the frame can be a different size from the client area.
bool ToFrame(HWND hwnd, int cx, int cy, std::int32_t* qx, std::int32_t* qy) {
    RECT rc;
    if (!GetClientRect(hwnd, &rc) || g_fbw <= 0 || g_fbh <= 0) return false;
    const int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return false;
    *qx = (std::int32_t)((float)cx * g_fbw / cw * RTX_SUBPX);
    *qy = (std::int32_t)((float)cy * g_fbh / ch * RTX_SUBPX);
    return true;
}

bool In(const std::int16_t* r, std::int32_t x, std::int32_t y) { return x >= r[0] && x < r[2] && y >= r[1] && y < r[3]; }

// The topmost input window under the point: over-layer windows first, later ones above earlier ones.
const InWin* WinAt(std::int32_t x, std::int32_t y) {
    for (int layer = RTX_LAYER_OVER_GAME_UI; layer >= RTX_LAYER_UNDER_GAME_UI; --layer)
        for (std::uint32_t i = g_nwins; i-- > 0;)
            if (g_wins[i].layer == layer && In(g_wins[i].rect, x, y)) return &g_wins[i];
    return nullptr;
}

const InHit* HitAt(const InWin* w, std::int32_t x, std::int32_t y) {
    if (!w) return nullptr;
    for (std::uint32_t i = g_nhits; i-- > 0;)
        if (g_hits[i].window == w->index && In(g_hits[i].rect, x, y)) return &g_hits[i];
    return nullptr;
}

std::uint8_t ButtonOf(UINT msg, WPARAM wp) {
    switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: return RTX_BUTTON_LEFT;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: return RTX_BUTTON_RIGHT;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: return RTX_BUTTON_MIDDLE;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK: return HIWORD(wp) == XBUTTON2 ? 5 : 4;
        default: return 0;
    }
}

// Typed characters come from the key itself: when the game is docked its window never translates keys.
void PushChars(RtxRegion* r, WPARAM vk, LPARAM lp) {
    BYTE ks[256] = {};
    const int mods[] = { VK_SHIFT, VK_LSHIFT, VK_RSHIFT, VK_CONTROL, VK_LCONTROL, VK_RCONTROL, VK_MENU, VK_LMENU, VK_RMENU };
    for (int m : mods) if (GetKeyState(m) < 0) ks[m] = 0x80;
    if (GetKeyState(VK_CAPITAL) & 1) ks[VK_CAPITAL] = 1;
    wchar_t buf[8];
    const int n = ToUnicodeEx((UINT)vk, (UINT)((lp >> 16) & 0xFF), ks, buf, 8, 4, GetKeyboardLayout(0));
    for (int i = 0; i < n; ++i) {
        std::uint32_t c = buf[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && buf[i + 1] >= 0xDC00 && buf[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (buf[++i] - 0xDC00);
        if (c >= 0x20 && c != 0x7F) Push(r, RTX_INPUT_CHAR, 0, 0, 0, 0, 0, c, 0);
    }
}

bool Route(RtxRegion* r, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL: {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (msg == WM_MOUSEWHEEL) ScreenToClient(hwnd, &p);
        std::int32_t qx, qy;
        if (!ToFrame(hwnd, p.x, p.y, &qx, &qy)) return false;
        const InWin* w = WinAt(qx, qy);
        const InHit* h = HitAt(w, qx, qy);
        const int fx = qx / (int)RTX_SUBPX, fy = qy / (int)RTX_SUBPX;
        const std::uint32_t wid = w ? w->id : 0, hid = h ? h->id : 0;
        const std::uint8_t b = ButtonOf(msg, wp);
        g_lastX = fx; g_lastY = fy;
        switch (msg) {
        case WM_MOUSEMOVE:
            if (!(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2))) {
                if (g_buttons && GetCapture() == hwnd) ReleaseCapture();
                g_buttons = 0;
            }
            // While a press that began on the interface is held, its movement is a drag the interface follows.
            if (g_buttons) Push(r, RTX_INPUT_MOVE, 0, fx, fy, wid, hid, 0, 0);
            // A region that tracks the pointer hears it move over it, and hears it leave.
            else if (h && (h->flags & RTX_HIT_TRACK)) { Push(r, RTX_INPUT_MOVE, 0, fx, fy, wid, hid, 0, 0); g_tracked = hid; }
            else if (g_tracked) { Push(r, RTX_INPUT_LEAVE, 0, fx, fy, wid, g_tracked, 0, 0); g_tracked = 0; }
            return g_buttons != 0 || w != nullptr;
        case WM_MOUSEWHEEL:
            if (!w) return false;
            Push(r, RTX_INPUT_WHEEL, 0, fx, fy, wid, hid, 0, (short)HIWORD(wp));
            return true;
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP:
            if (!(g_buttons & (1u << b))) return false;
            g_buttons &= ~(1u << b);
            Push(r, RTX_INPUT_UP, b, fx, fy, wid, hid, 0, 0);
            if (!g_buttons && GetCapture() == hwnd) ReleaseCapture();
            return true;
        default:
            if (!g_buttons && !w && !g_modal) return false;
            if (!g_buttons) SetCapture(hwnd);
            g_buttons |= 1u << b;
            Push(r, RTX_INPUT_DOWN, b, fx, fy, wid, hid, 0, 0);
            return true;
        }
    }
    case WM_CAPTURECHANGED:
        // Capture taken away mid-press (another window, a system dialog): the press ends where it was.
        if (g_buttons && (HWND)lp != hwnd) {
            for (std::uint8_t b = 1; b <= 5; ++b)
                if (g_buttons & (1u << b)) Push(r, RTX_INPUT_UP, b, g_lastX, g_lastY, 0, 0, 0, 0);
            g_buttons = 0;
        }
        return false;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        g_eatChar = false;
        const std::uint32_t hk = r->hotkey;
        if (hk && (wp & 0xFF) == (hk & 0xFF) && Mods() == ((hk >> 8) & 0xFF)) {
            Push(r, RTX_INPUT_KEY_DOWN, 0, 0, 0, 0, 0, (std::uint32_t)wp, 0);
            g_eatChar = true;
            return true;
        }
        if (msg != WM_KEYDOWN || !(r->capture & RTX_CAPTURE_KEYBOARD)) return false;
        Push(r, RTX_INPUT_KEY_DOWN, 0, 0, 0, 0, 0, (std::uint32_t)wp, 0);
        if (!(Mods() & (RTX_MOD_CTRL | RTX_MOD_ALT))) PushChars(r, wp, lp);
        return true;
    }
    case WM_KEYUP:
        if (r->capture & RTX_CAPTURE_KEYBOARD) Push(r, RTX_INPUT_KEY_UP, 0, 0, 0, 0, 0, (std::uint32_t)wp, 0);
        return false;
    case WM_CHAR: case WM_SYSCHAR:
        if (g_eatChar) { g_eatChar = false; return true; }
        return msg == WM_CHAR && (r->capture & RTX_CAPTURE_KEYBOARD);
    default:
        return false;
    }
}

}  // namespace

bool Input(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    AcquireSRWLockShared(&g_lock);
    bool took = false;
    if (g_reg) took = Route(g_reg, hwnd, msg, wp, lp);
    else g_buttons = 0;
    ReleaseSRWLockShared(&g_lock);
    return took;
}

int Cursor(HWND hwnd) {
    AcquireSRWLockShared(&g_lock);
    int c = -1;
    POINT p;
    std::int32_t qx, qy;
    if (g_reg && GetCursorPos(&p) && ScreenToClient(hwnd, &p) && ToFrame(hwnd, p.x, p.y, &qx, &qy)) {
        const InWin* w = WinAt(qx, qy);
        if (w || g_buttons) {
            const InHit* h = HitAt(w, qx, qy);
            c = h ? h->cursor : RTX_CURSOR_ARROW;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return c;
}

}  // namespace rtx::rtxui
