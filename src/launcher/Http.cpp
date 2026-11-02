#include "Http.h"
#include "../shared/Log.h"

#include <Windows.h>
#include <winhttp.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#pragma comment(lib, "winhttp.lib")

// Not in older SDK winhttp.h; value per current SDKs.
#ifndef WINHTTP_OPTION_IPV6_FAST_FALLBACK
#define WINHTTP_OPTION_IPV6_FAST_FALLBACK 140
#endif

namespace rtx::launcher::http {

namespace {

struct SessionScope { HINTERNET h = nullptr; ~SessionScope() { if (h) WinHttpCloseHandle(h); } };

// The launcher-wide WinHTTP session (thread safe; never closed, the process exit releases it).
HINTERNET shared_session() {
    static std::mutex mu;
    static HINTERNET h = nullptr;
    std::lock_guard<std::mutex> lk(mu);
    if (h) return h;
    h = WinHttpOpen(L"RuneToolsX/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) return nullptr;
    DWORD secProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &secProtocols, sizeof(secProtocols));
    // Race IPv4 against IPv6: dead IPv6 routes otherwise burn the connect budget (12002).
    BOOL fastFallback = TRUE;
    WinHttpSetOption(h, WINHTTP_OPTION_IPV6_FAST_FALLBACK, &fastFallback, sizeof(fastFallback));
    WinHttpSetTimeouts(h, 10000, 10000, 30000, 120000);
    return h;
}
// The session for requests to this PC: no proxy, so a system proxy never sees or reroutes them.
HINTERNET loopback_session() {
    static std::mutex mu;
    static HINTERNET h = nullptr;
    std::lock_guard<std::mutex> lk(mu);
    if (h) return h;
    h = WinHttpOpen(L"RuneToolsX/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) return nullptr;
    DWORD secProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &secProtocols, sizeof(secProtocols));
    WinHttpSetTimeouts(h, 10000, 10000, 30000, 120000);
    return h;
}
bool is_loopback(const std::wstring& host) {
    return host == L"127.0.0.1" || host == L"localhost" || host == L"::1" || host == L"[::1]";
}
struct ConnectScope { HINTERNET h = nullptr; ~ConnectScope() { if (h) WinHttpCloseHandle(h); } };
struct RequestScope { HINTERNET h = nullptr; ~RequestScope() { if (h) WinHttpCloseHandle(h); } };

std::wstring wide_from_utf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                                nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                        out.data(), n);
    return out;
}

std::string utf8_from_wide(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::string format_winhttp_error(DWORD err) {
    HMODULE mod = GetModuleHandleW(L"winhttp.dll");
    char buf[256] = {};
    DWORD len = FormatMessageA(
        FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS,
        mod, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        buf, sizeof(buf), nullptr);
    std::string out = "WinHTTP error " + std::to_string(err);
    if (len > 0) {
        std::string msg(buf, len);
        while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' '))
            msg.pop_back();
        out += " (" + msg + ")";
    }
    return out;
}

