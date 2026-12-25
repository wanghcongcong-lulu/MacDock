#include "pch.h"
#include "core/FixtureBoundary.h"
#include "core/AtomicFile.h"

#include <chrono>
#include <condition_variable>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Storage.Streams.h>

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/NotificationFeed.h"
#include "shell/NotificationToastAction.h"
#include "shell/VisibleMessageCard.h"
#include "shell/WorkAreaLogic.h"
#include "ui/NotificationLayout.h"

namespace {

namespace wun = winrt::Windows::UI::Notifications;
namespace wunm = winrt::Windows::UI::Notifications::Management;
namespace wss = winrt::Windows::Storage::Streams;
using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::JsonValueType;

std::mutex g_notifPersistMutex;
std::mutex g_persistFlightMutex;
std::condition_variable g_persistFlightCv;
size_t g_pendingPersistTasks = 0;
std::atomic<uint64_t> g_historyPersistSeq{0};
std::atomic<uint64_t> g_dismissedPersistSeq{0};
uint64_t g_lastWrittenHistorySeq = 0;
uint64_t g_lastWrittenDismissedSeq = 0;

std::shared_ptr<void> AcquirePersistTaskGuard() {
    {
        std::lock_guard<std::mutex> lk(g_persistFlightMutex);
        ++g_pendingPersistTasks;
    }
    return std::shared_ptr<void>(nullptr, [](void*) {
        {
            std::lock_guard<std::mutex> lk(g_persistFlightMutex);
            if (g_pendingPersistTasks > 0) --g_pendingPersistTasks;
        }
        g_persistFlightCv.notify_all();
    });
}

struct ScopedWinRtApartment {
    bool initialized = false;
    explicit ScopedWinRtApartment(winrt::apartment_type type = winrt::apartment_type::multi_threaded) {
        try {
            winrt::init_apartment(type);
            initialized = true;
        } catch (...) {
            initialized = false;
        }
    }
    ~ScopedWinRtApartment() {
        if (initialized) {
            try {
                winrt::uninit_apartment();
            } catch (...) {
            }
        }
    }
    ScopedWinRtApartment(const ScopedWinRtApartment&) = delete;
    ScopedWinRtApartment& operator=(const ScopedWinRtApartment&) = delete;
};

IconBitmap DecodeLogoStreamRefToIcon(const wss::RandomAccessStreamReference& ref) {
    if (!ref) return {};
    try {
        const auto stream = ref.OpenReadAsync().get();
        if (!stream) return {};
        const uint64_t sz = stream.Size();
        if (sz == 0 || sz > 4 * 1024 * 1024) return {};
        wss::Buffer buf(static_cast<uint32_t>(sz));
        const auto readBuf = stream.ReadAsync(buf, static_cast<uint32_t>(sz), wss::InputStreamOptions::None).get();
        const uint32_t len = readBuf.Length();
        if (len == 0) return {};

        winrt::com_ptr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(wic.put()))) ||
            !wic) {
            return {};
        }
        winrt::com_ptr<IWICStream> wicStream;
        if (FAILED(wic->CreateStream(wicStream.put())) || !wicStream) return {};
        if (FAILED(wicStream->InitializeFromMemory(const_cast<BYTE*>(readBuf.data()), len))) return {};

        winrt::com_ptr<IWICBitmapDecoder> dec;
        if (FAILED(wic->CreateDecoderFromStream(wicStream.get(), nullptr, WICDecodeMetadataCacheOnDemand, dec.put())) ||
            !dec) {
            return {};
        }
        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        if (FAILED(dec->GetFrame(0, frame.put())) || !frame) return {};

        UINT w = 0, h = 0;
        if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return {};

        winrt::com_ptr<IWICBitmapSource> src = frame;
        if (w > 128 || h > 128) {
            winrt::com_ptr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(wic->CreateBitmapScaler(scaler.put())) && scaler &&
                SUCCEEDED(scaler->Initialize(frame.get(), 96, 96, WICBitmapInterpolationModeHighQualityCubic))) {
                src = scaler;
                w = 96;
                h = 96;
            }
        }
        winrt::com_ptr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(conv.put())) || !conv) return {};
        if (FAILED(conv->Initialize(src.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom))) {
            return {};
        }
        IconBitmap out;
        out.width = static_cast<int>(w);
        out.height = static_cast<int>(h);
        out.bgra.resize(static_cast<size_t>(w) * h * 4);
        if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(out.bgra.size()), out.bgra.data()))) {
            return {};
        }
        return out;
    } catch (...) {
        return {};
    }
}

constexpr size_t kMaxHistoryItems = 80;
constexpr size_t kMaxDismissedEntries = 512;

std::wstring HistoryFilePath() {
    return Str::RoamingDataDir() + L"\\notif_history.json";
}

std::wstring DismissedFilePath() {
    return Str::RoamingDataDir() + L"\\notif_dismissed.json";
}

int64_t CurrentSystemFileTime() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

uint64_t LegacyFingerprint(const SystemNotificationItem& it) {
    // A user can dismiss one receipt group without hiding another group
    // that merely has the same text on a later attempt or after a restart.
    if (IsConfigSaveReceipt(it)) return 0;
    return notif_layout::ComputeNotificationFingerprint(it.appName, it.title, it.body, it.timeText);
}

uint64_t ItemFingerprint(const SystemNotificationItem& it) {
    const auto origin = NotificationDismissId(it);
    const auto payload = LegacyFingerprint(it);
    return origin && payload ? MixNotificationKey(origin, payload) : 0;
}

std::wstring CurrentClockText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
    return buf;
}

void LoadPersistedDismissed(std::unordered_set<uint64_t>& outIds,
                            std::unordered_set<uint64_t>& outFps,
                            int64_t& outClearedBeforeFt, bool& legacy) {
    legacy = false;
    outIds.clear();
    outFps.clear();
    outClearedBeforeFt = 0;
    std::ifstream ifs(std::filesystem::path(DismissedFilePath()), std::ios::binary);
    if (!ifs.is_open()) return;
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    JsonObject root{nullptr};
    if (raw.empty() || !JsonObject::TryParse(Str::FromUtf8(raw), root)) return;

    if (root.HasKey(L"clearedBeforeFt") && root.Lookup(L"clearedBeforeFt").ValueType() == JsonValueType::String) {
        try {
            outClearedBeforeFt = std::stoll(std::wstring(root.Lookup(L"clearedBeforeFt").GetString()));
        } catch (...) {
        }
    }
    legacy = !root.HasKey(L"sourceIds") && !root.HasKey(L"sourceFps");
    const auto idField = legacy ? L"ids" : L"sourceIds";
    const auto fpField = legacy ? L"fps" : L"sourceFps";
    if (root.HasKey(idField) && root.Lookup(idField).ValueType() == JsonValueType::Array) {
        for (const auto& v : root.Lookup(idField).GetArray()) {
            if (v.ValueType() == JsonValueType::String) {
                try {
                    outIds.insert( std::stoull(std::wstring(v.GetString())) );
                } catch (...) {
                }
            } else if (v.ValueType() == JsonValueType::Number) {
                outIds.insert(static_cast<uint64_t>(v.GetNumber()));
            }
            if (outIds.size() >= kMaxDismissedEntries) break;
        }
    }
    if (root.HasKey(fpField) && root.Lookup(fpField).ValueType() == JsonValueType::Array) {
        for (const auto& v : root.Lookup(fpField).GetArray()) {
            if (v.ValueType() == JsonValueType::String) {
                try {
                    outFps.insert(std::stoull(std::wstring(v.GetString())));
                } catch (...) {
                }
            }
            if (outFps.size() >= kMaxDismissedEntries) break;
        }
    }
}

void SavePersistedDismissed(const std::unordered_set<uint64_t>& ids,
                            const std::unordered_set<uint64_t>& fps,
                            int64_t clearedBeforeFt,
                            uint64_t seq) {
    std::lock_guard<std::mutex> ioLock(g_notifPersistMutex);
    if (seq != 0 && (seq < g_lastWrittenDismissedSeq || seq < g_dismissedPersistSeq.load(std::memory_order_acquire))) {
        return;
    }
    ScopedWinRtApartment winrtGuard;
    try {
        // Preserve old, unscoped keys for rollback and leave unfamiliar fields intact.
        JsonObject root;
        const std::filesystem::path old(DismissedFilePath());
        std::error_code ec;
        const bool exists = std::filesystem::exists(old, ec);
        if (ec) { LOG(L"NotificationFeed: dismissal store unavailable; preserved."); return; }
        if (exists) {
            std::ifstream input(old, std::ios::binary);
            if (!input) { LOG(L"NotificationFeed: dismissal store locked; preserved."); return; }
            const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            if (input.bad() || bytes.empty() || !JsonObject::TryParse(Str::FromUtf8(bytes), root)) {
                LOG(L"NotificationFeed: unreadable dismissal store preserved.");
                return;
            }
        }
        root.SetNamedValue(L"clearedBeforeFt", JsonValue::CreateStringValue(std::to_wstring(clearedBeforeFt)));
        JsonArray idArr;
        size_t cnt = 0;
        for (uint64_t v : ids) {
            idArr.Append(JsonValue::CreateStringValue(std::to_wstring(v)));
            if (++cnt >= kMaxDismissedEntries) break;
        }
        root.SetNamedValue(L"sourceIds", idArr);

        JsonArray fpArr;
        cnt = 0;
        for (uint64_t v : fps) {
            fpArr.Append(JsonValue::CreateStringValue(std::to_wstring(v)));
            if (++cnt >= kMaxDismissedEntries) break;
        }
        root.SetNamedValue(L"sourceFps", fpArr);

        const std::string utf8 = Str::ToUtf8(std::wstring(root.Stringify()));
        if (!atomic_file::Write(DismissedFilePath(), utf8)) {
            LOG(L"NotificationFeed: failed to persist dismissed (err=%lu).", GetLastError());
            return;
        }
        if (seq != 0) g_lastWrittenDismissedSeq = seq;
    } catch (...) {
    }
}

