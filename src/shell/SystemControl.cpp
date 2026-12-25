#include "pch.h"

#include <wbemidl.h>
#include <devpropdef.h>
#include <wlanapi.h>
#include <bluetoothapis.h>

#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Networking.Connectivity.h>
#include <winrt/Windows.Networking.NetworkOperators.h>

#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "shell/SystemAudio.h"
#include "shell/SystemControl.h"
#include "shell/BluetoothSnapshot.h"

namespace {

namespace wdr = winrt::Windows::Devices::Radios;

struct WinrtApartmentGuard {
    bool active = false;
    explicit WinrtApartmentGuard(winrt::apartment_type type = winrt::apartment_type::multi_threaded) {
        try {
            winrt::init_apartment(type);
            active = true;
        } catch (...) {
            active = false;
        }
    }
    ~WinrtApartmentGuard() {
        if (active) winrt::uninit_apartment();
    }
    WinrtApartmentGuard(const WinrtApartmentGuard&) = delete;
    WinrtApartmentGuard& operator=(const WinrtApartmentGuard&) = delete;
};

struct ComInitGuard {
    bool active = false;
    explicit ComInitGuard(DWORD coInit = COINIT_MULTITHREADED) {
        const HRESULT hr = CoInitializeEx(nullptr, coInit);
        active = SUCCEEDED(hr);
    }
    ~ComInitGuard() {
        if (active) CoUninitialize();
    }
    ComInitGuard(const ComInitGuard&) = delete;
    ComInitGuard& operator=(const ComInitGuard&) = delete;
};

// 动态加载 wlanapi.dll（彻底移除静态导入依赖，无 WLAN 服务的精简系统零崩溃）
struct WlanApiTable {
    using OpenHandleFn = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
    using CloseHandleFn = DWORD(WINAPI*)(HANDLE, PVOID);
    using EnumInterfacesFn = DWORD(WINAPI*)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*);
    using QueryInterfaceFn = DWORD(WINAPI*)(HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID, PDWORD, PVOID*,
                                            PWLAN_OPCODE_VALUE_TYPE);
    using GetAvailableNetworkListFn = DWORD(WINAPI*)(HANDLE, const GUID*, DWORD, PVOID,
                                                     PWLAN_AVAILABLE_NETWORK_LIST*);
    using GetProfileListFn = DWORD(WINAPI*)(HANDLE, const GUID*, PVOID, PWLAN_PROFILE_INFO_LIST*);
    using SetProfileFn = DWORD(WINAPI*)(HANDLE, const GUID*, DWORD, LPCWSTR, LPCWSTR, BOOL, PVOID, PDWORD);
    using ConnectFn = DWORD(WINAPI*)(HANDLE, const GUID*, const WLAN_CONNECTION_PARAMETERS*, PVOID);
    using DisconnectFn = DWORD(WINAPI*)(HANDLE, const GUID*, PVOID);
    using ScanFn = DWORD(WINAPI*)(HANDLE, const GUID*, const DOT11_SSID*, const WLAN_RAW_DATA*, PVOID);
    using FreeMemoryFn = VOID(WINAPI*)(PVOID);

    HMODULE mod = nullptr;
    OpenHandleFn openHandle = nullptr;
    CloseHandleFn closeHandle = nullptr;
    EnumInterfacesFn enumInterfaces = nullptr;
    QueryInterfaceFn queryInterface = nullptr;
    GetAvailableNetworkListFn getAvailableNetworkList = nullptr;
    GetProfileListFn getProfileList = nullptr;
    SetProfileFn setProfile = nullptr;
    ConnectFn connect = nullptr;
    DisconnectFn disconnect = nullptr;
    ScanFn scan = nullptr;
    FreeMemoryFn freeMemory = nullptr;

    WlanApiTable() {
        mod = LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return;
        openHandle = reinterpret_cast<OpenHandleFn>(GetProcAddress(mod, "WlanOpenHandle"));
        closeHandle = reinterpret_cast<CloseHandleFn>(GetProcAddress(mod, "WlanCloseHandle"));
        enumInterfaces = reinterpret_cast<EnumInterfacesFn>(GetProcAddress(mod, "WlanEnumInterfaces"));
        queryInterface = reinterpret_cast<QueryInterfaceFn>(GetProcAddress(mod, "WlanQueryInterface"));
        getAvailableNetworkList =
            reinterpret_cast<GetAvailableNetworkListFn>(GetProcAddress(mod, "WlanGetAvailableNetworkList"));
        getProfileList = reinterpret_cast<GetProfileListFn>(GetProcAddress(mod, "WlanGetProfileList"));
        setProfile = reinterpret_cast<SetProfileFn>(GetProcAddress(mod, "WlanSetProfile"));
        connect = reinterpret_cast<ConnectFn>(GetProcAddress(mod, "WlanConnect"));
        disconnect = reinterpret_cast<DisconnectFn>(GetProcAddress(mod, "WlanDisconnect"));
        scan = reinterpret_cast<ScanFn>(GetProcAddress(mod, "WlanScan"));
        freeMemory = reinterpret_cast<FreeMemoryFn>(GetProcAddress(mod, "WlanFreeMemory"));
    }

    bool ReadyBasic() const {
        return openHandle && closeHandle && enumInterfaces && freeMemory;
    }
};

const WlanApiTable& WlanApi() {
    static const WlanApiTable s_api;
    return s_api;
}

constexpr int kMaxGammaDisplays = 8;

struct DisplayGammaBackup {
    wchar_t deviceName[32]{};
    bool saved = false;
    WORD initialRamp[3][256]{};
};

std::mutex g_displayMutex;
bool g_nightShiftOn = false;
bool g_trueToneOn = false;
bool g_savedInitialRamp = false;
WORD g_initialRamp[3][256]{};
DisplayGammaBackup g_displayGammas[kMaxGammaDisplays]{};
std::atomic<int> g_displayGammaCount{0};
std::atomic<bool> g_gammaModifiedAtomic{false};

std::string WideToUtf8Local(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8OrAnsiToWide(const char* data, size_t len) {
    if (!data || len == 0) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), nullptr, 0);
    UINT cp = CP_UTF8;
    if (n <= 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(cp, 0, data, static_cast<int>(len), nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, 0, data, static_cast<int>(len), out.data(), n);
    return out;
}

std::wstring XmlEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t ch : s) {
        if (ch == L'&') out += L"&amp;";
        else if (ch == L'<') out += L"&lt;";
        else if (ch == L'>') out += L"&gt;";
        else if (ch == L'"') out += L"&quot;";
        else if (ch == L'\'') out += L"&apos;";
        else out.push_back(ch);
    }
    return out;
}

std::wstring BytesToHex(const std::string& bytes) {
    static const wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(bytes.size() * 2);
    for (unsigned char b : bytes) {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

// ---- 缓存 WMI root\WMI 服务连接（按线程局部复用，失败自动重连，消除反复创建 DCOM 开销）----
winrt::com_ptr<IWbemServices> ConnectWmiNamespace(bool forceReconnect = false) {
    thread_local winrt::com_ptr<IWbemServices> tlSvc;
    if (!forceReconnect && tlSvc) return tlSvc;
    tlSvc = nullptr;
    winrt::com_ptr<IWbemLocator> loc;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(loc.put()))) ||
        !loc) {
        return nullptr;
    }
    winrt::com_ptr<IWbemServices> svc;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    const HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, svc.put());
    SysFreeString(ns);
    if (FAILED(hr) || !svc) return nullptr;

    CoSetProxyBlanket(svc.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                      RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    tlSvc = svc;
    return tlSvc;
}

template <typename TAsyncOp>
bool WaitWinrtOpWithTimeout(const TAsyncOp& op, int timeoutMs) {
    using namespace std::chrono;
    const auto st = op.wait_for(milliseconds(timeoutMs));
    if (st == winrt::Windows::Foundation::AsyncStatus::Completed) {
        return true;
    }
    try {
        if (st == winrt::Windows::Foundation::AsyncStatus::Started) {
            op.Cancel();
        }
    } catch (...) {
    }
    return false;
}

bool WmiGetBrightness(float& outLevel) {
    auto svc = ConnectWmiNamespace();
    if (!svc) return false;

    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT CurrentBrightness FROM WmiMonitorBrightness");
    winrt::com_ptr<IEnumWbemClassObject> enumerator;
    HRESULT hr = svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                nullptr, enumerator.put());
    if (FAILED(hr)) {
        svc = ConnectWmiNamespace(true);
        if (svc) {
            hr = svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                nullptr, enumerator.put());
        }
    }
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !enumerator) return false;

    winrt::com_ptr<IWbemClassObject> obj;
    ULONG returned = 0;
    if (SUCCEEDED(enumerator->Next(1500, 1, obj.put(), &returned)) && returned == 1 && obj) {
        VARIANT vt{};
        VariantInit(&vt);
        if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &vt, nullptr, nullptr))) {
            int pct = -1;
            if (vt.vt == VT_UI1) pct = vt.bVal;
            else if (vt.vt == VT_I4) pct = vt.lVal;
            else if (vt.vt == VT_UI4) pct = static_cast<int>(vt.ulVal);
            else if (vt.vt == VT_I2) pct = vt.iVal;
            VariantClear(&vt);
            if (pct >= 0 && pct <= 100) {
                outLevel = mathx::Clamp(static_cast<float>(pct) / 100.0f, 0.0f, 1.0f);
                return true;
            }
        }
        VariantClear(&vt);
    }
    return false;
}

bool WmiSetBrightness(float level) {
    auto svc = ConnectWmiNamespace();
    if (!svc) return false;

    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT * FROM WmiMonitorBrightnessMethods");
    winrt::com_ptr<IEnumWbemClassObject> enumerator;
    HRESULT hr = svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                                enumerator.put());
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !enumerator) return false;

    winrt::com_ptr<IWbemClassObject> inst;
    ULONG returned = 0;
    if (FAILED(enumerator->Next(1500, 1, inst.put(), &returned)) || returned == 0 || !inst) return false;

    VARIANT pathVt{};
    VariantInit(&pathVt);
    if (FAILED(inst->Get(L"__PATH", 0, &pathVt, nullptr, nullptr)) || pathVt.vt != VT_BSTR) {
        VariantClear(&pathVt);
        return false;
    }

    BSTR clsName = SysAllocString(L"WmiMonitorBrightnessMethods");
    winrt::com_ptr<IWbemClassObject> clsObj;
    hr = svc->GetObject(clsName, 0, nullptr, clsObj.put(), nullptr);
    SysFreeString(clsName);
    if (FAILED(hr) || !clsObj) {
        VariantClear(&pathVt);
        return false;
    }

    winrt::com_ptr<IWbemClassObject> inSig;
    hr = clsObj->GetMethod(L"WmiSetBrightness", 0, inSig.put(), nullptr);
    if (FAILED(hr) || !inSig) {
        VariantClear(&pathVt);
        return false;
    }

    winrt::com_ptr<IWbemClassObject> inParams;
    hr = inSig->SpawnInstance(0, inParams.put());
    if (FAILED(hr) || !inParams) {
        VariantClear(&pathVt);
        return false;
    }

    const int pct = std::clamp(static_cast<int>(std::lround(level * 100.0f)), 0, 100);
    VARIANT vTimeout{}, vBright{};
    VariantInit(&vTimeout);
    VariantInit(&vBright);
    vTimeout.vt = VT_I4;
    vTimeout.lVal = 0;
    vBright.vt = VT_UI1;
    vBright.bVal = static_cast<BYTE>(pct);
    inParams->Put(L"Timeout", 0, &vTimeout, 0);
    inParams->Put(L"Brightness", 0, &vBright, 0);

    BSTR methodName = SysAllocString(L"WmiSetBrightness");
    winrt::com_ptr<IWbemClassObject> outParams;
    hr = svc->ExecMethod(pathVt.bstrVal, methodName, 0, nullptr, inParams.get(), outParams.put(), nullptr);
    SysFreeString(methodName);
    VariantClear(&pathVt);
    return SUCCEEDED(hr);
}

