#include "Markers.h"

#include "Process.h"
#include "Dock.h"
#include "../reader/Reader.h"
#include "../cache/CacheReader.h"
#include "Overlay.h"

#include <Windows.h>
#include <cmath>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace rtx::markers {

namespace {

namespace process = rtx::launcher::process;

std::mutex g_mu;

struct Account {
    std::vector<TileMarker> markers;
    std::uint64_t           version = 1;
    bool                    loaded  = false;
};
std::map<std::string, Account> g_accounts;   // keyed by sanitized account name (guarded by g_mu)
// Every account's version is drawn from this one sequence, so when the account behind a client
// changes the version the page sees changes too, and it fetches the new list (guarded by g_mu).
std::uint64_t g_version_seq = 0;

Keybinds g_kb;
bool     g_kb_loaded = false;
// Per-pid arm state, guarded by g_mu. Absent = disarmed.
std::map<std::uint32_t, bool> g_kb_armed;

std::filesystem::path user_dir() {
    wchar_t up[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH) == 0) return {};
    return std::filesystem::path(up) / L"RuneToolsX";
}

std::filesystem::path markers_dir() {
    auto d = user_dir();
    if (d.empty()) return {};
    d /= L"markers";
    std::error_code ec; std::filesystem::create_directories(d, ec);
    return d;
}

std::string sanitize_account(const std::string& name) {
    std::string out;
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') out.push_back(c);
        else if (c == ' ') out.push_back('_');
    }
    return out;
}

// Asked on every call, never kept per pid: without a Jagex display name the key is the character
// name, which changes when the player logs into another character, and Windows hands the pid of a
// closed client to a new process. The reader answers from memory it already holds.
std::string account_for(std::uint32_t pid) {
    if (!pid) return {};
    // Reader::AccountKey, not the JX env var: the Steam client sets no JX_ vars.
    std::string acct = sanitize_account(rtx::reader::AccountKey(pid));
    if (acct.empty()) {                       // reader not attached yet
        auto env = process::ReadJxEnv(pid);
        auto it = env.find("JX_DISPLAY_NAME");
        if (it != env.end()) acct = sanitize_account(it->second);
    }
    return acct;
}

// Length of the well-formed UTF-8 sequence starting at s[i], 0 if it is not one.
std::size_t utf8_len(const std::string& s, std::size_t i) {
    const unsigned char c = (unsigned char)s[i];
    std::size_t n = 0;
    unsigned char lo = 0x80, hi = 0xBF;       // allowed range of the second byte
    if (c < 0x80) return 1;
    else if (c >= 0xC2 && c <= 0xDF) n = 2;
    else if (c >= 0xE0 && c <= 0xEF) { n = 3; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 4; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; }
    else return 0;
    if (i + n > s.size()) return 0;
    const unsigned char c1 = (unsigned char)s[i + 1];
    if (c1 < lo || c1 > hi) return 0;
    for (std::size_t k = 2; k < n; ++k)
        if (((unsigned char)s[i + k] & 0xC0) != 0x80) return 0;
    return n;
}

// Labels reach the page as UTF-8, and one malformed byte makes the whole markers list unreadable
// there. So bytes that are not well-formed UTF-8 are dropped, and the 64-byte cap ends on a whole
// character. Labels already in a saved file are cleaned the same way when it is read.
std::string clean_label(const std::string& s) {
    std::string out; out.reserve(s.size() < 64 ? s.size() : 64);
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t n = utf8_len(s, i);
        if (n == 0) { ++i; continue; }
        if (out.size() + n > 64) break;
        const char c = s[i];
        if (c == '\t' || c == '\n' || c == '\r') out.push_back(' ');
        else if (n > 1 || (unsigned char)c >= 0x20) out.append(s, i, n);
        i += n;
    }
    return out;
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:
                if ((unsigned char)c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o.push_back(c);
        }
    }
    return o;
}