void LoadPersistedHistory(std::deque<SystemNotificationItem>& out) {
    out.clear();
    std::ifstream ifs(std::filesystem::path(HistoryFilePath()), std::ios::binary);
    if (!ifs.is_open()) return;
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    JsonArray arr{nullptr};
    if (raw.empty() || !JsonArray::TryParse(Str::FromUtf8(raw), arr)) return;
    for (const auto& elem : arr) {
        if (elem.ValueType() != JsonValueType::Object) continue;
        const auto o = elem.GetObject();
        SystemNotificationItem it;
        bool parsedId = false;
        if (o.HasKey(L"idStr") && o.Lookup(L"idStr").ValueType() == JsonValueType::String) {
            try {
                it.id = std::stoull(std::wstring(o.Lookup(L"idStr").GetString()));
                parsedId = true;
            } catch (...) {
            }
        }
        if (!parsedId && o.HasKey(L"id") && o.Lookup(L"id").ValueType() == JsonValueType::Number) {
            it.id = static_cast<uint64_t>(o.Lookup(L"id").GetNumber());
        }
        if (o.HasKey(L"appName") && o.Lookup(L"appName").ValueType() == JsonValueType::String) {
            it.appName = std::wstring(o.Lookup(L"appName").GetString());
        }
        if (o.HasKey(L"appId") && o.Lookup(L"appId").ValueType() == JsonValueType::String) {
            it.appId = std::wstring(o.Lookup(L"appId").GetString());
        }
        if (o.HasKey(L"exePath") && o.Lookup(L"exePath").ValueType() == JsonValueType::String) {
            it.exePath = std::wstring(o.Lookup(L"exePath").GetString());
        }
        if (o.HasKey(L"iconPath") && o.Lookup(L"iconPath").ValueType() == JsonValueType::String) {
            it.iconPath = std::wstring(o.Lookup(L"iconPath").GetString());
        }
        if (o.HasKey(L"title") && o.Lookup(L"title").ValueType() == JsonValueType::String) {
            it.title = std::wstring(o.Lookup(L"title").GetString());
        }
        if (o.HasKey(L"body") && o.Lookup(L"body").ValueType() == JsonValueType::String) {
            it.body = std::wstring(o.Lookup(L"body").GetString());
        }
        if (o.HasKey(L"timeText") && o.Lookup(L"timeText").ValueType() == JsonValueType::String) {
            it.timeText = std::wstring(o.Lookup(L"timeText").GetString());
        }
        if (o.HasKey(L"launchUri") && o.Lookup(L"launchUri").ValueType() == JsonValueType::String) {
            it.launchUri = std::wstring(o.Lookup(L"launchUri").GetString());
            it.declaredLaunch = o.HasKey(L"declaredLaunch") &&
                o.Lookup(L"declaredLaunch").ValueType() == JsonValueType::Boolean &&
                o.Lookup(L"declaredLaunch").GetBoolean();
        }
        it.fromWpn = o.HasKey(L"fromWpn") && o.Lookup(L"fromWpn").ValueType() == JsonValueType::Boolean &&
                     o.Lookup(L"fromWpn").GetBoolean();
        if (o.HasKey(L"arrivalFt") && o.Lookup(L"arrivalFt").ValueType() == JsonValueType::String) {
            try {
                it.arrivalFileTime = std::stoll(std::wstring(o.Lookup(L"arrivalFt").GetString()));
            } catch (...) {
            }
        }
        if (!it.title.empty() || !it.body.empty()) {
            out.push_back(std::move(it));
            if (out.size() >= kMaxHistoryItems) break;
        }
    }
    notif_layout::SortNotificationsNewestFirst(out);
}

void SavePersistedHistory(const std::deque<SystemNotificationItem>& hist, uint64_t seq) {
    std::lock_guard<std::mutex> ioLock(g_notifPersistMutex);
    if (seq != 0 && (seq < g_lastWrittenHistorySeq || seq < g_historyPersistSeq.load(std::memory_order_acquire))) {
        return;
    }
    ScopedWinRtApartment winrtGuard;
    try {
        JsonArray arr;
        for (const auto& it : hist) {
            JsonObject o;
            o.SetNamedValue(L"id", JsonValue::CreateNumberValue(static_cast<double>(it.id)));
            o.SetNamedValue(L"idStr", JsonValue::CreateStringValue(std::to_wstring(it.id)));
            o.SetNamedValue(L"appName", JsonValue::CreateStringValue(it.appName));
            o.SetNamedValue(L"appId", JsonValue::CreateStringValue(it.appId));
            if (!it.exePath.empty()) {
                o.SetNamedValue(L"exePath", JsonValue::CreateStringValue(it.exePath));
            }
            if (!it.iconPath.empty()) {
                o.SetNamedValue(L"iconPath", JsonValue::CreateStringValue(it.iconPath));
            }
            o.SetNamedValue(L"title", JsonValue::CreateStringValue(it.title));
            o.SetNamedValue(L"body", JsonValue::CreateStringValue(it.body));
            o.SetNamedValue(L"timeText", JsonValue::CreateStringValue(it.timeText));
            if (!it.launchUri.empty()) {
                o.SetNamedValue(L"launchUri", JsonValue::CreateStringValue(it.launchUri));
                if (it.declaredLaunch) o.SetNamedValue(L"declaredLaunch", JsonValue::CreateBooleanValue(true));
            }
            if (it.fromWpn) o.SetNamedValue(L"fromWpn", JsonValue::CreateBooleanValue(true));
            o.SetNamedValue(L"arrivalFt", JsonValue::CreateStringValue(std::to_wstring(it.arrivalFileTime)));
            arr.Append(o);
        }
        const std::string utf8 = Str::ToUtf8(std::wstring(arr.Stringify()));
        if (!atomic_file::Write(HistoryFilePath(), utf8)) {
            LOG(L"NotificationFeed: failed to persist history (err=%lu).", GetLastError());
            return;
        }
        if (seq != 0) g_lastWrittenHistorySeq = seq;
    } catch (...) {
    }
}

uint64_t NextLocalHistoryId() {
    static std::atomic<uint64_t> nextLocalId{static_cast<uint64_t>(CurrentSystemFileTime())};
    return ++nextLocalId;
}

bool PushUniqueToHistoryFront(std::deque<SystemNotificationItem>& hist, SystemNotificationItem item) {
    if (item.title.empty() && item.body.empty()) return false;
    if (item.timeText.empty()) item.timeText = CurrentClockText();
    if (item.id == 0) item.id = NextLocalHistoryId();
    if (item.arrivalFileTime <= 0) item.arrivalFileTime = CurrentSystemFileTime();

    // 防止相同弹窗在历史列表重复入库（若带更新的 targetHwnd 或更新的时间戳则刷新并重排）
    for (auto& existing : hist) {
        if (!SameNotificationOrigin(existing, item)) continue;
        if (SameNotificationRecord(existing, item) ||
            (!IsConfigSaveReceipt(item) && !IsConfigSaveReceipt(existing) &&
             existing.title == item.title && existing.body == item.body && existing.appName == item.appName &&
             existing.timeText == item.timeText)) {
            if (existing.id == item.id && item.arrivalFileTime >= existing.arrivalFileTime &&
                !item.body.empty() && (existing.body.empty() || item.arrivalFileTime > existing.arrivalFileTime) &&
                (item.body != existing.body || item.title != existing.title)) {
                existing = std::move(item);
                notif_layout::SortNotificationsNewestFirst(hist);
                return true;
            }
            if (item.arrivalFileTime > existing.arrivalFileTime) {
                existing.arrivalFileTime = item.arrivalFileTime;
                notif_layout::SortNotificationsNewestFirst(hist);
            }
            return false;
        }
    }
    hist.push_front(std::move(item));
    notif_layout::SortNotificationsNewestFirst(hist);
    while (hist.size() > kMaxHistoryItems) hist.pop_back();
    return true;
}

bool PushConfigSaveReceipt(std::deque<SystemNotificationItem>& hist, SystemNotificationItem& item) {
    if (item.id) return PushUniqueToHistoryFront(hist,item);
    item.arrivalFileTime=CurrentSystemFileTime();
    item.timeText=CurrentClockText();
    constexpr int64_t ticksPerMinute=600000000LL;
    for (auto& existing : hist) {
        if (!existing.id || !IsConfigSaveReceipt(existing) || existing.body!=item.body ||
            existing.arrivalFileTime<=0 || existing.arrivalFileTime/ticksPerMinute!=item.arrivalFileTime/ticksPerMinute ||
            existing.timeText!=item.timeText) continue;
        constexpr std::wstring_view prefix=L"设置未能保存（";
        unsigned count=0;
        if (existing.title.starts_with(prefix)) {
            for (size_t i=prefix.size(); i<existing.title.size() && count<999; ++i) {
                const auto ch=existing.title[i];
                if (ch<L'0' || ch>L'9') break;
                count=std::min(999u,count*10u+static_cast<unsigned>(ch-L'0'));
            }
        }
        count=std::max(1u,count)+1u;
        item.id=existing.id;
        item.title=std::wstring(prefix)+(count>=1000?L"999+":std::to_wstring(count))+L"次）";
        existing.title=item.title;
        existing.arrivalFileTime=item.arrivalFileTime;
        notif_layout::SortNotificationsNewestFirst(hist);
        return true;
    }
    item.id=NextLocalHistoryId();
    hist.push_front(item);
    notif_layout::SortNotificationsNewestFirst(hist);
    while (hist.size() > kMaxHistoryItems) hist.pop_back();
    return true;
}

#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

HWND g_toastNotifyHwnd = nullptr;
UINT g_toastNotifyMsg = 0;
UINT g_attentionNotifyMsg = 0;
UINT g_shakeAlertMsg = 0;
std::atomic<bool> g_suppressNative{false};
std::atomic<bool> g_relocateThirdParty{true};
std::atomic<bool> g_menuBarTopOffset{true};
ULONGLONG g_lastToastPostMs = 0;

std::mutex g_relocMutex;
std::unordered_map<HWND, ULONGLONG> g_relocatedPopups;
std::unordered_map<HWND, ULONGLONG> g_ignoredCursorPopups;

std::mutex g_shakeMutex;
std::unordered_map<HWND, notif_layout::WindowShakeSampleState> g_shakeStates;