bool ApplyGammaToDeviceLocked(const wchar_t* devName, float rMul, float gMul, float bMul) {
    HDC hdc = (devName && devName[0]) ? CreateDCW(L"DISPLAY", devName, nullptr, nullptr) : GetDC(nullptr);
    if (!hdc) return false;
    auto releaseDc = [&]() {
        if (devName && devName[0]) {
            DeleteDC(hdc);
        } else {
            ReleaseDC(nullptr, hdc);
        }
    };

    DisplayGammaBackup* slot = nullptr;
    const int curCount = std::min(kMaxGammaDisplays, g_displayGammaCount.load(std::memory_order_acquire));
    if (devName && devName[0]) {
        for (int i = 0; i < curCount; ++i) {
            if (_wcsicmp(g_displayGammas[i].deviceName, devName) == 0) {
                slot = &g_displayGammas[i];
                break;
            }
        }
        if (!slot && curCount < kMaxGammaDisplays) {
            slot = &g_displayGammas[curCount];
            wcsncpy_s(slot->deviceName, devName, _TRUNCATE);
            slot->saved = false;
            g_displayGammaCount.store(curCount + 1, std::memory_order_release);
        }
    }

    const WORD (*baseRamp)[256] = nullptr;
    if (slot) {
        if (!slot->saved && GetDeviceGammaRamp(hdc, slot->initialRamp)) {
            slot->saved = true;
        }
        if (slot->saved) baseRamp = slot->initialRamp;
    } else {
        if (!g_savedInitialRamp && GetDeviceGammaRamp(hdc, g_initialRamp)) {
            g_savedInitialRamp = true;
        }
        if (g_savedInitialRamp) baseRamp = g_initialRamp;
    }

    WORD ramp[3][256]{};
    for (int i = 0; i < 256; ++i) {
        const WORD baseR = baseRamp ? baseRamp[0][i] : static_cast<WORD>(i * 257);
        const WORD baseG = baseRamp ? baseRamp[1][i] : static_cast<WORD>(i * 257);
        const WORD baseB = baseRamp ? baseRamp[2][i] : static_cast<WORD>(i * 257);
        ramp[0][i] = static_cast<WORD>(std::clamp(static_cast<int>(std::lround(baseR * rMul)), 0, 65535));
        ramp[1][i] = static_cast<WORD>(std::clamp(static_cast<int>(std::lround(baseG * gMul)), 0, 65535));
        ramp[2][i] = static_cast<WORD>(std::clamp(static_cast<int>(std::lround(baseB * bMul)), 0, 65535));
    }
    const BOOL ok = SetDeviceGammaRamp(hdc, ramp);
    releaseDc();
    return ok != FALSE;
}

bool ApplyGammaStateLocked() {
    float rMul = 1.0f;
    float gMul = 1.0f;
    float bMul = 1.0f;
    if (g_nightShiftOn) {
        rMul *= 1.0f;
        gMul *= 0.86f;
        bMul *= 0.66f;
    }
    if (g_trueToneOn) {
        rMul *= 1.0f;
        gMul *= 0.95f;
        bMul *= 0.89f;
    }

    // 模块5 #6：遍历全部物理显示器同步应用护眼/原彩 Gamma（覆盖副屏），并校验返回值以识别 HDR 锁死防亮假开关
    std::vector<std::wstring> devices;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* out = reinterpret_cast<std::vector<std::wstring>*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hMon, &mi) && mi.szDevice[0]) {
                out->emplace_back(mi.szDevice);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&devices));

    bool anyOk = false;
    if (!devices.empty()) {
        for (const auto& dev : devices) {
            if (ApplyGammaToDeviceLocked(dev.c_str(), rMul, gMul, bMul)) {
                anyOk = true;
            }
        }
    }
    if (!anyOk) {
        anyOk = ApplyGammaToDeviceLocked(nullptr, rMul, gMul, bMul);
    }
    if (anyOk && (g_nightShiftOn || g_trueToneOn)) {
        g_gammaModifiedAtomic.store(true, std::memory_order_release);
    }
    return anyOk;
}

using bluetooth_snapshot::RadioSample;

struct RadioCache {
    std::mutex mutex;
    bluetooth_snapshot::RadioEntry wifi, bluetooth;
    bool refreshing = false;
    ULONGLONG wifiOptimisticUntilMs = 0;
    bool wifiOptimisticOn = false;

    auto& Entry(wdr::RadioKind kind) {
        return kind == wdr::RadioKind::WiFi ? wifi : bluetooth;
    }
};

std::shared_ptr<RadioCache> GetRadioCache() {
    static const auto state = std::make_shared<RadioCache>();
    return state;
}
constexpr ULONGLONG kWifiOptimisticWindowMs = 1500;

// 模块5 #6：按 HMONITOR 独立缓存硬件亮度，彻底消除笔记本内屏与外接显示器亮度串屏！
struct MonitorBrightEntry {
    bool valid = false;
    bool supported = false;
    float level = 0.75f;
    ULONGLONG updatedMs = 0;
    bool refreshing = false;
    float pendingSet = -1.0f;
    bool setWorkerActive = false;
};
std::mutex g_brightMapMutex;
std::unordered_map<HMONITOR, MonitorBrightEntry> g_brightByMonitor;

void RefreshRadioCacheAsync() {
    const auto state = GetRadioCache();
    uint64_t wifiRev, btRev;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (std::exchange(state->refreshing, true)) return;
        wifiRev = state->wifi.revision;
        btRev = state->bluetooth.revision;
    }

    auto finish = [state, wifiRev, btRev](RadioSample wifi, RadioSample bt) {
        wifi.updatedMs = bt.updatedMs = GetTickCount64();
        std::lock_guard<std::mutex> lock(state->mutex);
        state->wifi.Sample(wifiRev, wifi);
        state->bluetooth.Sample(btRev, bt);
        state->refreshing = false;
    };
    try {
        std::thread([finish]() {
            RadioSample wifi, bt;
            WinrtApartmentGuard apt;
            if (apt.active) {
                try {
                    auto op = wdr::Radio::GetRadiosAsync();
                    if (WaitWinrtOpWithTimeout(op, 4500)) {
                        wifi.valid = bt.valid = true;
                        for (const auto& r : op.GetResults()) {
                            const auto kind = r.Kind();
                            if (kind != wdr::RadioKind::WiFi && kind != wdr::RadioKind::Bluetooth) continue;
                            auto& sample = kind == wdr::RadioKind::WiFi ? wifi : bt;
                            sample.hasAdapter = true;
                            const auto power = r.State();
                            sample.isOn |= power == wdr::RadioState::On;
                            if (power == wdr::RadioState::Unknown) sample.valid = false;
                        }
                    }
                } catch (...) {
                    wifi = bt = {};  // report unknown, not "off"
                }
            }
            finish(wifi, bt);
        }).detach();
    } catch (const std::system_error&) {
        finish({}, {});
    }
}

bool QueryRadioState(wdr::RadioKind kind, bool& outHasAdapter, bool& outIsOn, bool* outCacheValid = nullptr) {
    const auto state = GetRadioCache();
    RadioSample sample;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        sample = state->Entry(kind).current;
    }
    outHasAdapter = sample.valid && sample.hasAdapter;
    outIsOn = sample.valid && sample.isOn;
    if (outCacheValid) *outCacheValid = sample.valid;
    if (!sample.updatedMs || GetTickCount64() - sample.updatedMs > 3000) RefreshRadioCacheAsync();
    return outHasAdapter;
}

RadioSample ChangeRadio(wdr::RadioKind kind, bool on) {
    auto radios = wdr::Radio::GetRadiosAsync();
    if (!WaitWinrtOpWithTimeout(radios, 4500)) return {};
    RadioSample observed{true};
    const auto deadline = GetTickCount64() + 4500;
    for (const auto& r : radios.GetResults()) {
        if (r.Kind() != kind) continue;
        observed.hasAdapter = true;
        const auto now = GetTickCount64();
        if (now >= deadline) return {};
        auto op = r.SetStateAsync(on ? wdr::RadioState::On : wdr::RadioState::Off);
        if (!WaitWinrtOpWithTimeout(op, static_cast<int>(deadline - now))) return {};
        // Access can be denied. Always read back the actual state rather than trusting the request.
        const auto power = r.State();
        if (power == wdr::RadioState::Unknown) return {};
        observed.isOn |= power == wdr::RadioState::On;
    }
    observed.updatedMs = GetTickCount64();
    return observed;
}

bool SetRadioState(wdr::RadioKind kind, bool on) {
    const auto state = GetRadioCache();
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (kind == wdr::RadioKind::WiFi) {
            state->wifiOptimisticOn = on;
            state->wifiOptimisticUntilMs = GetTickCount64() + kWifiOptimisticWindowMs;
        }
        if (!state->Entry(kind).Request(on, GetTickCount64())) return true;
    }
    try {
        std::thread([state, kind]() {
            WinrtApartmentGuard apt;
            for (;;) {
                bool target;
                uint64_t revision;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    const auto& entry = state->Entry(kind);
                    target = entry.current.isOn;
                    revision = entry.revision;
                }
                RadioSample observed;
                try {
                    if (apt.active) observed = ChangeRadio(kind, target);
                } catch (...) {
                    observed = {};  // expire optimistic state; next read will retry
                }
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->Entry(kind).Finish(revision, observed)) {
                    if (kind == wdr::RadioKind::WiFi && (!observed.valid || observed.isOn != target)) {
                        state->wifiOptimisticUntilMs = 0;
                    }
                    break;
                }
            }
        }).detach();
    } catch (const std::system_error&) {
        std::lock_guard<std::mutex> lock(state->mutex);
        auto& entry = state->Entry(kind);
        entry.Finish(entry.revision, {});
        if (kind == wdr::RadioKind::WiFi) state->wifiOptimisticUntilMs = 0;
        return false;
    }
    return true;
}

