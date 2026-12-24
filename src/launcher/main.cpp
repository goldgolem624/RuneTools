// Ultralight AppCore launcher. UI in launcher.html; one docked window per rs2client.exe via Dock.

#include "Bridge.h"
#include "Companion.h"
#include "Cs2Browser.h"
#include "Dock.h"
#include "Fights.h"
#include "Http.h"
#include "IconCache.h"
#include "LuaHost.h"
#include "Loader.h"
#include "Loot.h"
#include "NpcMap.h"
#include "Music.h"
#include "MonitorFix.h"
#include "Overlay.h"
#include "Process.h"
#include "../reader/Reader.h"
#include "../reader/Calibrate.h"
#include "../reader/CodeScan.h"
#include "../reader/HealthRun.h"
#include "../reader/Pins.h"
#include "../../companion/PacketIds.h"
#include "../../companion/PacketRefTable.h"
#include "../../companion/PacketReads.h"
#include "../../companion/PacketNames.h"
#include "../cache/CacheReader.h"
#include "../cache/Names.h"
#include "WinNotify.h"
#include "../shared/Log.h"

#include <AppCore/AppCore.h>
#include <Ultralight/Ultralight.h>

#include <Windows.h>
#include <ShlObj.h>
#include <shellapi.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include <cwchar>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <atomic>
#include <string>
#include <vector>
#include <thread>

using namespace ultralight;

namespace rtx::launcher { std::string CombatRecordRun(std::uint32_t pid, int seconds, const std::wstring& outdir); }   // Bridge.cpp

namespace {

void boot_log(const std::string& msg) { rtx::log::Launcher(msg); }

void fatal(const std::string& msg) {
    rtx::log::Launcher("FATAL: " + msg);
    // Paths in the text are UTF-8; a system error message is in the ANSI code page.
    const std::string shown = rtx::log::Redact(msg);
    const UINT cp = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, shown.c_str(), -1, nullptr, 0) > 0 ? CP_UTF8 : CP_ACP;
    std::wstring w(MultiByteToWideChar(cp, 0, shown.c_str(), -1, nullptr, 0), L'\0');
    if (!w.empty()) MultiByteToWideChar(cp, 0, shown.c_str(), -1, w.data(), (int)w.size());
    MessageBoxW(nullptr, w.c_str(), L"RuneTools", MB_OK | MB_ICONERROR | MB_TOPMOST);
}

std::filesystem::path exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
}

std::string read_file_utf8(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return {};
    std::stringstream ss; ss << f.rdbuf();
    return ss.str();
}

// The docked client page is opened through the narrow file API, which reads the name in the ANSI code
// page. A path that code page cannot hold goes as UTF-8 so startup carries on, but that page cannot load.
std::string dock_page_path(const std::filesystem::path& p) {
    try {
        return p.string();
    } catch (const std::system_error&) {
        boot_log("client page path is outside the ANSI code page; the docked panels cannot load it");
        return p.u8string();
    }
}

// Must run before any Ultralight symbol is touched (delay-load misses the Ultralight\ subdir, c0000139).
bool preload_ultralight_dlls(const std::filesystem::path& self) {
    const wchar_t* names[] = {
        L"UltralightCore.dll",
        L"WebCore.dll",
        L"Ultralight.dll",
        L"AppCore.dll",
    };
    auto ul_dir = self / L"Ultralight";
    for (auto name : names) {
        auto full = (ul_dir / name).wstring();
        HMODULE m = LoadLibraryExW(full.c_str(), nullptr,
                                   LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) {
            DWORD err = GetLastError();
            int n = WideCharToMultiByte(CP_UTF8, 0, full.c_str(), -1,
                                        nullptr, 0, nullptr, nullptr);
            std::string p(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, full.c_str(), -1,
                                p.data(), n, nullptr, nullptr);
            if (!p.empty() && p.back() == '\0') p.pop_back();
            boot_log("LoadLibrary failed: " + p +
                     " err=" + std::to_string(err));
            return false;
        }
        boot_log("Preloaded: " +
                 std::filesystem::path(name).u8string());
    }
    return true;
}

static WNDPROC g_launcherPrevProc = nullptr;

// The launcher page animates its themed scene and CSS decoration on the CPU renderer. Behind the game or
// minimised nobody sees it, so the page is told and holds still (window.rtxWindowMinimised). The call goes
// through a posted message so the page is never re-entered from inside the engine's own message handling.
static ultralight::View* g_launcherView = nullptr;
constexpr UINT kMsgPageIdle = WM_APP + 0x51;
static void QueuePageIdle(HWND h, bool idle) { PostMessageW(h, kMsgPageIdle, idle ? 1 : 0, 0); }

// Started again by the installer after an update or a repair. The installer runs unseen, so
// Windows hands the focus back to whatever was in front before it, and the launcher that has
// just come back ends up behind that window: to the user it never reopened. It steps in front
// again a few times while that settles, and flashes its taskbar button if it is still refused.
constexpr UINT_PTR kFrontTimer = 2;
static int g_frontTries = 0;
static void BringLauncherToFront(HWND h) {
    if (GetForegroundWindow() == h) return;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    SetWindowPos(h, HWND_TOPMOST,   0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(h);
    if (GetForegroundWindow() != h) {
        FLASHWINFO f{ sizeof(f), h, FLASHW_ALL | FLASHW_TIMERNOFG, 3, 0 };
        FlashWindowEx(&f);
    }
}

static LRESULT CALLBACK LauncherFrameProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER:
        if (w == kFrontTimer) {
            BringLauncherToFront(h);
            if (++g_frontTries >= 3) KillTimer(h, kFrontTimer);
            return 0;
        }
        break;
    case kMsgPageIdle: {
        static int s_last = -1;
        const int idle = w ? 1 : 0;
        if (g_launcherView && idle != s_last) {
            s_last = idle;
            g_launcherView->EvaluateScript(idle ? "window.rtxWindowMinimised && window.rtxWindowMinimised(true)"
                                                : "window.rtxWindowMinimised && window.rtxWindowMinimised(false)");
        }
        return 0;
    }
    case WM_ACTIVATE:
        QueuePageIdle(h, LOWORD(w) == WA_INACTIVE || HIWORD(w) != 0);   // HIWORD: activated while minimised
        break;
    case WM_NCACTIVATE:
        return DefWindowProcW(h, m, w, (LPARAM)-1);
    case WM_NCCALCSIZE:
        if (w) {
            auto* pr = reinterpret_cast<NCCALCSIZE_PARAMS*>(l);
            if (IsZoomed(h)) {
                const int fx = GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                const int fy = GetSystemMetrics(SM_CYFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                pr->rgrc[0].left += fx; pr->rgrc[0].right  -= fx;
                pr->rgrc[0].top  += fy; pr->rgrc[0].bottom -= fy;
            }
            return 0;
        }
        break;
    case WM_SIZE:
        // minimised: no music into an empty desktop. It comes back with the window.
        rtx::launcher::music::Minimised(w == SIZE_MINIMIZED);
        QueuePageIdle(h, w == SIZE_MINIMIZED || GetActiveWindow() != h);
        break;
    case WM_GETMINMAXINFO: {
        LRESULT r0 = CallWindowProcW(g_launcherPrevProc, h, m, w, l);
        using DpiFn = UINT(WINAPI*)(HWND);
        static DpiFn dpiFn = reinterpret_cast<DpiFn>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
        const double k = (dpiFn && dpiFn(h)) ? dpiFn(h) / 96.0 : 1.0;
        auto* mi = reinterpret_cast<MINMAXINFO*>(l);
        mi->ptMinTrackSize.x = (LONG)(860 * k);
        mi->ptMinTrackSize.y = (LONG)(600 * k);
        return r0; }
    case WM_NCHITTEST: {
        const int x = (int)(short)LOWORD(l), y = (int)(short)HIWORD(l);
        RECT r; GetWindowRect(h, &r);
        const int g = 8;
        const bool L = x < r.left + g, R = x >= r.right - g;
        const bool T = y < r.top + g,  B = y >= r.bottom - g;
        if (!IsZoomed(h)) {
            if (T && L) return HTTOPLEFT;
            if (T && R) return HTTOPRIGHT;
            if (B && L) return HTBOTTOMLEFT;
            if (B && R) return HTBOTTOMRIGHT;
            if (T) return HTTOP;
            if (B) return HTBOTTOM;
            if (L) return HTLEFT;
            if (R) return HTRIGHT;
        }
        break; }
    }
    return CallWindowProcW(g_launcherPrevProc, h, m, w, l);
}