bool ContainsCaseInsensitive(const wchar_t* haystack, const wchar_t* needle) {
    if (!haystack || !needle || !needle[0]) return false;
    const size_t nlen = wcslen(needle);
    for (const wchar_t* p = haystack; *p; ++p) {
        if (_wcsnicmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

bool IsWindowsNativeToastPopup(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;

    wchar_t cls[96]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return false;
    const bool isCoreWin = (wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0);
    const bool isXamlHost = (wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0);
    if (!isCoreWin && !isXamlHost) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return false;

    bool fromNotifHost = false;
    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t exePath[MAX_PATH * 2]{};
        DWORD sz = ARRAYSIZE(exePath);
        if (QueryFullProcessImageNameW(hp, 0, exePath, &sz)) {
            if (ContainsCaseInsensitive(exePath, L"ShellExperienceHost.exe") ||
                ContainsCaseInsensitive(exePath, L"ShellHost.exe")) {
                fromNotifHost = true;
            }
        }
        CloseHandle(hp);
    }
    if (!fromNotifHost) return false;

    wchar_t title[128]{};
    InternalGetWindowText(hwnd, title, ARRAYSIZE(title));

    if (ContainsCaseInsensitive(title, L"控制中心") || ContainsCaseInsensitive(title, L"Quick settings") ||
        ContainsCaseInsensitive(title, L"开始") || ContainsCaseInsensitive(title, L"Start") ||
        ContainsCaseInsensitive(title, L"搜索") || ContainsCaseInsensitive(title, L"Search") ||
        ContainsCaseInsensitive(title, L"操作中心") || ContainsCaseInsensitive(title, L"Action center") ||
        ContainsCaseInsensitive(title, L"通知中心") || ContainsCaseInsensitive(title, L"Notification Center")) {
        return false;
    }

    const bool titleMatches = (wcsstr(title, L"新通知") != nullptr) ||
                              (_wcsicmp(title, L"New notification") == 0) ||
                              (ContainsCaseInsensitive(title, L"Notification") && wcslen(title) < 28);
    if (titleMatches) return true;

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w < 220 || w > 640 || h < 52 || h > 420) return false;

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    const int midX = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;
    const int midY = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;
    return rc.left >= midX && rc.top >= midY && rc.left <= mi.rcMonitor.right + 120;
}

void HideNativeToastHwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    ShowWindowAsync(hwnd, SW_HIDE);
    SetWindowPos(hwnd, nullptr, -32000, -32000, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
    const ULONGLONG now = GetTickCount64();
    if (g_toastNotifyHwnd && g_toastNotifyMsg != 0 && now - g_lastToastPostMs >= 120) {
        g_lastToastPostMs = now;
        PostMessageW(g_toastNotifyHwnd, g_toastNotifyMsg, 0, 0);
    }
}

// 检测并接管抖音 (douyin.exe)、微信、QQ、Telegram、飞书、钉钉等第三方自绘右下角消息卡片：
// 自动平移到屏幕右上角菜单栏正下方（保留应用原生查看/关闭交互按钮，彻底杜绝遮挡底部 Dock！），并通知 Dock 闪烁对应图标！
bool TryRelocateThirdPartyBottomRightPopup(HWND hwnd, DWORD event) {
    if (!g_relocateThirdParty.load() || !hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
    if (IsIconic(hwnd) || IsZoomed(hwnd)) return false;

    // 性能优化与防拖拽干扰：对于 LOCATIONCHANGE 事件，仅跟踪已经被我们重定位过的通知浮窗，绝不在普通窗口拖拽/滚动时频繁检查！
    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        std::lock_guard<std::mutex> lk(g_relocMutex);
        if (g_relocatedPopups.find(hwnd) == g_relocatedPopups.end()) return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    // 截图覆盖态或用户正在按住鼠标拖拽/框选期间，严禁移动任何第三方悬浮工具栏或托盘溢出窗！
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return false;
    if (HWND fg = GetForegroundWindow(); fg && workarea_logic::IsLiveScreenshotOverlayWindow(fg)) {
        return false;
    }

    wchar_t cls[96]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return false;
    // 1. 强保护输入法（IME / TSF）候选框、状态栏、表情面板：绝不把输入法候选框当成右下角通知搬到右上角！
    auto containsIgnoreCase = [](const wchar_t* hay, const wchar_t* needle) -> bool {
        if (!hay || !needle || !needle[0]) return false;
        const size_t nLen = wcslen(needle);
        for (const wchar_t* p = hay; *p; ++p) {
            if (_wcsnicmp(p, needle, nLen) == 0) return true;
        }
        return false;
    };
    if (wcscmp(cls, L"#32768") == 0 || wcscmp(cls, L"#32770") == 0 ||
        wcscmp(cls, L"tooltips_class32") == 0 || wcscmp(cls, L"SysShadow") == 0 ||
        wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0 ||
        wcscmp(cls, L"CiceroUIWndFrame") == 0 ||
        containsIgnoreCase(cls, L"Candidate") || containsIgnoreCase(cls, L"Composition") ||
        containsIgnoreCase(cls, L"SoPY_") || containsIgnoreCase(cls, L"Sogou") ||
        containsIgnoreCase(cls, L"SGTool") || containsIgnoreCase(cls, L"WeType") ||
        containsIgnoreCase(cls, L"BaiduIme") || containsIgnoreCase(cls, L"BDIME") ||
        containsIgnoreCase(cls, L"QQPinyin") || containsIgnoreCase(cls, L"QQPY") ||
        containsIgnoreCase(cls, L"iFlyIME") || containsIgnoreCase(cls, L"Weasel") ||
        containsIgnoreCase(cls, L"Microsoft.IME") || containsIgnoreCase(cls, L"InputApp") ||
        containsIgnoreCase(cls, L"IME") ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
        wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
        wcsncmp(cls, L"MacDock", 7) == 0 || wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
        wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 || wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
        (wcsncmp(cls, L"Qt", 2) == 0 &&
         (wcsstr(cls, L"QWindowPopupSaveBits") != nullptr || wcsstr(cls, L"Shadow") != nullptr ||
          wcsstr(cls, L"Tray") != nullptr)) ||
        workarea_logic::IsScreenshotWindowClass(cls)) {
        return false;
    }
    if (workarea_logic::IsLiveScreenshotOverlayWindow(hwnd)) return false;

    // 2. 进程白名单与输入法进程黑名单双重保护：
    //    严禁搬移任何输入法进程（微信输入法/搜狗/微软拼音/百度/QQ/讯飞/小狼毫等）窗口，
    //    也严禁搬移当前前台正在打字进程的普通子浮窗（如微信内嵌表情/提及/@列表/预览浮窗）！
    std::wstring procExeLow;
    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t exeBuf[MAX_PATH * 2]{};
        DWORD sz = ARRAYSIZE(exeBuf);
        if (QueryFullProcessImageNameW(hp, 0, exeBuf, &sz) && sz > 0) {
            procExeLow = AppResolver::NormalizeLower(std::filesystem::path(exeBuf).filename().wstring());
        }
        CloseHandle(hp);
    }
    if (procExeLow.empty()) {
        return false;
    }
    {
        if (procExeLow == L"textinputhost.exe" || procExeLow == L"chsime.exe" ||
            procExeLow == L"ctfmon.exe" || procExeLow == L"tabtip.exe" ||
            procExeLow == L"sgtool.exe" || procExeLow.find(L"sogou") != std::wstring::npos ||
            procExeLow.find(L"wetype") != std::wstring::npos || procExeLow.find(L"baiduime") != std::wstring::npos ||
            procExeLow.find(L"qqpy") != std::wstring::npos || procExeLow.find(L"iflyime") != std::wstring::npos ||
            procExeLow.find(L"weasel") != std::wstring::npos || procExeLow.find(L"rime") != std::wstring::npos ||
            procExeLow.find(L"ime") != std::wstring::npos) {
            return false;
        }
        const bool isKnownNotifyApp =
            procExeLow == L"weixin.exe" || procExeLow == L"wechat.exe" ||
            procExeLow == L"qq.exe" || procExeLow == L"tim.exe" ||
            procExeLow == L"douyin.exe" || procExeLow == L"douyin_tray.exe" ||
            procExeLow == L"telegram.exe" || procExeLow == L"feishu.exe" || procExeLow == L"lark.exe" ||
            procExeLow == L"dingtalk.exe" || procExeLow == L"wxwork.exe" ||
            procExeLow == L"aliworkbench.exe" || procExeLow == L"qianniu.exe" ||
            procExeLow == L"cloudmusic.exe" || procExeLow == L"qqmusic.exe" ||
            procExeLow == L"discord.exe" || procExeLow == L"slack.exe";
        if (!isKnownNotifyApp) {
            return false;
        }
    }

    const bool isExplicitToastClass =
        (wcscmp(cls, L"ToastWnd") == 0 || wcscmp(cls, L"WeChatNotifyWndForPC") == 0);
    if (HWND fg = GetForegroundWindow()) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid == pid && !isExplicitToastClass) {
            // 用户正在该应用前台打字交互，绝不误搬其右下角输入联想/补全/面板窗！
            return false;
        }
    }

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    // Item 23 核心防线（图9/图10）：
    // 1) 用户按住鼠标左键拖动任意软件窗口期间，严禁因 Z 序/位置联动事件误搬弹窗或累加未读角标！
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        return false;
    }
    // 2) 过滤被 DWM 隐藏 (DWMWA_CLOAKED) 或全透明 (Layered Alpha < 16) 的后台常驻 Chromium/Qt 壳窗口！
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return false;
    }
    if ((exStyle & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD lwFlags = 0;
        if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwFlags) &&
            (lwFlags & LWA_ALPHA) != 0 && alpha < 16) {
            return false;
        }
    }

    const bool isQqProc = (procExeLow == L"qq.exe" || procExeLow == L"tim.exe");
    // 3) NTQQ (QQ 9.x) 的 Chrome_WidgetWin_0/1 顶层弹窗均为托盘悬停预览、表情预览或音视频浮窗，真实新消息走 WPN Toast；
    //    彻底禁止将其误判为右下角通知卡片，根治无消息误报红点与拖动窗口时角标累加！
    if (isQqProc && (wcscmp(cls, L"Chrome_WidgetWin_1") == 0 || wcscmp(cls, L"Chrome_WidgetWin_0") == 0)) {
        return false;
    }

    if (wcsncmp(cls, L"Qt", 2) == 0 &&
        (wcsstr(cls, L"Popup") != nullptr || wcsstr(cls, L"Tool") != nullptr)) {
        const bool isWeChatBgToast =
            (procExeLow == L"weixin.exe" || procExeLow == L"wechat.exe") &&
            ((exStyle & WS_EX_NOACTIVATE) != 0);
        if (!isWeChatBgToast) return false;
    }
    // 排除带标准标题栏、可自由缩放边框或由主窗口拥有的模态/子确认对话框（防止误移微信/网易云退出确认窗！）
    if ((style & WS_CHILD) != 0) return false;
    if ((style & WS_THICKFRAME) != 0 && (style & WS_MAXIMIZEBOX) != 0) return false;
    if ((style & WS_CAPTION) == WS_CAPTION && (style & WS_SYSMENU) != 0) return false;
    if (GetWindow(hwnd, GW_OWNER) != nullptr && !isExplicitToastClass) {
        return false;
    }

    const bool hasPopupTraits = ((style & WS_POPUP) != 0) &&
                                (((exStyle & WS_EX_TOPMOST) != 0) || ((exStyle & WS_EX_NOACTIVATE) != 0) ||
                                 ((exStyle & WS_EX_TOOLWINDOW) != 0) || wcscmp(cls, L"ToastWnd") == 0 ||
                                 wcscmp(cls, L"WeChatNotifyWndForPC") == 0);
    if (!hasPopupTraits) return false;

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = 96;
    const float s = static_cast<float>(dpi) / 96.0f;

    if (isQqProc) {
        // Item 10A 核心修复：NTQQ 的托盘悬停预览卡与右下角小型辅助浮窗极易误触！
        // 对 QQ/TIM 提高弹窗尺寸门槛（至少 230x72 DIP）且拒绝鼠标悬停或非标准通知尺寸卡片，杜绝假红点暴涨！
        if (w < static_cast<int>(230 * s) || w > static_cast<int>(540 * s) ||
            h < static_cast<int>(72 * s) || h > static_cast<int>(320 * s)) {
            return false;
        }
    } else if (w < static_cast<int>(180 * s) || w > static_cast<int>(580 * s) ||
               h < static_cast<int>(52 * s) || h > static_cast<int>(440 * s)) {
        return false;
    }

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    // 必须出现在右下角通知区域（右边缘靠近屏幕右侧，且底边处于屏幕下半区贴近底部 Dock 处）
    const bool inBottomRight = (rc.left >= mi.rcMonitor.left + monW * 52 / 100) &&
                               (rc.right >= mi.rcMonitor.right - static_cast<int>(96 * s)) &&
                               (rc.right <= mi.rcMonitor.right + static_cast<int>(160 * s)) &&
                               (rc.bottom >= mi.rcMonitor.top + monH * 62 / 100) &&
                               (rc.top >= mi.rcMonitor.top + monH * 45 / 100);
    if (!inBottomRight) return false;

    const ULONGLONG now = GetTickCount64();
    bool firstReloc = false;
    {
        std::lock_guard<std::mutex> lk(g_relocMutex);
        // 定期清理失效/过期句柄，防止长期运行内存增长与 HWND 复用误判
        if (g_relocatedPopups.size() > 64) {
            for (auto it = g_relocatedPopups.begin(); it != g_relocatedPopups.end();) {
                if (!IsWindow(it->first) || now - it->second > 30000) it = g_relocatedPopups.erase(it);
                else ++it;
            }
        }
        if (g_ignoredCursorPopups.size() > 64) {
            for (auto it = g_ignoredCursorPopups.begin(); it != g_ignoredCursorPopups.end();) {
                if (!IsWindow(it->first) || now - it->second > 15000) it = g_ignoredCursorPopups.erase(it);
                else ++it;
            }
        }
        auto igIt = g_ignoredCursorPopups.find(hwnd);
        if (igIt != g_ignoredCursorPopups.end() && now - igIt->second < 8000) {
            return false;
        }

        auto relIt = g_relocatedPopups.find(hwnd);
        // Item 10A 修复：对 QQ/TIM 使用更长重触发冷却（8s/12s），防止同一辅助/预览浮窗反复重显刷爆红点角标；
        // 微信 ToastWnd 等则维持 2.4s 冷却确保连续新消息不漏报。
        const ULONGLONG rearmCooldownMs =
            isQqProc ? ((event == EVENT_OBJECT_SHOW) ? 8000ULL : 12000ULL)
                     : ((event == EVENT_OBJECT_SHOW) ? 2400ULL : 5500ULL);
        if (relIt == g_relocatedPopups.end() || now - relIt->second > rearmCooldownMs) {
            // 首次出现时若鼠标就在该弹窗附近（如用户主动右击托盘图标弹出的自绘菜单），绝不移动！
            POINT pt{};
            if (GetCursorPos(&pt)) {
                const int pad = static_cast<int>(56 * s);
                if (pt.x >= rc.left - pad && pt.x <= rc.right + pad &&
                    pt.y >= rc.top - pad && pt.y <= rc.bottom + pad) {
                    g_ignoredCursorPopups[hwnd] = now;
                    return false;
                }
            }
            g_relocatedPopups[hwnd] = now;
            firstReloc = true;
        } else if (event == EVENT_OBJECT_LOCATIONCHANGE && now - relIt->second > 1800) {
            // 超过 1.8 秒后的位置变动可能是用户手动拖动，不再干预
            return false;
        }
    }

    const int targetX = mi.rcMonitor.right - w - static_cast<int>(std::lround(14.0f * s));
    const int topOffsetDip = g_menuBarTopOffset.load() ? 36 : 14;
    const int targetY = mi.rcMonitor.top + static_cast<int>(std::lround(topOffsetDip * s));

    SetWindowPos(hwnd, HWND_TOPMOST, targetX, targetY, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);

    // Item 23：QQ/TIM 未读角标严格以真实 WPN Toast 通知与经去重门控的会话闪烁为准，不再由右下角窗口位置变动盲目递增计数！
    if (firstReloc && !isQqProc && g_toastNotifyHwnd && g_attentionNotifyMsg != 0) {
        PostMessageW(g_toastNotifyHwnd, g_attentionNotifyMsg, static_cast<WPARAM>(pid),
                     reinterpret_cast<LPARAM>(hwnd));
    }
    return true;
}