int ClassifyBluetoothDevice(ULONG cod, const std::wstring& name = L"", const std::wstring& category = L"") {
    const ULONG major = (cod >> 8) & 0x1F;
    if (major == 4) return 0;  // Audio / Headphones / Speaker
    if (major == 5) return 1;  // Peripheral (Mouse / Keyboard)
    if (major == 2) return 2;  // Phone

    auto toLow = [](const std::wstring& s) {
        std::wstring out = s;
        for (auto& ch : out) ch = static_cast<wchar_t>(towlower(ch));
        return out;
    };
    const std::wstring nl = toLow(name);
    const std::wstring cl = toLow(category);
    if (cl.find(L"mouse") != std::wstring::npos || cl.find(L"keyboard") != std::wstring::npos ||
        cl.find(L"input") != std::wstring::npos || cl.find(L"pointing") != std::wstring::npos ||
        cl.find(L"gaming") != std::wstring::npos ||
        nl.find(L"mouse") != std::wstring::npos || nl.find(L"鼠标") != std::wstring::npos ||
        nl.find(L"keyboard") != std::wstring::npos || nl.find(L"键盘") != std::wstring::npos ||
        nl.find(L"trackpad") != std::wstring::npos || nl.find(L"触控板") != std::wstring::npos ||
        nl.find(L"mx master") != std::wstring::npos || nl.find(L"mx anywhere") != std::wstring::npos ||
        nl.find(L"logi") != std::wstring::npos || nl.find(L"razer") != std::wstring::npos ||
        nl.find(L"g304") != std::wstring::npos || nl.find(L"g502") != std::wstring::npos ||
        nl.find(L"controller") != std::wstring::npos || nl.find(L"xbox") != std::wstring::npos ||
        nl.find(L"dualsense") != std::wstring::npos || nl.find(L"笔") != std::wstring::npos ||
        nl.find(L"pencil") != std::wstring::npos) {
        return 1;  // Input / Mouse / Keyboard / Peripheral
    }
    if (cl.find(L"audio") != std::wstring::npos || cl.find(L"headphone") != std::wstring::npos ||
        cl.find(L"headset") != std::wstring::npos || cl.find(L"speaker") != std::wstring::npos ||
        nl.find(L"airpods") != std::wstring::npos || nl.find(L"buds") != std::wstring::npos ||
        nl.find(L"headphone") != std::wstring::npos || nl.find(L"headset") != std::wstring::npos ||
        nl.find(L"ear") != std::wstring::npos || nl.find(L"audio") != std::wstring::npos ||
        nl.find(L"speaker") != std::wstring::npos || nl.find(L"耳机") != std::wstring::npos ||
        nl.find(L"音箱") != std::wstring::npos || nl.find(L"wh-1000") != std::wstring::npos ||
        nl.find(L"bose") != std::wstring::npos || nl.find(L"jbl") != std::wstring::npos) {
        return 0;  // Audio
    }
    if (cl.find(L"phone") != std::wstring::npos || nl.find(L"iphone") != std::wstring::npos ||
        nl.find(L"phone") != std::wstring::npos || nl.find(L"手机") != std::wstring::npos) {
        return 2;  // Phone
    }
    return 3;
}

uint64_t ParseBtMacAddress(const std::wstring& addr) {
    uint64_t val = 0;
    int digits = 0;
    for (wchar_t ch : addr) {
        int nib = -1;
        if (ch >= L'0' && ch <= L'9') nib = ch - L'0';
        else if (ch >= L'a' && ch <= L'f') nib = 10 + (ch - L'a');
        else if (ch >= L'A' && ch <= L'F') nib = 10 + (ch - L'A');
        if (ch == L':' || ch == L'-') continue;
        if (nib < 0 || ++digits > 12) return 0;
        val = (val << 4) | static_cast<uint64_t>(nib);
    }
    return digits == 12 ? val : 0;
}

constexpr int kPairQueryMs = 4500;
constexpr int kConfirmClassicMs = 2500;
constexpr ULONGLONG kPairRefreshBudgetMs = 2 * kPairQueryMs + kConfirmClassicMs;

void MarkBluetoothStale(BluetoothStateSnapshot& snap) {
    snap.listState = snap.devices.empty() ? BluetoothListState::Unavailable : BluetoothListState::Partial;
    for (auto& item : snap.devices) {
        item.connected = false;
        item.cached = true;
    }
}

struct BluetoothCache {
    std::mutex mutex;
    bluetooth_snapshot::RefreshGate refresh;
    bluetooth_snapshot::PairCache pairs;
    BluetoothStateSnapshot snapshot;
    ULONGLONG startedMs = 0, updatedMs = 0;
};

std::shared_ptr<BluetoothCache> GetBluetoothCache() {
    static const auto cache = std::make_shared<BluetoothCache>();
    return cache;  // The active worker owns its state through the last notification.
}

void ReadBluetoothScan(bluetooth_snapshot::Scan& scan) {
    namespace wde = winrt::Windows::Devices::Enumeration;
    namespace wdb = winrt::Windows::Devices::Bluetooth;

    // Passive classic pairing cache: useful for icons and fallback rows only.
    // Remembered/connected alone do not prove pairing, and fConnected may be stale.
    std::unordered_map<uint64_t, DWORD> classicCodByAddr;
    {
        BLUETOOTH_DEVICE_SEARCH_PARAMS sp{};
        sp.dwSize = sizeof(sp);
        sp.fReturnAuthenticated = TRUE;
        sp.fReturnRemembered = TRUE;
        sp.fIssueInquiry = FALSE;
        BLUETOOTH_DEVICE_INFO info{};
        info.dwSize = sizeof(info);
        if (auto handle = BluetoothFindFirstDevice(&sp, &info)) {
            struct SearchGuard {
                HBLUETOOTH_DEVICE_FIND handle;
                ~SearchGuard() { BluetoothFindDeviceClose(handle); }
            } guard{handle};
            do {
                const auto address = info.Address.ullLong;
                if (address) classicCodByAddr[address] = info.ulClassofDevice;
                if (info.fAuthenticated && address) {
                    BluetoothDeviceItem item{info.szName, address, false, true};
                    item.deviceKind = ClassifyBluetoothDevice(info.ulClassofDevice, item.name, L"");
                    scan.authenticated.push_back({std::move(item), {}, {}});
                }
            } while (BluetoothFindNextDevice(handle, &info));
        }
    }

    WinrtApartmentGuard aptGuard;
    if (!aptGuard.active) return;
    auto props = winrt::single_threaded_vector<winrt::hstring>({
        L"System.Devices.Aep.IsConnected", L"System.Devices.Aep.DeviceAddress",
        L"System.Devices.Aep.Category", L"System.Devices.Aep.IsPaired", L"System.Devices.Aep.ContainerId",
    });
    for (const bool classic : {true, false}) {
        auto& source = classic ? scan.classic : scan.ble;
        try {
            const auto query = classic ? wdb::BluetoothDevice::GetDeviceSelectorFromPairingState(true)
                                       : wdb::BluetoothLEDevice::GetDeviceSelectorFromPairingState(true);
            auto op = wde::DeviceInformation::FindAllAsync(query, props, wde::DeviceInformationKind::AssociationEndpoint);
            if (!WaitWinrtOpWithTimeout(op, kPairQueryMs)) continue;
            bool complete = true;
            const auto confirmUntil = GetTickCount64() + kConfirmClassicMs;
            for (const auto& di : op.GetResults()) {
                try {
                    BluetoothDeviceItem item;
                    item.name = std::wstring(di.Name().c_str());
                    item.remembered = true;
                    std::wstring catStr;
                    std::wstring containerId;
                    const auto pmap = di.Properties();
                    if (pmap.HasKey(L"System.Devices.Aep.IsPaired") &&
                        !winrt::unbox_value_or<bool>(pmap.Lookup(L"System.Devices.Aep.IsPaired"), true)) continue;
                    if (pmap.HasKey(L"System.Devices.Aep.IsConnected")) {
                        auto v = pmap.Lookup(L"System.Devices.Aep.IsConnected");
                        if (v) item.connected = winrt::unbox_value_or<bool>(v, false);
                    }
                    if (pmap.HasKey(L"System.Devices.Aep.DeviceAddress")) {
                        auto v = pmap.Lookup(L"System.Devices.Aep.DeviceAddress");
                        if (v) {
                            const auto addrStr = winrt::unbox_value_or<winrt::hstring>(v, L"");
                            item.address = ParseBtMacAddress(addrStr.c_str());
                        }
                    }
                    if (pmap.HasKey(L"System.Devices.Aep.ContainerId")) {
                        auto v = pmap.Lookup(L"System.Devices.Aep.ContainerId");
                        if (v) {
                            if (auto pv = v.try_as<winrt::Windows::Foundation::IPropertyValue>()) {
                                if (pv.Type() == winrt::Windows::Foundation::PropertyType::Guid) {
                                    const auto g = pv.GetGuid();
                                    wchar_t gbuf[64]{};
                                    if (g != winrt::guid{} &&
                                        StringFromGUID2(reinterpret_cast<const GUID&>(g), gbuf, ARRAYSIZE(gbuf)) > 0) {
                                        containerId = gbuf;
                                    }
                                }
                            }
                        }
                    }
                    if (pmap.HasKey(L"System.Devices.Aep.Category")) {
                        auto v = pmap.Lookup(L"System.Devices.Aep.Category");
                        if (v) {
                            if (auto s = v.try_as<winrt::Windows::Foundation::IPropertyValue>()) {
                                if (s.Type() == winrt::Windows::Foundation::PropertyType::String) {
                                    catStr = s.GetString().c_str();
                                } else if (s.Type() ==
                                           winrt::Windows::Foundation::PropertyType::StringArray) {
                                    winrt::com_array<winrt::hstring> arr;
                                    s.GetStringArray(arr);
                                    for (const auto& cs : arr) {
                                        catStr += cs.c_str();
                                        catStr += L" ";
                                    }
                                }
                            }
                        }
                    }

                    // Retain R3's real-time Classic cross-check but cap it per *scan*, not per device.
                    const auto now = GetTickCount64();
                    if (classic && item.connected && now < confirmUntil) {
                        try {
                            auto devOp = wdb::BluetoothDevice::FromIdAsync(di.Id());
                            if (WaitWinrtOpWithTimeout(devOp, static_cast<int>(confirmUntil - now))) {
                                if (auto dev = devOp.GetResults()) {
                                    item.connected = dev.ConnectionStatus() == wdb::BluetoothConnectionStatus::Connected;
                                    dev.Close();
                                }
                            }
                        } catch (const winrt::hresult_error&) {
                            // Optional verification unavailable; keep the live AEP result, never fConnected.
                        }
                    }
                    const auto cod = classicCodByAddr.find(item.address);
                    item.deviceKind = ClassifyBluetoothDevice(
                        cod == classicCodByAddr.end() ? 0 : cod->second, item.name, catStr);
                    source.rows.push_back({std::move(item), std::move(containerId), di.Id().c_str()});
                } catch (const winrt::hresult_error&) {
                    complete = false;  // one bad endpoint must not discard other rows
                }
            }
            source.complete = complete;
        } catch (const winrt::hresult_error&) {
            source.complete = false;  // still attempt the other protocol
        }
    }
}