void save_locked(const std::string& acct, const Account& a) {
    auto dir = markers_dir();
    if (dir.empty() || acct.empty()) return;
    auto path = dir / (acct + ".tsv");
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return;
    for (const auto& m : a.markers) {
        char hdr[80];
        // Two-tone markers write "RRGGBB/RRGGBB"; older builds' hex parse stops at the '/'.
        if (m.color2)
            std::snprintf(hdr, sizeof(hdr), "%d\t%d\t%d\t%d\t%06X/%06X\t",
                          m.region, m.lx, m.ly, m.plane, m.color & 0xFFFFFF, m.color2 & 0xFFFFFF);
        else
            std::snprintf(hdr, sizeof(hdr), "%d\t%d\t%d\t%d\t%06X\t",
                          m.region, m.lx, m.ly, m.plane, m.color & 0xFFFFFF);
        // the style rides behind the colours as ":n"; a build without styles stops reading at the ':'
        if (m.style) { std::string h(hdr); h.insert(h.size() - 1, ":" + std::to_string(m.style)); f << h << m.label << '\n'; continue; }
        f << hdr << m.label << '\n';
    }
}

Account& get_or_load(const std::string& acct) {   // caller holds g_mu
    Account& a = g_accounts[acct];
    if (a.loaded || acct.empty()) { a.loaded = true; return a; }
    a.loaded = true;
    a.version = ++g_version_seq;
    auto dir = markers_dir();
    if (dir.empty()) return a;
    std::ifstream f(dir / (acct + ".tsv"), std::ios::binary);
    if (!f) return a;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        // region \t lx \t ly \t plane \t RRGGBB \t label(rest)
        std::istringstream ss(line);
        std::string region, lx, ly, plane, color, label;
        if (!std::getline(ss, region, '\t')) continue;
        if (!std::getline(ss, lx, '\t')) continue;
        if (!std::getline(ss, ly, '\t')) continue;
        if (!std::getline(ss, plane, '\t')) continue;
        if (!std::getline(ss, color, '\t')) continue;
        std::getline(ss, label);   // may be empty / contain spaces
        TileMarker m;
        try {
            m.region = std::stoi(region);
            m.lx = std::stoi(lx); m.ly = std::stoi(ly);
            m.plane = std::stoi(plane);
            m.color = (std::uint32_t)std::stoul(color, nullptr, 16) & 0xFFFFFF;
            auto slash = color.find('/');
            if (slash != std::string::npos && slash + 1 < color.size())
                m.color2 = (std::uint32_t)std::stoul(color.substr(slash + 1), nullptr, 16) & 0xFFFFFF;
            auto colon = color.find(':');
            if (colon != std::string::npos && colon + 1 < color.size()) m.style = std::stoi(color.substr(colon + 1));
            if (m.style < 0 || m.style > kStyleCorners) m.style = 0;
        } catch (...) { continue; }
        m.label = clean_label(label);
        if (m.lx < 0 || m.lx > 63 || m.ly < 0 || m.ly > 63 || m.plane < 0 || m.plane > 3) continue;
        a.markers.push_back(std::move(m));
    }
    return a;
}

int find_idx(const Account& a, int region, int lx, int ly, int plane) {
    for (int i = 0; i < (int)a.markers.size(); ++i) {
        const auto& m = a.markers[i];
        if (m.region == region && m.lx == lx && m.ly == ly && m.plane == plane) return i;
    }
    return -1;
}

void load_keybinds_locked() {
    if (g_kb_loaded) return;
    g_kb_loaded = true;
    auto dir = markers_dir();
    if (dir.empty()) return;
    std::ifstream f(dir / L"_input.txt");
    if (!f) return;
    // Format: markVk removeVk [unused flag] colorHex.
    int mk = 0, rm = 0, legacy = 0; unsigned col = 0x46E0C0;
    if (f >> mk >> rm >> legacy >> std::hex >> col) {
        if (mk) g_kb.markVk = mk;          // 0 = unbound -> keep the default
        if (rm) g_kb.removeVk = rm;
        g_kb.defColor = col & 0xFFFFFF;
        int st = 0, w = 0, lp = 0;          // added later: default style, outline thickness, label size
        if (f >> std::dec >> st >> w >> lp) {
            if (st >= 0 && st <= kStyleCorners) g_kb.defStyle = st;
            if (w >= 1 && w <= 5) g_kb.width = w;
            if (lp >= 10 && lp <= 28) g_kb.labelPx = lp;
        }
    }
}

void save_keybinds_locked() {
    auto dir = markers_dir();
    if (dir.empty()) return;
    std::ofstream f(dir / L"_input.txt", std::ios::trunc);
    if (!f) return;
    char b[96];   // the first four fields keep their layout (third reserved); the rest came later
    std::snprintf(b, sizeof(b), "%d %d %d %06X %d %d %d", g_kb.markVk, g_kb.removeVk,
                  1, g_kb.defColor & 0xFFFFFF, g_kb.defStyle, g_kb.width, g_kb.labelPx);
    f << b;
}

}  // namespace