struct WinSqliteApi {
    using sqlite3 = void;
    using sqlite3_stmt = void;
    using FnOpenV2 = int(__cdecl*)(const char*, sqlite3**, int, const char*);
    using FnClose = int(__cdecl*)(sqlite3*);
    using FnPrepareV2 = int(__cdecl*)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    using FnStep = int(__cdecl*)(sqlite3_stmt*);
    using FnFinalize = int(__cdecl*)(sqlite3_stmt*);
    using FnColInt64 = int64_t(__cdecl*)(sqlite3_stmt*, int);
    using FnColText = const unsigned char*(__cdecl*)(sqlite3_stmt*, int);
    using FnColBytes = int(__cdecl*)(sqlite3_stmt*, int);
    using FnColBlob = const void*(__cdecl*)(sqlite3_stmt*, int);

    HMODULE mod = nullptr;
    FnOpenV2 open_v2 = nullptr;
    FnClose close = nullptr;
    FnPrepareV2 prepare_v2 = nullptr;
    FnStep step = nullptr;
    FnFinalize finalize = nullptr;
    FnColInt64 column_int64 = nullptr;
    FnColText column_text = nullptr;
    FnColBytes column_bytes = nullptr;
    FnColBlob column_blob = nullptr;

    bool Load() {
        if (mod) return true;
        mod = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return false;
        open_v2 = reinterpret_cast<FnOpenV2>(GetProcAddress(mod, "sqlite3_open_v2"));
        close = reinterpret_cast<FnClose>(GetProcAddress(mod, "sqlite3_close"));
        prepare_v2 = reinterpret_cast<FnPrepareV2>(GetProcAddress(mod, "sqlite3_prepare_v2"));
        step = reinterpret_cast<FnStep>(GetProcAddress(mod, "sqlite3_step"));
        finalize = reinterpret_cast<FnFinalize>(GetProcAddress(mod, "sqlite3_finalize"));
        column_int64 = reinterpret_cast<FnColInt64>(GetProcAddress(mod, "sqlite3_column_int64"));
        column_text = reinterpret_cast<FnColText>(GetProcAddress(mod, "sqlite3_column_text"));
        column_bytes = reinterpret_cast<FnColBytes>(GetProcAddress(mod, "sqlite3_column_bytes"));
        column_blob = reinterpret_cast<FnColBlob>(GetProcAddress(mod, "sqlite3_column_blob"));
        if (!(open_v2 && close && prepare_v2 && step && finalize && column_int64 && column_text &&
              column_bytes && column_blob)) {
            FreeLibrary(mod);
            mod = nullptr;
            open_v2 = nullptr;
            close = nullptr;
            prepare_v2 = nullptr;
            step = nullptr;
            finalize = nullptr;
            column_int64 = nullptr;
            column_text = nullptr;
            column_bytes = nullptr;
            column_blob = nullptr;
            return false;
        }
        return true;
    }
};

std::wstring UnescapeXml(std::wstring s) {
    auto replaceAll = [&](const wchar_t* from, const wchar_t* to) {
        size_t pos = 0;
        const size_t flen = wcslen(from);
        const size_t tlen = wcslen(to);
        while ((pos = s.find(from, pos)) != std::wstring::npos) {
            s.replace(pos, flen, to);
            pos += tlen;
        }
    };
    replaceAll(L"&lt;", L"<");
    replaceAll(L"&gt;", L">");
    replaceAll(L"&quot;", L"\"");
    replaceAll(L"&apos;", L"'");
    replaceAll(L"&amp;", L"&");
    return s;
}

std::wstring FormatFileTimeShort(int64_t fileTime) {
    if (fileTime <= 0) return L"刚刚";
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(static_cast<uint64_t>(fileTime) & 0xFFFFFFFFull);
    ft.dwHighDateTime = static_cast<DWORD>(static_cast<uint64_t>(fileTime) >> 32);
    FILETIME localFt{};
    SYSTEMTIME st{}, now{};
    if (!FileTimeToLocalFileTime(&ft, &localFt) || !FileTimeToSystemTime(&localFt, &st)) return L"刚刚";
    GetLocalTime(&now);
    wchar_t buf[32]{};
    if (st.wYear == now.wYear && st.wMonth == now.wMonth && st.wDay == now.wDay) {
        swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
    } else {
        swprintf_s(buf, L"%u/%u %02u:%02u", st.wMonth, st.wDay, st.wHour, st.wMinute);
    }
    return buf;
}

std::wstring FriendlyHandlerName(const std::wstring& primaryId) {
    if (primaryId.empty()) return L"系统通知";
    std::wstring s = primaryId;
    if (const size_t excl = s.find(L'!'); excl != std::wstring::npos) s = s.substr(0, excl);
    if (const size_t slash = s.find_last_of(L"\\/"); slash != std::wstring::npos) s = s.substr(slash + 1);
    if (const size_t under = s.find(L'_'); under != std::wstring::npos && under > 4) s = s.substr(0, under);
    if (s.rfind(L"electron.app.", 0) == 0 && s.size() > 13) s = s.substr(13);
    if (s.rfind(L"Microsoft.", 0) == 0 && s.size() > 10) s = s.substr(10);
    if (s.rfind(L"Windows.SystemToast.", 0) == 0 && s.size() > 20) s = s.substr(20);
    if (_wcsicmp(s.c_str(), L"SecurityAndMaintenance") == 0) return L"安全与维护";
    if (_wcsicmp(s.c_str(), L"WindowsUpdate") == 0) return L"Windows 更新";
    if (_wcsicmp(s.c_str(), L"ScreenSketch") == 0) return L"截图工具";
    if (_wcsicmp(s.c_str(), L"Explorer") == 0) return L"访达";
    if (_wcsicmp(s.c_str(), L"com.google.gemini.windows") == 0) return L"Gemini";
    if (_wcsicmp(s.c_str(), L"com.bytedance.douyin.desktop") == 0) return L"抖音";
    return s.empty() ? L"系统通知" : s;
}

std::mutex g_winrtLogoCacheMutex;
std::unordered_map<std::wstring, std::shared_ptr<IconBitmap>> g_winrtLogoCache;

std::wstring NormalizeLocalImageUri(std::wstring raw) {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t' || raw.front() == L'\r' || raw.front() == L'\n')) {
        raw.erase(raw.begin());
    }
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t' || raw.back() == L'\r' || raw.back() == L'\n')) {
        raw.pop_back();
    }
    if (raw.empty()) return {};
    const std::wstring low = AppResolver::NormalizeLower(raw);
    if (low.rfind(L"http://", 0) == 0 || low.rfind(L"https://", 0) == 0 ||
        low.rfind(L"ms-appx://", 0) == 0 || low.rfind(L"ms-appdata://", 0) == 0 ||
        low.rfind(L"ms-resource:", 0) == 0) {
        return {};
    }
    if (low.rfind(L"file:///", 0) == 0) {
        raw = raw.substr(8);
    } else if (low.rfind(L"file://", 0) == 0) {
        raw = raw.substr(7);
    }
    // 先剥离查询串（例如 ?scale=100）
    if (const size_t q = raw.find(L'?'); q != std::wstring::npos) {
        raw.resize(q);
    }
    // 先转 UTF-8 字节串，再解码 %XX 字节序列并用 MultiByteToWideChar(CP_UTF8) 还原中文路径（严禁逐字节强转 wchar_t）
    const std::string utf8Raw = Str::ToUtf8(raw);
    std::string decodedBytes;
    decodedBytes.reserve(utf8Raw.size());
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < utf8Raw.size(); ++i) {
        if (utf8Raw[i] == '%' && i + 2 < utf8Raw.size()) {
            const int hi = hexVal(utf8Raw[i + 1]);
            const int lo = hexVal(utf8Raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decodedBytes.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decodedBytes.push_back(utf8Raw[i] == '/' ? '\\' : utf8Raw[i]);
    }
    if (decodedBytes.empty()) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, decodedBytes.data(),
                                   static_cast<int>(decodedBytes.size()), nullptr, 0);
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (wlen <= 0) {
        flags = 0;
        wlen = MultiByteToWideChar(CP_UTF8, 0, decodedBytes.data(),
                                   static_cast<int>(decodedBytes.size()), nullptr, 0);
    }
    if (wlen <= 0) return {};
    std::wstring decoded(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, flags, decodedBytes.data(), static_cast<int>(decodedBytes.size()),
                        decoded.data(), wlen);
    for (wchar_t& ch : decoded) {
        if (ch == L'/') ch = L'\\';
    }
    return decoded;
}

std::wstring ExtractXmlAttrValue(const std::wstring& tag, const wchar_t* attrName) {
    const std::wstring lowTag = AppResolver::NormalizeLower(tag);
    const std::wstring needle = AppResolver::NormalizeLower(attrName) + L"=";
    const size_t pos = lowTag.find(needle);
    if (pos == std::wstring::npos) return {};
    size_t valStart = pos + needle.size();
    while (valStart < tag.size() && (tag[valStart] == L' ' || tag[valStart] == L'\t')) ++valStart;
    if (valStart >= tag.size()) return {};
    const wchar_t quote = tag[valStart];
    if (quote != L'"' && quote != L'\'') return {};
    ++valStart;
    const size_t valEnd = tag.find(quote, valStart);
    if (valEnd == std::wstring::npos) return {};
    return UnescapeXml(tag.substr(valStart, valEnd - valStart));
}