class LauncherApp : public WindowListener, public LoadListener, public AppListener {
public:
    bool ok = false;

    LauncherApp() {
        // Paths for the web engine and the log go out as UTF-8: path::string() converts through the ANSI
        // code page and throws on a name outside it (a user folder in another script), and the web engine
        // reads its paths as UTF-8.
        auto self = exe_dir();
        boot_log("exe dir: " + self.u8string());
        SetCurrentDirectoryW(self.c_str());

        auto resources = (self / "Ultralight" / "resources").u8string() + "/";
        for (auto& c : resources) if (c == '\\') c = '/';
        boot_log("resource path: " + resources);

        Settings settings;
        settings.app_name       = String("RuneToolsX");
        settings.developer_name = String("RuneTools");
        // RTX_GPU_RENDER=1 switches to D3D11; the CPU renderer is the default.
        bool useGpu = false;
        {
            char buf[8] = {0};
            DWORD n = GetEnvironmentVariableA("RTX_GPU_RENDER", buf, (DWORD)sizeof(buf));
            if (n > 0 && n < sizeof(buf))
                useGpu = (buf[0] == '1' || buf[0] == 't' || buf[0] == 'T' || buf[0] == 'y' || buf[0] == 'Y');
        }
        settings.force_cpu_renderer = !useGpu;
        boot_log(useGpu ? "renderer: GPU/D3D11 (RTX_GPU_RENDER set) -- watch for D3D11 crashes with many clients"
                        : "renderer: CPU (default)");

        Config config;
        config.resource_path_prefix = String(resources.data(), resources.size());
        {
            std::filesystem::path cacheDir;
            wchar_t* lad = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &lad))) {
                cacheDir = std::filesystem::path(lad) / L"RuneToolsX" / L"webcache";
                CoTaskMemFree(lad);
            } else {
                cacheDir = self / "webcache";
            }
            std::error_code ec;
            std::filesystem::create_directories(cacheDir, ec);
            std::string cp = cacheDir.u8string();
            for (auto& c : cp) if (c == '\\') c = '/';
            config.cache_path = String(cp.data(), cp.size());
            boot_log("webcore cache path: " + cp);
        }

        boot_log("App::Create...");
        app_ = App::Create(settings, config);
        if (!app_) { fatal("App::Create returned null"); return; }

        auto client_html = dock_page_path(self / "client.html");
        // Panel UI dev override: RTX_UI_DIR env var, else the first line of rtx_ui_dev.txt (UTF-8) next to the exe.
        bool uiDev = false;
        {
            std::wstring dir;
            wchar_t buf[512] = {0};
            DWORD n = GetEnvironmentVariableW(L"RTX_UI_DIR", buf, 512);
            if (n > 0 && n < 512) dir = buf;
            if (dir.empty()) {
                std::ifstream mk(self / "rtx_ui_dev.txt");
                std::string line;
                if (mk && std::getline(mk, line)) {
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                    if (!line.empty()) {
                        dir.resize(MultiByteToWideChar(CP_UTF8, 0, line.data(), (int)line.size(), nullptr, 0));
                        MultiByteToWideChar(CP_UTF8, 0, line.data(), (int)line.size(), dir.data(), (int)dir.size());
                    }
                }
            }
            if (!dir.empty()) {
                std::error_code ec;
                std::filesystem::path dev(dir);
                if (std::filesystem::exists(dev / "client.html", ec)) {
                    client_html = dock_page_path(dev / "client.html");
                    uiDev = true;
                    boot_log("ui dev override: " + (dev / "client.html").u8string());
                } else {
                    boot_log("ui dev dir set but no client.html at '" + dev.u8string() + "'; using the exe dir");
                }
            }
        }
        rtx::launcher::dock::Init(app_.get(), client_html, uiDev);
        app_->set_listener(this);

        boot_log("Window::Create...");
        window_ = Window::Create(app_->main_monitor(), 1060, 700, false,
                                 kWindowFlags_Borderless |
                                 kWindowFlags_Resizable);
        if (!window_) { fatal("Window::Create returned null"); return; }
        window_->SetTitle("RuneTools");
        window_->set_listener(this);

        HWND hwnd = static_cast<HWND>(window_->native_handle());
        rtx::launcher::SetLauncherWindow(hwnd);
        if (hwnd) {
            LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
            st |= WS_THICKFRAME | WS_MINIMIZEBOX | WS_SYSMENU;
            SetWindowLongPtrW(hwnd, GWL_STYLE, st);
            g_launcherPrevProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                  reinterpret_cast<LONG_PTR>(LauncherFrameProc)));
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            { COLORREF border = DWMWA_COLOR_NONE;
              DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));
              DWORD pref = DWMWCP_DONOTROUND;
              DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref)); }
            HMODULE hMod = GetModuleHandleW(nullptr);
            HICON hBig = (HICON)LoadImageW(hMod, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                           GetSystemMetrics(SM_CXICON),
                                           GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
            HICON hSm  = (HICON)LoadImageW(hMod, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                           GetSystemMetrics(SM_CXSMICON),
                                           GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
            if (hBig) SendMessageW(hwnd, WM_SETICON, ICON_BIG,   (LPARAM)hBig);
            if (hSm)  SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hSm);

            SetWindowPos(hwnd, HWND_TOPMOST,   0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetForegroundWindow(hwnd);
            BringWindowToTop(hwnd);
            SetActiveWindow(hwnd);

            SetTimer(hwnd, 1, 100, nullptr);
            if (std::wcsstr(GetCommandLineW(), L"/relaunched")) SetTimer(hwnd, kFrontTimer, 1200, nullptr);

            rtx::winnotify::EnableTray(hwnd);
        }

        overlay_ = Overlay::Create(window_, window_->width(),
                                   window_->height(), 0, 0);
        if (!overlay_) { fatal("Overlay::Create returned null"); return; }
        overlay_->view()->set_load_listener(this);
        g_launcherView = overlay_->view().get();

        auto html_path = self / "launcher.html";
        auto html = read_file_utf8(html_path);
        if (html.empty()) {
            fatal("launcher.html not found or empty:\n" + html_path.u8string());
            return;
        }
        boot_log("Loading " + std::to_string(html.size()) + " bytes of HTML");
        overlay_->view()->LoadHTML(String(html.c_str()));
        ok = true;
    }

    void Run() {
        if (!ok) return;
        boot_log("Running...");
        app_->Run();
        boot_log("Run returned");
    }

    ~LauncherApp() { g_launcherView = nullptr; }
    void OnClose(Window*) override { g_launcherView = nullptr; app_->Quit(); }
    void OnResize(Window*, uint32_t w, uint32_t h) override {
        if (overlay_) overlay_->Resize(w, h);
    }

    void OnUpdate() override {
        rtx::launcher::dock::Tick();
    }

    static bool local_url(const String& url) {
        String8 u8 = url.utf8();
        std::string u(u8.data(), u8.length());
        return u.empty() || u.rfind("about:", 0) == 0;
    }
    void OnBeginLoading(View* view, uint64_t, bool is_main, const String& url) override {
        if (is_main && !local_url(url)) {
            view->Stop();
            boot_log("BLOCKED main-frame navigation off the launcher page");
        }
    }
    void OnWindowObjectReady(View* view, uint64_t, bool is_main,
                             const String& url) override {
        if (!is_main || !local_url(url)) return;
        boot_log("window object ready (local); attaching JS bridge");
        rtx::launcher::AttachBridge(view);
    }
    void OnDOMReady(View* view, uint64_t, bool is_main,
                    const String& url) override {
        if (!is_main || !local_url(url)) return;
        boot_log("DOM ready (local); re-attaching JS bridge");
        rtx::launcher::AttachBridge(view);
    }