std::vector<TileMarker> Snapshot(std::uint32_t pid) {
    std::string acct = account_for(pid);
    if (acct.empty()) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    return get_or_load(acct).markers;
}

std::string GetJson(std::uint32_t pid) {
    std::string acct = account_for(pid);
    if (acct.empty()) return "[]";
    std::lock_guard<std::mutex> lk(g_mu);
    const Account& a = get_or_load(acct);
    std::string out = "[";
    for (size_t i = 0; i < a.markers.size(); ++i) {
        const auto& m = a.markers[i];
        char buf[224];
        if (m.color2)
            std::snprintf(buf, sizeof(buf),
                "%s{\"region\":%d,\"lx\":%d,\"ly\":%d,\"plane\":%d,\"style\":%d,\"color\":\"#%06X\","
                "\"color2\":\"#%06X\",\"label\":\"",
                i ? "," : "", m.region, m.lx, m.ly, m.plane, m.style,
                m.color & 0xFFFFFF, m.color2 & 0xFFFFFF);
        else
            std::snprintf(buf, sizeof(buf),
                "%s{\"region\":%d,\"lx\":%d,\"ly\":%d,\"plane\":%d,\"style\":%d,\"color\":\"#%06X\",\"label\":\"",
                i ? "," : "", m.region, m.lx, m.ly, m.plane, m.style, m.color & 0xFFFFFF);
        out += buf; out += json_escape(m.label); out += "\"}";
    }
    out += "]";
    return out;
}

std::uint64_t Version(std::uint32_t pid) {
    std::string acct = account_for(pid);
    if (acct.empty()) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    return get_or_load(acct).version;
}