bool TryReadWinRtNotifications(std::vector<SystemNotificationItem>& out) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    (void)fixture_boundary::BlockExternal();
    return false;
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    try {
        const auto listener = wunm::UserNotificationListener::Current();
        if (!listener) return false;
        const auto status = listener.GetAccessStatus();
        if (status != wunm::UserNotificationListenerAccessStatus::Allowed) return false;

        const auto list = listener.GetNotificationsAsync(wun::NotificationKinds::Toast).get();
        if (!list) return false;
        for (const auto& n : list) {
            SystemNotificationItem item;
            item.winrtId = n.Id();
            item.id = 0x100000000ull | static_cast<uint64_t>(n.Id());
            if (const auto app = n.AppInfo()) {
                item.appId = std::wstring(app.AppUserModelId());
                if (const auto disp = app.DisplayInfo()) {
                    item.appName = std::wstring(disp.DisplayName());
                    const std::wstring cacheKey =
                        !item.appId.empty() ? AppResolver::NormalizeLower(item.appId)
                                            : AppResolver::NormalizeLower(item.appName);
                    if (!cacheKey.empty()) {
                        std::shared_ptr<IconBitmap> cached;
                        bool found = false;
                        {
                            std::lock_guard<std::mutex> lk(g_winrtLogoCacheMutex);
                            if (auto it = g_winrtLogoCache.find(cacheKey); it != g_winrtLogoCache.end()) {
                                cached = it->second;
                                found = true;
                            }
                        }
                        if (!found) {
                            try {
                                const auto logoRef = disp.GetLogo({96.0f, 96.0f});
                                IconBitmap decoded = DecodeLogoStreamRefToIcon(logoRef);
                                if (!decoded.Empty()) {
                                    cached = std::make_shared<IconBitmap>(std::move(decoded));
                                }
                            } catch (...) {
                            }
                            std::lock_guard<std::mutex> lk(g_winrtLogoCacheMutex);
                            if (g_winrtLogoCache.size() > 96) g_winrtLogoCache.clear();
                            g_winrtLogoCache[cacheKey] = cached;
                        }
                        if (cached && !cached->Empty()) {
                            item.preloadedIcon = std::move(cached);
                        }
                    }
                }
            }
            if (item.appName.empty()) item.appName = L"系统通知";
            item.arrivalFileTime = n.CreationTime().time_since_epoch().count();
            item.timeText = FormatFileTimeShort(item.arrivalFileTime);

            if (const auto notif = n.Notification()) {
                if (const auto visual = notif.Visual()) {
                    if (const auto binding = visual.GetBinding(wun::KnownNotificationBindings::ToastGeneric())) {
                        const auto texts = binding.GetTextElements();
                        for (uint32_t i = 0; i < texts.Size(); ++i) {
                            const std::wstring t(texts.GetAt(i).Text());
                            if (t.empty()) continue;
                            if (item.title.empty()) item.title = t;
                            else {
                                if (!item.body.empty()) item.body += L" · ";
                                item.body += t;
                            }
                        }
                    }
                }
            }
            if (!item.title.empty() || !item.body.empty()) {
                out.push_back(std::move(item));
            }
        }
        notif_layout::SortNotificationsNewestFirst(out);
        return true;
    } catch (...) {
        return false;
    }
#endif
}

ULONGLONG ComputeWpnDatabaseStamp() {
    const std::wstring localApp = Str::KnownFolder(FOLDERID_LocalAppData);
    if (localApp.empty()) return 0;

    auto readStamp = [](const std::wstring& path) -> ULONGLONG {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
        const ULONGLONG ft = (static_cast<ULONGLONG>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                             fad.ftLastWriteTime.dwLowDateTime;
        const ULONGLONG sz = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        return ft ^ (sz * 2654435761ull);
    };

    const std::wstring base = localApp + L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
    ULONGLONG stamp = readStamp(base) ^ (readStamp(base + L"-wal") << 1);

    HANDLE hShm = CreateFileW((base + L"-shm").c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hShm != INVALID_HANDLE_VALUE) {
        uint64_t shmHdr[12]{};
        DWORD got = 0;
        if (ReadFile(hShm, shmHdr, sizeof(shmHdr), &got, nullptr) && got >= 48) {
            for (size_t i = 0; i < got / sizeof(uint64_t); ++i) {
                stamp ^= (shmHdr[i] + 0x9E3779B97F4A7C15ull + (stamp << 6) + (stamp >> 2));
            }
        }
        CloseHandle(hShm);
    }
    return stamp;
}

void RecordDismissedFifo(std::unordered_set<uint64_t>& setRef, std::deque<uint64_t>& orderRef, uint64_t val,
                         size_t maxEntries) {
    if (val == 0) return;
    if (setRef.insert(val).second) {
        orderRef.push_back(val);
        while (orderRef.size() > maxEntries) {
            const uint64_t oldest = orderRef.front();
            orderRef.pop_front();
            setRef.erase(oldest);
        }
    }
}

void ReadWpnDatabaseFallback(std::vector<SystemNotificationItem>& out) {
    // 仅当 wpndatabase.db / -wal / -shm 真实变更时才执行磁盘快照拷贝与 SQLite 解析，彻底消除 SSD 写放大！
    static std::mutex s_cacheMutex;
    static ULONGLONG s_cachedStamp = 0;
    static std::vector<SystemNotificationItem> s_cachedRows;
    const ULONGLONG curStamp = ComputeWpnDatabaseStamp();
    if (curStamp != 0) {
        std::lock_guard<std::mutex> lk(s_cacheMutex);
        if (curStamp == s_cachedStamp) {
            out = s_cachedRows;
            return;
        }
    }

    static WinSqliteApi sq;
    if (!sq.Load()) return;

    const std::wstring localApp = Str::KnownFolder(FOLDERID_LocalAppData);
    if (localApp.empty()) return;
    const std::wstring srcDb = localApp + L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
    if (GetFileAttributesW(srcDb.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(ARRAYSIZE(tmpDir), tmpDir);
    static std::atomic<uint64_t> s_wpnSnapSeq{0};
    const uint64_t snapSeq = s_wpnSnapSeq.fetch_add(1, std::memory_order_relaxed);
    const std::wstring snapDb =
        std::wstring(tmpDir) + L"macdock_wpn_snap_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
        std::to_wstring(GetCurrentThreadId()) + L"_" + std::to_wstring(snapSeq) + L".db";
    const std::wstring snapWal = snapDb + L"-wal";
    const std::wstring snapShm = snapDb + L"-shm";
    if (!CopyFileW(srcDb.c_str(), snapDb.c_str(), FALSE)) return;
    CopyFileW((srcDb + L"-wal").c_str(), snapWal.c_str(), FALSE);
    CopyFileW((srcDb + L"-shm").c_str(), snapShm.c_str(), FALSE);

    WinSqliteApi::sqlite3* db = nullptr;
    const std::string snapUtf8 = Str::ToUtf8(snapDb);
    // Item 11A 修复：优先以 SQLITE_OPEN_READONLY(1) 只读打开快照，避免杀软/竞争写锁导致整次拉取扑空！
    constexpr int kSqliteOpenReadOnly = 1;
    constexpr int kSqliteOpenReadWrite = 2;
    int openRc = sq.open_v2(snapUtf8.c_str(), &db, kSqliteOpenReadOnly, nullptr);
    if (openRc != 0 || !db) {
        if (db) {
            sq.close(db);
            db = nullptr;
        }
        openRc = sq.open_v2(snapUtf8.c_str(), &db, kSqliteOpenReadWrite, nullptr);
    }
    if (openRc == 0 && db) {
        constexpr int kSqliteRow = 100;

        // 可选预加载 HandlerAssets 图标路径映射（若当前系统版本无此表/列则静默跳过，绝不影响主查询）
        std::unordered_map<int64_t, std::wstring> handlerIcons;
        {
            const char* assetSql =
                "SELECT HandlerId, AssetValue FROM HandlerAssets "
                "WHERE AssetKey IN ('IconUri', 'Square44x44Logo', 'Logo') AND AssetValue IS NOT NULL;";
            WinSqliteApi::sqlite3_stmt* astmt = nullptr;
            if (sq.prepare_v2(db, assetSql, -1, &astmt, nullptr) == 0 && astmt) {
                while (sq.step(astmt) == kSqliteRow) {
                    const int64_t hid = sq.column_int64(astmt, 0);
                    const unsigned char* valUtf8 = sq.column_text(astmt, 1);
                    if (!valUtf8) continue;
                    const std::wstring localPath =
                        NormalizeLocalImageUri(Str::FromUtf8(reinterpret_cast<const char*>(valUtf8)));
                    if (!localPath.empty() && handlerIcons.find(hid) == handlerIcons.end()) {
                        handlerIcons[hid] = localPath;
                    }
                }
                sq.finalize(astmt);
            }
        }

        const char* sql =
            "SELECT n.Id, COALESCE(h.PrimaryId, ''), n.Payload, n.ArrivalTime, COALESCE(n.HandlerId, 0) "
            "FROM Notification n "
            "LEFT JOIN NotificationHandler h ON n.HandlerId = h.RecordId "
            "WHERE n.Type = 'toast' AND n.Payload IS NOT NULL "
            "ORDER BY n.ArrivalTime DESC LIMIT 40;";
        WinSqliteApi::sqlite3_stmt* stmt = nullptr;
        if (sq.prepare_v2(db, sql, -1, &stmt, nullptr) == 0 && stmt) {
            while (sq.step(stmt) == kSqliteRow) {
                const uint64_t rowId = static_cast<uint64_t>(sq.column_int64(stmt, 0));
                const unsigned char* appUtf8 = sq.column_text(stmt, 1);
                const void* payloadPtr = sq.column_blob(stmt, 2);
                const int payloadLen = sq.column_bytes(stmt, 2);
                const int64_t arrival = sq.column_int64(stmt, 3);
                const int64_t handlerId = sq.column_int64(stmt, 4);

                if (!payloadPtr || payloadLen <= 0) continue;
                const std::string payloadStr(static_cast<const char*>(payloadPtr),
                                             static_cast<size_t>(payloadLen));
                std::wstring title, body, launchUri, iconPath;
                NotificationFeed::ParseToastXml(Str::FromUtf8(payloadStr), title, body, &launchUri, &iconPath);
                if (title.empty() && body.empty()) continue;

                const std::wstring rawPrimary =
                    appUtf8 ? Str::FromUtf8(reinterpret_cast<const char*>(appUtf8)) : L"";
                SystemNotificationItem item;
                item.id = rowId;
                item.fromWpn = true;
                item.appId = rawPrimary;
                item.appName = FriendlyHandlerName(rawPrimary);
                item.iconPath = std::move(iconPath);
                if (item.iconPath.empty()) {
                    if (auto itH = handlerIcons.find(handlerId); itH != handlerIcons.end()) {
                        item.iconPath = itH->second;
                    }
                }
                item.title = std::move(title);
                item.body = std::move(body);
                item.launchUri = std::move(launchUri);
                item.declaredLaunch = !item.launchUri.empty();
                item.arrivalFileTime = arrival;
                item.timeText = FormatFileTimeShort(arrival);
                out.push_back(std::move(item));
            }
            sq.finalize(stmt);
        }
        sq.close(db);
    } else if (db) {
        sq.close(db);
    }

    DeleteFileW(snapDb.c_str());
    DeleteFileW(snapWal.c_str());
    DeleteFileW(snapShm.c_str());

    if (curStamp != 0) {
        std::lock_guard<std::mutex> lk(s_cacheMutex);
        s_cachedStamp = curStamp;
        s_cachedRows = out;
    }
}

void EnrichLaunchUrisFromWpnDatabase(std::vector<SystemNotificationItem>& items) {
    bool needsLookup = false;
    for (auto& it : items) {
        if ((it.launchUri.empty() || (it.iconPath.empty() && (!it.preloadedIcon || it.preloadedIcon->Empty()))) &&
            it.winrtId != 0) {
            needsLookup = true;
        }
    }
    if (!needsLookup) return;

    std::vector<SystemNotificationItem> dbRows;
    ReadWpnDatabaseFallback(dbRows);
    for (auto& it : items) {
        const bool needUri = it.launchUri.empty();
        const bool needIcon = it.iconPath.empty() && (!it.preloadedIcon || it.preloadedIcon->Empty());
        if (!needUri && !needIcon) continue;
        const SystemNotificationItem* match = nullptr;
        for (const auto& row : dbRows) {
            if (!notification_activation::SameNotification(it.winrtId, it.appId, row.id, row.appId) ||
                !SameNotificationEvent(it, row) || !SameNotificationOrigin(it, row)) continue;
            if (match) {
                match = nullptr; // ambiguous payloads must not substitute a different action
                break;
            }
            match = &row;
        }
        if (!match) continue;
        if (needUri && match->declaredLaunch && !match->launchUri.empty()) {
            it.launchUri = match->launchUri;
            it.declaredLaunch = true;
        }
        if (needIcon && !match->iconPath.empty()) it.iconPath = match->iconPath;
    }
}

}  // namespace

void NotificationFeed::ParseToastXml(const std::wstring& xml, std::wstring& outTitle,
                                     std::wstring& outBody, std::wstring* outLaunchUri,
                                     std::wstring* outImagePath) {
    outTitle.clear();
    outBody.clear();
    if (outLaunchUri) {
        *outLaunchUri = notification_activation::DeclaredToastUri(xml);
    }
    if (outImagePath) {
        outImagePath->clear();
        std::wstring firstLocalImg;
        size_t ipos = 0;
        while (ipos < xml.size()) {
            const size_t open = xml.find(L"<image", ipos);
            if (open == std::wstring::npos) break;
            const size_t gt = xml.find(L'>', open);
            if (gt == std::wstring::npos) break;
            const std::wstring tag = xml.substr(open, gt - open + 1);
            const std::wstring src = NormalizeLocalImageUri(ExtractXmlAttrValue(tag, L"src"));
            if (!src.empty()) {
                const std::wstring placement =
                    AppResolver::NormalizeLower(ExtractXmlAttrValue(tag, L"placement"));
                if (placement == L"applogooverride") {
                    *outImagePath = src;
                    break;
                }
                if (firstLocalImg.empty()) {
                    firstLocalImg = src;
                }
            }
            ipos = gt + 1;
        }
        if (outImagePath->empty() && !firstLocalImg.empty()) {
            *outImagePath = std::move(firstLocalImg);
        }
    }
    // Item 11A 强化：大小写无关解析 <text> / </text>，剥离 <![CDATA[...]]>，并跳过 placement="attribution" 归属副标
    std::wstring xmlLow = xml;
    std::transform(xmlLow.begin(), xmlLow.end(), xmlLow.begin(), ::towlower);
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t open = xmlLow.find(L"<text", pos);
        if (open == std::wstring::npos) break;
        const size_t afterTag = open + 5;
        if (afterTag < xmlLow.size() && xmlLow[afterTag] != L'>' && xmlLow[afterTag] != L' ' &&
            xmlLow[afterTag] != L'\t' && xmlLow[afterTag] != L'\r' && xmlLow[afterTag] != L'\n' &&
            xmlLow[afterTag] != L'/') {
            pos = afterTag;
            continue;
        }
        const size_t gt = xml.find(L'>', open);
        if (gt == std::wstring::npos) break;
        if (gt > open && xml[gt - 1] == L'/') {
            pos = gt + 1;
            continue;
        }
        const std::wstring openTag = xml.substr(open, gt - open + 1);
        const std::wstring placement = AppResolver::NormalizeLower(ExtractXmlAttrValue(openTag, L"placement"));
        const size_t close = xmlLow.find(L"</text>", gt + 1);
        if (close == std::wstring::npos) break;
        pos = close + 7;
        if (placement == L"attribution") continue;

        std::wstring inner = xml.substr(gt + 1, close - gt - 1);
        if (inner.size() >= 12 && inner.rfind(L"<![CDATA[", 0) == 0 &&
            inner.compare(inner.size() - 3, 3, L"]]>") == 0) {
            inner = inner.substr(9, inner.size() - 12);
        }
        std::wstring val = UnescapeXml(inner);
        while (!val.empty() && (val.front() == L' ' || val.front() == L'\r' || val.front() == L'\n')) {
            val.erase(val.begin());
        }
        while (!val.empty() && (val.back() == L' ' || val.back() == L'\r' || val.back() == L'\n')) {
            val.pop_back();
        }
        if (!val.empty()) {
            if (outTitle.empty()) {
                outTitle = std::move(val);
            } else {
                if (!outBody.empty()) outBody += L" · ";
                outBody += val;
            }
        }
    }
}

static bool IsVisibleWeChatCard(HWND hwnd, DWORD pid) {
    DWORD owner = 0;
    if (!pid || !GetWindowThreadProcessId(hwnd, &owner) || owner != pid ||
        !IsWindowVisible(hwnd) || GetForegroundWindow() == hwnd) return false;
    wchar_t cls[96]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return false;
    const bool passive = (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_POPUP) != 0 &&
                         (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0;
    if (!message_preview::IsCard(cls, passive)) return false;
    const auto name = Str::ToLower(workarea_logic::QueryProcessExeNameSafe(pid));
    return name == L"weixin.exe" || name == L"wechat.exe";
}

bool NotificationFeed::QueueWeChatPopup(HWND hwnd, DWORD pid) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return false;
#else
    if (!m_state) return false;
    if (!IsVisibleWeChatCard(hwnd, pid)) return false;
    const auto state = m_state;
    const auto now = GetTickCount64();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->shuttingDown.load()) return false;
    if (state->lastPopup == hwnd && now - state->lastPopupTick < 650) return true;
    state->lastPopup = hwnd;
    state->lastPopupTick = now;
    if (state->popups.size() >= 8) state->popups.pop_front();
    state->popups.push_back({hwnd, pid, now, CurrentSystemFileTime()});
    if (!state->popupWorker) {
        state->popupWorker = true;
        try {
            std::thread([state]() {
                try { PopupWorker(state); }
                catch (...) {
                    std::lock_guard<std::mutex> guard(state->mutex);
                    state->popupWorker = false;
                }
            }).detach();
        } catch (...) {
            state->popupWorker = false;
            state->popups.clear();
            return false;
        }
    }
    return true;
#endif
}