void FinishBluetoothScan(const std::shared_ptr<BluetoothCache>& state, uint64_t revision,
                         bluetooth_snapshot::PairCache* pairs, BluetoothStateSnapshot snapshot = {}) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->refresh.revision == revision) {
        if (pairs) {
            state->pairs = std::move(*pairs);
            state->snapshot = std::move(snapshot);
        } else {
            MarkBluetoothStale(state->snapshot);
        }
        state->updatedMs = GetTickCount64();
    }
    // Serialize this asynchronous post with ControlCenter's window teardown.
    const auto notify = state->refresh.Finish();
    DWORD pid = 0;
    if (notify.hwnd && GetWindowThreadProcessId(notify.hwnd, &pid) && pid == GetCurrentProcessId()) {
        PostMessageW(notify.hwnd, notify.msg, 0, 0);
    }
}

void RefreshBluetoothDevicesAsync(HWND notifyHwnd = nullptr, UINT notifyMsg = 0) {
    const auto state = GetBluetoothCache();
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->refresh.Start(notifyHwnd, notifyMsg)) return;
        state->startedMs = GetTickCount64();
        revision = state->refresh.revision;
    }
    try {
        std::thread([state, revision]() {
            try {
                bluetooth_snapshot::Scan scan;
                ReadBluetoothScan(scan);
                auto pairs = state->pairs;  // only the active worker touches the raw pairing cache
                auto snap = pairs.Update(scan);
                FinishBluetoothScan(state, revision, &pairs, std::move(snap));
            } catch (...) {
                FinishBluetoothScan(state, revision, nullptr);
            }
        }).detach();
    } catch (const std::system_error&) {
        FinishBluetoothScan(state, revision, nullptr);
    }
}

}  // namespace

namespace {

// UX-09：精准识别指定 HMONITOR 是否为笔记本内置面板（仅内置面板走 WMI，外接显示器直接走 DDC/CI）
bool IsInternalLaptopMonitor(HMONITOR monitor) {
    if (!monitor) return true;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) return true;

    UINT32 numPaths = 0, numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) != ERROR_SUCCESS || numPaths == 0) {
        return (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) !=
        ERROR_SUCCESS) {
        return (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    }

    for (UINT32 i = 0; i < numPaths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
        srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        srcName.header.size = sizeof(srcName);
        srcName.header.adapterId = paths[i].sourceInfo.adapterId;
        srcName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;
        if (_wcsicmp(srcName.viewGdiDeviceName, mi.szDevice) != 0) continue;

        const auto tech = paths[i].targetInfo.outputTechnology;
        return tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
               tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
               tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED ||
               tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS;
    }
    return false;
}

}  // namespace

// ---- 显示器与亮度 ----

bool SystemControl::QueryHardwareBrightness(HMONITOR monitor, float& outLevel) {
    HMONITOR monKey = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const ULONGLONG now = GetTickCount64();
    const bool isInternal = IsInternalLaptopMonitor(monKey);
    auto probeBright = [monKey, isInternal](float& lv) -> bool {
        if (isInternal) {
            return WmiGetBrightness(lv) || SystemAudio::GetBrightness(monKey, lv);
        }
        return SystemAudio::GetBrightness(monKey, lv);
    };

    bool needSpawn = false;
    bool cachedSup = false;
    float cachedLv = 0.75f;
    {
        std::lock_guard<std::mutex> lk(g_brightMapMutex);
        auto& entry = g_brightByMonitor[monKey];
        cachedSup = entry.supported;
        cachedLv = entry.level;
        if (!entry.valid || (now - entry.updatedMs) > 4500ULL) {
            if (!entry.refreshing) {
                entry.refreshing = true;
                needSpawn = true;
            }
        }
    }

    if (needSpawn) {
        std::thread([monKey, cachedLv, probeBright]() {
            ComInitGuard comGuard(COINIT_MULTITHREADED);
            float lv = cachedLv;
            bool sup = false;
            try {
                sup = probeBright(lv);
            } catch (...) {
            }
            std::lock_guard<std::mutex> lk(g_brightMapMutex);
            auto& entry = g_brightByMonitor[monKey];
            entry.supported = sup;
            if (sup) entry.level = lv;
            entry.updatedMs = GetTickCount64();
            entry.valid = true;
            entry.refreshing = false;
        }).detach();
    }
    outLevel = cachedLv;
    return cachedSup;
}

bool SystemControl::SetHardwareBrightness(HMONITOR monitor, float level) {
    HMONITOR monKey = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const float clamped = mathx::Clamp(level, 0.0f, 1.0f);
    const bool isInternal = IsInternalLaptopMonitor(monKey);

    bool spawnWorker = false;
    {
        std::lock_guard<std::mutex> lk(g_brightMapMutex);
        auto& entry = g_brightByMonitor[monKey];
        entry.level = clamped;
        entry.updatedMs = GetTickCount64();
        entry.pendingSet = clamped;
        if (!entry.setWorkerActive) {
            entry.setWorkerActive = true;
            spawnWorker = true;
        }
    }

    if (spawnWorker) {
        std::thread([monKey, isInternal]() {
            ComInitGuard comGuard(COINIT_MULTITHREADED);
            for (;;) {
                float target = -1.0f;
                {
                    std::lock_guard<std::mutex> lk(g_brightMapMutex);
                    auto& entry = g_brightByMonitor[monKey];
                    target = entry.pendingSet;
                    entry.pendingSet = -1.0f;
                    if (target < 0.0f) {
                        entry.setWorkerActive = false;
                        break;
                    }
                }
                try {
                    if (isInternal) {
                        if (!WmiSetBrightness(target)) {
                            SystemAudio::SetBrightness(monKey, target);
                        }
                    } else {
                        SystemAudio::SetBrightness(monKey, target);
                    }
                    std::lock_guard<std::mutex> lk(g_brightMapMutex);
                    g_brightByMonitor[monKey].updatedMs = GetTickCount64();
                } catch (...) {
                }
            }
        }).detach();
    }
    return true;
}

DisplayStateSnapshot SystemControl::QueryDisplayState(HMONITOR monitor) {
    DisplayStateSnapshot snap;
    snap.hardwareBrightnessSupported = QueryHardwareBrightness(monitor, snap.brightness);
    {
        std::lock_guard<std::mutex> lock(g_displayMutex);
        snap.nightShiftEnabled = g_nightShiftOn;
        snap.trueToneEnabled = g_trueToneOn;
    }

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    std::wstring deviceName;
    if (GetMonitorInfoW(mon, &mi)) {
        deviceName = mi.szDevice;
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0) && dd.DeviceString[0]) {
            snap.monitorName = dd.DeviceString;
        }
    }

    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    const wchar_t* devPtr = deviceName.empty() ? nullptr : deviceName.c_str();
    if (EnumDisplaySettingsW(devPtr, ENUM_CURRENT_SETTINGS, &cur)) {
        snap.currentWidth = static_cast<int>(cur.dmPelsWidth);
        snap.currentHeight = static_cast<int>(cur.dmPelsHeight);
        snap.currentHz = static_cast<int>(cur.dmDisplayFrequency);
    }

    std::vector<int> hzList;
    std::vector<std::pair<int, int>> resList;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD idx = 0; EnumDisplaySettingsW(devPtr, idx, &dm); ++idx) {
        if (dm.dmBitsPerPel < 32) continue;
        const int w = static_cast<int>(dm.dmPelsWidth);
        const int h = static_cast<int>(dm.dmPelsHeight);
        const int hz = static_cast<int>(dm.dmDisplayFrequency);
        if (w == snap.currentWidth && h == snap.currentHeight && hz >= 48) {
            if (std::find(hzList.begin(), hzList.end(), hz) == hzList.end()) hzList.push_back(hz);
        }
        if (w >= 1280 && h >= 720) {
            auto p = std::make_pair(w, h);
            if (std::find(resList.begin(), resList.end(), p) == resList.end()) resList.push_back(p);
        }
    }
    std::sort(hzList.begin(), hzList.end());
    if (hzList.empty() && snap.currentHz > 0) hzList.push_back(snap.currentHz);
    if (hzList.size() > 4) {
        // 保留最低与最高档位，确保选项精炼美观
        std::vector<int> trimmed = {hzList.front(), hzList[hzList.size() / 2], hzList.back()};
        if (std::find(trimmed.begin(), trimmed.end(), snap.currentHz) == trimmed.end()) {
            trimmed.push_back(snap.currentHz);
        }
        std::sort(trimmed.begin(), trimmed.end());
        trimmed.erase(std::unique(trimmed.begin(), trimmed.end()), trimmed.end());
        hzList = std::move(trimmed);
    }
    snap.availableRefreshRates = std::move(hzList);

    std::sort(resList.begin(), resList.end(), [](const auto& a, const auto& b) {
        return (a.first * a.second) > (b.first * b.second);
    });
    for (const auto& [w, h] : resList) {
        if (snap.resolutionOptions.size() >= 4) break;
        // 为每个候选分辨率查询其真实支持的最佳刷新率（优先不高于当前 Hz 的最高值），避免切高分辨率强套 240Hz 触发 BADMODE
        int bestHz = 0;
        int minHz = 0;
        DEVMODEW dm2{};
        dm2.dmSize = sizeof(dm2);
        for (DWORD idx = 0; EnumDisplaySettingsW(devPtr, idx, &dm2); ++idx) {
            if (dm2.dmBitsPerPel < 32) continue;
            if (static_cast<int>(dm2.dmPelsWidth) != w || static_cast<int>(dm2.dmPelsHeight) != h) continue;
            const int hz = static_cast<int>(dm2.dmDisplayFrequency);
            if (hz < 24) continue;
            if (minHz == 0 || hz < minHz) minHz = hz;
            if (snap.currentHz > 0 && hz <= snap.currentHz) {
                bestHz = std::max(bestHz, hz);
            } else if (snap.currentHz <= 0) {
                bestHz = std::max(bestHz, hz);
            }
        }
        const int chosenHz = (bestHz > 0) ? bestHz : (minHz > 0 ? minHz : snap.currentHz);
        snap.resolutionOptions.push_back(
            {w, h, chosenHz, w == snap.currentWidth && h == snap.currentHeight});
    }
    return snap;
}

bool SystemControl::SetNightShiftEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_displayMutex);
    const bool prev = g_nightShiftOn;
    g_nightShiftOn = enabled;
    const bool ok = ApplyGammaStateLocked();
    if (enabled && !ok) {
        g_nightShiftOn = prev;
        return false;
    }
    if (!g_nightShiftOn && !g_trueToneOn) {
        g_gammaModifiedAtomic.store(false, std::memory_order_release);
    }
    return ok;
}

bool SystemControl::IsNightShiftEnabled() {
    std::lock_guard<std::mutex> lock(g_displayMutex);
    return g_nightShiftOn;
}

bool SystemControl::SetTrueToneEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_displayMutex);
    const bool prev = g_trueToneOn;
    g_trueToneOn = enabled;
    const bool ok = ApplyGammaStateLocked();
    if (enabled && !ok) {
        g_trueToneOn = prev;
        return false;
    }
    if (!g_nightShiftOn && !g_trueToneOn) {
        g_gammaModifiedAtomic.store(false, std::memory_order_release);
    }
    return ok;
}

bool SystemControl::IsTrueToneEnabled() {
    std::lock_guard<std::mutex> lock(g_displayMutex);
    return g_trueToneOn;
}

