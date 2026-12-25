#pragma once

#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <string>
#include <new>
#include <algorithm>
#include <vector>

// MacDock 主进程 <-> MacDockIsland 独立灵动岛进程 双向命名管道 IPC（单真源 + FIFO 无丢事件队列）：
// 1. 主进程 -> 灵动岛：推送 FIFO 实时提醒事件（微信/邮件/IM）、清除红点指令、媒体快照与游戏模式状态；
// 2. 灵动岛 -> 主进程：透传灵动岛内用户修改的配置项（islandStyle / islandAutoCollapse / islandAutoLineMode /
//    dynamicIslandEnabled / islandWeChatAlert），由主进程单点串行落盘 config.json，彻底消灭双写 Lost Update；
// 3. 支持 MACDOCK_INSTANCE_TAG 多实例完全隔离；若灵动岛独立启动无主进程连接，两端均平滑降级。
namespace island_ipc {
inline constexpr UINT kStartFocus = WM_APP + 116; // minutes only; no pointer payload

inline std::wstring GetInstanceTagSuffix() {
    wchar_t tag[64]{};
    const DWORD n = GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", tag, ARRAYSIZE(tag));
    if (n > 0 && n < ARRAYSIZE(tag)) {
        return std::wstring(L"_") + tag;
    }
    return {};
}

inline std::wstring ResolveMutexName() {
    return L"Local\\MacDockStandaloneIslandMutex" + GetInstanceTagSuffix();
}

inline std::wstring ResolveStopEventName() {
    return L"Local\\MacDockStandaloneIslandStopEvent" + GetInstanceTagSuffix();
}

inline std::wstring ResolvePipeName() {
    return L"\\\\.\\pipe\\MacDockIslandState" + GetInstanceTagSuffix();
}

inline std::wstring ResolveIslandWindowTitle() {
    const std::wstring suf = GetInstanceTagSuffix();
    return suf.empty() ? L"MacDockStandaloneIsland" : (L"MacDockStandaloneIsland" + suf);
}

inline HWND FindIslandWindow() {
    const std::wstring title = ResolveIslandWindowTitle();
    return FindWindowW(L"MacDockStandaloneIslandWindow", title.c_str());
}

// A manual peer is addressable only during a verified connection; its handle
// has no termination rights. Only CreateProcess gives the host ownership.
struct CloseNativeHandle {
    void operator()(HANDLE h) const noexcept {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using NativeHandle = std::unique_ptr<void, CloseNativeHandle>;

// For a manually launched companion, the named pipe and a class name alone
// do not establish identity. Require the expected installed peer, that PID's
// live query-only process handle and the matching window in this desktop.
enum class Image { Self, Host, Island };
inline NativeHandle MatchImage(DWORD pid, Image expected) {
    if (!pid) return {};
    NativeHandle peer(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
    if (!peer) return {};
    wchar_t local[MAX_PATH * 4]{}, remote[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, local, ARRAYSIZE(local));
    DWORD size = ARRAYSIZE(remote);
    if (!n || n >= ARRAYSIZE(local) || !QueryFullProcessImageNameW(peer.get(), 0, remote, &size) ||
        WaitForSingleObject(peer.get(), 0) != WAIT_TIMEOUT) return {};
    std::wstring base(local, n);
    const size_t slash = base.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    auto same = [&](const std::wstring& image) { return _wcsicmp(remote, image.c_str()) == 0; };
    if (expected == Image::Self) {
        if (!same(base)) return {};
    } else {
        base.resize(slash);
        constexpr std::wstring_view suffix = L"\\tools\\DynamicIsland";
        if (expected == Image::Host) {
            if (base.size() > suffix.size() && !_wcsicmp(base.c_str() + base.size() - suffix.size(), suffix.data())) {
                base.resize(base.size() - suffix.size());
            }
            if (!same(base + L"\\MacDock.exe")) return {};
        } else {
            if (!same(base + L"\\tools\\DynamicIsland\\MacDockIsland.exe") &&
                !same(base + L"\\MacDockIsland.exe")) return {};
        }
    }
    return peer;
}

inline DWORD WindowPid(HWND window) {
    DWORD pid = 0;
    return window && GetWindowThreadProcessId(window, &pid) ? pid : 0;
}

inline NativeHandle MatchPeerWindow(HWND window, DWORD pid, Image expected) {
    if (!pid || WindowPid(window) != pid) return {};
    auto peer = MatchImage(pid, expected);
    if (!peer || WindowPid(window) != pid) return {};
    return peer;
}

class ManagedClient {
public:
    bool Bind(HANDLE process) {
        std::lock_guard lock(m_mutex);
        if (!process || Live(m_process) || Live(m_manual)) return false;
        m_process = process;
        m_retiring = false;
        return true;
    }
    void Retire(HANDLE process) {
        std::lock_guard lock(m_mutex);
        if (process == m_process) m_retiring = true;
    }
    void Unbind(HANDLE process) {
        std::lock_guard lock(m_mutex);
        if (process == m_process) m_process = nullptr;
        if (process == m_manual) m_manual = nullptr;
    }
    bool Accept(DWORD pid, NativeHandle& borrowed) {
        {
            std::lock_guard lock(m_mutex);
            if (Live(m_process)) return !m_retiring && pid == GetProcessId(m_process);
        }
        auto peer = MatchPeerWindow(FindIslandWindow(), pid, Image::Island);
        if (!peer) return false;
        std::lock_guard lock(m_mutex);
        if (Live(m_process) || Live(m_manual)) return false;
        borrowed = std::move(peer);
        m_manual = borrowed.get();
        return true;
    }
    bool CanAddress(DWORD pid) const {
        std::lock_guard lock(m_mutex);
        return pid && ((!m_retiring && Live(m_process) && GetProcessId(m_process) == pid) ||
                       (Live(m_manual) && GetProcessId(m_manual) == pid));
    }
    bool Manual(DWORD pid = 0) const {
        std::lock_guard lock(m_mutex);
        return Live(m_manual) && (!pid || GetProcessId(m_manual) == pid);
    }
    static std::shared_ptr<ManagedClient> ForHost() {
        static const auto host = std::make_shared<ManagedClient>();
        return host;
    }
private:
    static bool Live(HANDLE h) { return h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT; }
    mutable std::mutex m_mutex;
    HANDLE m_process = nullptr;
    HANDLE m_manual = nullptr;
    bool m_retiring = false;
};

inline HWND FindManagedIslandWindow() {
    const HWND window = FindIslandWindow();
    return ManagedClient::ForHost()->CanAddress(WindowPid(window)) ? window : nullptr;
}

// Only these two inherited handles are admitted by PROC_THREAD_ATTRIBUTE_HANDLE_LIST.
// The parent handle is synchronization-only. Neither value is a globally named object.
struct ManagedLaunch {
    static constexpr std::wstring_view kPrefix = L"--macdock-managed=";
    DWORD hostPid = 0;
    HANDLE parent = nullptr;
    HANDLE stop = nullptr;

    std::wstring Argument() const {
        return std::wstring(kPrefix) + std::to_wstring(hostPid) + L"," +
               std::to_wstring(reinterpret_cast<uintptr_t>(parent)) + L"," +
               std::to_wstring(reinterpret_cast<uintptr_t>(stop));
    }
    static bool Parse(std::wstring_view text, ManagedLaunch& target) {
        if (!text.starts_with(kPrefix)) return false;
        text.remove_prefix(kPrefix.size());
        uintptr_t fields[3]{};
        for (size_t i = 0; i < 3; ++i) {
            auto& value = fields[i];
            while (!text.empty() && text.front() >= L'0' && text.front() <= L'9') {
                const auto digit = static_cast<uintptr_t>(text.front() - L'0');
                if (value > (UINTPTR_MAX - digit) / 10) return false;
                value = value * 10 + digit;
                text.remove_prefix(1);
            }
            if (!value) return false;
            if (i != 2) {
                if (text.empty() || text.front() != L',') return false;
                text.remove_prefix(1);
            }
        }
        if (!text.empty() || fields[0] > MAXDWORD || fields[1] == fields[2] ||
            fields[1] == UINTPTR_MAX || fields[2] == UINTPTR_MAX) return false;
        target = {static_cast<DWORD>(fields[0]), reinterpret_cast<HANDLE>(fields[1]),
                  reinterpret_cast<HANDLE>(fields[2])};
        return true;
    }
    bool Active() const {
        return parent && WaitForSingleObject(parent, 0) == WAIT_TIMEOUT &&
               stop && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT;
    }
};

inline std::string JsonEscapeUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8]{};
                    sprintf_s(buf, "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

inline std::string WideToUtf8Simple(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWideSimple(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// 轻量单行 NDJSON 帧（每条消息以 '\n' 结束），便于跨进程流式解析且 0 外部依赖
inline std::string BuildLiveEventFrame(uint64_t seq, const std::wstring& kind, const std::wstring& appKey,
                                       const std::wstring& appName, const std::wstring& exePath,
                                       const std::wstring& title, const std::wstring& body,
                                       uintptr_t targetHwnd, const std::wstring& ticket = {}) {
    std::string s = "{\"t\":\"evt\",\"seq\":" + std::to_string(seq) +
                    ",\"kind\":\"" + JsonEscapeUtf8(WideToUtf8Simple(kind)) +
                    "\",\"appKey\":\"" + JsonEscapeUtf8(WideToUtf8Simple(appKey)) +
                    "\",\"appName\":\"" + JsonEscapeUtf8(WideToUtf8Simple(appName)) +
                    "\",\"exePath\":\"" + JsonEscapeUtf8(WideToUtf8Simple(exePath)) +
                    "\",\"title\":\"" + JsonEscapeUtf8(WideToUtf8Simple(title)) +
                    "\",\"body\":\"" + JsonEscapeUtf8(WideToUtf8Simple(body)) +
                    "\",\"hwnd\":" + std::to_string(static_cast<uint64_t>(targetHwnd));
    if (!ticket.empty()) s += ",\"ticket\":\"" + JsonEscapeUtf8(WideToUtf8Simple(ticket)) + "\"";
    s += "}\n";
    return s;
}

inline std::string BuildClearAppFrame(const std::wstring& appKey) {
    return "{\"t\":\"clr\",\"appKey\":\"" + JsonEscapeUtf8(WideToUtf8Simple(appKey)) + "\"}\n";
}

// Pipe reader stamps its UI posts. A surviving standalone window must not
// keep a former host's fullscreen latch after the pipe disconnects; the
// existing local monitor still decides whether that window may reappear.
class HostFullscreen {
public:
    LPARAM Stamp() const { return generation_.load(std::memory_order_acquire); }
    void Disconnected() { generation_.fetch_add(1, std::memory_order_release); }

    // Apply and Active run on the UI thread only. Older direct window posts
    // use lParam 0/1, not the reader's session stamp.
    bool Apply(bool active, LPARAM stamp, bool hostPresent) {
        const auto current = Stamp();
        if (!hostPresent || (stamp != 0 && stamp != 1 && stamp != current)) return false;
        activeGeneration_ = active ? current : 0;
        return true;
    }
    bool Active() const { return activeGeneration_ == Stamp(); }
private:
    std::atomic<LPARAM> generation_{2};
    LPARAM activeGeneration_ = 0;
};

inline std::string BuildGameModeFrame(bool active) {
    return std::string("{\"t\":\"game\",\"v\":") + (active ? "true" : "false") + "}\n";
}

inline std::string BuildMediaFrame(bool hasSession, bool playing, const std::wstring& title,
                                   const std::wstring& artist, const std::wstring& sourceApp,
                                   double posSec, double durSec, const std::wstring& curLyric,
                                   const std::wstring& nextLyric, bool hasSynced, uint32_t artRev = 0) {
    char numBuf[128]{};
    sprintf_s(numBuf, "\"pos\":%.3f,\"dur\":%.3f,\"artRev\":%u", posSec, durSec, artRev);
    return std::string("{\"t\":\"media\",\"has\":") + (hasSession ? "true" : "false") +
           ",\"play\":" + (playing ? "true" : "false") +
           ",\"title\":\"" + JsonEscapeUtf8(WideToUtf8Simple(title)) +
           "\",\"artist\":\"" + JsonEscapeUtf8(WideToUtf8Simple(artist)) +
           "\",\"src\":\"" + JsonEscapeUtf8(WideToUtf8Simple(sourceApp)) + "\"," + numBuf +
           ",\"curL\":\"" + JsonEscapeUtf8(WideToUtf8Simple(curLyric)) +
           "\",\"nextL\":\"" + JsonEscapeUtf8(WideToUtf8Simple(nextLyric)) +
           "\",\"sync\":" + (hasSynced ? "true" : "false") + "}\n";
}

inline std::string BuildConfigSetBoolFrame(const std::wstring& key, bool value) {
    return "{\"t\":\"cfg_b\",\"k\":\"" + JsonEscapeUtf8(WideToUtf8Simple(key)) +
           "\",\"v\":" + (value ? "true" : "false") + "}\n";
}

inline std::string BuildConfigSetStrFrame(const std::wstring& key, const std::wstring& value) {
    return "{\"t\":\"cfg_s\",\"k\":\"" + JsonEscapeUtf8(WideToUtf8Simple(key)) +
           "\",\"v\":\"" + JsonEscapeUtf8(WideToUtf8Simple(value)) + "\"}\n";
}

// 主进程端命名管道服务端（单实例，异步读写，不阻塞 UI 主线程）
class HostPipeServer {
public:
    using ConfigBoolCallback = std::function<void(const std::wstring& key, bool val)>;
    using ConfigStrCallback = std::function<void(const std::wstring& key, const std::wstring& val)>;

    static HostPipeServer& Instance() {
        static HostPipeServer s_inst;
        return s_inst;
    }

    // A worker owns one complete generation. Stopping a generation invalidates
    // its callbacks synchronously, but pending kernel I/O drains on that worker.
    bool Start(ConfigBoolCallback onBool, ConfigStrCallback onStr) {
        auto session = std::make_shared<Session>();
        if (!session->wake || !session->stop || !session->io) return false;
        session->onBool = std::move(onBool);
        session->onStr = std::move(onStr);
        auto* retained = new (std::nothrow) std::shared_ptr<Session>(session);
        if (!retained) return false;
        if (auto previous = m_active.exchange(session)) previous->Cancel();
        if (!TrySubmitThreadpoolCallback(&Worker, retained, nullptr)) {
            delete retained;
            session->Cancel();
            m_active.compare_exchange_strong(session, nullptr);
            return false;
        }
        return true;
    }

    void Stop() {
        if (auto session = m_active.exchange(nullptr)) session->Cancel();
    }

    bool IsClientConnected() const {
        const auto session = m_active.load();
        return session && session->Connected();
    }

    bool EnqueueFrame(std::string frame, bool coalesceMedia = false) {
        const auto session = m_active.load();
        if (!session || session->stopped.load()) return false;
        {
            std::lock_guard lock(session->queueMutex);
            auto& queue = session->outbound;
            if (coalesceMedia) {
                std::erase_if(queue, [](const auto& old) { return old.rfind("{\"t\":\"media\",", 0) == 0; });
            }
            if (queue.size() >= 64) queue.pop_front();
            queue.push_back(std::move(frame));
        }
        return SetEvent(session->wake.get()) != FALSE;
    }

    // P2-12：显式入站键名白名单校验，防止同用户非授权进程通过管道注入任意配置键
    static bool IsAllowedInboundConfigKey(bool isBool, const std::wstring& key) {
        if (isBool) {
            return key == L"islandAutoLineMode" || key == L"islandAutoCollapse" ||
                   key == L"islandWeChatAlert" || key == L"dynamicIslandEnabled";
        }
        return key == L"islandStyle" || key == L"wakeTrayApp";
    }

private:
    HostPipeServer() = default;
    ~HostPipeServer() { Stop(); }

    static bool ParseSimpleCfgFrame(const std::string& line, bool& outIsBool, std::wstring& outKey,
                                    bool& outBoolVal, std::wstring& outStrVal) {
        auto extractStr = [&](const char* field, std::string& dst) -> bool {
            const std::string pat = std::string("\"") + field + "\":\"";
            const size_t p = line.find(pat);
            if (p == std::string::npos) return false;
            size_t i = p + pat.size();
            dst.clear();
            while (i < line.size()) {
                if (line[i] == '\\' && i + 1 < line.size()) {
                    dst.push_back(line[i + 1]);
                    i += 2;
                } else if (line[i] == '"') {
                    return true;
                } else {
                    dst.push_back(line[i++]);
                }
            }
            return false;
        };
        std::string keyUtf8;
        if (!extractStr("k", keyUtf8) || keyUtf8.empty() || keyUtf8.size() > 64) return false;
        outKey = Utf8ToWideSimple(keyUtf8);
        if (line.find("\"t\":\"cfg_b\"") != std::string::npos) {
            if (!IsAllowedInboundConfigKey(true, outKey)) return false;
            outIsBool = true;
            const auto position = line.find("\"v\":");
            if (position == std::string::npos) return false;
            const auto value = std::string_view(line).substr(position + 4);
            if (value.starts_with("true}") || value.starts_with("true,")) outBoolVal = true;
            else if (value.starts_with("false}") || value.starts_with("false,")) outBoolVal = false;
            else return false;
            return true;
        }
        if (line.find("\"t\":\"cfg_s\"") != std::string::npos) {
            if (!IsAllowedInboundConfigKey(false, outKey)) return false;
            outIsBool = false;
            std::string valUtf8;
            if (!extractStr("v", valUtf8) || valUtf8.size() > 512) return false;
            outStrVal = Utf8ToWideSimple(valUtf8);
            return true;
        }
        return false;
    }

    static PSECURITY_DESCRIPTOR BuildCurrentUserPipeSecurityDescriptor() {
        std::wstring sddl = L"D:(A;;GA;;;OW)";
        HANDLE hToken = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken) && hToken) {
            DWORD len = 0;
            GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
            if (len > 0) {
                std::vector<uint8_t> buf(len);
                if (GetTokenInformation(hToken, TokenUser, buf.data(), len, &len)) {
                    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
                    LPWSTR sidStr = nullptr;
                    if (tu && tu->User.Sid && ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr) {
                        sddl = std::wstring(L"D:(A;;GA;;;") + sidStr + L")";
                        LocalFree(sidStr);
                    }
                }
            }
            CloseHandle(hToken);
        }
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
            return nullptr;
        }
        return sd;
    }

    struct Session {
        const NativeHandle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
        const NativeHandle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const NativeHandle io{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const std::shared_ptr<ManagedClient> client = ManagedClient::ForHost();
        std::atomic<bool> stopped{false};
        std::atomic<DWORD> pid{};
        std::mutex queueMutex;
        std::deque<std::string> outbound;
        std::recursive_mutex callbacks;
        ConfigBoolCallback onBool;
        ConfigStrCallback onStr;

        bool Connected() const {
            return !stopped.load() && client->CanAddress(pid.load());
        }
        void Cancel() {
            stopped.store(true);
            SetEvent(stop.get());
            // Dock callbacks only push to a queue and PostMessage. Never hold
            // a pipe/queue lock here. A callback may itself request Stop().
            std::lock_guard lock(callbacks);
            onBool = {};
            onStr = {};
        }
        void Dispatch(const std::string& line) {
            bool isBool = false, value = false;
            std::wstring key, text;
            if (!ParseSimpleCfgFrame(line, isBool, key, value, text)) return;
            std::lock_guard lock(callbacks);
            if (!Connected()) return;
            if (isBool) {
                if (auto notify = onBool) notify(key, value);
            } else {
                if (auto notify = onStr) notify(key, text);
            }
        }

        bool Await(HANDLE pipe, OVERLAPPED& pending, DWORD& count, DWORD timeout) const {
            const HANDLE events[] = {stop.get(), pending.hEvent};
            if (WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, timeout) == WAIT_OBJECT_0 + 1) {
                if (GetOverlappedResult(pipe, &pending, &count, FALSE)) return true;
                if (GetLastError() != ERROR_IO_INCOMPLETE) return false;
            }
            // CancelIoEx starts cancellation, it does not release buffer/OVERLAPPED
            // ownership. Even ERROR_NOT_FOUND may mean a completion won this race.
            CancelIoEx(pipe, &pending);
            DWORD discarded = 0;
            GetOverlappedResult(pipe, &pending, &discarded, TRUE);
            return false;
        }
        bool Connect(HANDLE pipe) const {
            OVERLAPPED operation{};
            operation.hEvent = io.get();
            if (!ResetEvent(operation.hEvent)) return false;
            if (ConnectNamedPipe(pipe, &operation)) return true;
            const DWORD error = GetLastError();
            DWORD ignored = 0;
            return error == ERROR_PIPE_CONNECTED ||
                   (error == ERROR_IO_PENDING && Await(pipe, operation, ignored, INFINITE));
        }
        bool Write(HANDLE pipe, const std::string& frame) const {
            if (frame.empty() || frame.size() > MAXDWORD) return false;
            OVERLAPPED operation{};
            operation.hEvent = io.get();
            if (!ResetEvent(operation.hEvent)) return false;
            DWORD sent = 0;
            if (!WriteFile(pipe, frame.data(), static_cast<DWORD>(frame.size()), &sent, &operation) &&
                (GetLastError() != ERROR_IO_PENDING || !Await(pipe, operation, sent, 1200))) return false;
            return sent == frame.size();
        }
        bool Read(HANDLE pipe, char* buffer, DWORD length, DWORD& received) const {
            OVERLAPPED operation{};
            operation.hEvent = io.get();
            if (!ResetEvent(operation.hEvent)) return false;
            if (!ReadFile(pipe, buffer, length, &received, &operation) &&
                (GetLastError() != ERROR_IO_PENDING || !Await(pipe, operation, received, 800))) return false;
            return received != 0 && received <= length;
        }

        void Pump(HANDLE pipe) {
            std::string partial;
            char buffer[2048]{};
            while (Connected()) {
                std::deque<std::string> batch;
                {
                    std::lock_guard lock(queueMutex);
                    batch.swap(outbound);
                }
                for (const auto& frame : batch) {
                    if (!Connected() || !Write(pipe, frame)) return;
                }
                DWORD available = 0;
                if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) return;
                if (!available) {
                    const HANDLE events[] = {stop.get(), wake.get()};
                    const auto wait = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, 60);
                    if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) return;
                    continue;
                }
                DWORD received = 0;
                if (!Read(pipe, buffer, std::min<DWORD>(available, sizeof(buffer)), received)) return;
                partial.append(buffer, received);
                for (size_t newline; (newline = partial.find('\n')) != std::string::npos;) {
                    if (!Connected()) return;
                    Dispatch(partial.substr(0, newline));
                    partial.erase(0, newline + 1);
                }
                if (partial.size() > 65536) return;
            }
        }
    };