void NotificationFeed::PopupWorker(const std::shared_ptr<SharedState>& state) {
    for (;;) {
        SharedState::Popup card{};
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->shuttingDown.load() || state->popups.empty()) {
                state->popupWorker = false;
                return;
            }
            card = state->popups.front();
            state->popups.pop_front();
        }
        if (GetTickCount64() - card.tick > 2000) continue;
        SystemNotificationItem item;
        item.appName = L"微信";
        item.appId = L"wechat";
        item.arrivalFileTime = card.arrival;
        item.id = static_cast<uint64_t>(card.arrival);
        item.fromPopup = true;
        for (const DWORD delay : {45u, 105u, 210u}) {
            Sleep(delay);
            if (state->shuttingDown.load() || !IsVisibleWeChatCard(card.hwnd, card.pid)) break;
            std::wstring title, body;
            if (!message_preview::ReadVisibleCard(card.hwnd, title, body)) continue;
            if (!IsVisibleWeChatCard(card.hwnd, card.pid)) break;
            item.title = title;
            item.body = body;
            if (!title.empty()) break;  // 首次只有一行时，等待正文控件加载。
        }
        if (GetTickCount64() - card.tick > 3000) continue;
        if (item.title.empty()) item.title = L"微信";
        if (item.body.empty()) item.body = L"微信未提供消息预览，点击查看";
        std::lock_guard<std::mutex> lock(state->mutex);
        state->clearedBeforeFileTime = ValidNotificationClearTime(
            state->clearedBeforeFileTime, CurrentSystemFileTime());
        if (state->shuttingDown.load() || card.arrival <= state->clearedBeforeFileTime ||
            notif_layout::MatchesMutedNotificationApp(item.appName, item.appId, L"", state->mutedApps)) continue;
        if (state->pendingBanners.size() >= 64) state->pendingBanners.pop_front();
        state->pendingBanners.push_back(std::move(item));
        if (state->notifyHwnd && state->notifyMsg) PostMessageW(state->notifyHwnd, state->notifyMsg, 2, 0);
    }
}

uint64_t NotificationFeed::AllocateLocalId() { return NextLocalHistoryId(); }

NotificationFeed::NotificationFeed() {
#ifdef MACDOCK_INTERNAL_VERIFY
    ++s_defaultStarts;
    if (GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", nullptr, 0)) return;
#endif
    m_state = std::make_shared<SharedState>();
    bool legacy = false;
    LoadPersistedDismissed(m_state->dismissedIds, m_state->dismissedFingerprints,
                           m_state->clearedBeforeFileTime, legacy);
    m_state->clearedBeforeFileTime = ValidNotificationClearTime(
        m_state->clearedBeforeFileTime, CurrentSystemFileTime());
    LoadPersistedHistory(m_state->historyItems);
    for (auto it = m_state->historyItems.begin(); it != m_state->historyItems.end();) {
        if (notif_layout::ShouldSuppressNotification(legacy ? it->id : NotificationDismissId(*it),
                                                     legacy ? LegacyFingerprint(*it) : ItemFingerprint(*it), it->arrivalFileTime,
                                                     m_state->dismissedIds, m_state->dismissedFingerprints,
                                                     m_state->clearedBeforeFileTime)) {
            it = m_state->historyItems.erase(it);
        } else {
            ++it;
        }
    }
    if (legacy) {
        // Old labels can filter the old history once. They cannot be treated as
        // proof of ownership of a newly observed live notification.
        m_state->dismissedIds.clear();
        m_state->dismissedFingerprints.clear();
    }
    for (uint64_t id : m_state->dismissedIds) m_state->dismissedIdOrder.push_back(id);
    for (uint64_t fp : m_state->dismissedFingerprints) m_state->dismissedFpOrder.push_back(fp);
}

NotificationFeed::~NotificationFeed() {
    if (!m_state) return;
    ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0, 0);
    if (m_state) m_state->shuttingDown.store(true);
}