bool SystemControl::SwitchDisplayMode(int width, int height, int refreshHz, HMONITOR monitor) {
    const wchar_t* devName = nullptr;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (monitor && GetMonitorInfoW(monitor, &mi) && mi.szDevice[0]) {
        devName = mi.szDevice;
    }
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(devName, ENUM_CURRENT_SETTINGS, &dm)) return false;

    // 核验目标分辨率实际支持的刷新率，若指定 refreshHz 不受支持则自动降选 <= refreshHz 的最高支持档（防 DISP_CHANGE_BADMODE）
    int effectiveHz = refreshHz;
    bool exactMatch = false;
    int bestLeqHz = 0;
    int maxAvailHz = 0;
    DEVMODEW probe{};
    probe.dmSize = sizeof(probe);
    for (DWORD idx = 0; EnumDisplaySettingsW(devName, idx, &probe); ++idx) {
        if (probe.dmBitsPerPel < 32) continue;
        if (static_cast<int>(probe.dmPelsWidth) != width || static_cast<int>(probe.dmPelsHeight) != height) continue;
        const int hz = static_cast<int>(probe.dmDisplayFrequency);
        if (hz < 24) continue;
        if (hz == refreshHz) {
            exactMatch = true;
            break;
        }
        maxAvailHz = std::max(maxAvailHz, hz);
        if (refreshHz > 0 && hz <= refreshHz) {
            bestLeqHz = std::max(bestLeqHz, hz);
        }
    }
    if (!exactMatch) {
        if (bestLeqHz > 0) effectiveHz = bestLeqHz;
        else if (maxAvailHz > 0) effectiveHz = maxAvailHz;
    }

    dm.dmPelsWidth = static_cast<DWORD>(width);
    dm.dmPelsHeight = static_cast<DWORD>(height);
    dm.dmDisplayFrequency = static_cast<DWORD>(effectiveHz);
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    if (devName) {
        return ChangeDisplaySettingsExW(devName, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr) ==
               DISP_CHANGE_SUCCESSFUL;
    }
    return ChangeDisplaySettingsW(&dm, CDS_UPDATEREGISTRY) == DISP_CHANGE_SUCCESSFUL;
}

void SystemControl::RestoreGammaRamp() {
    // P0-3：崩溃恢复路径严禁无条件阻塞抢 g_displayMutex！采用 try_to_lock + 定长静态多屏快照数组实现零死锁恢复
    std::unique_lock<std::mutex> lock(g_displayMutex, std::try_to_lock);
    const bool modified = g_gammaModifiedAtomic.exchange(false, std::memory_order_acq_rel);
    if (!modified && (!lock.owns_lock() || (!g_savedInitialRamp && !g_nightShiftOn && !g_trueToneOn))) {
        return;
    }
    if (lock.owns_lock()) {
        g_nightShiftOn = false;
        g_trueToneOn = false;
    }
    WORD identity[3][256]{};
    for (int i = 0; i < 256; ++i) {
        identity[0][i] = identity[1][i] = identity[2][i] = static_cast<WORD>(i * 257);
    }
    const int n = std::min(kMaxGammaDisplays, g_displayGammaCount.load(std::memory_order_acquire));
    bool restoredAny = false;
    for (int i = 0; i < n; ++i) {
        if (g_displayGammas[i].deviceName[0] == L'\0') continue;
        HDC hdc = CreateDCW(L"DISPLAY", g_displayGammas[i].deviceName, nullptr, nullptr);
        if (hdc) {
            SetDeviceGammaRamp(hdc, g_displayGammas[i].saved ? g_displayGammas[i].initialRamp : identity);
            DeleteDC(hdc);
            restoredAny = true;
        }
    }
    if (!restoredAny) {
        HDC hdc = GetDC(nullptr);
        if (hdc) {
            SetDeviceGammaRamp(hdc, g_savedInitialRamp ? g_initialRamp : identity);
            ReleaseDC(nullptr, hdc);
        }
    }
}

// ---- Wi-Fi ----

namespace {

const WLAN_INTERFACE_INFO* SelectBestWlanInterface(const PWLAN_INTERFACE_INFO_LIST ifaceList) {
    if (!ifaceList || ifaceList->dwNumberOfItems == 0) return nullptr;
    const WLAN_INTERFACE_INFO* readyCandidate = nullptr;
    for (DWORD i = 0; i < ifaceList->dwNumberOfItems; ++i) {
        const auto& info = ifaceList->InterfaceInfo[i];
        if (info.isState == wlan_interface_state_connected) {
            return &info;
        }
        if (!readyCandidate && info.isState != wlan_interface_state_not_ready) {
            readyCandidate = &info;
        }
    }
    return readyCandidate ? readyCandidate : &ifaceList->InterfaceInfo[0];
}

bool IsLikelyVirtualProfileName(const std::wstring& name) {
    std::wstring low = name;
    for (auto& ch : low) ch = static_cast<wchar_t>(towlower(ch));
    static constexpr const wchar_t* kVirtTokens[] = {
        L"clash", L"mihomo", L"meta", L"sing-box", L"sing-tun", L"wintun", L"utun",
        L"wireguard", L"tailscale", L"zerotier", L"openvpn", L"v2ray", L"nekobox",
        L"nekoray", L"hiddify", L"karing", L"flclash", L"verge", L"vpn", L"proxy",
        L"tunnel", L"virtual", L"hyper-v", L"vethernet", L"vmware", L"vbox", L"wsl",
    };
    for (const wchar_t* tok : kVirtTokens) {
        if (low.find(tok) != std::wstring::npos) return true;
    }
    return false;
}

}  // namespace