    struct Connection {
        Session& session;
        NativeHandle manual;
        Connection(Session& owner) : session(owner) {}
        ~Connection() {
            session.pid.store(0);
            if (manual) session.client->Unbind(manual.get());
            // Producer and consumer lifetimes must not bridge a reconnect.
            std::lock_guard lock(session.queueMutex);
            session.outbound.clear();
        }
        bool Verify(HANDLE pipe) {
            ULONG peer = 0;
            if (!GetNamedPipeClientProcessId(pipe, &peer) || !peer ||
                !session.client->Accept(peer, manual)) return false;
            session.pid.store(peer);
            return true;
        }
    };

    static void ServerLoop(Session& session) {
        const auto pipeName = ResolvePipeName();
        const std::unique_ptr<void, decltype(&LocalFree)> descriptor(
            BuildCurrentUserPipeSecurityDescriptor(), LocalFree);
        if (!descriptor) return;
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.get(), FALSE};
        while (!session.stopped.load()) {
            NativeHandle pipe(CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1, 65536, 32768, 0, &attributes));
            if (!pipe || pipe.get() == INVALID_HANDLE_VALUE) {
                if (WaitForSingleObject(session.stop.get(), 300) != WAIT_TIMEOUT) return;
                continue;
            }
            if (!session.Connect(pipe.get())) {
                if (WaitForSingleObject(session.stop.get(), 60) != WAIT_TIMEOUT) return;
                continue;
            }
            if (session.stopped.load()) return;
            {
                Connection connection(session);
                if (connection.Verify(pipe.get())) session.Pump(pipe.get());
            }
            DisconnectNamedPipe(pipe.get());
        }
    }

    static void CALLBACK Worker(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
        std::unique_ptr<std::shared_ptr<Session>> session(static_cast<std::shared_ptr<Session>*>(context));
        if (instance) CallbackMayRunLong(instance);
        try {
            ServerLoop(**session);
        } catch (...) {
            OutputDebugStringW(L"MacDock: island IPC worker failed; disabling this session.\n");
        }
        (*session)->Cancel();
    }

    std::atomic<std::shared_ptr<Session>> m_active{};
};

}  // namespace island_ipc