private:
    RefPtr<App>     app_;
    RefPtr<Window>  window_;
    RefPtr<Overlay> overlay_;
};

}  // namespace

void DeclareDpiAwareness() {
    using SetCtxFn = BOOL(WINAPI*)(HANDLE);
    auto setCtx = reinterpret_cast<SetCtxFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"));
    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (DPI_AWARENESS_CONTEXT)-4
    if (setCtx && setCtx(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)))) {
        boot_log("dpi: per-monitor v2");
        return;
    }
    using SetAwFn = HRESULT(WINAPI*)(int);
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    auto setAw = shcore ? reinterpret_cast<SetAwFn>(
        GetProcAddress(shcore, "SetProcessDpiAwareness")) : nullptr;
    if (setAw && SUCCEEDED(setAw(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) {
        boot_log("dpi: per-monitor v1");
        return;
    }
    boot_log(SetProcessDPIAware() ? "dpi: system-aware (legacy fallback)"
                                  : "dpi: awareness NOT set -- overlays may misalign on scaled displays");
}

int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    rtx::launcher::loader::LockPageNetwork();   // before anything loads the web engine
    {   // Headless switches that must not touch the running launcher's logs (no rtx::log::Init).
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        // --iface-dump <pid> [group[:comps]]: print the open interface groups (with the engine mount and the
        // resolved screen origin of each) or one group's comps to iface-dump.txt and exit. No window.
        // --health <pid> [pins file]: the update check for a live client: health.txt (JSON),
        // health-summary.txt (grouped text) and a copy in the run history. No window.
        // --health-diff <a.json> <b.json>: what changed between two runs, to health-diff.txt.
        // --health-diff - [run name]: a history run (the newest when left out) against the run the
        // launcher compares it with (last clean, previous build or previous run).
        // --sigs-check <exe>: the client code group alone for any exe on disk, to sigs-check.txt.
        // --sigs-record <exe>: that exe's per-build pins file lines, to sigs-record.txt.
        // --calib-check <exe> <opcodes.json>: every calibration rule against that exe and operation
        // table (its build label not required), to calib-check.txt.
        // --pins-check [pins file]: the cache content and format groups, no game, to pins-check.txt.
        // --pins-record <ids.tsv> <out.tsv>: a pins file recorded from the cache now; log to pins-record.txt.
        // All read only. They end the process directly: the reader's sampler threads are still
        // running and would fault in static teardown.
        auto headless_exit = [&](int code) -> int {
            rtx::log::BeginShutdown();
            LocalFree(argv);
            TerminateProcess(GetCurrentProcess(), (UINT)code);
            return code;
        };
        auto opcodes_json = []() -> std::wstring {
            wchar_t up[MAX_PATH] = {};
            return GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH) ? std::wstring(up) + L"\\RuneToolsX\\cs2\\opcodes.json" : std::wstring();
        };
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--health") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            if (argc >= 4) rtx::pins::UseFile(argv[3]);
            rtx::log::Init();
            rtx::reader::SetHealthHeadless(true);
            rtx::reader::SampleAll();
            Sleep(3000);
            rtx::reader::SampleAll();
            std::string out = rtx::reader::ReaderHealthJson(pid);
            { std::ofstream f("health.txt", std::ios::binary | std::ios::trunc); f << out; }
            { std::ofstream f("health-summary.txt", std::ios::binary | std::ios::trunc); f << rtx::health::SummaryText(out); }
            return headless_exit(0);
        }
        // --dbrows <table> <out.json>: one database table as cache.dbRows serves it
        // --iface-defs <group> <out.json>: one interface group's component definitions
        if (argv && argc >= 4 && (std::wstring(argv[1]) == L"--dbrows" || std::wstring(argv[1]) == L"--iface-defs")) {
            rtx::log::Init();
            const int id = _wtoi(argv[2]);
            std::string out;
            for (int i = 0; i < 100; ++i) {      // the cache opens in the background
                out = std::wstring(argv[1]) == L"--dbrows" ? rtx::cache::DbRowsJson(id) : rtx::cache::IfaceGroupDefsJson(id);
                if (out.size() > 4) break;
                Sleep(100);
            }
            { std::ofstream f(argv[3], std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // --worlds <pid>: the world list as the reader holds it, into worlds.json
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--worlds") {
            const std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::log::Init();
            rtx::reader::SampleAll();
            Sleep(1000);
            rtx::reader::SampleAll();
            { std::ofstream f("worlds.json", std::ios::binary | std::ios::trunc); f << rtx::reader::WorldsJson(pid); }
            return headless_exit(0);
        }
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--health-diff" && std::wstring(argv[2]) == L"-") {
            std::string name;
            if (argc >= 4) { for (const wchar_t* p = argv[3]; *p; ++p) name.push_back(*p < 0x80 ? static_cast<char>(*p) : '?'); }
            else {
                rtx::health::JVal list;
                if (rtx::health::ParseJson(rtx::health::HistoryListJson(), list) && !list.a.empty()) name = list.a[0].str("name");
            }
            const std::string newer = rtx::health::HistoryRead(name);
            rtx::health::JVal v;
            std::string flavour, against;
            if (rtx::health::ParseJson(newer, v)) if (const rtx::health::JVal* bl = v.get("build")) flavour = bl->str("flavour");
            const std::string older = newer.empty() ? std::string() : rtx::health::LastGood(flavour, name, &against);
            std::string out = "run: " + name + "\n";
            out += older.empty() ? std::string("no run to compare with\n") : rtx::health::DiffText(older, newer, against);
            { std::ofstream f("health-diff.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--health-diff") {
            auto slurp = [](const wchar_t* p) { std::ifstream f(p, std::ios::binary); std::ostringstream ss; ss << f.rdbuf(); return ss.str(); };
            const std::string a = slurp(argv[2]), b = slurp(argv[3]);
            { std::ofstream f("health-diff.txt", std::ios::binary | std::ios::trunc); f << rtx::health::DiffText(a, b); }
            return headless_exit(0);
        }
        if (argv && argc >= 3 && (std::wstring(argv[1]) == L"--sigs-check" || std::wstring(argv[1]) == L"--sigs-record")) {
            const bool record = std::wstring(argv[1]) == L"--sigs-record";
            if (argc >= 4) rtx::pins::UseFile(argv[3]);
            rtx::calib::Run(argv[2], opcodes_json());
            const std::string out = record ? rtx::codescan::Record(argv[2]) : rtx::codescan::CheckText(argv[2]);
            { std::ofstream f(record ? "sigs-record.txt" : "sigs-check.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--calib-check") {
            const std::string out = rtx::calib::CheckText(argv[2], argv[3]);
            { std::ofstream f("calib-check.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // --op-prints <out.h> [--base <table.h>] [--names <file>] [--name <label>=<op> ...] <exe> <opcodes.json> [<exe> <opcodes.json> ...]:
        // the table operations are named from, made from those exes and their script exports, built on
        // the shipped table when --base names it (a game update: the one new exe and its export);
        // --name gives a shipped placeholder label the operation number its handler has in these exes
        // when the shipped rows no longer find it. Log to op-prints.txt.
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--op-prints") {
            std::vector<std::pair<std::wstring, std::wstring>> builds;
            std::vector<std::pair<std::string, std::uint32_t>> labels;
            std::wstring base;
            std::vector<std::string> drop;
            int i = 3;
            if (i + 1 < argc && std::wstring(argv[i]) == L"--base") { base = argv[i + 1]; i += 2; }
            // --names <file>: one "<op><tab><NAME>" a line, names given by hand for these exes'
            // operation numbers; a "-<NAME>" line leaves that name's shipped rows out
            if (i + 1 < argc && std::wstring(argv[i]) == L"--names") {
                std::ifstream nf(argv[i + 1]);
                std::string ln;
                while (std::getline(nf, ln)) {
                    while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ' || ln.back() == '\t')) ln.pop_back();
                    if (ln.empty() || ln[0] == '#') continue;
                    if (ln[0] == '-') { drop.push_back(ln.substr(1)); continue; }
                    const std::size_t tab = ln.find('\t');
                    if (tab == std::string::npos) continue;
                    std::size_t end = ln.find('\t', tab + 1);
                    if (end == std::string::npos) end = ln.size();
                    labels.emplace_back(ln.substr(tab + 1, end - tab - 1), (std::uint32_t)std::strtoul(ln.c_str(), nullptr, 10));
                }
                i += 2;
            }
            while (i + 1 < argc && std::wstring(argv[i]) == L"--name") {
                const std::wstring a = argv[i + 1];
                const std::size_t eq = a.find(L'=');
                if (eq == std::wstring::npos) break;
                labels.emplace_back(std::string(a.begin(), a.begin() + eq), (std::uint32_t)_wtoi(a.c_str() + eq + 1));
                i += 2;
            }
            for (; i + 1 < argc; i += 2) builds.emplace_back(argv[i], argv[i + 1]);
            std::string log;
            const std::string table = rtx::calib::OpPrintsTable(builds, base, labels, log, drop);
            if (!table.empty()) { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << table; }
            else log += "nothing written\n";
            { std::ofstream f("op-prints.txt", std::ios::binary | std::ios::trunc); f << log; }
            return headless_exit(table.empty() ? 1 : 0);
        }
        // --op-names <out.json> <exe>: every operation that exe's own code names (the file the script
        // exporter is given), no script export read.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--op-names") {
            const std::string json = rtx::calib::ExeOpNamesJson(argv[3]);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << json; }
            return headless_exit(json.size() > 2 ? 0 : 1);
        }
        // --getter-paths <out.txt> <exe>: what every operation's results read, from the exe's code.
        // --getter-history <out.txt> <exe> <exe> ...: builds in order, what each update moved, by operation.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--getter-paths") {
            const std::string t = rtx::calib::PathsText(argv[3]);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(t.size() > 80 ? 0 : 1);
        }
        // --format-map <out.txt> <exe>: the game's cache record shapes, read from its decoders.
        // --format-check <out.txt> <exe>: those shapes against every NPC, scenery and item record of the cache.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--format-map") {
            const std::string t = rtx::calib::FormatsText(argv[3]);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(t.size() > 80 ? 0 : 1);
        }
        // --seq-dump <out.txt> <exe> [id...]: animations from the cache, or a summary of all of them.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--seq-dump") {
            rtx::calib::LearnGameFormats(argv[3]);
            std::ofstream f(argv[2], std::ios::binary | std::ios::trunc);
            if (argc == 4) f << rtx::cache::SeqJson(-1) << "\n";
            for (int k = 4; k < argc; ++k) f << rtx::cache::SeqJson(_wtoi(argv[k])) << "\n";
            f.close();
            return headless_exit(0);
        }
        // --cache-kinds <out.txt> <exe>: every config set in the cache matched to the game's record kind.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--cache-kinds") {
            const int n = rtx::calib::LearnGameFormats(argv[3]);
            const std::string t = rtx::cache::CacheKindsMap();
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(n ? 0 : 1);
        }
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--format-check") {
            // "cold" in place of the exe: nothing is loaded up front, as when the client starts
            const bool cold = std::wstring(argv[3]) == L"cold";
            const int n = cold ? 1 : rtx::calib::LearnGameFormats(argv[3]);
            const std::string t = rtx::cache::CacheFormatCheck();
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(n ? 0 : 1);
        }
        // --api-map <out.txt> <exe>: the scripting interface's property names with what each reads.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--api-map") {
            const std::string t = rtx::calib::BindingsText(argv[3]);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(t.size() > 200 ? 0 : 1);
        }
        // --fill-test <out.txt> <old exe> <new exe>: what the paths recover on the new build with no rule working.
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--fill-test") {
            const std::string t = rtx::calib::FillTest(argv[3], argv[4], std::wstring(argv[2]) + L".paths");
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(0);
        }
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--getter-history") {
            std::vector<std::wstring> exes;
            for (int i = 3; i < argc; ++i) exes.push_back(argv[i]);
            const std::string t = rtx::calib::PathsHistory(exes);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(0);
        }
        // --pkt-ref <out.h> <exe>: the reference packet table (companion/PacketRefTable.h) from that
        // exe, the build ServerOps.h numbers packets by; log to pkt-ref.txt.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--pkt-ref") {
            std::ifstream in(argv[3], std::ios::binary);
            std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::vector<rtx::pktid::Row> t; std::vector<rtx::pktid::ZoneRow> zt; std::string why;
            const bool ok = rtx::pktid::Table(file.data(), file.size(), t, &why, &zt);
            char stamp[16] = "?";
            if (file.size() > 0x40) { std::uint32_t lf; std::memcpy(&lf, file.data() + 0x3C, 4); if (file.size() > lf + 12ull) { std::uint32_t st; std::memcpy(&st, file.data() + lf + 8, 4); std::snprintf(stamp, sizeof(stamp), "%08x", st); } }
            if (ok) { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << rtx::pktid::RefTableText(t, std::string("the client exe with stamp ") + stamp, &zt); }
            { std::ofstream f("pkt-ref.txt", std::ios::binary | std::ios::trunc); f << (ok ? std::to_string(t.size()) + " packets, " + std::to_string(zt.size()) + " zone sub-packets\n" : "nothing written: " + why + "\n"); }
            return headless_exit(ok ? 0 : 1);
        }
        // --pkt-list <out.txt> <exe>: every server packet of that exe: live opcode, wire length, the
        // reference opcode it carries as, its kind, and the routine its callback runs (rva).
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--pkt-list") {
            std::ifstream in(argv[3], std::ios::binary);
            std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::vector<rtx::pktid::Row> t; std::vector<rtx::pktid::ZoneRow> zt; std::string why;
            const bool ok = rtx::pktid::Table(file.data(), file.size(), t, &why, &zt);
            if (ok) rtx::pktid::SetCurrent(file.data(), file.size(), rtx::pktid::kRef, rtx::pktid::kRefCount, rtx::pktid::kZoneRef, rtx::pktid::kZoneRefCount);
            std::string o = ok ? "" : "no table: " + why + "\n";
            char line[256];
            for (const auto& r : t) {
                const int ref = rtx::pktid::RefOf(r.op);
                const char* kind = "?";
                for (const auto& n : rtx::pktnames::kRows) if (n.op == ref) kind = n.kind;
                std::snprintf(line, sizeof(line), "live 0x%02X len %4d ref 0x%03X %-34s invoke 0x%08X\n", r.op, r.len, ref, kind, r.invoke);
                o += line;
            }
            for (const auto& z : zt) {
                std::snprintf(line, sizeof(line), "zone %2d len %4d twin %3d invoke 0x%08X callee 0x%08X %s\n", z.sub, z.len, z.twin, z.invoke, z.callee, z.name.c_str());
                o += line;
            }
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << o; }
            return headless_exit(ok ? 0 : 1);
        }
        // --pkt-replay <out.txt> <exe> <recording.jsonl> [kind]: a recorded session's server packets through
        // the decoders of the event feed, per kind: how many decode, and the first one decoded; with a
        // kind, every packet of it.
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--pkt-replay") {
            std::string every;
            if (argc >= 6) for (const wchar_t* p = argv[5]; *p; ++p) every += (char)*p;
            const std::string t = rtx::reader::PacketReplayText(argv[3], argv[4], every);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(t.empty() ? 1 : 0);
        }
        // --pkt-shapes <out.txt> <exe>: the packets read by where their values go (PacketShapes.h), in that exe
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--pkt-shapes") {
            const std::string t = rtx::reader::PacketShapesText(argv[3]);
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << t; }
            return headless_exit(t.empty() ? 1 : 0);
        }
        // --pkt-reads <out.h> <exe>: the reference packets' read programs (companion/PacketReadsRef.h)
        // from the exe PacketRefTable.h was made from; log to pkt-reads.txt.
        // --pkt-reads-diff <out.txt> <reference exe> <live exe>: both builds' programs and the pairing.
        // --pkt-reads-trace <out.txt> <exe> <handler rva hex> <length>: one handler's run, instruction by instruction.
        if (argv && argc >= 6 && std::wstring(argv[1]) == L"--pkt-reads-trace") {
            std::ifstream in(argv[3], std::ios::binary);
            std::vector<std::uint8_t> a((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            rtx::pktid::detail::Pe pe; std::string tr;
            if (rtx::pktid::detail::Open(a.data(), a.size(), pe)) {
                rtx::preads::Program p;
                const bool ok = rtx::preads::Extract(pe, (std::uint32_t)std::wcstoul(argv[4], nullptr, 16), _wtoi(argv[5]), p, &tr);
                tr += std::string(ok ? "ok" : "not read: " + p.why) + "\n" + rtx::preads::ProgramText(p) + "\n";
                for (const auto& f : p.forms) tr += "form [" + rtx::preads::KeyText(f.key) + "] " + (f.ok ? std::string("ok") : f.why) + ": " + rtx::preads::ProgramText(f) + "\n";
            }
            { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << tr; }
            return headless_exit(0);
        }
        if (argv && argc >= 4 && (std::wstring(argv[1]) == L"--pkt-reads" || (argc >= 5 && std::wstring(argv[1]) == L"--pkt-reads-diff"))) {
            auto slurp = [](const wchar_t* p) { std::ifstream in(p, std::ios::binary); return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); };
            const std::vector<std::uint8_t> a = slurp(argv[3]);
            std::string out, log;
            if (std::wstring(argv[1]) == L"--pkt-reads") {
                char stamp[16] = "?";
                if (a.size() > 0x40) { std::uint32_t lf; std::memcpy(&lf, a.data() + 0x3C, 4); if (a.size() > lf + 12ull) { std::uint32_t st; std::memcpy(&st, a.data() + lf + 8, 4); std::snprintf(stamp, sizeof(stamp), "%08x", st); } }
                out = rtx::preads::RefReadsText(a.data(), a.size(), std::string("the client exe with stamp ") + stamp, log);
            } else {
                const std::vector<std::uint8_t> b = slurp(argv[4]);
                out = rtx::preads::DiffText(a.data(), a.size(), b.data(), b.size(), rtx::pktid::kRef, rtx::pktid::kRefCount, rtx::pktid::kZoneRef, rtx::pktid::kZoneRefCount);
                log = "written\n";
            }
            if (!out.empty()) { std::ofstream f(argv[2], std::ios::binary | std::ios::trunc); f << out; }
            { std::ofstream f("pkt-reads.txt", std::ios::binary | std::ios::trunc); f << (out.empty() ? "nothing written\n" : "") << log; }
            return headless_exit(out.empty() ? 1 : 0);
        }
        // script pins: the operand widths of the client exe the launcher starts
        auto script_operands = []() {
            std::vector<std::uint8_t> f, widths;
            rtx::calib::Pe pe;
            if (rtx::calib::ReadFile(L"C:\\ProgramData\\Jagex\\launcher\\rs2client.exe", f) && rtx::calib::ParsePe(f, pe)) widths = rtx::calib::ScriptOperandWidths(pe);
            rtx::cache::UseScriptOperands(std::move(widths));
        };
        if (argv && argc >= 2 && (std::wstring(argv[1]) == L"--pins-check" || std::wstring(argv[1]) == L"--pins-record")) script_operands();
        if (argv && argc >= 2 && std::wstring(argv[1]) == L"--pins-check") {
            const std::string out = rtx::pins::CheckText(argc >= 3 ? std::wstring(argv[2]) : std::wstring());
            { std::ofstream f("pins-check.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--pins-record") {
            std::string log;
            const int n = rtx::pins::Record(argv[2], argv[3], log);
            { std::ofstream f("pins-record.txt", std::ios::binary | std::ios::trunc); f << log; }
            return headless_exit(n >= 0 ? 0 : 1);
        }
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--iface-dump") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            auto snaps = rtx::reader::SampleAll();   // attach + resolve MainData for the live client(s)
            std::string diag = "{\"clients\":[";
            for (size_t i = 0; i < snaps.size(); ++i) diag += (i ? "," : "") + std::to_string(snaps[i].pid) + ":" + (snaps[i].in_world ? "1" : "0");
            diag += "]}\n";
            std::string out;
            if (argc >= 4) {
                std::wstring spec = argv[3];
                size_t colon = spec.find(L':');
                int gid = _wtoi(spec.substr(0, colon).c_str());
                if (spec.rfind(L"cache:", 0) == 0) out = rtx::cache::IfaceGroupDefsJson(_wtoi(spec.c_str() + 6));   // js5 definitions
                else if (colon == std::wstring::npos) out = rtx::reader::InterfaceGroupJson(pid, gid);
                else {
                    std::wstring wc = spec.substr(colon + 1);
                    out = rtx::reader::InterfaceCompsJson(pid, gid, std::string(wc.begin(), wc.end()));
                }
            } else {
                out = rtx::reader::InterfaceGroupsJson(pid);
            }
            { std::ofstream f("iface-dump.txt", std::ios::binary | std::ios::trunc); f << diag << out; }
            return headless_exit(0);
        }
        // --combat-record <pid> <seconds> <outdir>: the combat recorder against a running client for that
        // long, read only, its logs under <outdir> (the same files the launcher keeps under
        // RuneToolsX\combat), a summary to combat-record.txt. Runs beside a launcher that owns the client.
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--combat-record") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            int seconds = _wtoi(argv[3]);
            if (seconds < 1) seconds = 1;
            if (seconds > 3600) seconds = 3600;
            rtx::reader::SampleAll();
            const std::string out = rtx::launcher::CombatRecordRun(pid, seconds, argv[4]);
            { std::ofstream f("combat-record.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // Combat log uploads against a local test server, never the live site, the account link, the combat
        // folder or its settings. The device token comes from RTX_DEV_TOKEN and is never written anywhere.
        // --combat-upload <in.json.gz> <base-url> [keep]: the upload body of a saved log, posted to
        //   <base-url>/api/client/combat/logs; counts and the answer to combat-upload.txt.
        // --combat-upload-prep <in.json.gz> <out.json.gz> [keep]: the upload body only, counts to combat-upload.txt.
        // --combat-live-replay <in.json.gz> <base-url> [chunkEvents] [final]: a saved log sent as live chunks
        //   11 s apart, then its final upload when `final` is given; report to combat-live.txt.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--combat-upload") {
            std::string report;
            const int code = rtx::launcher::fights::CliUpload(argv[2], argv[3], argc >= 5 && std::wstring(argv[4]) == L"keep", report);
            { std::ofstream f("combat-upload.txt", std::ios::binary | std::ios::trunc); f << report; }
            return headless_exit(code);
        }
        // --npcmap-test <base-url> <script.json>: the NPC map's sampling, batches and calls against a stand-in
        // server on this PC (tools/npcmap/run_test.js), never the live site or the account link; the token comes
        // from RTX_DEV_TOKEN. The report goes to npcmap-test.txt.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--npcmap-test") {
            std::string report;
            const int code = rtx::launcher::npcmap::CliTest(argv[2], argv[3], report);
            { std::ofstream f("npcmap-test.txt", std::ios::binary | std::ios::trunc); f << report; }
            return headless_exit(code);
        }
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--combat-upload-prep") {
            std::string report;
            const int code = rtx::launcher::fights::CliPrep(argv[2], argv[3], argc >= 5 && std::wstring(argv[4]) == L"keep", report);
            { std::ofstream f("combat-upload.txt", std::ios::binary | std::ios::trunc); f << report; }
            return headless_exit(code);
        }
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--combat-live-replay") {
            int chunk = 500; bool final = false;
            for (int i = 4; i < argc; ++i) {
                if (std::wstring(argv[i]) == L"final") final = true;
                else if (_wtoi(argv[i]) > 0) chunk = _wtoi(argv[i]);
            }
            std::string report;
            const int code = rtx::launcher::fights::CliLiveReplay(argv[2], argv[3], chunk, final, report);
            { std::ofstream f("combat-live.txt", std::ios::binary | std::ios::trunc); f << report; }
            return headless_exit(code);
        }
        // --scene-dump <pid> [range]: the scene as plugins receive it, to scene-dump.txt. For
        // checking what the objects around the player actually report before trusting a plugin rule.
        // The channels the companion writes (live objects, ground items, specials) are named per
        // session, so they only resolve for the launcher that owns the client: run from a second
        // process those lists come back empty and the cache-backed half is what this shows.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--scene-dump") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            int range = argc >= 4 ? _wtoi(argv[3]) : 20;
            if (range < 1) range = 1;
            if (range > 64) range = 64;
            rtx::reader::SampleAll();
            std::string out = rtx::reader::SceneJson(pid, range);
            { std::ofstream f("scene-dump.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // --overhead <pid>: every scene entity with its class pointer and the class entries the
        // game's overhead drawing uses, to overhead.txt. For reading those back in the binary.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--overhead") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            std::string out = rtx::reader::OverheadClassJson(pid) + "\n" + rtx::reader::LiveLocsJson(pid) + "\n" + rtx::reader::OverheadBarsJson(pid);
            { std::ofstream f("overhead.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // --names-dump <outdir> [rebuild]: Jagex's names for the game's ids, one JSON per kind plus stats.json,
        // log to names-dump.txt. `rebuild` ignores the kept file.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--names-dump") {
            std::string log;
            const int n = rtx::names::Dump(argv[2], log, argc >= 4 && std::wstring(argv[3]) == L"rebuild");
            { std::ofstream f("names-dump.txt", std::ios::binary | std::ios::trunc); f << log; }
            return headless_exit(n >= 0 ? 0 : 1);
        }
        // --cs2-extract: one script extraction as the CS2 panel starts it, official names included, into
        // %USERPROFILE%\RuneToolsX\cs2; waits for it, then the start reply and final status to cs2-extract.txt.
        if (argv && argc >= 2 && std::wstring(argv[1]) == L"--cs2-extract") {
            std::string out = cs2browser::StartExtract() + "\n";
            if (out.find("\"ok\":true") != std::string::npos)
                while (cs2browser::StatusJson().find("\"running\":true") != std::string::npos) Sleep(1000);
            out += cs2browser::StatusJson() + "\n";
            { std::ofstream f("cs2-extract.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // --walk-export <out.bin>: the blocked grid of every mapsquare (the tile grid's flags), for
        // packing into plugin data with tools/walkgrid_pack.py; the record count goes to walk-export.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--walk-export") {
            std::wstring wp = argv[2];
            const int rows = rtx::cache::WalkGridExport(std::string(wp.begin(), wp.end()));
            { std::ofstream f("walk-export.txt", std::ios::binary | std::ios::trunc); f << rows; }
            LocalFree(argv);
            return rows >= 0 ? 0 : 1;
        }
        // --loc-dump <out.tsv>: every loc definition (name, footprint, actions, models, morphs) for offline tooling.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--loc-dump") {
            std::wstring wp = argv[2];
            int rows = rtx::cache::LocDumpTsv(std::string(wp.begin(), wp.end()));
            { std::ofstream f("loc-dump.txt", std::ios::binary | std::ios::trunc); f << rows; }
            LocalFree(argv);
            return rows >= 0 ? 0 : 1;
        }
        // --item-links <name substring>: every item whose name contains it, with the items its
        // definition links to and their names, to item-links.txt. For tracing a variant the market
        // does not list back to the form it does.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--item-links") {
            std::wstring wp = argv[2];
            const std::string needle(wp.begin(), wp.end());
            std::vector<int> ids(400);
            const int n = rtx::cache::ItemsByName(needle.c_str(), ids.data(), (int)ids.size());
            std::ofstream f("item-links.txt", std::ios::binary | std::ios::trunc);
            f << n << " items matching " << needle << "\n";
            for (int i = 0; i < n; ++i) {
                const int id = ids[i];
                rtx::cache::ItemInfo info = rtx::cache::GetItem(id);
                f << id << "\t" << info.name << "\tvalue=" << info.value
                  << (info.augmented ? "\taugmented" : "");
                int links[6];
                const int ln = rtx::cache::ItemLinkedForms(id, links);
                for (int k = 0; k < ln; ++k)
                    f << "\t-> " << links[k] << " " << rtx::cache::ItemName(links[k]);
                const int traded = rtx::cache::ItemTradeableForm(id);
                if (traded != id) f << "\tTRADED=" << traded << " " << rtx::cache::ItemName(traded);
                f << "\t|" << rtx::cache::ItemRelationsText(id) << "\n";
            }
            LocalFree(argv);
            return 0;
        }
        // --item-extra <pid> <container> <slot>: the per-instance ints of one container slot (varobj keys) to item-extra.txt.
        // --container <pid> <id>: one container's items as the plugin API gives them, to container.txt.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--container") {
            rtx::reader::SampleAll();
            { std::ofstream f("container.txt", std::ios::binary | std::ios::trunc); f << rtx::reader::ContainerItemsJson((std::uint32_t)_wtoi(argv[2]), _wtoi(argv[3])); }
            return headless_exit(0);
        }
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--item-extra") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            int cont = _wtoi(argv[3]), slot = _wtoi(argv[4]);
            rtx::reader::SampleAll();
            std::string items = rtx::reader::ContainerItemsJson(pid, cont);
            int itemId = -1;
            std::string key = "[" + std::to_string(slot) + ",";
            std::size_t at = items.find(key);
            if (at != std::string::npos) itemId = std::atoi(items.c_str() + at + key.size());
            std::string out = "{\"itemId\":" + std::to_string(itemId) + ",\"extra\":" + rtx::reader::ItemExtraIntsJson(pid, cont, itemId, slot) + "}";
            { std::ofstream f("item-extra.txt", std::ios::binary | std::ios::trunc); f << out; }
            return headless_exit(0);
        }
        // --actor-targets <pid>: every actor the fight recorder reads, with both target fields (the interacting
        // target +0x1B4 with its kind, and the NPC target), to actor-targets.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--actor-targets") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            rtx::reader::CombatSample s;
            const bool ok = rtx::reader::CombatRead(pid, false, s);
            std::ofstream f("actor-targets.txt", std::ios::binary | std::ios::trunc);
            f << "read " << (ok ? "ok" : "failed") << " local uid " << s.localUid << " actors " << s.actors.size() << "\n";
            for (const auto& a : s.actors)
                f << (a.type == 1 ? "npc " : "player ") << "uid " << a.uid << " id " << a.id << " " << a.name << (a.self ? " (self)" : "")
                  << " tile " << a.tx << "," << a.ty << " anim " << a.anim << " target " << a.targetUid << " kind " << a.targetKind
                  << " npcTarget " << a.npcTarget << "\n";
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --entity-vars <pid>: every actor's entity vars (the per-entity var map the sync packets fill), to entity-vars.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--entity-vars") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            std::ofstream f("entity-vars.txt", std::ios::binary | std::ios::trunc);
            f << rtx::reader::EntityVarsJson(pid);
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --client-state <pid>: the client options and state the settings panel shows, to client-state.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--client-state") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            std::ofstream f("client-state.txt", std::ios::binary | std::ios::trunc);
            f << rtx::reader::ClientStateJson(pid);
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --path-peek <pid> <out.txt> <path> [path...]: the live bytes at the end of paths from the client root.
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--path-peek") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            std::vector<std::string> specs;
            for (int k = 4; k < argc; ++k) { std::string a; for (const wchar_t* c = argv[k]; *c; ++c) a += (char)*c; specs.push_back(a); }
            std::ofstream f(argv[3], std::ios::binary | std::ios::trunc);
            f << rtx::reader::PathPeekText(pid, specs);
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --npc-dump <id> [id...]: the cache definition of each NPC, one line each, to npc-dump.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--npc-dump") {
            std::ofstream f("npc-dump.txt", std::ios::binary | std::ios::trunc);
            for (int k = 2; k < argc; ++k) { const int id = _wtoi(argv[k]); f << id << " " << rtx::cache::NpcJson(id) << "\n"; }
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --struct-dump <id> [id...]: every param of the given cache structs, one line each, to struct-dump.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--struct-dump") {
            std::ofstream f("struct-dump.txt", std::ios::binary | std::ios::trunc);
            for (int k = 2; k < argc; ++k) { const int id = _wtoi(argv[k]); f << id << " " << rtx::cache::StructParamsJson(id) << "\n"; }
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --eof-dump <pid>: every Essence of Finality in the inventory and equipment as the fight recorder reads it,
        // with the weapon its stored special comes from, to eof-dump.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--eof-dump") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            rtx::reader::CombatSample s;
            const bool ok = rtx::reader::CombatRead(pid, false, s);
            std::ofstream f("eof-dump.txt", std::ios::binary | std::ios::trunc);
            f << "read " << (ok ? "ok" : "failed") << " items " << (s.haveItems ? "yes" : "no") << " inv " << s.inv.size() << " equip " << s.equip.size() << "\n";
            auto dump = [&](const char* what, const std::vector<std::pair<int, int>>& slots, const std::vector<int>& eof) {
                for (std::size_t k = 0; k < eof.size() && k < slots.size(); ++k) {
                    if (eof[k] == -2) continue;
                    const int w = eof[k] > 0 ? rtx::cache::EnumIntValue(15970, eof[k], -1) : -1;
                    f << what << " slot " << k << " item " << slots[k].first << " " << rtx::cache::ItemName(slots[k].first) << " index " << eof[k]
                      << " weapon " << w << " " << (w >= 0 ? rtx::cache::ItemName(w) : std::string("none")) << "\n";
                }
            };
            dump("equip", s.equip, s.equipEof);
            dump("inv", s.inv, s.invEof);
            f.close();   // headless_exit ends the process without running destructors
            return headless_exit(0);
        }
        // --enum-scan <keyA> <keyB>: every cache enum holding int values at both keys, with the item names those
        // values would be, to enum-scan.txt. Finds the table behind a per-item index (e.g. a stored special attack).
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--enum-scan") {
            const int ka = _wtoi(argv[2]), kb = _wtoi(argv[3]);
            std::ofstream f("enum-scan.txt", std::ios::binary | std::ios::trunc);
            std::string strA, strB;   // string-valued enums report the text instead of an item
            auto valueAt = [&](const std::string& j, int k, long long& out, std::string& str) {
                std::string key = "\"" + std::to_string(k) + "\":";
                std::size_t at = j.find(key); if (at == std::string::npos) return false;
                const char* p = j.c_str() + at + key.size();
                if (*p == '"') { std::size_t e = j.find('"', at + key.size() + 1); str = j.substr(at + key.size() + 1, e == std::string::npos ? 0 : e - (at + key.size() + 1)); out = -1; return true; }
                out = std::atoll(p); return true;
            };
            for (int id = 0; id < 40000; ++id) {
                std::string j = rtx::cache::EnumJson(id);
                if (j.size() < 8) continue;
                long long va = 0, vb = 0; strA.clear(); strB.clear();
                if (!valueAt(j, ka, va, strA) || !valueAt(j, kb, vb, strB)) continue;
                int n = 0; for (char c : j) if (c == ':') ++n;
                if (n < 8 || n > 400) continue;
                std::string na = !strA.empty() ? ("\"" + strA + "\"") : (va > 0 && va < 100000 ? rtx::cache::ItemInfoJson((int)va) : "");
                std::string nb = !strB.empty() ? ("\"" + strB + "\"") : (vb > 0 && vb < 100000 ? rtx::cache::ItemInfoJson((int)vb) : "");
                f << id << "\tentries=" << n << "\t" << ka << "=" << va << " " << na << "\t" << kb << "=" << vb << " " << nb << "\n";
            }
            LocalFree(argv);
            return 0;
        }
        // --bank-dump <pid>: the bank rows as the Bank tab sees them (live or from the cache, with per-item vars)
        // to bank-dump.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--bank-dump") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            rtx::reader::SampleAll();
            std::ofstream f("bank-dump.txt", std::ios::binary | std::ios::trunc);
            f << rtx::reader::BankJson(pid);
            f.close();
            return headless_exit(0);
        }
        // --var-scan <pid> <lo> <hi>: every varp and varbit whose live value lies in [lo, hi], to var-scan.txt.
        // Finds the vars behind a number the game shows (rune counts in a nexus, charges, ...).
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--var-scan") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            const long long lo = _wtoi64(argv[3]), hi = _wtoi64(argv[4]);
            rtx::reader::SampleAll();
            std::ofstream f("var-scan.txt", std::ios::binary | std::ios::trunc);
            auto scan = [&](const char* kind, int maxId, auto&& reader) {
                for (int base = 0; base < maxId; base += 400) {
                    std::string csv;
                    for (int id = base; id < base + 400 && id < maxId; ++id) { if (!csv.empty()) csv += ","; csv += std::to_string(id); }
                    std::string j = reader(csv);
                    std::size_t pos = 1;
                    while (pos < j.size()) {
                        if (j[pos] != '"') { ++pos; continue; }
                        std::size_t e = j.find('"', pos + 1); if (e == std::string::npos) break;
                        int id = std::atoi(j.c_str() + pos + 1);
                        if (e + 1 >= j.size() || j[e + 1] != ':') break;
                        long long v = std::atoll(j.c_str() + e + 2);
                        if (v >= lo && v <= hi) f << kind << "\t" << id << "\t" << v << "\n";
                        pos = j.find_first_of(",}", e + 2); if (pos == std::string::npos) break; ++pos;
                    }
                }
            };
            scan("varp",   20000, [&](const std::string& csv) { return rtx::reader::VarpsJson(pid, csv); });
            scan("varbit", 70000, [&](const std::string& csv) { return rtx::reader::VarbitsJson(pid, csv); });
            f.close();
            return headless_exit(0);
        }
        // --var-block <pid> <lo> <hi>: player varps lo..hi with their cache type code, live int value and live long
        // value (long-typed varps keep a full i64), to var-block.txt. For mapping a family of related vars.
        if (argv && argc >= 5 && std::wstring(argv[1]) == L"--var-block") {
            std::uint32_t pid = (std::uint32_t)_wtoi(argv[2]);
            const int lo = _wtoi(argv[3]), hi = _wtoi(argv[4]);
            rtx::reader::SampleAll();
            std::string csv;
            for (int id = lo; id <= hi; ++id) { if (!csv.empty()) csv += ","; csv += std::to_string(id); }
            std::string defs = rtx::cache::VarDefsJson(60);
            std::string ints = rtx::reader::VarpsJson(pid, csv), longs = rtx::reader::VarpsLongJson(pid, csv);
            auto field = [](const std::string& j, int id) -> std::string {
                std::string key = "\"" + std::to_string(id) + "\":";
                std::size_t at = j.find(key); if (at == std::string::npos) return "";
                std::size_t e = j.find_first_of(",}", at + key.size()); return j.substr(at + key.size(), e == std::string::npos ? std::string::npos : e - at - key.size());
            };
            std::size_t tpos = defs.find("\"types\":{");
            std::string types = tpos == std::string::npos ? "" : defs.substr(tpos + 8);
            std::ofstream f("var-block.txt", std::ios::binary | std::ios::trunc);
            f << "id\ttype\tint\tlong\n";
            for (int id = lo; id <= hi; ++id)
                f << id << "\t" << field(types, id) << "\t" << field(ints, id) << "\t" << field(longs, id) << "\n";
            f.close();
            return headless_exit(0);
        }
        // --enum-dump <id>: one cache enum as JSON to enum-<id>.txt.
        if (argv && argc >= 3 && std::wstring(argv[1]) == L"--enum-dump") {
            const int id = _wtoi(argv[2]);
            std::ofstream f("enum-" + std::to_string(id) + ".txt", std::ios::binary | std::ios::trunc);
            f << rtx::cache::EnumJson(id);
            LocalFree(argv);
            return 0;
        }
        // --enum-rscan <valA> <valB>: enums that map some key to valA and another key to valB (reverse lookup, e.g.
        // weapon item id -> special attack index), with the item names of those keys, to enum-rscan.txt.
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--enum-rscan") {
            const long long va = _wtoi(argv[2]), vb = _wtoi(argv[3]);
            std::ofstream f("enum-rscan.txt", std::ios::binary | std::ios::trunc);
            for (int id = 0; id < 40000; ++id) {
                std::string j = rtx::cache::EnumJson(id);
                if (j.size() < 8) continue;
                long long ka = -1, kb = -1; int n = 0;
                std::size_t pos = 1;
                while (pos < j.size()) {
                    if (j[pos] != '"') { ++pos; continue; }
                    std::size_t e = j.find('"', pos + 1); if (e == std::string::npos) break;
                    long long key = std::atoll(j.c_str() + pos + 1);
                    std::size_t colon = e + 1; if (colon >= j.size() || j[colon] != ':') break;
                    if (j[colon + 1] == '"') { std::size_t e2 = j.find('"', colon + 2); pos = e2 == std::string::npos ? j.size() : e2 + 1; ++n; continue; }
                    long long val = std::atoll(j.c_str() + colon + 1); ++n;
                    if (val == va) ka = key; if (val == vb) kb = key;
                    pos = j.find_first_of(",}", colon + 1); if (pos == std::string::npos) break; ++pos;
                }
                if (ka < 0 || kb < 0) continue;
                std::string na = ka > 0 && ka < 100000 ? rtx::cache::ItemName((int)ka) : "", nb = kb > 0 && kb < 100000 ? rtx::cache::ItemName((int)kb) : "";
                f << id << "\tentries=" << n << "\tkey(" << va << ")=" << ka << " " << na << "\tkey(" << vb << ")=" << kb << " " << nb << "\n";
            }
            LocalFree(argv);
            return 0;
        }
        // --model-icons <ids.txt> <outdir>: write modelicons.pack entries as <outdir>/<modelId>.png (one id per line).
        if (argv && argc >= 4 && std::wstring(argv[1]) == L"--model-icons") {
            std::wstring wi = argv[2], wo = argv[3];
            std::ifstream in{ std::filesystem::path(wi) };
            std::filesystem::create_directories(std::filesystem::path(wo));
            auto b64val = [](char c) -> int {
                if (c >= 'A' && c <= 'Z') return c - 'A'; if (c >= 'a' && c <= 'z') return c - 'a' + 26;
                if (c >= '0' && c <= '9') return c - '0' + 52; if (c == '+') return 62; if (c == '/') return 63; return -1; };
            int written = 0, missing = 0; std::string line;
            while (std::getline(in, line)) {
                int id = std::atoi(line.c_str()); if (id <= 0) continue;
                std::string url = rtx::launcher::icons::ModelIconDataUrl(id);
                std::size_t comma = url.find(',');
                if (url.empty() || comma == std::string::npos) { ++missing; continue; }
                std::string ext = url.rfind("data:image/gif", 0) == 0 ? ".gif" : ".png";
                std::vector<unsigned char> bytes; int acc = 0, bits = 0;
                for (std::size_t i = comma + 1; i < url.size(); ++i) {
                    int v = b64val(url[i]); if (v < 0) continue;
                    acc = (acc << 6) | v; bits += 6;
                    if (bits >= 8) { bits -= 8; bytes.push_back((unsigned char)((acc >> bits) & 0xFF)); }
                }
                std::ofstream o(std::filesystem::path(wo) / (std::to_wstring(id) + std::wstring(ext.begin(), ext.end())), std::ios::binary | std::ios::trunc);
                o.write((const char*)bytes.data(), (std::streamsize)bytes.size());
                ++written;
            }
            { std::ofstream f("model-icons.txt", std::ios::binary | std::ios::trunc); f << written << " written, " << missing << " missing"; }
            LocalFree(argv);
            return 0;
        }
        if (argv) LocalFree(argv);
    }
    rtx::log::Init();
    {   // --lua-selftest [plugin dir]: exercise the Lua plugin host against a stub page, write
        // lua-selftest.txt next to the working directory and exit with 0 on pass. No window, no game.
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv && argc >= 2 && std::wstring(argv[1]) == L"--lua-selftest") {
            std::filesystem::path dir = (argc >= 3) ? std::filesystem::path(argv[2]) : std::filesystem::path(L"SampleLuaPluginX");
            std::string report;
            int rc = rtx::launcher::lua::SelfTest(dir, report);
            { std::ofstream f("lua-selftest.txt", std::ios::binary | std::ios::trunc); f << report; }
            boot_log("lua selftest rc=" + std::to_string(rc) + "\n" + report);
            LocalFree(argv);
            return rc;
        }
        if (argv) LocalFree(argv);
    }
    // Named mutex matching the installer's AppMutex (RuneToolsX.iss); held for the process lifetime.
    // Taken before this run lays claim to the logs: a second instance appends its two lines to the
    // running launcher's file and leaves it otherwise untouched.
    CreateMutexW(nullptr, FALSE, L"RuneToolsXLauncher");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        boot_log("another RuneToolsX launcher is already running; asking it to show itself and exiting");
        const UINT showMain = RegisterWindowMessageW(L"RuneToolsX.ShowMain");
        AllowSetForegroundWindow(ASFW_ANY);
        HWND tray = nullptr; int sent = 0;
        while ((tray = FindWindowExW(HWND_MESSAGE, tray, L"RuneToolsXNotifyWnd", nullptr)) != nullptr) {
            DWORD_PTR res = 0;
            SendMessageTimeoutW(tray, showMain, 0, 0, SMTO_ABORTIFHUNG, 2000, &res);
            ++sent;
        }
        boot_log("single-instance: notified " + std::to_string(sent) + " tray window(s)");
        return 0;
    }

    rtx::log::StartRun();
    boot_log("=== RuneToolsX starting ===");
    DeclareDpiAwareness();

    auto self = exe_dir();
    if (!preload_ultralight_dlls(self)) {
        fatal("RuneTools cannot start: some of its files are missing from the Ultralight folder next to "
              "RuneToolsXLauncher.exe.\n\nAntivirus software sometimes removes them. Add the RuneTools "
              "folder to your antivirus exclusions, then install RuneTools again to put the files back.");
        return 1;
    }

    boot_log(rtx::launcher::InstallMonitorInfoFix()
                 ? "GetMonitorInfoW fix installed in AppCore.dll"
                 : "GetMonitorInfoW fix NOT installed (import not found)");

    static std::atomic<bool> g_scan_stop{false};
    std::thread([] {
        while (!g_scan_stop.load()) {
            bool any_loaded = false;
            try {
                for (const auto& info : rtx::launcher::process::ScanRsClients()) {
                    if (_wcsicmp(info.name.c_str(), L"rs2client.exe") == 0 &&
                        rtx::launcher::companion::EnsureLoaded(info.pid))
                        any_loaded = true;
                }
            } catch (const std::exception& e) {
                boot_log(std::string("companion scan: ") + e.what());
            } catch (...) {
                boot_log("companion scan: non-std exception");
            }
            Sleep(rtx::launcher::companion::ScanDelay(any_loaded));
        }
    }).detach();

    try {
        LauncherApp app;
        app.Run();
        rtx::launcher::loot::Shutdown();
        rtx::log::BeginShutdown();
        rtx::overlay::Stop();
        rtx::launcher::dock::Shutdown();
        rtx::winnotify::Shutdown();
        g_scan_stop.store(true);
        rtx::launcher::http::Shutdown();
    } catch (const std::exception& e) {
        fatal(std::string("Unhandled exception: ") + e.what());
        return 1;
    } catch (...) {
        fatal("Unhandled non-std exception during startup");
        return 1;
    }
    boot_log("=== Clean exit ===");
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;   // unreachable
}