WifiStateSnapshot SystemControl::QueryWifiState(bool forceNetworkRefresh) {
    WifiStateSnapshot snap;
    const NetworkStatusInfo netInfo = SystemAudio::QueryNetworkStatus(forceNetworkRefresh);
    snap.ethernetConnected = netInfo.ethernetConnected;
    snap.ethernetName = netInfo.ethernetName;
    if (netInfo.medium == network_route::Medium::Ethernet) snap.ethernetAccess = netInfo.access;

    bool radioHas = false, radioOn = false, radioValid = false;
    QueryRadioState(wdr::RadioKind::WiFi, radioHas, radioOn, &radioValid);
    if (radioValid) {
        snap.hasAdapter = radioHas;
        snap.radioOn = radioOn;
    }

    bool inOptimisticWindow = false;
    bool optimisticOn = false;
    {
        const auto state = GetRadioCache();
        std::lock_guard<std::mutex> lk(state->mutex);
        if (GetTickCount64() < state->wifiOptimisticUntilMs) {
            inOptimisticWindow = true;
            optimisticOn = state->wifiOptimisticOn;
        }
    }

    bool wlanHasInterface = false;
    const auto& wlan = WlanApi();
    if (wlan.ReadyBasic()) {
        HANDLE hClient = nullptr;
        DWORD curVer = 0;
        if (wlan.openHandle(2, nullptr, &curVer, &hClient) == ERROR_SUCCESS && hClient) {
            const auto closeClient = [&wlan](HANDLE h) { wlan.closeHandle(h, nullptr); };
            const std::unique_ptr<void, decltype(closeClient)> client(hClient, closeClient);
            PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
            const DWORD enumRet = wlan.enumInterfaces(hClient, nullptr, &ifaceList);
            if (enumRet == ERROR_ACCESS_DENIED) {
                snap.locationPermissionDenied = true;
            }
            if (enumRet == ERROR_SUCCESS && ifaceList) {
                const std::unique_ptr<WLAN_INTERFACE_INFO_LIST, WlanApiTable::FreeMemoryFn>
                    interfaces(ifaceList, wlan.freeMemory);
                if (const WLAN_INTERFACE_INFO* bestIface = SelectBestWlanInterface(ifaceList)) {
                    wlanHasInterface = true;
                    snap.hasAdapter = true;
                    const auto& iface = *bestIface;
                    if (!radioValid || !radioHas) {
                        snap.radioOn = (iface.isState != wlan_interface_state_not_ready);
                    }

                    // 已知配置文件集合
                    std::unordered_set<std::wstring> savedProfiles;
                    PWLAN_PROFILE_INFO_LIST profList = nullptr;
                    if (wlan.getProfileList &&
                        wlan.getProfileList(hClient, &iface.InterfaceGuid, nullptr, &profList) == ERROR_SUCCESS &&
                        profList) {
                        const std::unique_ptr<WLAN_PROFILE_INFO_LIST, WlanApiTable::FreeMemoryFn>
                            profiles(profList, wlan.freeMemory);
                        for (DWORD i = 0; i < profList->dwNumberOfItems; ++i) {
                            savedProfiles.insert(profList->ProfileInfo[i].strProfileName);
                        }
                    }

                    // 当前连接状态（处于关 Wi-Fi 乐观窗口期内时忽略尚未落地的旧连接态，防止同帧回弹）
                    if (!(inOptimisticWindow && !optimisticOn) && wlan.queryInterface) {
                        DWORD connSize = 0;
                        PWLAN_CONNECTION_ATTRIBUTES connAttr = nullptr;
                        WLAN_OPCODE_VALUE_TYPE opType{};
                        const DWORD qRet = wlan.queryInterface(
                            hClient, &iface.InterfaceGuid, wlan_intf_opcode_current_connection, nullptr, &connSize,
                            reinterpret_cast<PVOID*>(&connAttr), &opType);
                        if (qRet == ERROR_SUCCESS && connAttr) {
                            const std::unique_ptr<WLAN_CONNECTION_ATTRIBUTES, WlanApiTable::FreeMemoryFn>
                                connection(connAttr, wlan.freeMemory);
                            if (connSize >= sizeof(*connAttr)) {
                                const auto& d = connAttr->wlanAssociationAttributes.dot11Ssid;
                                if (d.uSSIDLength && d.uSSIDLength <= sizeof(d.ucSSID)) {
                                    snap.connectedSsid =
                                        Utf8OrAnsiToWide(reinterpret_cast<const char*>(d.ucSSID), d.uSSIDLength);
                                }
                                snap.connectedSignal =
                                    static_cast<int>(connAttr->wlanAssociationAttributes.wlanSignalQuality);
                                snap.connected = !snap.connectedSsid.empty() ||
                                                 (connAttr->isState == wlan_interface_state_connected);
                                if (snap.connected) snap.radioOn = true;
                            }
                        } else if (qRet == ERROR_ACCESS_DENIED) {
                            snap.locationPermissionDenied = true;
                        }
                    }

                    // 附近可用 Wi-Fi 列表（按 SSID 去重取最强信号）
                    PWLAN_AVAILABLE_NETWORK_LIST netList = nullptr;
                    if (!(inOptimisticWindow && !optimisticOn) && wlan.getAvailableNetworkList) {
                        const DWORD listRet = wlan.getAvailableNetworkList(
                            hClient, &iface.InterfaceGuid,
                            WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES, nullptr, &netList);
                        if (listRet == ERROR_ACCESS_DENIED) {
                            snap.locationPermissionDenied = true;
                        }
                        if (listRet == ERROR_SUCCESS && netList) {
                            const std::unique_ptr<WLAN_AVAILABLE_NETWORK_LIST, WlanApiTable::FreeMemoryFn>
                                networks(netList, wlan.freeMemory);
                            std::unordered_map<std::wstring, WifiNetworkItem> dedup;
                            for (DWORD i = 0; i < netList->dwNumberOfItems; ++i) {
                                const auto& n = netList->Network[i];
                                if (!n.dot11Ssid.uSSIDLength ||
                                    n.dot11Ssid.uSSIDLength > sizeof(n.dot11Ssid.ucSSID)) continue;
                                std::wstring ssid = Utf8OrAnsiToWide(
                                    reinterpret_cast<const char*>(n.dot11Ssid.ucSSID), n.dot11Ssid.uSSIDLength);
                                if (ssid.empty()) continue;

                                WifiNetworkItem item;
                                item.ssid = ssid;
                                item.profileName = n.strProfileName;
                                item.signalQuality = static_cast<int>(n.wlanSignalQuality);
                                item.connected = (n.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0 ||
                                                 (snap.connected && ssid == snap.connectedSsid);
                                item.secured = (n.bSecurityEnabled != FALSE);
                                item.hasProfile =
                                    (n.dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) != 0 ||
                                    (!item.profileName.empty()) || (savedProfiles.count(ssid) > 0);
                                if (item.profileName.empty() && savedProfiles.count(ssid) > 0) item.profileName = ssid;

                                auto it = dedup.find(ssid);
                                if (it == dedup.end()) {
                                    dedup.emplace(ssid, std::move(item));
                                } else {
                                    if (item.connected) it->second.connected = true;
                                    if (item.hasProfile) {
                                        it->second.hasProfile = true;
                                        if (it->second.profileName.empty()) it->second.profileName = item.profileName;
                                    }
                                    if (item.signalQuality > it->second.signalQuality) {
                                        it->second.signalQuality = item.signalQuality;
                                    }
                                }
                            }

                            for (auto& [k, v] : dedup) snap.networks.push_back(std::move(v));
                            std::sort(snap.networks.begin(), snap.networks.end(),
                                      [](const WifiNetworkItem& a, const WifiNetworkItem& b) {
                                          if (a.connected != b.connected) return a.connected > b.connected;
                                          if (a.hasProfile != b.hasProfile) return a.hasProfile > b.hasProfile;
                                          return a.signalQuality > b.signalQuality;
                                      });
                        }
                    }
                }
            }
        }
    }

    // TUN / Win11 关闭定位权限场景兜底：若 WlanEnumInterfaces 或 WlanQueryInterface 因位置服务关闭被拒 (ERROR_ACCESS_DENIED)，
    // 完整复用 SystemAudio::QueryNetworkStatus 已核验的物理 Wi-Fi 连接、信号强度与 INetworkListManager / Profile 名称。
    if (netInfo.hasWifiAdapter && !wlanHasInterface && !radioValid && !(inOptimisticWindow && !optimisticOn)) {
        snap.radioOn = true;
    }
    if (!(inOptimisticWindow && !optimisticOn) && netInfo.wifiConnected) {
        if (!snap.connected) {
            snap.connected = true;
            snap.radioOn = true;
        }
        if (snap.connectedSsid.empty()) {
            snap.connectedSsid = !netInfo.wifiSsid.empty() ? netInfo.wifiSsid : L"Wi-Fi";
        }
        if (snap.connectedSignal <= 0) {
            snap.connectedSignal = (netInfo.wifiSignal > 0) ? netInfo.wifiSignal : 85;
        }
    }

    if (!(inOptimisticWindow && !optimisticOn) && snap.connected && !snap.connectedSsid.empty()) {
        bool foundConnected = false;
        for (auto& item : snap.networks) {
            if (item.ssid == snap.connectedSsid) {
                item.connected = true;
                if (item.signalQuality <= 0 && snap.connectedSignal > 0) {
                    item.signalQuality = snap.connectedSignal;
                }
                foundConnected = true;
                break;
            }
        }
        if (!foundConnected) {
            WifiNetworkItem curItem;
            curItem.ssid = snap.connectedSsid;
            curItem.profileName = snap.connectedSsid;
            curItem.signalQuality = snap.connectedSignal > 0 ? snap.connectedSignal : 80;
            curItem.connected = true;
            curItem.secured = true;
            curItem.hasProfile = true;
            snap.networks.insert(snap.networks.begin(), std::move(curItem));
        }
    }

    // 物理网卡强权威校验：以 SystemAudio::QueryNetworkStatus().hasWifiAdapter 与 WlanEnumInterfaces 真实结果为准，
    // 无物理 Wi-Fi 网卡的纯有线台式机严禁误显 Wi-Fi！
    if (!netInfo.hasWifiAdapter && !wlanHasInterface) {
        snap.hasAdapter = false;
        snap.radioOn = false;
        snap.connected = false;
        snap.connectedSsid.clear();
        snap.connectedSignal = 0;
        snap.networks.clear();
        return snap;
    }

    snap.hasAdapter = true;
    if (inOptimisticWindow) {
        snap.radioOn = optimisticOn;
        if (!optimisticOn) {
            snap.connected = false;
            snap.connectedSsid.clear();
            snap.connectedSignal = 0;
            snap.networks.clear();
        }
    }
    return snap;
}

bool SystemControl::SetWifiRadioEnabled(bool on) {
    return SetRadioState(wdr::RadioKind::WiFi, on);
}

bool SystemControl::TriggerWifiScan() {
    const auto& wlan = WlanApi();
    if (!wlan.ReadyBasic() || !wlan.scan) return false;
    HANDLE hClient = nullptr;
    DWORD curVer = 0;
    if (wlan.openHandle(2, nullptr, &curVer, &hClient) != ERROR_SUCCESS || !hClient) return false;
    bool ok = false;
    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (wlan.enumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList) {
        if (const WLAN_INTERFACE_INFO* bestIface = SelectBestWlanInterface(ifaceList)) {
            ok = (wlan.scan(hClient, &bestIface->InterfaceGuid, nullptr, nullptr, nullptr) == ERROR_SUCCESS);
        }
        wlan.freeMemory(ifaceList);
    }
    wlan.closeHandle(hClient, nullptr);
    return ok;
}

bool SystemControl::ConnectWifiProfile(const std::wstring& ssid, const std::wstring& profileName,
                                       const std::wstring& optionalPassword,
                                       std::wstring* outError) {
    if (ssid.empty() && profileName.empty()) {
        if (outError) *outError = L"缺少有效的 Wi-Fi 网络名称";
        return false;
    }
    const auto& wlan = WlanApi();
    if (!wlan.ReadyBasic() || !wlan.connect) {
        if (outError) *outError = L"当前系统未安装或未启用 WLAN 服务";
        return false;
    }
    HANDLE hClient = nullptr;
    DWORD curVer = 0;
    if (wlan.openHandle(2, nullptr, &curVer, &hClient) != ERROR_SUCCESS || !hClient) {
        if (outError) *outError = L"无法打开系统 WLAN 客户端句柄";
        return false;
    }

    bool ok = false;
    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (wlan.enumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList) {
        if (const WLAN_INTERFACE_INFO* bestIface = SelectBestWlanInterface(ifaceList)) {
            const GUID guid = bestIface->InterfaceGuid;
            std::wstring useProfile = profileName.empty() ? ssid : profileName;

            std::unordered_set<std::wstring> savedProfiles;
            PWLAN_PROFILE_INFO_LIST profList = nullptr;
            if (wlan.getProfileList &&
                wlan.getProfileList(hClient, &guid, nullptr, &profList) == ERROR_SUCCESS && profList) {
                for (DWORD i = 0; i < profList->dwNumberOfItems; ++i) {
                    savedProfiles.insert(profList->ProfileInfo[i].strProfileName);
                }
                wlan.freeMemory(profList);
            }

            const bool profileAlreadyExists = (!useProfile.empty() && savedProfiles.count(useProfile) > 0);
            bool needWriteProfile = false;
            bool allowOverwrite = false;

            if (!optionalPassword.empty()) {
                needWriteProfile = true;
                allowOverwrite = true;
            } else if (profileName.empty()) {
                if (profileAlreadyExists) {
                    // 已有保存的 Profile（可能为 WPA2/WPA3/企业加密）：直接复用，严禁以开放配置覆写！
                    needWriteProfile = false;
                } else {
                    // 检查扫描列表确认是否为加密网络；仅当明确扫描到开放网络或未发现加密记录且 Profile 不存在时才生成 open Profile
                    bool foundInScan = false;
                    bool scannedSecured = false;
                    PWLAN_AVAILABLE_NETWORK_LIST netList = nullptr;
                    if (wlan.getAvailableNetworkList &&
                        wlan.getAvailableNetworkList(
                            hClient, &guid, WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES,
                            nullptr, &netList) == ERROR_SUCCESS &&
                        netList) {
                        for (DWORD i = 0; i < netList->dwNumberOfItems; ++i) {
                            const auto& n = netList->Network[i];
                            if (n.dot11Ssid.uSSIDLength == 0) continue;
                            const std::wstring nSsid = Utf8OrAnsiToWide(
                                reinterpret_cast<const char*>(n.dot11Ssid.ucSSID), n.dot11Ssid.uSSIDLength);
                            if (nSsid == ssid) {
                                foundInScan = true;
                                if (n.bSecurityEnabled != FALSE) {
                                    scannedSecured = true;
                                }
                            }
                        }
                        wlan.freeMemory(netList);
                    }
                    if (foundInScan && scannedSecured) {
                        if (outError) *outError = L"该 Wi-Fi 网络已启用安全加密，请输入密码后再连接";
                        LOG(L"SystemControl::ConnectWifiProfile blocked insecure profile overwrite");
                        wlan.freeMemory(ifaceList);
                        wlan.closeHandle(hClient, nullptr);
                        return false;
                    }
                    needWriteProfile = true;
                    allowOverwrite = false;  // 严禁覆写已有加密 Profile
                }
            }

            bool profileReady = true;
            if (needWriteProfile) {
                if (!wlan.setProfile) {
                    if (outError) *outError = L"系统 WLAN 组件不支持写入网络配置";
                    profileReady = false;
                } else {
                    const std::string ssidUtf8 = WideToUtf8Local(ssid);
                    const std::wstring hexSsid = BytesToHex(ssidUtf8);
                    const std::wstring escSsid = XmlEscape(ssid);
                    auto buildWifiXml = [&](const wchar_t* authAlgo, const wchar_t* encAlgo,
                                            bool withPassword) -> std::wstring {
                        if (withPassword) {
                            return L"<?xml version=\"1.0\"?>"
                                   L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">"
                                   L"<name>" + escSsid + L"</name>"
                                   L"<SSIDConfig><SSID><hex>" + hexSsid + L"</hex><name>" + escSsid +
                                   L"</name></SSID></SSIDConfig>"
                                   L"<connectionType>ESS</connectionType><connectionMode>auto</connectionMode>"
                                   L"<MSM><security><authEncryption>"
                                   L"<authentication>" + std::wstring(authAlgo) + L"</authentication>"
                                   L"<encryption>" + std::wstring(encAlgo) + L"</encryption>"
                                   L"<useOneX>false</useOneX></authEncryption>"
                                   L"<sharedKey><keyType>passPhrase</keyType><protected>false</protected>"
                                   L"<keyMaterial>" + XmlEscape(optionalPassword) +
                                   L"</keyMaterial></sharedKey></security></MSM></WLANProfile>";
                        }
                        return L"<?xml version=\"1.0\"?>"
                               L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">"
                               L"<name>" + escSsid + L"</name>"
                               L"<SSIDConfig><SSID><hex>" + hexSsid + L"</hex><name>" + escSsid +
                               L"</name></SSID></SSIDConfig>"
                               L"<connectionType>ESS</connectionType><connectionMode>manual</connectionMode>"
                               L"<MSM><security><authEncryption>"
                               L"<authentication>open</authentication><encryption>none</encryption>"
                               L"<useOneX>false</useOneX></authEncryption></security></MSM></WLANProfile>";
                    };

                    // UX-17：扫描当前 SSID 的认证协议，WPA3-SAE 路由器优先写 WPA3SAE（若驱动不支持则自动回退 WPA2PSK）
                    bool preferWpa3Sae = false;
                    if (!optionalPassword.empty() && wlan.getAvailableNetworkList) {
                        PWLAN_AVAILABLE_NETWORK_LIST authNetList = nullptr;
                        if (wlan.getAvailableNetworkList(
                                hClient, &guid, WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES,
                                nullptr, &authNetList) == ERROR_SUCCESS &&
                            authNetList) {
                            for (DWORD i = 0; i < authNetList->dwNumberOfItems; ++i) {
                                const auto& n = authNetList->Network[i];
                                if (n.dot11Ssid.uSSIDLength == 0) continue;
                                const std::wstring nSsid = Utf8OrAnsiToWide(
                                    reinterpret_cast<const char*>(n.dot11Ssid.ucSSID), n.dot11Ssid.uSSIDLength);
                                if (nSsid == ssid) {
                                    // DOT11_AUTH_ALGO_WPA3_SAE = 9
                                    if (static_cast<int>(n.dot11DefaultAuthAlgorithm) == 9) {
                                        preferWpa3Sae = true;
                                    }
                                    break;
                                }
                            }
                            wlan.freeMemory(authNetList);
                        }
                    }

                    DWORD reasonCode = 0;
                    DWORD setRet = ERROR_INVALID_PARAMETER;
                    if (!optionalPassword.empty()) {
                        if (preferWpa3Sae) {
                            const std::wstring wpa3Xml = buildWifiXml(L"WPA3SAE", L"AES", true);
                            setRet = wlan.setProfile(
                                hClient, &guid, 0, wpa3Xml.c_str(), nullptr, allowOverwrite ? TRUE : FALSE, nullptr,
                                &reasonCode);
                        }
                        if (setRet != ERROR_SUCCESS) {
                            const std::wstring wpa2Xml = buildWifiXml(L"WPA2PSK", L"AES", true);
                            setRet = wlan.setProfile(
                                hClient, &guid, 0, wpa2Xml.c_str(), nullptr, allowOverwrite ? TRUE : FALSE, nullptr,
                                &reasonCode);
                        }
                    } else {
                        const std::wstring openXml = buildWifiXml(L"open", L"none", false);
                        setRet = wlan.setProfile(
                            hClient, &guid, 0, openXml.c_str(), nullptr, allowOverwrite ? TRUE : FALSE, nullptr,
                            &reasonCode);
                    }
                    if (setRet != ERROR_SUCCESS) {
                        if (outError) {
                            *outError = L"写入 Wi-Fi 配置失败（错误码 " + std::to_wstring(setRet) +
                                        L"，原因码 " + std::to_wstring(reasonCode) + L"）";
                        }
                        LOG(L"SystemControl::ConnectWifiProfile WlanSetProfile failed ret=%lu reason=%lu",
                            setRet, reasonCode);
                        profileReady = false;
                    } else {
                        useProfile = ssid;
                    }
                }
            }

            if (profileReady) {
                WLAN_CONNECTION_PARAMETERS params{};
                params.wlanConnectionMode = wlan_connection_mode_profile;
                params.strProfile = useProfile.c_str();
                params.dot11BssType = dot11_BSS_type_any;
                const DWORD connRet = wlan.connect(hClient, &guid, &params, nullptr);
                ok = (connRet == ERROR_SUCCESS);
                if (!ok) {
                    if (outError) {
                        *outError = L"发起 Wi-Fi 连接失败（错误码 " + std::to_wstring(connRet) + L"）";
                    }
                    LOG(L"SystemControl::ConnectWifiProfile WlanConnect failed ret=%lu", connRet);
                }
            }
        } else if (outError) {
            *outError = L"未检测到可用的物理 Wi-Fi 无线网卡";
        }
        wlan.freeMemory(ifaceList);
    } else if (outError) {
        *outError = L"枚举系统无线网卡接口失败";
    }

    wlan.closeHandle(hClient, nullptr);
    return ok;
}

bool SystemControl::DisconnectWifi() {
    const auto& wlan = WlanApi();
    if (!wlan.ReadyBasic() || !wlan.disconnect) return false;
    HANDLE hClient = nullptr;
    DWORD curVer = 0;
    if (wlan.openHandle(2, nullptr, &curVer, &hClient) != ERROR_SUCCESS || !hClient) return false;
    bool ok = false;
    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (wlan.enumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList) {
        if (const WLAN_INTERFACE_INFO* bestIface = SelectBestWlanInterface(ifaceList)) {
            ok = (wlan.disconnect(hClient, &bestIface->InterfaceGuid, nullptr) == ERROR_SUCCESS);
        }
        wlan.freeMemory(ifaceList);
    }
    wlan.closeHandle(hClient, nullptr);
    return ok;
}

// ---- 蓝牙（Classic BR/EDR + BLE 低功耗鼠标/键盘/耳机全量异步缓存枚举）----

void SystemControl::RequestBluetoothRefresh(HWND notifyHwnd, UINT notifyMsg) {
    RefreshRadioCacheAsync();
    RefreshBluetoothDevicesAsync(notifyHwnd, notifyMsg);
}

void SystemControl::CancelBluetoothNotifications(HWND notifyHwnd) {
    const auto state = GetBluetoothCache();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->refresh.notify.hwnd == notifyHwnd) state->refresh.notify = {};
}