bool Add(std::uint32_t pid, int region, int lx, int ly, int plane,
         std::uint32_t color, const std::string& label) {
    if (lx < 0 || lx > 63 || ly < 0 || ly > 63 || plane < 0 || plane > 3) return false;
    std::string acct = account_for(pid);
    if (acct.empty()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    Account& a = get_or_load(acct);
    int idx = find_idx(a, region, lx, ly, plane);
    if (idx >= 0) {   // already a marker here -> update colour/label in place
        a.markers[idx].color = color & 0xFFFFFF;
        a.markers[idx].label = clean_label(label);
    } else {
        TileMarker m; m.region = region; m.lx = lx; m.ly = ly; m.plane = plane;
        m.color = color & 0xFFFFFF; m.label = clean_label(label);
        load_keybinds_locked();
        m.style = g_kb.defStyle;
        if (a.markers.size() < 4096) a.markers.push_back(std::move(m)); else return false;
    }
    a.version = ++g_version_seq;
    save_locked(acct, a);
    return true;
}

bool Remove(std::uint32_t pid, int region, int lx, int ly, int plane) {
    std::string acct = account_for(pid);
    if (acct.empty()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    Account& a = get_or_load(acct);
    int idx = find_idx(a, region, lx, ly, plane);
    if (idx < 0) return false;
    a.markers.erase(a.markers.begin() + idx);
    a.version = ++g_version_seq;
    save_locked(acct, a);
    return true;
}

bool SetLabel(std::uint32_t pid, int region, int lx, int ly, int plane, const std::string& label) {
    std::string acct = account_for(pid);
    if (acct.empty()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    Account& a = get_or_load(acct);
    int idx = find_idx(a, region, lx, ly, plane);
    if (idx < 0) return false;
    a.markers[idx].label = clean_label(label);
    a.version = ++g_version_seq;
    save_locked(acct, a);
    return true;
}

bool SetColor(std::uint32_t pid, int region, int lx, int ly, int plane, std::uint32_t color,
              std::uint32_t color2) {
    std::string acct = account_for(pid);
    if (acct.empty()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    Account& a = get_or_load(acct);
    int idx = find_idx(a, region, lx, ly, plane);
    if (idx < 0) return false;
    a.markers[idx].color = color & 0xFFFFFF;
    a.markers[idx].color2 = color2 & 0xFFFFFF;   // 0 = back to single-colour
    a.version = ++g_version_seq;
    save_locked(acct, a);
    return true;
}

bool SetStyle(std::uint32_t pid, int region, int lx, int ly, int plane, int style) {
    if (style < 0 || style > kStyleCorners) return false;
    std::string acct = account_for(pid);
    if (acct.empty()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    Account& a = get_or_load(acct);
    int idx = find_idx(a, region, lx, ly, plane);
    if (idx < 0) return false;
    a.markers[idx].style = style;
    a.version = ++g_version_seq;
    save_locked(acct, a);
    return true;
}

bool Clear(std::uint32_t pid) {
    std::string acct = account_for(pid);
    if (acct.empty()) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    Account& a = get_or_load(acct);
    if (a.markers.empty()) return false;
    a.markers.clear();
    a.version = ++g_version_seq;
    save_locked(acct, a);
    return true;
}

namespace {

bool world_to_screen(const float* m, float vpX, float vpY, float vpW, float vpH,
                     float x, float y, float z, float& sx, float& sy) {
    float w = m[3] * x + m[11] * y + m[7] * z + m[15];
    if (w <= 1.0f) return false;
    float nx = (m[0] * x + m[8] * y + m[4] * z + m[12]) / w;
    float ny = (m[1] * x + m[9] * y + m[5] * z + m[13]) / w;
    float cx = vpW / 2.0f, cy = vpH / 2.0f;
    sx = nx * cx - nx * 2.0f + cx + vpX;
    sy = -(ny * cy) + ny + cy + vpY;
    return true;
}

bool point_in_quad(float px, float py, const float* qx, const float* qy) {
    auto cr = [](float ax, float ay, float bx, float by, float cx, float cy) {
        return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    };
    float d0 = cr(qx[0], qy[0], qx[1], qy[1], px, py);
    float d1 = cr(qx[1], qy[1], qx[2], qy[2], px, py);
    float d2 = cr(qx[2], qy[2], qx[3], qy[3], px, py);
    float d3 = cr(qx[3], qy[3], qx[0], qy[0], px, py);
    bool neg = (d0 < 0) || (d1 < 0) || (d2 < 0) || (d3 < 0);
    bool pos = (d0 > 0) || (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

bool cursor_tile(std::uint32_t pid, int& outTx, int& outTy, int& outPlane) {
    HWND hwnd = reinterpret_cast<HWND>(rtx::launcher::dock::GameWindowHandle(pid));
    if (!hwnd || !IsWindow(hwnd)) return false;
    POINT pt;
    if (!GetCursorPos(&pt) || !ScreenToClient(hwnd, &pt)) return false;
    RECT rc;
    if (!GetClientRect(hwnd, &rc)) return false;
    // Cursor and client rect are physical px; the projection viewport (gv_*) is in game pixel space.
    const float gsf = (float)rtx::launcher::dock::GameSpaceFactor(hwnd, pid);
    float W = (float)(rc.right - rc.left) * gsf, H = (float)(rc.bottom - rc.top) * gsf;
    if (W < 16 || H < 16) return false;
    const float curX = (float)pt.x * gsf, curY = (float)pt.y * gsf;
    if (curX < 0 || curY < 0 || curX > W || curY > H) return false;   // cursor outside the game

    rtx::reader::OverlayFrame f;
    std::vector<std::string> none;
    std::vector<rtx::reader::OutlineNpcReq> noOutline;
    std::vector<rtx::reader::GuideSite> noGuides;
    std::vector<rtx::reader::OutlineLocReq> noOutlineLocs;
    if (!rtx::reader::BuildOverlayFrame(pid, false, false, false, false, 0, false, false, none, noOutline, noOutlineLocs, noGuides, f) || !f.ok)
        return false;

    float gvScale = 1.0f;
    if (f.gv_w > 0 && f.lc_w > 0) {
        const float s = W / (float)f.lc_w;
        if (s > 0.2f && s < 5.0f && (s < 0.995f || s > 1.005f)) gvScale = s;
    }
    float vpW = f.gv_w > 0 ? (float)f.gv_w * gvScale : W; if (vpW > W) vpW = W;
    float vpH = f.gv_h > 0 ? (float)f.gv_h * gvScale : H; if (vpH > H) vpH = H;
    float vpX = f.gv_w > 0 ? (float)f.gv_x * gvScale : 0.f; if (vpX < 0) vpX = 0; if (vpX + vpW > W) vpX = W - vpW;
    float vpY = f.gv_h > 0 ? (float)f.gv_y * gvScale : 0.f; if (vpY < 0) vpY = 0; if (vpY + vpH > H) vpY = H - vpH;

    const float mx = curX, my = curY;
    if (mx < vpX || my < vpY || mx > vpX + vpW || my > vpY + vpH) return false;

    const int R = 24;
    bool found = false; int bx = 0, by = 0; float bestFront = -1e18f;
    for (int tx = f.player_tx - R; tx <= f.player_tx + R; ++tx)
        for (int ty = f.player_ty - R; ty <= f.player_ty + R; ++ty) {
            std::int16_t ch[4];
            rtx::cache::TileCornerHeights(tx, ty, f.plane, ch);
            std::int32_t lch[4]; const bool liveOk = rtx::reader::LiveCornerHeights(f.pid, tx, ty, f.plane, lch);
            auto cz = [&](int c) { return liveOk ? (float)lch[c] : (ch[c] == -32768) ? f.player_z : 32.0f * (float)ch[c]; };
            float zSW = cz(0), zSE = cz(1), zNE = cz(2), zNW = cz(3);
            float qx[4], qy[4];
            if (!world_to_screen(f.matrix, vpX, vpY, vpW, vpH, tx * 512.f,       ty * 512.f,       zSW, qx[0], qy[0]) ||
                !world_to_screen(f.matrix, vpX, vpY, vpW, vpH, (tx + 1) * 512.f, ty * 512.f,       zSE, qx[1], qy[1]) ||
                !world_to_screen(f.matrix, vpX, vpY, vpW, vpH, (tx + 1) * 512.f, (ty + 1) * 512.f, zNE, qx[2], qy[2]) ||
                !world_to_screen(f.matrix, vpX, vpY, vpW, vpH, tx * 512.f,       (ty + 1) * 512.f, zNW, qx[3], qy[3]))
                continue;
            if (!point_in_quad(mx, my, qx, qy)) continue;
            float frontness = (qy[0] + qy[1] + qy[2] + qy[3]) * 0.25f;   // lower on screen = nearer camera
            if (frontness > bestFront) { bestFront = frontness; bx = tx; by = ty; found = true; }
        }
    if (!found) return false;
    outTx = bx; outTy = by; outPlane = f.plane;
    return true;
}

}  // namespace

void SetKeybindArmed(std::uint32_t pid, bool armed) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (armed) g_kb_armed[pid] = true;
    else g_kb_armed.erase(pid);
}
bool KeybindArmed(std::uint32_t pid) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_kb_armed.find(pid);
    return it != g_kb_armed.end() && it->second;
}

void ToStored(std::uint32_t pid, int& region, int& lx, int& ly, int& plane) {
    const int x = ((region >> 8) << 6) | (lx & 63), y = ((region & 0xFF) << 6) | (ly & 63);
    int sx = 0, sy = 0, sp = 0;
    // only an instance stores a marker under its source tile, as only an instance draws it at every copy
    if (!rtx::reader::InInstance(pid) || rtx::reader::InstanceSource(pid, x, y, plane, sx, sy, sp) != 1) return;
    region = ((sx >> 6) << 8) | (sy >> 6); lx = sx & 63; ly = sy & 63; plane = sp;
}

bool MarkAtCursor(std::uint32_t pid, int action) {
    if (!KeybindArmed(pid)) return false;             // panel not open: key falls through to the game
    if (account_for(pid).empty()) {
        rtx::overlay::Toast(pid, "Markers need a logged-in character - none detected yet");
        return false;
    }
    int tx = 0, ty = 0, plane = 0;
    if (!cursor_tile(pid, tx, ty, plane)) return false;
    int region = ((tx >> 6) << 8) | (ty >> 6);
    int lx = tx & 63, ly = ty & 63;
    ToStored(pid, region, lx, ly, plane);
    std::uint32_t col;
    { std::lock_guard<std::mutex> lk(g_mu); load_keybinds_locked(); col = g_kb.defColor; }
    if (action < 0) return Remove(pid, region, lx, ly, plane);
    return Add(pid, region, lx, ly, plane, col, std::string());
}

Keybinds GetKeybinds() {
    std::lock_guard<std::mutex> lk(g_mu);
    load_keybinds_locked();
    return g_kb;
}

void SetKeybinds(const Keybinds& kb) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_kb_loaded = true;
    g_kb = kb;
    g_kb.defColor &= 0xFFFFFF;
    if (g_kb.defStyle < 0 || g_kb.defStyle > kStyleCorners) g_kb.defStyle = 0;
    if (g_kb.width < 1 || g_kb.width > 5) g_kb.width = 2;
    if (g_kb.labelPx < 10 || g_kb.labelPx > 28) g_kb.labelPx = 14;
    save_keybinds_locked();
}

}  // namespace rtx::markers