void CALLBACK NotificationFeed::ToastWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject,
                                                  LONG idChild, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;
    if (event != EVENT_OBJECT_SHOW && event != EVENT_OBJECT_CREATE &&
        event != EVENT_OBJECT_LOCATIONCHANGE && event != EVENT_OBJECT_UNCLOAKED) {
        return;
    }

    if (g_suppressNative.load() && IsWindowsNativeToastPopup(hwnd)) {
        HideNativeToastHwnd(hwnd);
        return;
    }

    // 多聊天窗口物理抖动监测（微信拍一拍 / 抖动消息 / QQ 抖一抖）：零阻塞，仅在确认 4 次高频往返抖动后校验进程
    if (event == EVENT_OBJECT_LOCATIONCHANGE && g_toastNotifyHwnd && g_shakeAlertMsg != 0 &&
        IsWindowVisible(hwnd) && !IsIconic(hwnd) && !IsZoomed(hwnd)) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            const bool mouseDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            const uint64_t nowMs = GetTickCount64();
            bool shook = false;
            {
                std::lock_guard<std::mutex> lk(g_shakeMutex);
                if (g_shakeStates.size() > 64) {
                    for (auto it = g_shakeStates.begin(); it != g_shakeStates.end();) {
                        if (!IsWindow(it->first) || nowMs - it->second.lastTickMs > 60000) {
                            it = g_shakeStates.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                shook = notif_layout::FeedWindowShakeSample(
                    g_shakeStates[hwnd], rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, nowMs,
                    mouseDown);
            }
            if (shook) {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid != 0 && pid != GetCurrentProcessId()) {
                    bool isChatApp = false;
                    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                        wchar_t exePath[MAX_PATH * 2]{};
                        DWORD sz = ARRAYSIZE(exePath);
                        if (QueryFullProcessImageNameW(hp, 0, exePath, &sz) && sz > 0) {
                            std::wstring low(exePath, sz);
                            std::transform(low.begin(), low.end(), low.begin(), ::towlower);
                            // Item 10C 修复：移除 qq.exe/tim.exe 的原始位置微动检测（NTQQ 拖动/吸附/DPI重排极易引发假红点风暴）
                            if (notif_layout::IsWeChatProcessPath(low) ||
                                low.find(L"feishu.exe") != std::wstring::npos ||
                                low.find(L"dingtalk.exe") != std::wstring::npos) {
                                isChatApp = true;
                            }
                        }
                        CloseHandle(hp);
                    }
                    if (isChatApp) {
                        PostMessageW(g_toastNotifyHwnd, g_shakeAlertMsg, static_cast<WPARAM>(pid),
                                     reinterpret_cast<LPARAM>(hwnd));
                    }
                }
            }
        }
    }

    if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED ||
        event == EVENT_OBJECT_LOCATIONCHANGE) {
        TryRelocateThirdPartyBottomRightPopup(hwnd, event);
    }
}

bool NotificationFeed::SuppressVisibleNativeToasts() {
    if (!m_state) return false;
    if (!m_suppressionEnabled) return false;
    bool suppressed = false;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(hwnd)) return TRUE;
            if (g_suppressNative.load() && IsWindowsNativeToastPopup(hwnd)) {
                HideNativeToastHwnd(hwnd);
                *reinterpret_cast<bool*>(lp) = true;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&suppressed));
    return suppressed;
}

bool NotificationFeed::PollWpnFileChanged() {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return false;
#else
    if (!m_state) return false;
    const ULONGLONG stamp = ComputeWpnDatabaseStamp();
    if (stamp == 0) return false;
    if (m_lastWpnStamp == 0) {
        m_lastWpnStamp = stamp;
        return false;
    }
    if (stamp != m_lastWpnStamp) {
        m_lastWpnStamp = stamp;
        return true;
    }
    return false;
#endif
}

void NotificationFeed::ConfigureNativeToastSuppression(bool enabled, HWND notifyHwnd, UINT notifyMsg,
                                                       bool relocateThirdParty, bool menuBarVisible,
                                                       UINT attentionMsg, UINT shakeAlertMsg) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return;