BluetoothStateSnapshot SystemControl::QueryBluetoothState(HWND notifyHwnd, UINT notifyMsg) {
    bool radioValid = false, radioHas = false, radioOn = false;
    QueryRadioState(wdr::RadioKind::Bluetooth, radioHas, radioOn, &radioValid);

    const auto state = GetBluetoothCache();
    BluetoothStateSnapshot snap;
    bool needRefresh;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        snap = state->snapshot;
        const auto now = GetTickCount64();
        if (state->refresh.busy && now - state->startedMs >= kPairRefreshBudgetMs) MarkBluetoothStale(snap);
        needRefresh = !state->updatedMs || now - state->updatedMs > 1500;
    }
    if (needRefresh) RefreshBluetoothDevicesAsync(notifyHwnd, notifyMsg);
    bluetooth_snapshot::ApplyRadio(snap, radioValid, radioHas, radioOn);
    return snap;
}

bool SystemControl::SetBluetoothRadioEnabled(bool on) {
    if (!SetRadioState(wdr::RadioKind::Bluetooth, on)) return false;
    const auto state = GetBluetoothCache();
    std::lock_guard<std::mutex> lock(state->mutex);
    state->refresh.Invalidate();
    state->updatedMs = 0;
    if (state->snapshot.devices.empty()) state->snapshot.listState = BluetoothListState::Loading;
    else MarkBluetoothStale(state->snapshot);
    return true;
}

namespace {

namespace wnc = winrt::Windows::Networking::Connectivity;
namespace wnno = winrt::Windows::Networking::NetworkOperators;

struct HotspotCache {
    struct Listener {
        HWND hwnd = nullptr;
        UINT msg = 0;
        void Post(WPARAM ok = 0, LPARAM action = 0) const {
            DWORD pid = 0;
            if (hwnd && msg && GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId()) {
                PostMessageW(hwnd, msg, ok, action);
            }
        }
    };
    std::mutex mutex;
    HotspotStateSnapshot snap{};
    ULONGLONG updatedMs = 0;
    uint64_t revision = 0;
    bool refreshing = false;
    bool pending = false;
    bool toggling = false;
    bool desired = false;
    Listener reader, writer;
};

std::shared_ptr<HotspotCache> GetHotspotCache() {
    static const auto cache = std::make_shared<HotspotCache>();
    return cache;
}

wnc::ConnectionProfile SelectHotspotConnectionProfile() {
    // 模块5 #6：优先选择具备真实外网连通性 (InternetAccess) 的物理连接（以太网或 Wi-Fi），
    // 绝不因连着一个无外网的打印机/相机局域网 Wi-Fi 就放弃有外网的有线以太网！
    const auto all = wnc::NetworkInformation::GetConnectionProfiles();
    wnc::ConnectionProfile physInetWlan{nullptr};
    wnc::ConnectionProfile physInetWired{nullptr};
    wnc::ConnectionProfile physLocalBest{nullptr};
    wnc::ConnectionProfile fallback{nullptr};
    if (all) {
        for (const auto& p : all) {
            if (!p) continue;
            if (!fallback) fallback = p;
            const std::wstring pname(p.ProfileName());
            const bool isVirt = IsLikelyVirtualProfileName(pname);
            const auto level = p.GetNetworkConnectivityLevel();
            if (!isVirt && level != wnc::NetworkConnectivityLevel::None) {
                if (level == wnc::NetworkConnectivityLevel::InternetAccess) {
                    if (p.IsWlanConnectionProfile()) {
                        if (!physInetWlan) physInetWlan = p;
                    } else {
                        if (!physInetWired) physInetWired = p;
                    }
                } else if (!physLocalBest) {
                    physLocalBest = p;
                }
            }
        }
    }
    if (physInetWired) return physInetWired;
    if (physInetWlan) return physInetWlan;
    auto inet = wnc::NetworkInformation::GetInternetConnectionProfile();
    if (inet && !IsLikelyVirtualProfileName(std::wstring(inet.ProfileName()))) return inet;
    if (physLocalBest) return physLocalBest;
    if (inet) return inet;
    return fallback;
}

HotspotStateSnapshot ProbeHotspotStateSync() {
    HotspotStateSnapshot out;
    out.probed = true;
    try {
        auto profile = SelectHotspotConnectionProfile();
        if (!profile) {
            out.supported = false;
            out.statusText = L"未连接可共享网络";
            return out;
        }
        const auto cap = wnno::NetworkOperatorTetheringManager::GetTetheringCapabilityFromConnectionProfile(profile);
        auto mgr = wnno::NetworkOperatorTetheringManager::CreateFromConnectionProfile(profile);
        if (!mgr) {
            out.supported = false;
            out.statusText = L"热点服务不可用";
            return out;
        }
        const auto op = mgr.TetheringOperationalState();
        out.enabled = (op == wnno::TetheringOperationalState::On);
        out.transitioning = (op == wnno::TetheringOperationalState::InTransition);
        out.clientCount = out.enabled ? static_cast<int>(mgr.ClientCount()) : 0;
        out.supported = out.enabled || out.transitioning || (cap == wnno::TetheringCapability::Enabled);
        if (out.enabled) {
            out.statusText =
                out.clientCount > 0 ? (std::to_wstring(out.clientCount) + L" 台已连") : std::wstring(L"已开启");
        } else if (out.transitioning) {
            out.statusText = L"切换中";
        } else if (!out.supported) {
            out.statusText = (cap == wnno::TetheringCapability::DisabledByHardwareLimitation)
                                 ? L"无可用热点网卡"
                                 : L"系统暂不支持热点";
        } else {
            out.statusText = L"已关闭";
        }
    } catch (...) {
        out.supported = false;
        out.enabled = false;
        out.transitioning = false;
        out.statusText = L"系统暂不支持热点";
    }
    return out;
}

}  // namespace