// Shared request engine. `sink` returns false to abort (set out.detail first); `on_status`
// fires before the body, false aborts with .ok == false and the body undrained.
void do_request(Response& out,
                const Endpoint& ep, const std::wstring& path,
                const wchar_t* verb,
                const std::vector<Header>& headers,
                const std::string& body,
                const std::function<bool(const char*, DWORD)>& sink,
                const std::function<void(long long, long long)>& on_progress,
                const std::function<bool(int)>& on_status = nullptr,
                bool decompress = false,
                int receive_timeout_ms = 0) {
    const bool loopback = is_loopback(ep.host);
    if (!ep.secure && !loopback) { out.detail = "insecure endpoint refused"; return; }
    // One session for the whole launcher: WinHTTP keeps finished connections alive inside a session, so the
    // minute heartbeat, kill events and panel requests reuse an open TLS connection instead of a new handshake.
    HINTERNET session = loopback ? loopback_session() : shared_session();
    if (!session) { out.detail = format_winhttp_error(GetLastError()); return; }

    ConnectScope conn;
    const std::wstring host = ep.host == L"[::1]" ? std::wstring(L"::1") : ep.host;
    conn.h = WinHttpConnect(session, host.c_str(), (INTERNET_PORT)ep.port, 0);
    if (!conn.h) { out.detail = format_winhttp_error(GetLastError()); return; }

    RequestScope req;
    req.h = WinHttpOpenRequest(conn.h, verb, path.c_str(), nullptr,
                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               ep.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req.h) { out.detail = format_winhttp_error(GetLastError()); return; }
    // A request that carries credentials never follows a redirect: the header would go to whatever host the
    // redirect names. A 3xx then simply comes back as the answer.
    for (const auto& h : headers) {
        if (_stricmp(h.name.c_str(), "Authorization") != 0) continue;
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never));
        break;
    }
    if (receive_timeout_ms > 0) WinHttpSetTimeouts(req.h, 10000, 10000, 30000, receive_timeout_ms);
    if (decompress) {
        // WinHTTP adds Accept-Encoding: gzip, deflate and inflates the body itself (Windows 8.1+; a no-op
        // where unsupported). The price relay's 536 KB latest becomes 121 KB on the wire.
        DWORD dec = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(req.h, WINHTTP_OPTION_DECOMPRESSION, &dec, sizeof(dec));
    }

    // Per-row AddRequestHeaders: packing into pwszHeaders intermittently drops headers.
    bool saw_content_type = false;
    for (const auto& h : headers) {
        if (h.name.empty()) continue;
        if (_stricmp(h.name.c_str(), "Content-Type") == 0) saw_content_type = true;
        std::wstring line = wide_from_utf8(h.name);
        line.append(L": ");
        line.append(wide_from_utf8(h.value));
        WinHttpAddRequestHeaders(req.h, line.c_str(), (DWORD)-1L,
            WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
    if (!saw_content_type && !body.empty()) {
        const wchar_t* ct = L"Content-Type: application/json";
        WinHttpAddRequestHeaders(req.h, ct, (DWORD)-1L,
            WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(),
                            (DWORD)body.size(), (DWORD)body.size(), 0)) {
        out.detail = format_winhttp_error(GetLastError()); return;
    }
    if (!WinHttpReceiveResponse(req.h, nullptr)) {
        out.detail = format_winhttp_error(GetLastError()); return;
    }

    DWORD status = 0, status_size = sizeof(status);
    if (!WinHttpQueryHeaders(req.h,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             &status, &status_size, WINHTTP_NO_HEADER_INDEX)) {
        out.detail = format_winhttp_error(GetLastError()); return;
    }
    out.status = (int)status;
    if (on_status && !on_status(out.status)) {
        if (out.detail.empty()) out.detail = "rejected by status " + std::to_string(out.status);
        return;                                      // .ok stays false; body never drained
    }

    {
        DWORD hsz = 0;
        WinHttpQueryHeaders(req.h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                            WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &hsz, WINHTTP_NO_HEADER_INDEX);
        if (hsz > 0) {
            std::wstring raw(hsz / sizeof(wchar_t), L'\0');
            if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                    WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &hsz,
                                    WINHTTP_NO_HEADER_INDEX)) {
                std::string all = utf8_from_wide(raw.c_str());
                size_t p = 0;
                while (p < all.size()) {
                    size_t e = all.find("\r\n", p);
                    if (e == std::string::npos) e = all.size();
                    std::string line = all.substr(p, e - p);
                    p = e + 2;
                    size_t c = line.find(':');
                    if (c != std::string::npos) {
                        std::string nm = line.substr(0, c);
                        std::string vl = line.substr(c + 1);
                        while (!vl.empty() && (vl.front() == ' ' || vl.front() == '\t')) vl.erase(vl.begin());
                        out.headers.push_back({ nm, vl });
                    }
                }
            }
        }
    }

    long long total = 0;
    {
        DWORD len = 0, sz = sizeof(len);
        if (WinHttpQueryHeaders(req.h,
                                WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &len, &sz,
                                WINHTTP_NO_HEADER_INDEX))
            total = (long long)len;
    }

    long long got = 0;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail)) {
            out.detail = format_winhttp_error(GetLastError()); return;
        }
        if (avail == 0) break;
        std::string chunk(avail, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(req.h, chunk.data(), avail, &read)) {
            out.detail = format_winhttp_error(GetLastError()); return;
        }
        if (read == 0) break;
        if (sink && !sink(chunk.data(), read)) return;   // sink set out.detail
        got += read;
        if (on_progress) on_progress(got, total);
    }
    out.ok = true;
    if (out.detail.empty()) out.detail = "OK";
}

bool append_capped(Response& out, const char* d, DWORD n) {
    if (out.body.size() + n > 1u * 1024 * 1024) { out.detail = "response too large"; return false; }
    out.body.append(d, n);
    return true;
}

}  // namespace

Response PostJson(const std::wstring& host, const std::wstring& path,
                  const std::vector<Header>& headers, const std::string& body) {
    Response out;
    do_request(out, Endpoint{ host }, path, L"POST", headers, body,
        [&out](const char* d, DWORD n) { return append_capped(out, d, n); }, nullptr, nullptr, true);
    return out;
}

Response Post(const Endpoint& ep, const std::wstring& path,
              const std::vector<Header>& headers, const std::string& body) {
    Response out;
    do_request(out, ep, path, L"POST", headers, body,
        [&out](const char* d, DWORD n) { return append_capped(out, d, n); }, nullptr);
    return out;
}

Response Get(const std::wstring& host, const std::wstring& path,
             const std::vector<Header>& headers) {
    Response out;
    do_request(out, Endpoint{ host }, path, L"GET", headers, std::string(),
        [&out](const char* d, DWORD n) { return append_capped(out, d, n); }, nullptr, nullptr, true);
    return out;
}