#else
    if (!m_state) return;
    m_suppressionEnabled = enabled;
    g_suppressNative.store(enabled);
    g_relocateThirdParty.store(relocateThirdParty);
    g_menuBarTopOffset.store(menuBarVisible);
    g_toastNotifyHwnd = notifyHwnd;
    g_toastNotifyMsg = notifyMsg;
    g_attentionNotifyMsg = attentionMsg;
    g_shakeAlertMsg = shakeAlertMsg;
    if (m_state) {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        m_state->notifyHwnd = notifyHwnd;
        m_state->notifyMsg = notifyMsg;
    }

    if (!enabled && !relocateThirdParty && shakeAlertMsg == 0) {
        if (m_toastHook) {
            UnhookWinEvent(m_toastHook);
            m_toastHook = nullptr;
        }
        if (m_toastLocHook) {
            UnhookWinEvent(m_toastLocHook);
            m_toastLocHook = nullptr;
        }
        if (m_uncloakHook) {
            UnhookWinEvent(m_uncloakHook);
            m_uncloakHook = nullptr;
        }
        return;
    }
    // Item 15 核心修复：严禁注册跨越 0x8000..0x800C 的宽泛区间钩子！
    // 原先包含 EVENT_OBJECT_FOCUS / SELECTION / STATECHANGE / VALUECHANGE / NAMECHANGE 会强制
    // Microsoft Word 在按 Ctrl+P 打开 Backstage (FullpageUIHost / NetUIHWND) 时同步实例化庞大无障碍树并卡死在打印驱动查询！
    // 现精准拆分为 0x8000..0x8002 (CREATE..SHOW) 与单点 0x800B (LOCATIONCHANGE) 两个窄钩子。
    if (!m_toastHook) {
        m_toastHook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, nullptr,
                                      &NotificationFeed::ToastWinEventProc, 0, 0,
                                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    if ((relocateThirdParty || shakeAlertMsg != 0) && !m_toastLocHook) {
        m_toastLocHook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                                         &NotificationFeed::ToastWinEventProc, 0, 0,
                                         WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    } else if (!relocateThirdParty && shakeAlertMsg == 0 && m_toastLocHook) {
        UnhookWinEvent(m_toastLocHook);
        m_toastLocHook = nullptr;
    }
    if (!m_uncloakHook) {
        m_uncloakHook = SetWinEventHook(EVENT_OBJECT_UNCLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr,
                                        &NotificationFeed::ToastWinEventProc, 0, 0,
                                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    SuppressVisibleNativeToasts();
#endif
}

void NotificationFeed::RequestRefresh() {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return;
#else
    if (!m_state) return;
    m_state->refreshQueued.store(true);
    bool expected = false;
    if (!m_state->refreshing.compare_exchange_strong(expected, true)) return;

    auto state = m_state;
    auto persistGuard = AcquirePersistTaskGuard();
    std::thread([state, persistGuard = std::move(persistGuard)]() {
        ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
        try {
            for (;;) {
                while (state->refreshQueued.exchange(false) && !state->shuttingDown.load()) {
                    RefreshWorker(state);
                }
                state->refreshing.store(false);
                if (state->shuttingDown.load() || !state->refreshQueued.load()) {
                    break;
                }
                bool exp = false;
                if (!state->refreshing.compare_exchange_strong(exp, true)) {
                    break;
                }
            }
        } catch (...) {
            state->refreshing.store(false);
        }
    }).detach();
#endif
}

void NotificationFeed::RefreshWorker(const std::shared_ptr<SharedState>& state) {
    if (state->shuttingDown.load()) return;

    std::vector<SystemNotificationItem> fresh;
    if (!TryReadWinRtNotifications(fresh)) {
        ReadWpnDatabaseFallback(fresh);
    } else {
        EnrichLaunchUrisFromWpnDatabase(fresh);
    }

    if (state->shuttingDown.load()) return;
    HWND wakeHwnd = nullptr;
    UINT wakeMsg = 0;
    bool hasNewBanner = false;
    bool historyDirty = false;
    uint64_t historySeq = 0;
    std::deque<SystemNotificationItem> historyToSave;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->clearedBeforeFileTime = ValidNotificationClearTime(
            state->clearedBeforeFileTime, CurrentSystemFileTime());
        wakeHwnd = state->notifyHwnd;
        wakeMsg = state->notifyMsg;

        // 关键修复：先过滤已被用户单条清除、早于「全部清除」水位线或命中「按应用静默」黑名单的通知，再写入历史与活跃列表，彻底根治循环复活与静音穿透！
        auto recordSeenApp = [&](const std::wstring& appName) {
            if (appName.empty()) return;
            const std::wstring tok = notif_layout::NormalizeMuteAppToken(appName);
            if (tok.empty()) return;
            for (const auto& existing : state->seenAppNames) {
                if (notif_layout::NormalizeMuteAppToken(existing) == tok) return;
            }
            if (state->seenAppNames.size() < 48) {
                state->seenAppNames.push_back(appName);
            }
        };
        std::vector<SystemNotificationItem> activeSurvivors;
        activeSurvivors.reserve(fresh.size());
        for (auto& item : fresh) {
            recordSeenApp(item.appName);
            if (notif_layout::MatchesMutedNotificationApp(item.appName, item.appId, item.exePath,
                                                          state->mutedApps)) {
                state->seenIds.insert(NotificationCardId(item));
                continue;
            }
            const uint64_t fp = ItemFingerprint(item);
            if (notif_layout::ShouldSuppressNotification(NotificationDismissId(item), fp, item.arrivalFileTime,
                                                         state->dismissedIds, state->dismissedFingerprints,
                                                         state->clearedBeforeFileTime)) {
                state->seenIds.insert(NotificationCardId(item));
                continue;
            }
            activeSurvivors.push_back(std::move(item));
        }
        // Item 2：统一按到达时间戳降序（最新消息永远置顶），确保历史入库与活跃列表顺序完全一致
        notif_layout::SortNotificationsNewestFirst(activeSurvivors);

        for (auto it = activeSurvivors.rbegin(); it != activeSurvivors.rend(); ++it) {
            if (PushUniqueToHistoryFront(state->historyItems, *it)) {
                historyDirty = true;
            }
        }

        std::unordered_set<uint64_t> missingBody;
        for (const auto& previous : state->items) {
            if (previous.body.empty()) missingBody.insert(NotificationCardId(previous));
        }
        std::vector<SystemNotificationItem> filtered;
        filtered.reserve(activeSurvivors.size());
        for (auto& item : activeSurvivors) {
            const bool enriched = !item.body.empty() && missingBody.count(NotificationCardId(item)) != 0;
            if (state->initializedSeen && (enriched || state->seenIds.count(NotificationCardId(item)) == 0)) {
                auto& queue = state->pendingBanners;
                queue.erase(std::remove_if(queue.begin(), queue.end(),
                    [&](const auto& entry) { return SameNotificationRecord(entry, item); }), queue.end());
                if (queue.size() >= 64) queue.pop_front();
                state->pendingBanners.push_back(item);
                hasNewBanner = true;
            }
            state->seenIds.insert(NotificationCardId(item));
            filtered.push_back(std::move(item));
        }
        if (state->seenIds.size() > 4096) {
            state->seenIds.clear();
            for (const auto& item : filtered) state->seenIds.insert(NotificationCardId(item));
            for (const auto& item : state->historyItems) state->seenIds.insert(NotificationCardId(item));
        }
        state->initializedSeen = true;
        state->items = std::move(filtered);
        if (historyDirty) {
            historyToSave = state->historyItems;
            historySeq = g_historyPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
    }

    if (historyDirty) {
        SavePersistedHistory(historyToSave, historySeq);
    }

    if (hasNewBanner && wakeHwnd && IsWindow(wakeHwnd) && wakeMsg != 0) {
        PostMessageW(wakeHwnd, wakeMsg, 1, 0);
    }
}

std::vector<SystemNotificationItem> NotificationFeed::Items() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->items;
}

size_t NotificationFeed::UnreadCount() const {
    if (!m_state) return 0;
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->items.size();
}

bool NotificationFeed::PopNewBanner(SystemNotificationItem& outItem) {
    if (!m_state) return false;
    std::lock_guard<std::mutex> lock(m_state->mutex);
    if (m_state->pendingBanners.empty()) return false;
    outItem = std::move(m_state->pendingBanners.front());
    m_state->pendingBanners.pop_front();
    return true;
}

void NotificationFeed::Dismiss(const SystemNotificationItem& target) {
    if (!m_state || !target.id) return;
    uint32_t winrtId = 0;
    int64_t winrtTime = 0;
    std::wstring winrtApp;
    std::deque<SystemNotificationItem> histSnap;
    std::unordered_set<uint64_t> idsSnap;
    std::unordered_set<uint64_t> fpsSnap;
    int64_t clearedFtSnap = 0;
    uint64_t histSeq = 0;
    uint64_t dismissedSeq = 0;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        const auto selected = [&](const SystemNotificationItem& row) {
            return SameNotificationRecord(target, row);
        };
        auto& pending = m_state->pendingBanners;
        pending.erase(std::remove_if(pending.begin(), pending.end(), selected), pending.end());
        auto remember = [&](const SystemNotificationItem& row) {
            RecordDismissedFifo(m_state->dismissedIds, m_state->dismissedIdOrder,
                                NotificationDismissId(row), kMaxDismissedEntries);
            RecordDismissedFifo(m_state->dismissedFingerprints, m_state->dismissedFpOrder,
                                ItemFingerprint(row), kMaxDismissedEntries);
        };
        bool removed = false;
        for (auto it = m_state->items.begin(); it != m_state->items.end();) {
            if (!selected(*it)) { ++it; continue; }
            if (it->winrtId != 0) {
                winrtId = it->winrtId;
                winrtTime = it->arrivalFileTime;
                winrtApp = it->appId;
            }
            remember(*it);
            it = m_state->items.erase(it);
            removed = true;
        }
        for (auto it = m_state->historyItems.begin(); it != m_state->historyItems.end();) {
            if (!selected(*it)) { ++it; continue; }
            remember(*it);
            it = m_state->historyItems.erase(it);
            removed = true;
        }
        if (!removed) return; // A stale press must not suppress a future record.
        histSnap = m_state->historyItems;
        idsSnap = m_state->dismissedIds;
        fpsSnap = m_state->dismissedFingerprints;
        clearedFtSnap = m_state->clearedBeforeFileTime;
        histSeq = g_historyPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        dismissedSeq = g_dismissedPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    // 零阻塞后台落盘，通过单调版本号杜绝旧快照覆盖 ClearAll，且 RAII 守卫 WinRT apartment
    auto persistGuard = AcquirePersistTaskGuard();
    std::thread([histSnap = std::move(histSnap), idsSnap = std::move(idsSnap),
                 fpsSnap = std::move(fpsSnap), clearedFtSnap, winrtId, winrtTime, winrtApp = std::move(winrtApp), histSeq, dismissedSeq,
                 persistGuard = std::move(persistGuard)]() {
        ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
        SavePersistedHistory(histSnap, histSeq);
        SavePersistedDismissed(idsSnap, fpsSnap, clearedFtSnap, dismissedSeq);
#if !defined(MACDOCK_TEST_SOURCE_ROOT) && !defined(MACDOCK_INTERNAL_VERIFY)
        if (winrtId != 0) {
            try {
                if (const auto l = wunm::UserNotificationListener::Current()) {
                    RemoveNotificationIfCurrent(l, {winrtId, winrtTime, winrtApp});
                }
            } catch (...) {
                LOG(L"NotificationFeed: system item unavailable; dismissal was local only.");
            }
        }
#endif
    }).detach();
}

void NotificationFeed::ClearAll() {
    if (!m_state) return;
    std::vector<NotificationRemovalReceipt> systemRows;
    std::deque<SystemNotificationItem> emptyHist;
    std::unordered_set<uint64_t> idsSnap;
    std::unordered_set<uint64_t> fpsSnap;
    int64_t clearedFtSnap = 0;
    uint64_t histSeq = 0;
    uint64_t dismissedSeq = 0;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        const int64_t clickedAt = CurrentSystemFileTime();
        for (const auto& it : m_state->items) {
            RecordDismissedFifo(m_state->dismissedIds, m_state->dismissedIdOrder, NotificationDismissId(it), kMaxDismissedEntries);
            RecordDismissedFifo(m_state->dismissedFingerprints, m_state->dismissedFpOrder, ItemFingerprint(it),
                                kMaxDismissedEntries);
            if (it.winrtId && it.arrivalFileTime > 0)
                systemRows.push_back({it.winrtId, it.arrivalFileTime, it.appId});
        }
        for (const auto& it : m_state->historyItems) {
            RecordDismissedFifo(m_state->dismissedIds, m_state->dismissedIdOrder, NotificationDismissId(it), kMaxDismissedEntries);
            RecordDismissedFifo(m_state->dismissedFingerprints, m_state->dismissedFpOrder, ItemFingerprint(it),
                                kMaxDismissedEntries);
        }
        m_state->clearedBeforeFileTime = clickedAt;
        m_state->items.clear();
        m_state->historyItems.clear();
        m_state->pendingBanners.clear();
        m_state->popups.clear();

        idsSnap = m_state->dismissedIds;
        fpsSnap = m_state->dismissedFingerprints;
        clearedFtSnap = m_state->clearedBeforeFileTime;
        histSeq = g_historyPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        dismissedSeq = g_dismissedPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    auto persistGuard = AcquirePersistTaskGuard();
    std::thread([emptyHist = std::move(emptyHist), idsSnap = std::move(idsSnap),
                 fpsSnap = std::move(fpsSnap), clearedFtSnap, systemRows = std::move(systemRows), histSeq, dismissedSeq,
                 persistGuard = std::move(persistGuard)]() {
        ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
        SavePersistedHistory(emptyHist, histSeq);
        SavePersistedDismissed(idsSnap, fpsSnap, clearedFtSnap, dismissedSeq);
#if !defined(MACDOCK_TEST_SOURCE_ROOT) && !defined(MACDOCK_INTERNAL_VERIFY)
        if (!systemRows.empty()) {
            try {
                if (const auto l = wunm::UserNotificationListener::Current()) {
                    bool partial = false;
                    for (const auto& receipt : systemRows) {
                        try {
                            RemoveNotificationIfCurrent(l, receipt);
                        } catch (...) {
                            partial = true; // one vanished row cannot block the other receipts
                        }
                    }
                    if (partial) LOG(L"NotificationFeed: some system entries were unavailable.");
                }
            } catch (...) {
                LOG(L"NotificationFeed: system listener unavailable; cleared local snapshot only.");
            }
        }
#endif
    }).detach();
}

void NotificationFeed::SetMutedApps(const std::vector<std::wstring>& mutedApps) {
    if (!m_state) return;
    std::deque<SystemNotificationItem> histSnap;
    bool historyChanged = false;
    uint64_t histSeq = 0;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->mutedApps = mutedApps;
        if (!mutedApps.empty()) {
            auto isMuted = [&](const SystemNotificationItem& it) {
                return notif_layout::MatchesMutedNotificationApp(it.appName, it.appId, it.exePath,
                                                                 m_state->mutedApps);
            };
            m_state->items.erase(std::remove_if(m_state->items.begin(), m_state->items.end(), isMuted),
                                 m_state->items.end());
            m_state->pendingBanners.erase(
                std::remove_if(m_state->pendingBanners.begin(), m_state->pendingBanners.end(), isMuted),
                m_state->pendingBanners.end());
            const size_t beforeHist = m_state->historyItems.size();
            m_state->historyItems.erase(
                std::remove_if(m_state->historyItems.begin(), m_state->historyItems.end(), isMuted),
                m_state->historyItems.end());
            if (m_state->historyItems.size() != beforeHist) {
                historyChanged = true;
                histSnap = m_state->historyItems;
                histSeq = g_historyPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
            }
        }
    }
    if (historyChanged) {
        auto persistGuard = AcquirePersistTaskGuard();
        std::thread([histSnap = std::move(histSnap), histSeq, persistGuard = std::move(persistGuard)]() {
            ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
            SavePersistedHistory(histSnap, histSeq);
        }).detach();
    }
}

std::vector<std::wstring> NotificationFeed::KnownAppNames() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    std::vector<std::wstring> out;
    auto pushUnique = [&](const std::wstring& name) {
        if (name.empty()) return;
        const std::wstring tok = notif_layout::NormalizeMuteAppToken(name);
        if (tok.empty()) return;
        for (const auto& existing : out) {
            if (notif_layout::NormalizeMuteAppToken(existing) == tok) return;
        }
        out.push_back(name);
    };
    for (const auto& it : m_state->items) pushUnique(it.appName);
    for (const auto& it : m_state->historyItems) pushUnique(it.appName);
    for (const auto& s : m_state->seenAppNames) pushUnique(s);
    return out;
}

void NotificationFeed::RecordHistoryItem(const SystemNotificationItem& item) {
    RecordHistoryItemImpl(item,nullptr);
}

bool NotificationFeed::RecordConfigSaveReceipt(SystemNotificationItem& item) {
    return RecordHistoryItemImpl(item,&item);
}

bool NotificationFeed::RecordHistoryItemImpl(const SystemNotificationItem& item, SystemNotificationItem* configReceipt) {
    if (!m_state) return true;
    std::deque<SystemNotificationItem> snap;
    bool changed = false;
    uint64_t histSeq = 0;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (!item.appName.empty()) {
            const std::wstring tok = notif_layout::NormalizeMuteAppToken(item.appName);
            bool seen = false;
            for (const auto& existing : m_state->seenAppNames) {
                if (notif_layout::NormalizeMuteAppToken(existing) == tok) {
                    seen = true;
                    break;
                }
            }
            if (!seen && !tok.empty() && m_state->seenAppNames.size() < 48) {
                m_state->seenAppNames.push_back(item.appName);
            }
        }
        if (notif_layout::MatchesMutedNotificationApp(item.appName, item.appId, item.exePath,
                                                      m_state->mutedApps)) {
            return false;
        }
        changed = configReceipt ? PushConfigSaveReceipt(m_state->historyItems,*configReceipt)
                                : PushUniqueToHistoryFront(m_state->historyItems,item);
        if (changed) {
            snap = m_state->historyItems;
            histSeq = g_historyPersistSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
    }
    if (changed) {
        auto persistGuard = AcquirePersistTaskGuard();
        std::thread([snap = std::move(snap), histSeq, persistGuard = std::move(persistGuard)]() {
            ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
            SavePersistedHistory(snap, histSeq);
        }).detach();
    }
    return true;
}

std::vector<SystemNotificationItem> NotificationFeed::HistoryItems() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return std::vector<SystemNotificationItem>(m_state->historyItems.begin(), m_state->historyItems.end());
}

void NotificationFeed::ClearHistory() {
    ClearAll();
}

void NotificationFeed::FlushPendingPersistenceForTests(uint32_t timeoutMs) {
    std::unique_lock<std::mutex> lk(g_persistFlightMutex);
    g_persistFlightCv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                               []() { return g_pendingPersistTasks == 0; });
}