HotspotStateSnapshot SystemControl::QueryHotspotState() {
    const auto state = GetHotspotCache();
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->snap;
}

void SystemControl::CancelHotspotNotifications(HWND notifyHwnd) {
    const auto state = GetHotspotCache();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->reader.hwnd == notifyHwnd) {
        state->reader = {};
        state->pending = false;
    }
    if (state->writer.hwnd == notifyHwnd) state->writer = {};
}

// Caller holds the cache lock. A burst during a read or toggle leaves exactly
// one trailing read; the pre-toggle result must not roll back a completed write.
static void StartHotspotReadLocked(const std::shared_ptr<HotspotCache>& state) {
    if (!state->pending || state->refreshing || state->toggling) return;
    state->pending = false;
    state->refreshing = true;
    try {
        std::thread([state, revision = state->revision]() mutable {
            WinrtApartmentGuard guard(winrt::apartment_type::multi_threaded);
            for (;;) {
                auto fresh = ProbeHotspotStateSync();
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->revision == revision) {
                    state->snap = std::move(fresh);
                    state->updatedMs = GetTickCount64();
                    state->reader.Post();
                }
                if (!state->pending || state->toggling) {
                    state->refreshing = false;
                    if (!state->pending) state->reader = {};
                    return;
                }
                state->pending = false;
                revision = state->revision;
            }
        }).detach();
    } catch (const std::system_error&) {
        state->refreshing = false;
        state->reader = {};
        state->updatedMs = 0;  // permit the next timer refresh
    }
}

void SystemControl::RequestHotspotRefresh(HWND notifyHwnd, UINT notifyMsg) {
    const auto state = GetHotspotCache();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->refreshing && !state->toggling && state->updatedMs &&
        GetTickCount64() - state->updatedMs < 2000) return;
    if (notifyHwnd && notifyMsg) state->reader = {notifyHwnd, notifyMsg};
    state->pending = true;
    StartHotspotReadLocked(state);
}

static void RunHotspotWriter(std::shared_ptr<HotspotCache> state) {
    WinrtApartmentGuard guard(winrt::apartment_type::multi_threaded);
    for (;;) {
        bool enable;
        uint64_t issued;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            issued = state->revision;
            enable = state->desired;
        }
        bool ok = false;
        std::wstring failHint;
        try {
            auto profile = SelectHotspotConnectionProfile();
            if (profile) {
                auto mgr = wnno::NetworkOperatorTetheringManager::CreateFromConnectionProfile(profile);
                if (mgr) {
                    auto op = enable ? mgr.StartTetheringAsync() : mgr.StopTetheringAsync();
                    if (WaitWinrtOpWithTimeout(op, 12000)) {
                        const auto res = op.GetResults();
                        ok = (res.Status() == wnno::TetheringOperationStatus::Success);
                        if (!ok) {
                            failHint = res.AdditionalErrorMessage().empty()
                                           ? L"切换热点失败，请确认已开启 Wi-Fi"
                                           : std::wstring(res.AdditionalErrorMessage());
                        }
                    } else {
                        ok = false;
                        failHint = L"切换热点超时，请检查无线网卡或系统热点设置";
                    }
                }
            } else {
                failHint = L"未连接可共享网络";
            }
        } catch (...) {
            ok = false;
            failHint = L"无法直接切换，右键可打开系统热点设置";
        }
        HotspotStateSnapshot fresh = ProbeHotspotStateSync();
        if (!ok && !failHint.empty()) {
            fresh.statusText = failHint;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        if (issued != state->revision &&
            (enable != state->desired || !ok || !fresh.probed || fresh.transitioning || fresh.enabled != state->desired)) continue;
        state->snap = std::move(fresh);
        state->updatedMs = GetTickCount64();
        state->toggling = false;
        state->writer.Post(ok ? 1 : 0, 1);
        state->writer = {};
        StartHotspotReadLocked(state);
        return;
    }
}

void SystemControl::SetHotspotEnabledAsync(bool enable, HWND notifyHwnd, UINT notifyMsg) {
    const auto state = GetHotspotCache();
    std::lock_guard<std::mutex> lock(state->mutex);
    ++state->revision;
    state->desired = enable;
    state->writer = {notifyHwnd, notifyMsg};
    state->snap.transitioning = true;
    state->snap.statusText = enable ? L"开启中" : L"关闭中";
    if (state->toggling) return;  // the active writer checks revision before publishing
    state->toggling = true;
    try {
        std::thread(RunHotspotWriter, state).detach();
    } catch (const std::system_error&) {
        state->toggling = false;
        state->updatedMs = 0;
        state->snap.transitioning = false;
        state->snap.statusText = L"热点任务启动失败，请重试";
        state->writer.Post();
        state->writer = {};
    }
}

namespace {

void FindDesktopDefViewAndListView(HWND& outDefView, HWND& outListView) {
    outDefView = nullptr;
    outListView = nullptr;
    if (HWND progman = FindWindowW(L"Progman", nullptr)) {
        if (HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr)) {
            if (HWND lv = FindWindowExW(defView, nullptr, L"SysListView32", nullptr)) {
                outDefView = defView;
                outListView = lv;
                return;
            }
        }
    }
    struct DesktopFindCtx {
        HWND defView = nullptr;
        HWND listView = nullptr;
    } ctx{};
    EnumWindows(
        [](HWND top, LPARAM lp) -> BOOL {
            wchar_t cls[32]{};
            if (GetClassNameW(top, cls, ARRAYSIZE(cls)) && wcscmp(cls, L"WorkerW") == 0) {
                if (HWND defView = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr)) {
                    if (HWND lv = FindWindowExW(defView, nullptr, L"SysListView32", nullptr)) {
                        auto* c = reinterpret_cast<DesktopFindCtx*>(lp);
                        c->defView = defView;
                        c->listView = lv;
                        return FALSE;
                    }
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    outDefView = ctx.defView;
    outListView = ctx.listView;
}

void PersistDesktopIconsRegistryState(bool hideIcons) {
    SHELLSTATEW ss{};
    ss.fHideIcons = hideIcons ? TRUE : FALSE;
    SHGetSetSettings(&ss, SSF_HIDEICONS, TRUE);

    HKEY hAdv = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &hAdv, nullptr) == ERROR_SUCCESS &&
        hAdv) {
        const DWORD val = hideIcons ? 1u : 0u;
        RegSetValueExW(hAdv, L"HideIcons", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(hAdv);
    }
}

}  // namespace

bool SystemControl::AreDesktopIconsVisible() {
    SHELLSTATEW ss{};
    SHGetSetSettings(&ss, SSF_HIDEICONS, FALSE);
    const bool shellVisible = (ss.fHideIcons == 0);

    HWND defView = nullptr;
    HWND lv = nullptr;
    FindDesktopDefViewAndListView(defView, lv);
    if (lv && IsWindow(lv)) {
        const bool lvVisible = (IsWindowVisible(lv) != FALSE);
        // BUG-14 核心自愈判据：只有 SysListView32 可见且 Shell CDefView 内部 SSF_HIDEICONS==0（未处于冻结态）才算健康可见！
        // 一旦检测到「ListView 被强行 SW_SHOW 可见但 SSF_HIDEICONS=1 导致桌面新增图片不实时显示」的脑裂态，
        // 返回 false 使 BootGuard 或状态切换立即通过原生 0x7402 治愈 CDefView 实时监听！
        return lvVisible && shellVisible;
    }
    return shellVisible;
}

bool SystemControl::SetDesktopIconsVisible(bool visible) {
    HWND defView = nullptr;
    HWND lv = nullptr;
    FindDesktopDefViewAndListView(defView, lv);
    if (!lv || !IsWindow(lv)) {
        PersistDesktopIconsRegistryState(!visible);
        return false;
    }

    SHELLSTATEW ss{};
    SHGetSetSettings(&ss, SSF_HIDEICONS, FALSE);
    const bool shellVis = (ss.fHideIcons == 0);
    const bool lvVis = (IsWindowVisible(lv) != FALSE);

    // BUG-14 根因修复：
    // 1) 严禁在向 SHELLDLL_DefView 发送 WM_COMMAND(0x7402 / IDM_SHVIEW_TOGGLEDESKTOP) 之前调用 PersistDesktopIconsRegistryState(!visible)！
    //    因为 Explorer CDefView::_ToggleDesktop() 会读取当前 SSF_HIDEICONS 并对其取反；若提前把 SSF_HIDEICONS 写为 0，
    //    0x7402 会反将其翻转为 1（_fHideIcons=TRUE 冻结新文件插入），随后旧版又裸调 ShowWindow(lv, SW_SHOW) 造成「旧图标可见、新存桌面图片永不显示」脑裂！
    // 2) 若当前处于历史遗留脑裂态（lvVis != shellVis 且 shellVis == visible），先将 SSF_HIDEICONS 对齐到 !visible，
    //    再统一由单次 0x7402 让 Explorer CDefView 原生原子切换 _fHideIcons、ListView 可见性与 SHChangeNotify 监听，全程严禁裸调 ShowWindow(lv)！
    const bool splitBrain = (lvVis != shellVis);
    if (lvVis != visible || shellVis != visible) {
        if (defView && IsWindow(defView) && !IsHungAppWindow(defView)) {
            if (shellVis == visible) {
                SHELLSTATEW alignSs{};
                alignSs.fHideIcons = visible ? TRUE : FALSE;
                SHGetSetSettings(&alignSs, SSF_HIDEICONS, TRUE);
            }
            DWORD_PTR res = 0;
            SendMessageTimeoutW(defView, WM_COMMAND, 0x7402, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1200, &res);
            if (visible && splitBrain) {
                // 治愈脑裂态后主动通知 Shell 刷新桌面目录视图，使冻结期间下载/保存的图片立刻浮现
                PWSTR deskPath = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &deskPath)) && deskPath) {
                    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, deskPath, nullptr);
                    CoTaskMemFree(deskPath);
                }
            }
        }
    }

    // 3. 在 0x7402 完成后再落盘同步注册表 HideIcons，确保与 CDefView 内存态 100% 一致
    const bool finalLvVis = (IsWindowVisible(lv) != FALSE);
    if (finalLvVis == visible) {
        PersistDesktopIconsRegistryState(!visible);
    }
    return finalLvVis == visible;
}

bool SystemControl::ToggleDesktopIcons() {
    const bool next = !AreDesktopIconsVisible();
    SetDesktopIconsVisible(next);
    return next;
}