Response Get(const Endpoint& ep, const std::wstring& path,
             const std::vector<Header>& headers, std::size_t max_bytes) {
    Response out;
    do_request(out, ep, path, L"GET", headers, std::string(),
        [&out, max_bytes](const char* d, DWORD n) {
            if (out.body.size() + (size_t)n > max_bytes) { out.detail = "response too large"; return false; }
            out.body.append(d, n);
            return true;
        }, nullptr, nullptr, true);
    return out;
}

std::string Response::header(const std::string& name) const {
    for (const auto& h : headers)
        if (_stricmp(h.name.c_str(), name.c_str()) == 0) return h.value;
    return {};
}

Response Fetch(const std::wstring& host, const std::wstring& path,
               const std::vector<Header>& headers, std::size_t max_bytes) {
    Response out;
    do_request(out, Endpoint{ host }, path, L"GET", headers, std::string(),
        [&out, max_bytes](const char* d, DWORD n) {
            if (out.body.size() + (size_t)n > max_bytes) { out.detail = "response too large"; return false; }
            out.body.append(d, n);
            return true;
        }, nullptr, nullptr, true);
    return out;
}

Response Download(const std::wstring& host, const std::wstring& path,
                  const std::vector<Header>& headers, const std::wstring& dest_path,
                  const std::function<void(long long, long long)>& on_progress, long long max_bytes) {
    Response out;
    HANDLE f = CreateFileW(dest_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { out.detail = "cannot open destination file"; return out; }
    do_request(out, Endpoint{ host }, path, L"GET", headers, std::string(),
        [f, max_bytes, &out, written = 0ll](const char* d, DWORD n) mutable {
            if (max_bytes > 0 && written + (long long)n > max_bytes) { out.detail = "download larger than expected"; return false; }
            DWORD w = 0;
            if (!WriteFile(f, d, n, &w, nullptr) || w != n) return false;
            written += n;
            return true;
        },
        on_progress);
    CloseHandle(f);
    if (!out.ok || out.status != 200) DeleteFileW(dest_path.c_str());   // no partial files
    return out;
}

Response Stream(const std::wstring& host, const std::wstring& path,
                const std::vector<Header>& headers,
                const std::function<bool(const char*, std::size_t)>& on_data,
                const std::function<bool(int)>& on_status) {
    Response out;
    do_request(out, Endpoint{ host }, path, L"GET", headers, std::string(),
        [&on_data](const char* d, DWORD n) { return on_data ? on_data(d, (std::size_t)n) : true; }, nullptr,
        on_status, false, 180000);   // the server writes a comment every 25 s; a quiet stream is not a dead one
    return out;
}

namespace {

constexpr std::size_t kPoolWorkers  = 2;
constexpr std::size_t kPoolQueueCap = 64;

std::mutex                        g_pool_mu;
std::condition_variable           g_pool_cv;
std::deque<std::function<void()>> g_pool_q;
std::vector<std::thread>          g_pool_threads;
bool                              g_pool_started = false;
bool                              g_pool_stop    = false;
bool                              g_pool_logged_full = false;

void pool_worker() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lk(g_pool_mu);
            g_pool_cv.wait(lk, [] { return g_pool_stop || !g_pool_q.empty(); });
            if (g_pool_stop) return;
            job = std::move(g_pool_q.front());
            g_pool_q.pop_front();
        }
        try { job(); }
        catch (const std::exception& e) { rtx::log::Launcher(std::string("http worker: job threw: ") + e.what()); }
        catch (...) { rtx::log::Launcher("http worker: job threw (non-std)"); }
    }
}

}  // namespace

void Enqueue(std::function<void()> job) {
    if (!job) return;
    std::lock_guard<std::mutex> lk(g_pool_mu);
    if (g_pool_stop) return;                     // shutting down: drop silently
    if (!g_pool_started) {
        g_pool_started = true;
        for (std::size_t i = 0; i < kPoolWorkers; ++i) g_pool_threads.emplace_back(pool_worker);
    }
    if (g_pool_q.size() >= kPoolQueueCap) {
        g_pool_q.pop_front();                    // oldest is the least useful (stale refresh)
        if (!g_pool_logged_full) {
            g_pool_logged_full = true;
            rtx::log::Launcher("http worker: queue full (" + std::to_string(kPoolQueueCap) + "), dropping oldest job");
        }
    }
    g_pool_q.push_back(std::move(job));
    g_pool_cv.notify_one();
}

void Shutdown() {
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lk(g_pool_mu);
        if (g_pool_stop) return;
        g_pool_stop = true;
        g_pool_q.clear();
        threads.swap(g_pool_threads);
    }
    g_pool_cv.notify_all();
    // detach: a worker stuck in a slow request must not block exit
    for (auto& t : threads) t.detach();
}

}  // namespace rtx::launcher::http
