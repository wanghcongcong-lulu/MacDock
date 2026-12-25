#include "pch.h"
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
#include "core/FixtureBoundary.h"
#endif

#include <audiopolicy.h>
#include <cfgmgr32.h>
#include <dxgi1_4.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <netlistmgr.h>
#include <powrprof.h>
#include <setupapi.h>
#include <tcpestats.h>
#include <tcpmib.h>
#include <udpmib.h>
#include <wlanapi.h>

#include <winrt/Windows.Networking.Connectivity.h>

#include <condition_variable>
#include <cmath>
#include <memory>
#include <new>
#include <utility>
#include "shell/VolumeIntent.h"
#include <unordered_map>
#include <unordered_set>

#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/SystemAudio.h"
#include "shell/AudioPulseWatch.h"
#include "shell/WorkAreaLogic.h"

namespace {

winrt::com_ptr<IAudioEndpointVolume> OpenDefaultEndpointVolume() {
    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(enumerator.put()))) ||
        !enumerator) {
        return nullptr;
    }
    winrt::com_ptr<IMMDevice> device;
    // 与 EnumerateOutputDevices 统一默认设备角色优先级（先 eMultimedia 再回退 eConsole），防止音量条与勾选设备不一致
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, device.put())) || !device) {
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put())) || !device) {
            return nullptr;
        }
    }
    winrt::com_ptr<IAudioEndpointVolume> vol;
    if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(vol.put())))) {
        return nullptr;
    }
    return vol;
}

// CoreAudio IPolicyConfig / IPolicyConfigVista 未公开 COM 接口（Windows 7/10/11 切换系统默认播放设备标准方案）
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

struct __declspec(uuid("568b9108-44bf-40b4-9006-86afe5b5a620")) IPolicyConfigVista : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

constexpr CLSID kClsidPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
constexpr CLSID kClsidPolicyConfigVistaClient = {
    0x294935ce, 0xf637, 0x4e7c, {0xa4, 0x1b, 0xab, 0x25, 0x54, 0x60, 0xb8, 0x62}};
constexpr PROPERTYKEY kPkeyDevFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
constexpr PROPERTYKEY kPkeyAudioFormFactor = {
    {0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};

int ClassifyAudioOutputKind(uint32_t formFactor, const std::wstring& name) {
    // EndpointFormFactor: Headphones=3, Headset=5, DigitalAudioDisplayDevice=9
    if (formFactor == 3 || formFactor == 5) return 1;
    if (formFactor == 9) return 2;
    const std::wstring low = AppResolver::NormalizeLower(name);
    if (low.find(L"airpods") != std::wstring::npos || low.find(L"headphone") != std::wstring::npos ||
        low.find(L"headset") != std::wstring::npos || low.find(L"earphone") != std::wstring::npos ||
        low.find(L"buds") != std::wstring::npos || low.find(L"耳机") != std::wstring::npos ||
        low.find(L"耳麦") != std::wstring::npos) {
        return 1;
    }
    if (low.find(L"hdmi") != std::wstring::npos || low.find(L"display") != std::wstring::npos ||
        low.find(L"monitor") != std::wstring::npos || low.find(L"nvidia") != std::wstring::npos ||
        low.find(L"显示器") != std::wstring::npos) {
        return 2;
    }
    return 0;
}

void SendMediaKey(WORD vk) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return;
#else
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = vk;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
#endif
}

uint64_t FileTimeToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

std::wstring FormatMinutesChinese(int mins) {
    if (mins <= 0) return L"不到 1 分钟";
    const int h = mins / 60;
    const int m = mins % 60;
    wchar_t buf[48]{};
    if (h > 0 && m > 0) swprintf_s(buf, L"%d 小时 %d 分钟", h, m);
    else if (h > 0) swprintf_s(buf, L"%d 小时", h);
    else swprintf_s(buf, L"%d 分钟", m);
    return buf;
}

// BUG-10 高频音量无锁合并异步引擎：
// UI 线程拖动滑块/滚轮调节时 0ms 写入内存乐观态并唤醒后台常驻 MTA 工作线程合并提交 CoreAudio RPC，
// 工作线程复用持久缓存的 IAudioEndpointVolume（仅在切换输出设备或端点失效时重建），彻底消灭 UI 线程每像素 CoCreateInstance + RPC 卡顿！
struct AsyncVolumeController {
    using Intent = volume_intent::Pending;
    struct State {
        std::mutex mu;
        Intent pending;
        audio_pulse::RetryGate retry;
        uint64_t epoch = 1;
        ULONGLONG sampled = 0;
        unsigned switching = 0;
        float level = 0.0f;
        bool muted = false;
        bool valid = false;
        bool read = false;
        bool busy = false;
        bool closed = false;

        void Reset() noexcept {
            ++epoch;
            valid = read = false;
            pending = {};
            retry.Ready();
        }
        bool Current(uint64_t generation) {
            std::lock_guard lock(mu);
            return epoch == generation && !closed && !switching;
        }
    };

    // The worker owns state only, never an HWND, a controller or UI object.
    // No lock is held across activation, a provider call, or COM release.
    std::shared_ptr<State> state = std::make_shared<State>();
    ~AsyncVolumeController() { Shutdown(); }

    static bool Apply(State& q, uint64_t epoch, const Intent& op, float& level, bool& muted) {
        auto endpoint = OpenDefaultEndpointVolume();
        if (!endpoint || !q.Current(epoch)) return false;
        if (op.NeedsBase()) {
            if (FAILED(endpoint->GetMasterVolumeLevelScalar(&level)) || !std::isfinite(level) ||
                !q.Current(epoch)) return false;
        }
        if (!op.Empty()) {
            op.Resolve(level, muted);
            if (op.level && FAILED(endpoint->SetMasterVolumeLevelScalar(level, nullptr))) return false;
            // A failed call must never be retried on a newly selected output.
            if (!q.Current(epoch) || FAILED(endpoint->SetMute(muted ? TRUE : FALSE, nullptr))) return false;
        }
        BOOL muteFlag = FALSE;
        if (!q.Current(epoch) || FAILED(endpoint->GetMasterVolumeLevelScalar(&level)) ||
            !std::isfinite(level) || !q.Current(epoch) || FAILED(endpoint->GetMute(&muteFlag))) return false;
        level = std::clamp(level, 0.0f, 1.0f);
        muted = muteFlag != FALSE;
        return true;
    }

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE instance, void* raw) {
        auto* token = static_cast<std::shared_ptr<State>*>(raw);
        auto q = std::move(*token);
        delete token;
        CallbackMayRunLong(instance);
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            Intent op;
            uint64_t epoch = 0;
            {
                std::lock_guard lock(q->mu);
                if (q->closed || q->switching || (q->pending.Empty() && !q->read)) {
                    q->busy = false;
                    break;
                }
                epoch = q->epoch;
                op = std::exchange(q->pending, Intent{});
                q->read = false;
            }
            float level = 0.0f;
            bool muted = false;
            const bool ok = SUCCEEDED(hr) && Apply(*q, epoch, op, level, muted);
            std::lock_guard lock(q->mu);
            if (q->epoch != epoch || !q->pending.Empty()) continue;
            q->valid = ok;
            if (ok) {
                q->level = level;
                q->muted = muted;
                q->sampled = GetTickCount64();
                q->retry.Ready();
            } else {
                q->retry.Unavailable(GetTickCount64());
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    }

    bool ScheduleLocked() {
        if (state->busy) return true;
        auto* token = new (std::nothrow) std::shared_ptr<State>(state);
        if (!token) return false;
        if (!TrySubmitThreadpoolCallback(Run, token, nullptr)) {
            delete token;
            return false;
        }
        state->busy = true;
        return true;
    }

    bool Get(float& level, bool& muted) {
        auto& q = *state;
        std::lock_guard lock(q.mu);
        if (q.closed || q.switching) return false;
        const auto now = GetTickCount64();
        if (!q.busy && (!q.valid || now - q.sampled >= 420) && q.retry.Due(now)) {
            if (ScheduleLocked()) q.read = true;
            else q.retry.Unavailable(now);
        }
        if (!q.valid) return false;
        level = q.level;
        muted = q.muted;
        return true;
    }

    template<class Update>
    bool Write(Update update) {
        auto& q = *state;
        std::lock_guard lock(q.mu);
        if (q.closed || q.switching || !ScheduleLocked()) return false;
        update(q.pending);
        // Mirror only a previously valid pair. A mute-only event on a cold
        // endpoint does not tell us its volume.
        if (q.valid) {
            Intent one;
            update(one);
            one.Resolve(q.level, q.muted);
        }
        return true;
    }

    void InvalidateEndpoint() {
        std::lock_guard lock(state->mu);
        state->Reset();
    }
    void BeginSwitch() {
        std::lock_guard lock(state->mu);
        ++state->switching;
        state->Reset();
    }
    void EndSwitch() {
        std::lock_guard lock(state->mu);
        --state->switching;
        state->Reset();
    }
    void Shutdown() {
        std::lock_guard lock(state->mu);
        state->closed = true;
        state->Reset();
    }
};

AsyncVolumeController& GetAsyncVolumeController() {
    static AsyncVolumeController s_ctrl;
    return s_ctrl;
}

}  // namespace

bool SystemAudio::GetVolume(float& outLevel, bool& outMuted) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    return GetAsyncVolumeController().Get(outLevel, outMuted);
#endif
}

bool SystemAudio::SetVolume(float level) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    return std::isfinite(level) &&
        GetAsyncVolumeController().Write([=](auto& value) { value.Set(level); });
#endif
}

bool SystemAudio::SetMute(bool muted) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    return GetAsyncVolumeController().Write([=](auto& value) { value.mute = muted; });
#endif
}

bool SystemAudio::AdjustVolume(float delta) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    return std::isfinite(delta) &&
        GetAsyncVolumeController().Write([=](auto& value) { value.Adjust(delta); });
#endif
}

std::vector<AudioOutputDevice> SystemAudio::EnumerateOutputDevices() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    std::vector<AudioOutputDevice> out;
    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(enumerator.put()))) ||
        !enumerator) {
        return out;
    }

    std::wstring defaultId;
    {
        winrt::com_ptr<IMMDevice> defDev;
        if ((SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, defDev.put())) && defDev) ||
            (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, defDev.put())) && defDev)) {
            LPWSTR rawId = nullptr;
            if (SUCCEEDED(defDev->GetId(&rawId)) && rawId) {
                defaultId = rawId;
                CoTaskMemFree(rawId);
            }
        }
    }

    winrt::com_ptr<IMMDeviceCollection> col;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.put())) || !col) {
        return out;
    }
    UINT count = 0;
    if (FAILED(col->GetCount(&count))) return out;

    out.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        winrt::com_ptr<IMMDevice> dev;
        if (FAILED(col->Item(i, dev.put())) || !dev) continue;
        LPWSTR rawId = nullptr;
        if (FAILED(dev->GetId(&rawId)) || !rawId) continue;
        AudioOutputDevice item;
        item.id = rawId;
        CoTaskMemFree(rawId);
        item.isDefault = (!defaultId.empty() && _wcsicmp(item.id.c_str(), defaultId.c_str()) == 0);

        uint32_t formFactor = 0;
        winrt::com_ptr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.put())) && props) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(kPkeyDevFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                item.name = pv.pwszVal;
            }
            PropVariantClear(&pv);

            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(kPkeyAudioFormFactor, &pv)) && pv.vt == VT_UI4) {
                formFactor = pv.ulVal;
            }
            PropVariantClear(&pv);
        }
        if (item.name.empty()) item.name = L"音频输出设备";
        item.deviceKind = ClassifyAudioOutputKind(formFactor, item.name);
        out.push_back(std::move(item));
    }

    std::stable_sort(out.begin(), out.end(), [](const AudioOutputDevice& a, const AudioOutputDevice& b) {
        if (a.isDefault != b.isDefault) return a.isDefault;
        return false;
    });
    return out;
#endif
}

std::wstring SystemAudio::GetDefaultOutputDeviceName() {
    const auto devs = EnumerateOutputDevices();
    for (const auto& d : devs) {
        if (d.isDefault) return d.name;
    }
    return devs.empty() ? L"" : devs.front().name;
}

bool SystemAudio::SetDefaultOutputDevice(const std::wstring& deviceId) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (deviceId.empty()) return false;
    // Reject queued operations throughout all role changes, including a
    // partial failure or reentrancy during the system policy call.
    struct SwitchScope {
        AsyncVolumeController& controller;
        SwitchScope() : controller(GetAsyncVolumeController()) { controller.BeginSwitch(); }
        ~SwitchScope() { controller.EndSwitch(); }
    } switchScope;
    bool didCoInit = false;
    auto tryCreateAndSet = [&](bool& outConsoleOk, bool& outMediaOk, bool& outCommOk) {
        winrt::com_ptr<IPolicyConfig> pc;
        HRESULT hrCreate = CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                                            __uuidof(IPolicyConfig), reinterpret_cast<void**>(pc.put()));
        if (hrCreate == CO_E_NOTINITIALIZED && !didCoInit) {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
                didCoInit = true;
                hrCreate = CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                                            __uuidof(IPolicyConfig), reinterpret_cast<void**>(pc.put()));
            }
        }
        if (SUCCEEDED(hrCreate) && pc) {
            const HRESULT h1 = pc->SetDefaultEndpoint(deviceId.c_str(), eConsole);
            const HRESULT h2 = pc->SetDefaultEndpoint(deviceId.c_str(), eMultimedia);
            const HRESULT h3 = pc->SetDefaultEndpoint(deviceId.c_str(), eCommunications);
            outConsoleOk = SUCCEEDED(h1);
            outMediaOk = SUCCEEDED(h2);
            outCommOk = SUCCEEDED(h3);
            if (!outConsoleOk || !outMediaOk || !outCommOk) {
                LOG(L"SystemAudio: IPolicyConfig partial (c=0x%08X m=0x%08X comm=0x%08X)",
                    static_cast<unsigned>(h1), static_cast<unsigned>(h2), static_cast<unsigned>(h3));
            }
        } else {
            LOG(L"SystemAudio: IPolicyConfig CoCreateInstance failed (0x%08X)", static_cast<unsigned>(hrCreate));
        }

        if (!outConsoleOk || !outMediaOk || !outCommOk) {
            winrt::com_ptr<IPolicyConfigVista> pcv;
            const HRESULT hrVista =
                CoCreateInstance(kClsidPolicyConfigVistaClient, nullptr, CLSCTX_ALL,
                                 __uuidof(IPolicyConfigVista), reinterpret_cast<void**>(pcv.put()));
            if (SUCCEEDED(hrVista) && pcv) {
                if (!outConsoleOk) outConsoleOk = SUCCEEDED(pcv->SetDefaultEndpoint(deviceId.c_str(), eConsole));
                if (!outMediaOk) outMediaOk = SUCCEEDED(pcv->SetDefaultEndpoint(deviceId.c_str(), eMultimedia));
                if (!outCommOk) outCommOk = SUCCEEDED(pcv->SetDefaultEndpoint(deviceId.c_str(), eCommunications));
            }
        }
    };

    bool cOk = false, mOk = false, commOk = false;
    tryCreateAndSet(cOk, mOk, commOk);
    if (didCoInit) CoUninitialize();
    const bool ok = (cOk || mOk || commOk);
    LOG(L"SystemAudio::SetDefaultOutputDevice ok=%d (c=%d m=%d comm=%d)",
        ok ? 1 : 0, cOk ? 1 : 0, mOk ? 1 : 0, commOk ? 1 : 0);
    return ok;
#endif
}

bool SystemAudio::GetBrightness(HMONITOR monitor, float& outLevel) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (!monitor) monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    DWORD count = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(monitor, &count) || count == 0) return false;
    std::vector<PHYSICAL_MONITOR> mons(count);
    if (!GetPhysicalMonitorsFromHMONITOR(monitor, count, mons.data())) return false;

    DWORD lo = 0, cur = 0, hi = 100;
    const bool ok = GetMonitorBrightness(mons[0].hPhysicalMonitor, &lo, &cur, &hi) != FALSE && hi > lo;
    DestroyPhysicalMonitors(count, mons.data());
    if (!ok) return false;
    const DWORD clampedCur = std::clamp(cur, lo, hi);
    outLevel = mathx::Clamp(static_cast<float>(clampedCur - lo) / static_cast<float>(hi - lo), 0.0f, 1.0f);
    return true;
#endif
}

bool SystemAudio::SetBrightness(HMONITOR monitor, float level) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (!monitor) monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    DWORD count = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(monitor, &count) || count == 0) return false;
    std::vector<PHYSICAL_MONITOR> mons(count);
    if (!GetPhysicalMonitorsFromHMONITOR(monitor, count, mons.data())) return false;

    DWORD lo = 0, cur = 0, hi = 100;
    bool ok = false;
    if (GetMonitorBrightness(mons[0].hPhysicalMonitor, &lo, &cur, &hi) && hi > lo) {
        const DWORD val = lo + static_cast<DWORD>(std::lround(mathx::Clamp(level, 0.0f, 1.0f) * (hi - lo)));
        ok = SetMonitorBrightness(mons[0].hPhysicalMonitor, val) != FALSE;
    }
    DestroyPhysicalMonitors(count, mons.data());
    return ok;
#endif
}

void SystemAudio::SendMediaPrev() { SendMediaKey(VK_MEDIA_PREV_TRACK); }
void SystemAudio::SendMediaPlayPause() { SendMediaKey(VK_MEDIA_PLAY_PAUSE); }
void SystemAudio::SendMediaNext() { SendMediaKey(VK_MEDIA_NEXT_TRACK); }

extern "C" __declspec(dllimport) BOOL WINAPI InternetGetConnectedState(LPDWORD lpdwFlags, DWORD dwReserved);

bool SystemAudio::IsNetworkConnected() {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    DWORD flags = 0;
    return InternetGetConnectedState(&flags, 0) != FALSE;
#endif
}

namespace {

bool IsVirtualAdapterDescription(const wchar_t* desc) {
    if (!desc || !desc[0]) return false;
    std::wstring low = desc;
    for (wchar_t& ch : low) ch = static_cast<wchar_t>(towlower(ch));
    static constexpr const wchar_t* kVirtualTokens[] = {
        L"virtual",   L"hyper-v",   L"vmware",    L"virtualbox", L"tap-windows", L"wintun",
        L"wireguard", L"tailscale", L"zerotier",  L"clash",      L"mihomo",      L"sing-box",
        L"sing-tun",  L"utun",      L"meta",      L"v2ray",      L"flclash",     L"nekobox",
        L"nekoray",   L"hiddify",   L"karing",    L"verge",      L"vpn",         L"proxy",
        L"tunnel",    L"easytier",  L"surge",     L"netbird",    L"mullvad",     L"amnezia",
        L"nordlynx",  L"km-test",   L"loopback",  L"teredo",     L"isatap",      L"6to4",
        L"bluetooth", L"wan miniport", L"npcap",  L"radmin",     L"hamachi",     L"sangfor",
        L"openvpn",   L"vethernet",
    };
    for (const wchar_t* tok : kVirtualTokens) {
        if (low.find(tok) != std::wstring::npos) return true;
    }
    size_t pos = low.find(L"tun");
    while (pos != std::wstring::npos) {
        const bool leftOk = (pos == 0 || !iswalnum(low[pos - 1]));
        const size_t after = pos + 3;
        const bool rightOk = (after >= low.size() || !iswalpha(low[after]));
        if (leftOk && rightOk) return true;
        pos = low.find(L"tun", pos + 1);
    }
    return false;
}

bool HasUsableUnicastAddress(const IP_ADAPTER_ADDRESSES* aa, int family = AF_UNSPEC) {
    if (!aa) return false;
    for (const auto* ua = aa->FirstUnicastAddress; ua; ua = ua->Next) {
        if (!ua->Address.lpSockaddr) continue;
        const int fam = ua->Address.lpSockaddr->sa_family;
        if (family != AF_UNSPEC && family != fam) continue;
        if (ua->DadState == IpDadStateTentative || ua->DadState == IpDadStateDuplicate) continue;
        if (fam == AF_INET) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
            const uint32_t ip = ntohl(sin->sin_addr.s_addr);
            // 排除 127.x.x.x 与 169.254.x.x 链路本地无效地址
            if ((ip >> 24) != 0 && (ip >> 24) != 127 && (ip >> 24) < 224 && (ip >> 16) != 0xA9FE) return true;
        } else if (fam == AF_INET6) {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(ua->Address.lpSockaddr);
            // 排除 ::1 回环、:: 未指定地址与 fe80:: 链路本地地址
            if (!IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) &&
                !IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr) &&
                !IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) {
                return true;
            }
        }
    }
    return false;
}

// 电源覆层与省电阈值标准 GUID（Windows 10 / 11）
constexpr GUID kGuidBalancedScheme = {
    0x381b4222, 0xf694, 0x41f0, {0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e}};
constexpr GUID kGuidMaxPowerSavings = {
    0xa1841308, 0x3541, 0x4fab, {0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a}};
constexpr GUID kGuidOverlayBetterBattery = {
    0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}};
constexpr GUID kGuidOverlayBalanced = {
    0x00000000, 0x0000, 0x0000, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};
constexpr GUID kGuidSubEnergySaver = {
    0xde830923, 0xa562, 0x41af, {0xa0, 0x86, 0xe3, 0xa2, 0xc6, 0xba, 0xd2, 0xda}};
constexpr GUID kGuidEsBattThreshold = {
    0xe69653ca, 0xcf7f, 0x4f05, {0xaa, 0x73, 0xcb, 0x83, 0x3f, 0xa9, 0x0a, 0xd4}};

using PowerGetEffectiveOverlaySchemeFn = DWORD(WINAPI*)(GUID*);
using PowerSetActiveOverlaySchemeFn = DWORD(WINAPI*)(const GUID*);

PowerGetEffectiveOverlaySchemeFn ResolvePowerGetOverlayFn() {
    static auto fn = []() -> PowerGetEffectiveOverlaySchemeFn {
        HMODULE mod = GetModuleHandleW(L"powrprof.dll");
        if (!mod) mod = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<PowerGetEffectiveOverlaySchemeFn>(
                         GetProcAddress(mod, "PowerGetEffectiveOverlayScheme"))
                   : nullptr;
    }();
    return fn;
}

PowerSetActiveOverlaySchemeFn ResolvePowerSetOverlayFn() {
    static auto fn = []() -> PowerSetActiveOverlaySchemeFn {
        HMODULE mod = GetModuleHandleW(L"powrprof.dll");
        if (!mod) mod = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<PowerSetActiveOverlaySchemeFn>(
                         GetProcAddress(mod, "PowerSetActiveOverlayScheme"))
                   : nullptr;
    }();
    return fn;
}

void SavePowerSaverBackupToReg(const GUID* prevScheme, DWORD prevDcThreshold, DWORD prevAcThreshold) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\MacDock\\PowerSaver", 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (prevScheme) {
        wchar_t gbuf[64]{};
        if (StringFromGUID2(*prevScheme, gbuf, ARRAYSIZE(gbuf)) > 0) {
            RegSetValueExW(key, L"PrevScheme", 0, REG_SZ, reinterpret_cast<const BYTE*>(gbuf),
                           static_cast<DWORD>((wcslen(gbuf) + 1) * sizeof(wchar_t)));
        }
    }
    if (prevDcThreshold < 100) {
        RegSetValueExW(key, L"PrevEsThreshold", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&prevDcThreshold), sizeof(prevDcThreshold));
    }
    if (prevAcThreshold < 100) {
        RegSetValueExW(key, L"PrevEsAcThreshold", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&prevAcThreshold), sizeof(prevAcThreshold));
    }
    RegCloseKey(key);
}

bool LoadPowerSaverBackupFromReg(GUID& outPrevScheme, bool& hasPrevScheme, DWORD& outPrevDcThreshold,
                                 DWORD& outPrevAcThreshold) {
    hasPrevScheme = false;
    outPrevDcThreshold = 20;
    outPrevAcThreshold = 0;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\MacDock\\PowerSaver", 0, KEY_QUERY_VALUE, &key) !=
        ERROR_SUCCESS) {
        return false;
    }
    wchar_t gbuf[64]{};
    DWORD cb = sizeof(gbuf);
    DWORD type = 0;
    if (RegQueryValueExW(key, L"PrevScheme", nullptr, &type, reinterpret_cast<LPBYTE>(gbuf), &cb) ==
            ERROR_SUCCESS &&
        type == REG_SZ && gbuf[0]) {
        if (SUCCEEDED(CLSIDFromString(gbuf, &outPrevScheme))) {
            hasPrevScheme = true;
        }
    }
    DWORD thr = 20;
    DWORD cbThr = sizeof(thr);
    if (RegQueryValueExW(key, L"PrevEsThreshold", nullptr, &type, reinterpret_cast<LPBYTE>(&thr), &cbThr) ==
            ERROR_SUCCESS &&
        type == REG_DWORD && thr < 100) {
        outPrevDcThreshold = thr;
    }
    DWORD acThr = 0;
    DWORD cbAc = sizeof(acThr);
    if (RegQueryValueExW(key, L"PrevEsAcThreshold", nullptr, &type, reinterpret_cast<LPBYTE>(&acThr), &cbAc) ==
            ERROR_SUCCESS &&
        type == REG_DWORD && acThr < 100) {
        outPrevAcThreshold = acThr;
    }
    RegCloseKey(key);
    return true;
}

void ClearSavedPrevSchemeReg() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\MacDock\\PowerSaver", 0, KEY_SET_VALUE, &key) ==
        ERROR_SUCCESS) {
        RegDeleteValueW(key, L"PrevScheme");
        RegCloseKey(key);
    }
}

struct NetworkStatusCache {
    std::mutex mutex;
    NetworkStatusInfo sample;
    std::optional<bool> wifiHardware;
    uint64_t updatedMs = 0;
    network_route::SampleOrder order;
};

std::shared_ptr<NetworkStatusCache> GetNetworkStatusCache() {
    static const auto cache = std::make_shared<NetworkStatusCache>();
    return cache;
}

}  // namespace

std::optional<bool> SystemAudio::CachedWifiHardware() {
    const auto cache = GetNetworkStatusCache();
    std::lock_guard<std::mutex> lock(cache->mutex);
    // UI-only lookup. If the menu has not sampled recently, do not guess or wait on WLAN.
    if (!cache->updatedMs || GetTickCount64() - cache->updatedMs > 15000) return std::nullopt;
    return cache->wifiHardware;
}

NetworkStatusInfo SystemAudio::QueryNetworkStatus(bool forceRefresh) {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    using network_route::Access;
    using network_route::Medium;
    const auto cache = GetNetworkStatusCache();
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(cache->mutex);
        if (!forceRefresh && cache->updatedMs && GetTickCount64() - cache->updatedMs < 3000) return cache->sample;
        revision = cache->order.Begin();
    }

    NetworkStatusInfo info;
    network_route::Routes routes;
    bool hardwareInspected = false;
    std::wstring wifiAdapterName, ethAdapterName;
    std::unordered_set<ULONG64> wiredLuids;
    auto isWiredEthernetType = [](DWORD ifType) -> bool {
        return ifType == IF_TYPE_ETHERNET_CSMACD || ifType == IF_TYPE_FASTETHER ||
               ifType == IF_TYPE_FASTETHER_FX || ifType == IF_TYPE_GIGABITETHERNET ||
               ifType == IF_TYPE_PPP;
    };

    // 0. 联查 GetIfTable2 构建物理硬件接口索引表（Item 12 致命 Bug 修复）：
    //    - 跳过所有 FilterInterface==1 的 NDIS 6 Lightweight Filter（WFP/QoS/Npcap/Hyper-V 筛选器），
    //      杜绝其以相同 InterfaceIndex 把物理以太网卡的 isPhysicalHw=true 覆写成 false！
    //    - 同时建立 InterfaceLuid.Value 与 InterfaceIndex 双索引并用 |= 合并，彻底兼容纯 IPv6 (aa->IfIndex==0) 与 USB-C 扩展坞网卡。
    std::unordered_map<ULONG64, bool> physicalHwByLuid;
    std::unordered_map<ULONG, bool> physicalHwByIfIndex;
    bool wifiIfTableUp = false;
    int wifiLinkSpeedSignal = 0;
    {
        PMIB_IF_TABLE2 ifTable = nullptr;
        if (GetIfTable2(&ifTable) == NO_ERROR && ifTable) {
            std::unique_ptr<MIB_IF_TABLE2, decltype(&FreeMibTable)> freeInterfaces(ifTable, &FreeMibTable);
            hardwareInspected = true;
            for (ULONG i = 0; i < ifTable->NumEntries; ++i) {
                const MIB_IF_ROW2& row = ifTable->Table[i];
                if (row.InterfaceAndOperStatusFlags.FilterInterface) {
                    continue;
                }
                const bool notVirtualDesc =
                    !IsVirtualAdapterDescription(row.Description) &&
                    !IsVirtualAdapterDescription(row.Alias);
                const bool isWifiMedia =
                    (row.Type == IF_TYPE_IEEE80211) ||
                    (row.PhysicalMediumType == NdisPhysicalMediumNative802_11) ||
                    (row.PhysicalMediumType == NdisPhysicalMediumWirelessLan);
                const bool isPhysicalHw =
                    notVirtualDesc &&
                    (isWifiMedia
                         ? (row.InterfaceAndOperStatusFlags.HardwareInterface ||
                            row.PhysicalMediumType != NdisPhysicalMediumUnspecified)
                         : (row.InterfaceAndOperStatusFlags.HardwareInterface ||
                            row.InterfaceAndOperStatusFlags.ConnectorPresent ||
                            row.PhysicalMediumType == NdisPhysicalMedium802_3));
                if (row.InterfaceLuid.Value) physicalHwByLuid[row.InterfaceLuid.Value] |= isPhysicalHw;
                if (row.InterfaceIndex != 0) {
                    physicalHwByIfIndex[row.InterfaceIndex] |= isPhysicalHw;
                }
                if (isPhysicalHw && isWifiMedia) {
                    info.hasWifiAdapter = true;
                    if (row.OperStatus == IfOperStatusUp) {
                        wifiIfTableUp |= row.MediaConnectState == MediaConnectStateConnected;
                        const ULONG64 bps = std::max(row.TransmitLinkSpeed, row.ReceiveLinkSpeed);
                        const int sig = (bps >= 300000000ULL) ? 90
                                      : (bps >= 140000000ULL) ? 82
                                      : (bps >= 54000000ULL)  ? 72
                                                              : 65;
                        wifiLinkSpeedSignal = std::max(wifiLinkSpeedSignal, sig);
                    }
                } else if (isPhysicalHw && isWiredEthernetType(row.Type) &&
                           row.OperStatus == IfOperStatusUp && row.MediaConnectState == MediaConnectStateConnected) {
                    // A physical port under an external bridge can have carrier but no direct IP address.
                    info.ethernetConnected = true;
                    if (row.InterfaceLuid.Value) wiredLuids.insert(row.InterfaceLuid.Value);
                    if (ethAdapterName.empty()) ethAdapterName = row.Alias;
                }
            }
        }
    }

    // 1. 通过 iphlpapi 枚举物理网络适配器（覆盖以太网/千兆口/USB-C 有线坞/PPPoE 拨号/Wi-Fi，过滤 TUN/VPN 虚拟网卡）
    ULONG bufLen = 16384;
    std::vector<BYTE> buf(bufLen);
    ULONG ret = GetAdaptersAddresses(AF_UNSPEC,
                                     GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW && bufLen > 0 && bufLen <= 1024 * 1024) {
        buf.resize(bufLen);
        ret = GetAdaptersAddresses(AF_UNSPEC,
                                   GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &bufLen);
    }
    GUID wifiAdapterGuid{};
    bool hasWifiAdapterGuid = false;
    // Read the local routing table; do not generate traffic or infer a medium from Internet reachability.
    PMIB_IPFORWARD_TABLE2 table = nullptr;
    if (GetIpForwardTable2(AF_UNSPEC, &table) != NO_ERROR) table = nullptr;
    std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> freeRoutes(table, &FreeMibTable);
    auto addRoutes = [&](const IP_ADAPTER_ADDRESSES* aa, network_route::Cost& cost) {
        if (!table) return false;
        const auto before = cost;
        for (ULONG i = 0; i < table->NumEntries; ++i) {
            const auto& row = table->Table[i];
            const auto family = row.DestinationPrefix.Prefix.si_family;
            if ((family != AF_INET && family != AF_INET6) || row.DestinationPrefix.PrefixLength != 0 ||
                row.Loopback || !row.ValidLifetime) continue;
            const bool ipv6 = family == AF_INET6;
            if (!network_route::SameInterface(aa->Luid.Value, ipv6 ? aa->Ipv6IfIndex : aa->IfIndex,
                                               row.InterfaceLuid.Value, row.InterfaceIndex)) continue;
            if (!HasUsableUnicastAddress(aa, family)) continue;
            cost.Add(ipv6, row.Metric, ipv6 ? aa->Ipv6Metric : aa->Ipv4Metric);
        }
        return cost.v4 < before.v4 || (cost.v4 == network_route::Cost::missing && cost.v6 < before.v6);
    };
    if (ret == NO_ERROR) {
        for (auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); aa; aa = aa->Next) {
            if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK || aa->IfType == IF_TYPE_TUNNEL ||
                aa->IfType == IF_TYPE_PROP_VIRTUAL) {
                continue;
            }
            if (IsVirtualAdapterDescription(aa->Description) || IsVirtualAdapterDescription(aa->FriendlyName)) {
                continue;
            }
            const bool isPppDial = (aa->IfType == IF_TYPE_PPP);
            if (!isPppDial && (!physicalHwByLuid.empty() || !physicalHwByIfIndex.empty())) {
                bool matchedPhysical = true;
                if (auto itL = physicalHwByLuid.find(aa->Luid.Value); itL != physicalHwByLuid.end()) {
                    matchedPhysical = itL->second;
                } else {
                    const ULONG effIdx = (aa->IfIndex != 0) ? aa->IfIndex : aa->Ipv6IfIndex;
                    if (effIdx != 0) {
                        if (auto itI = physicalHwByIfIndex.find(effIdx); itI != physicalHwByIfIndex.end()) {
                            matchedPhysical = itI->second;
                        }
                    }
                }
                if (!matchedPhysical) continue;
            }
            const bool up = (aa->OperStatus == IfOperStatusUp);
            if (aa->IfType == IF_TYPE_IEEE80211) {
                info.hasWifiAdapter = true;
                if (up && (HasUsableUnicastAddress(aa) || wifiIfTableUp)) {
                    info.wifiConnected = true;
                    const bool preferred = addRoutes(aa, routes.wifi);
                    if ((!hasWifiAdapterGuid || preferred) && aa->AdapterName && aa->AdapterName[0]) {
                        const auto gStr = Str::FromUtf8(aa->AdapterName);
                        hasWifiAdapterGuid = SUCCEEDED(CLSIDFromString(gStr.c_str(), &wifiAdapterGuid));
                    }
                    if ((wifiAdapterName.empty() || preferred) && aa->FriendlyName && aa->FriendlyName[0]) {
                        wifiAdapterName = aa->FriendlyName;
                    }
                }
            } else if (isWiredEthernetType(aa->IfType)) {
                if (up && HasUsableUnicastAddress(aa)) {
                    info.ethernetConnected = true;
                    if (aa->Luid.Value) wiredLuids.insert(aa->Luid.Value);
                    const bool preferred = addRoutes(aa, routes.wired);
                    if (ethAdapterName.empty() || preferred) {
                        if (aa->FriendlyName && aa->FriendlyName[0]) {
                            ethAdapterName = aa->FriendlyName;
                        } else if (aa->Description && aa->Description[0]) {
                            ethAdapterName = aa->Description;
                        }
                    }
                }
            }
        }
    }
    freeRoutes.reset();

    // 2. 动态探测 wlanapi.dll（零硬依赖，无 WLAN 服务的精简台式机系统不崩溃）以确认真实无线网卡、SSID 与信号强度
    using WlanOpenHandleFn = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
    using WlanEnumInterfacesFn = DWORD(WINAPI*)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*);
    using WlanQueryInterfaceFn = DWORD(WINAPI*)(HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID, PDWORD, PVOID*,
                                                PWLAN_OPCODE_VALUE_TYPE);
    using WlanFreeMemoryFn = VOID(WINAPI*)(PVOID);
    using WlanCloseHandleFn = DWORD(WINAPI*)(HANDLE, PVOID);

    static HMODULE s_wlanMod = LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (s_wlanMod) {
        static auto pOpen = reinterpret_cast<WlanOpenHandleFn>(GetProcAddress(s_wlanMod, "WlanOpenHandle"));
        static auto pEnum = reinterpret_cast<WlanEnumInterfacesFn>(GetProcAddress(s_wlanMod, "WlanEnumInterfaces"));
        static auto pQuery = reinterpret_cast<WlanQueryInterfaceFn>(GetProcAddress(s_wlanMod, "WlanQueryInterface"));
        static auto pFree = reinterpret_cast<WlanFreeMemoryFn>(GetProcAddress(s_wlanMod, "WlanFreeMemory"));
        static auto pClose = reinterpret_cast<WlanCloseHandleFn>(GetProcAddress(s_wlanMod, "WlanCloseHandle"));
        if (pOpen && pEnum && pQuery && pFree && pClose) {
            HANDLE hWlan = nullptr;
            DWORD ver = 0;
            if (pOpen(2, nullptr, &ver, &hWlan) == ERROR_SUCCESS && hWlan) {
                const auto close = [](HANDLE h) { pClose(h, nullptr); };
                std::unique_ptr<void, decltype(close)> session(hWlan, close);
                PWLAN_INTERFACE_INFO_LIST list = nullptr;
                if (pEnum(hWlan, nullptr, &list) == ERROR_SUCCESS && list) {
                    std::unique_ptr<WLAN_INTERFACE_INFO_LIST, WlanFreeMemoryFn> interfaces(list, pFree);
                    hardwareInspected = true;
                    if (list->dwNumberOfItems) info.hasWifiAdapter = true;
                    const WLAN_INTERFACE_INFO* active = nullptr;
                    for (DWORD i = 0; i < list->dwNumberOfItems; ++i) {
                        const auto& iface = list->InterfaceInfo[i];
                        if (iface.isState != wlan_interface_state_connected) continue;
                        if (!active) active = &iface;
                        if (hasWifiAdapterGuid && IsEqualGUID(iface.InterfaceGuid, wifiAdapterGuid)) {
                            active = &iface;
                            break;
                        }
                    }
                    if (active) {
                        info.wifiConnected = true;
                        wifiAdapterGuid = active->InterfaceGuid;
                        hasWifiAdapterGuid = true;
                        DWORD sz = 0;
                        PWLAN_CONNECTION_ATTRIBUTES attr = nullptr;
                        WLAN_OPCODE_VALUE_TYPE opType{};
                        if (pQuery(hWlan, &wifiAdapterGuid, wlan_intf_opcode_current_connection,
                                   nullptr, &sz, reinterpret_cast<PVOID*>(&attr), &opType) == ERROR_SUCCESS && attr) {
                            std::unique_ptr<WLAN_CONNECTION_ATTRIBUTES, WlanFreeMemoryFn> connection(attr, pFree);
                            if (sz >= sizeof(*attr)) {
                                info.wifiSignal = static_cast<int>(
                                    std::min<ULONG>(attr->wlanAssociationAttributes.wlanSignalQuality, 100));
                                const auto& d = attr->wlanAssociationAttributes.dot11Ssid;
                                if (d.uSSIDLength > 0 && d.uSSIDLength <= sizeof(d.ucSSID)) {
                                    info.wifiSsid = Str::FromUtf8(
                                        std::string(reinterpret_cast<const char*>(d.ucSSID), d.uSSIDLength));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // 3. A system profile describes reachability. An arbitrary IANA type 6 profile can
    // equally be a VPN or a bridge, so do not turn it into a physical wire without an ID match.
    {
        try {
            namespace wnc = winrt::Windows::Networking::Connectivity;
            auto inspectProfile = [&](const wnc::ConnectionProfile& p, bool systemDefault) {
                if (!p) return;
                const auto lvl = p.GetNetworkConnectivityLevel();
                if (lvl == wnc::NetworkConnectivityLevel::None) return;
                if (systemDefault) {
                    routes.profile = Medium::Other;
                    info.access = lvl == wnc::NetworkConnectivityLevel::InternetAccess ? Access::Internet :
                                  lvl == wnc::NetworkConnectivityLevel::ConstrainedInternetAccess ? Access::Limited :
                                  Access::LocalOnly;
                }
                if (p.IsWlanConnectionProfile()) {
                    // A secondary Wi-Fi profile must not replace the selected interface's
                    // SSID or signal, even when Windows reports it as the Internet profile.
                    if (hasWifiAdapterGuid) {
                        try {
                            const auto adapter = p.NetworkAdapter();
                            if (!adapter) return;
                            const auto id = adapter.NetworkAdapterId();
                            if (!IsEqualGUID(reinterpret_cast<const GUID&>(id), wifiAdapterGuid)) return;
                        } catch (const winrt::hresult_error&) {
                            return;  // Unknown identity; keep the interface-specific WLAN/NLM result.
                        }
                    }
                    if (systemDefault) routes.profile = Medium::Wifi;
                    if (info.wifiConnected && !systemDefault && !info.wifiSsid.empty()) return;
                    info.hasWifiAdapter = true;
                    info.wifiConnected = true;
                    try {
                        if (auto wd = p.WlanConnectionProfileDetails()) {
                            const auto ssid = wd.GetConnectedSsid();
                            if (!ssid.empty()) info.wifiSsid = ssid.c_str();
                        }
                    } catch (...) {
                    }
                    try {
                        if (info.wifiSsid.empty()) {
                            const auto profName = p.ProfileName();
                            if (!profName.empty()) info.wifiSsid = profName.c_str();
                        }
                    } catch (...) {
                    }
                    try {
                        if (info.wifiSignal <= 0) {
                            if (auto bars = p.GetSignalBars()) {
                                info.wifiSignal = std::clamp(static_cast<int>(bars.Value()) * 20, 25, 100);
                            }
                        }
                    } catch (...) {
                    }
                } else if (systemDefault && !p.IsWwanConnectionProfile()) {
                    if (auto ad = p.NetworkAdapter()) {
                        const auto id = ad.NetworkAdapterId();
                        NET_LUID luid{};
                        if (ConvertInterfaceGuidToLuid(reinterpret_cast<const GUID*>(&id), &luid) == NO_ERROR &&
                            wiredLuids.count(luid.Value)) routes.profile = Medium::Ethernet;
                    }
                }
            };
            inspectProfile(wnc::NetworkInformation::GetInternetConnectionProfile(), true);
            if (!info.wifiConnected || info.wifiSsid.empty() || info.wifiSignal <= 0) {
                if (const auto profiles = wnc::NetworkInformation::GetConnectionProfiles()) {
                    for (const auto& p : profiles) inspectProfile(p, false);
                }
            }
        } catch (const winrt::hresult_error&) {
            // Capability or profile service unavailable. Use local NLM status below.
        }
    }

    // 4. NLM reports connectivity, not the adapter type. Do not use another adapter's name as the SSID.
    if (info.access == Access::Unknown || (info.wifiConnected && info.wifiSsid.empty() && hasWifiAdapterGuid)) {
        struct Apartment {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
        } apartment;
        winrt::com_ptr<INetworkListManager> nlm;
        if (SUCCEEDED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, IID_PPV_ARGS(nlm.put()))) && nlm) {
            if (info.access == Access::Unknown) {
                NLM_CONNECTIVITY flags = NLM_CONNECTIVITY_DISCONNECTED;
                if (SUCCEEDED(nlm->GetConnectivity(&flags))) {
                    if (flags & (NLM_CONNECTIVITY_IPV4_INTERNET | NLM_CONNECTIVITY_IPV6_INTERNET)) {
                        info.access = Access::Internet;
                    } else if (flags & (NLM_CONNECTIVITY_IPV4_LOCALNETWORK | NLM_CONNECTIVITY_IPV6_LOCALNETWORK |
                                       NLM_CONNECTIVITY_IPV4_SUBNET | NLM_CONNECTIVITY_IPV6_SUBNET)) {
                        info.access = Access::LocalOnly;
                    }
                }
            }
            if (info.wifiConnected && info.wifiSsid.empty() && hasWifiAdapterGuid) {
                winrt::com_ptr<IEnumNetworkConnections> enumConn;
                if (SUCCEEDED(nlm->GetNetworkConnections(enumConn.put())) && enumConn) {
                    while (true) {
                        winrt::com_ptr<INetworkConnection> conn;
                        ULONG fetched = 0;
                        if (enumConn->Next(1, conn.put(), &fetched) != S_OK || fetched == 0 || !conn) break;
                        VARIANT_BOOL isConn = VARIANT_FALSE;
                        conn->get_IsConnected(&isConn);
                        if (isConn == VARIANT_FALSE) continue;
                        GUID adGuid{};
                        if (FAILED(conn->GetAdapterId(&adGuid)) || !IsEqualGUID(adGuid, wifiAdapterGuid)) {
                            continue;
                        }
                        winrt::com_ptr<INetwork> net;
                        if (SUCCEEDED(conn->GetNetwork(net.put())) && net) {
                            BSTR bName = nullptr;
                            if (SUCCEEDED(net->GetName(&bName)) && bName) {
                                std::unique_ptr<OLECHAR, decltype(&SysFreeString)> name(bName, &SysFreeString);
                                info.wifiSsid.assign(bName, SysStringLen(bName));
                                if (!info.wifiSsid.empty()) break;
                            }
                        }
                    }
                }
            }
        }
    }

    if (info.wifiConnected) {
        if (info.wifiSignal <= 0) {
            info.wifiSignal = (wifiLinkSpeedSignal > 0) ? wifiLinkSpeedSignal : 85;
        }
        if (info.wifiSsid.empty()) {
            info.wifiSsid = !wifiAdapterName.empty() ? wifiAdapterName : L"Wi-Fi";
        }
    }

    info.connected = info.wifiConnected || info.ethernetConnected || info.access != Access::Unknown;
    info.medium = routes.Select(info.wifiConnected, info.ethernetConnected, info.connected);
    if (info.ethernetConnected) info.ethernetName = ethAdapterName.empty() ? L"以太网" : ethAdapterName;
    if (info.medium == Medium::Ethernet) info.adapterName = info.ethernetName;
    if (info.medium == Medium::Wifi) info.adapterName = wifiAdapterName.empty() ? L"Wi-Fi" : wifiAdapterName;

    {
        std::lock_guard<std::mutex> lock(cache->mutex);
        if (!cache->order.Publish(revision)) return cache->sample;
        cache->sample = info;
        cache->wifiHardware = info.hasWifiAdapter || hardwareInspected || ret == NO_ERROR
            ? std::optional<bool>{info.hasWifiAdapter} : std::nullopt;
        cache->updatedMs = GetTickCount64();
    }
    return info;
#endif
}

bool SystemAudio::QueryPowerSaverEnabled() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    SYSTEM_POWER_STATUS sps{};
    const bool hasPowerStatus = (GetSystemPowerStatus(&sps) != FALSE);
    if (hasPowerStatus && sps.SystemStatusFlag != 0) {
        return true;
    }
    if (auto getOverlay = ResolvePowerGetOverlayFn()) {
        GUID overlay{};
        if (getOverlay(&overlay) == ERROR_SUCCESS) {
            if (IsEqualGUID(overlay, kGuidOverlayBetterBattery) || IsEqualGUID(overlay, kGuidMaxPowerSavings)) {
                return true;
            }
        }
    }
    GUID* activeScheme = nullptr;
    bool isMaxSavings = false;
    bool isBalanced = false;
    if (PowerGetActiveScheme(nullptr, &activeScheme) == ERROR_SUCCESS && activeScheme) {
        isMaxSavings = (IsEqualGUID(*activeScheme, kGuidMaxPowerSavings) != FALSE);
        isBalanced = (IsEqualGUID(*activeScheme, kGuidBalancedScheme) != FALSE);
        LocalFree(activeScheme);
    }
    if (isMaxSavings) return true;

    // 模块5 #5：当系统侧关闭了省电模式（或重启后恢复普通模式），若此前为开启省电而备份了原自定义方案（如卓越性能），
    // 自动无损切回原电源方案，避免用户长期停留在系统平衡计划！
    if (isBalanced) {
        GUID prevScheme{};
        bool hasPrevScheme = false;
        DWORD prevDcThr = 20;
        DWORD prevAcThr = 0;
        if (LoadPowerSaverBackupFromReg(prevScheme, hasPrevScheme, prevDcThr, prevAcThr) &&
            hasPrevScheme && !IsEqualGUID(prevScheme, kGuidMaxPowerSavings) &&
            !IsEqualGUID(prevScheme, kGuidBalancedScheme)) {
            if (PowerSetActiveScheme(nullptr, &prevScheme) == ERROR_SUCCESS) {
                LOG(L"SystemAudio: Auto-restored backed-up custom power scheme after external power-saver off");
            }
            ClearSavedPrevSchemeReg();
        }
    }
    return false;
#endif
}

bool SystemAudio::SetPowerSaverEnabled(bool enabled) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    GUID* curScheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &curScheme) != ERROR_SUCCESS || !curScheme) {
        return false;
    }
    GUID activeGuid = *curScheme;
    LocalFree(curScheme);

    auto setOverlay = ResolvePowerSetOverlayFn();
    bool ok = false;

    if (enabled) {
        // 1. 若当前处于自定义高性能/卓越性能计划，先切换到系统平衡计划以解锁 Windows 原生节电引擎与能效覆层，
        // 并按实际修改的 targetScheme 同步备份原 DC 与 AC 节电阈值
        GUID targetScheme = activeGuid;
        const bool isCustomScheme =
            !IsEqualGUID(activeGuid, kGuidBalancedScheme) && !IsEqualGUID(activeGuid, kGuidMaxPowerSavings);
        if (isCustomScheme) {
            if (PowerSetActiveScheme(nullptr, &kGuidBalancedScheme) == ERROR_SUCCESS) {
                targetScheme = kGuidBalancedScheme;
            }
        }
        DWORD curDcThr = 20;
        if (PowerReadDCValueIndex(nullptr, &targetScheme, &kGuidSubEnergySaver, &kGuidEsBattThreshold,
                                  &curDcThr) != ERROR_SUCCESS) {
            curDcThr = 20;
        }
        DWORD curAcThr = 0;
        if (PowerReadACValueIndex(nullptr, &targetScheme, &kGuidSubEnergySaver, &kGuidEsBattThreshold,
                                  &curAcThr) != ERROR_SUCCESS) {
            curAcThr = 0;
        }
        SavePowerSaverBackupToReg(isCustomScheme ? &activeGuid : nullptr, curDcThr, curAcThr);

        // 2. 写入系统节电阈值为 100%（DC + AC 同步，适配 Win10 节电模式与 Win11 24H2 节能模式）
        if (PowerWriteDCValueIndex(nullptr, &targetScheme, &kGuidSubEnergySaver, &kGuidEsBattThreshold, 100) ==
            ERROR_SUCCESS) {
            ok = true;
        }
        PowerWriteACValueIndex(nullptr, &targetScheme, &kGuidSubEnergySaver, &kGuidEsBattThreshold, 100);

        // 3. 启用系统「最佳能效」电源覆层（插电与电池供电均立即降低 CPU/后台功耗）
        if (setOverlay && setOverlay(&kGuidOverlayBetterBattery) == ERROR_SUCCESS) {
            ok = true;
        }
        if (PowerSetActiveScheme(nullptr, &targetScheme) == ERROR_SUCCESS) {
            ok = true;
        }
        LOG(L"SystemAudio: SetPowerSaverEnabled(1) ok=%d", ok ? 1 : 0);
    } else {
        GUID prevScheme{};
        bool hasPrevScheme = false;
        DWORD prevDcThr = 20;
        DWORD prevAcThr = 0;
        LoadPowerSaverBackupFromReg(prevScheme, hasPrevScheme, prevDcThr, prevAcThr);
        if (prevDcThr >= 100) prevDcThr = 20;
        if (prevAcThr >= 100) prevAcThr = 0;

        // 模块5 #5：低电量手动关闭省电模式时绝不把系统自动省电阈值永久清零为 0！
        // 完整还原用户备份的 prevDcThr / prevAcThr，通过切回平衡覆层与原电源计划退出省电态。
        const DWORD applyDcThr = prevDcThr;

        // 1. 恢复系统节电阈值（DC + AC 均按备份恢复，不再硬编码 AC=0）
        if (PowerWriteDCValueIndex(nullptr, &activeGuid, &kGuidSubEnergySaver, &kGuidEsBattThreshold, applyDcThr) ==
            ERROR_SUCCESS) {
            ok = true;
        }
        PowerWriteACValueIndex(nullptr, &activeGuid, &kGuidSubEnergySaver, &kGuidEsBattThreshold, prevAcThr);
        PowerWriteDCValueIndex(nullptr, &kGuidBalancedScheme, &kGuidSubEnergySaver, &kGuidEsBattThreshold,
                               applyDcThr);
        PowerWriteACValueIndex(nullptr, &kGuidBalancedScheme, &kGuidSubEnergySaver, &kGuidEsBattThreshold,
                               prevAcThr);

        // 2. 退出最佳能效覆层恢复平衡
        if (setOverlay && setOverlay(&kGuidOverlayBalanced) == ERROR_SUCCESS) {
            ok = true;
        }

        // 3. 若此前备份了用户原自定义电源方案（如卓越性能），无损切回；若已被删除则清除脏键并回退平衡计划
        if (hasPrevScheme && !IsEqualGUID(prevScheme, kGuidMaxPowerSavings)) {
            if (PowerSetActiveScheme(nullptr, &prevScheme) == ERROR_SUCCESS) {
                ok = true;
                ClearSavedPrevSchemeReg();
            } else {
                ClearSavedPrevSchemeReg();
                if (PowerSetActiveScheme(nullptr, &kGuidBalancedScheme) == ERROR_SUCCESS) {
                    ok = true;
                }
            }
        } else if (IsEqualGUID(activeGuid, kGuidMaxPowerSavings)) {
            if (PowerSetActiveScheme(nullptr, &kGuidBalancedScheme) == ERROR_SUCCESS) {
                ok = true;
            }
        } else {
            if (PowerSetActiveScheme(nullptr, &activeGuid) == ERROR_SUCCESS) {
                ok = true;
            }
        }
        LOG(L"SystemAudio: SetPowerSaverEnabled(0) ok=%d", ok ? 1 : 0);
    }
    return ok;
#endif
}

BatteryInfo SystemAudio::QueryBattery() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    BatteryInfo info;
    info.powerSaver = QueryPowerSaverEnabled();
    SYSTEM_POWER_STATUS sps{};
    if (!GetSystemPowerStatus(&sps)) return info;
    if (sps.SystemStatusFlag != 0) info.powerSaver = true;
    if (sps.BatteryFlag == 128 || sps.BatteryFlag == 255 || sps.BatteryLifePercent == 255) {
        info.hasBattery = false;
        return info;
    }
    info.hasBattery = true;
    info.percent = std::clamp<int>(sps.BatteryLifePercent, 0, 100);
    info.acConnected = (sps.ACLineStatus == 1);
    info.charging = info.acConnected || ((sps.BatteryFlag & 8) != 0);
    if (!info.acConnected && sps.BatteryLifeTime != static_cast<DWORD>(-1)) {
        info.minutesRemaining = static_cast<int>(sps.BatteryLifeTime / 60);
    }

    SYSTEM_BATTERY_STATE sbs{};
    if (CallNtPowerInformation(SystemBatteryState, nullptr, 0, &sbs, sizeof(sbs)) == 0 &&
        sbs.BatteryPresent) {
        info.maxMwh = static_cast<int>(sbs.MaxCapacity);
        info.remainingMwh = static_cast<int>(sbs.RemainingCapacity);
        // P0-12：显式拦截 BATTERY_UNKNOWN_RATE (0x80000000) 并使用 int64_t + std::llabs，彻底消除 INT32_MIN UB 爆出 2147483.6 W
        const bool rateKnown = (sbs.Rate != static_cast<DWORD>(0x80000000u));
        const int64_t rateMw = rateKnown ? static_cast<int64_t>(static_cast<int32_t>(sbs.Rate)) : 0LL;
        const int64_t absRateMw = std::llabs(rateMw);
        if (rateKnown && rateMw != 0 && absRateMw < 250000LL) {
            info.powerWatts = static_cast<float>(absRateMw) / 1000.0f;
        }

        if (info.acConnected || sbs.Charging) {
            info.charging = true;
            if (info.percent >= 100 || (info.maxMwh > 0 && info.remainingMwh >= info.maxMwh)) {
                info.minutesToFull = 0;
            } else if (rateKnown && rateMw > 150 && info.maxMwh > info.remainingMwh) {
                const int64_t diffMwh = static_cast<int64_t>(info.maxMwh - info.remainingMwh);
                info.minutesToFull = std::clamp(static_cast<int>((diffMwh * 60) / rateMw), 1, 900);
            } else {
                // 部分笔记本固件瞬态不报告充电速率时，按标准恒流-恒压曲线估算预计充满时间
                info.minutesToFull = std::max(2, static_cast<int>(std::lround((100 - info.percent) * 1.15f)));
            }
        } else if (sbs.Discharging || !info.acConnected) {
            if (info.minutesRemaining < 0 && rateKnown && absRateMw > 150 && absRateMw < 250000LL && info.remainingMwh > 0) {
                info.minutesRemaining =
                    std::clamp(static_cast<int>((static_cast<int64_t>(info.remainingMwh) * 60) / absRateMw), 1, 1440);
            }
            if (info.minutesRemaining < 0) {
                info.minutesRemaining = std::max(5, info.percent * 3);
            }
        }
    } else if (info.charging) {
        info.minutesToFull = (info.percent >= 100) ? 0 : std::max(2, (100 - info.percent));
    }

    return info;
#endif
}

std::wstring SystemAudio::FormatBatteryTimeSummary(const BatteryInfo& bat) {
    if (!bat.hasBattery) return L"交流电源供电（台式机）";
    if (bat.acConnected || bat.charging) {
        if (bat.percent >= 100 || bat.minutesToFull == 0) {
            return L"电池已充满 · 正在使用电源适配器";
        }
        if (bat.minutesToFull > 0) {
            return L"预计充满还需 " + FormatMinutesChinese(bat.minutesToFull);
        }
        return L"正在充电中";
    }
    if (bat.minutesRemaining > 0) {
        return L"预计剩余续航 " + FormatMinutesChinese(bat.minutesRemaining);
    }
    return L"正在使用电池供电";
}

std::wstring SystemAudio::FormatBatteryStatusHeader(const BatteryInfo& bat) {
    if (!bat.hasBattery) {
        return bat.powerSaver ? L"电源 · 省电模式" : L"交流电源";
    }
    if (bat.powerSaver) {
        return bat.acConnected ? L"充电 · 省电模式" : L"电池 · 省电模式";
    }
    return bat.acConnected ? L"电池 · 正在充电" : L"电池 · 独立供电";
}

bool SystemAudio::SetSystemDarkTheme(bool dark) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD lightVal = dark ? 0u : 1u;
    RegSetValueExW(key, L"AppsUseLightTheme", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&lightVal),
                   sizeof(lightVal));
    RegSetValueExW(key, L"SystemUsesLightTheme", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&lightVal),
                   sizeof(lightVal));
    RegCloseKey(key);

    DWORD_PTR res = 0;
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"), SMTO_ABORTIFHUNG, 150, &res);
    return true;
#endif
}

namespace {

std::wstring FormatWin32ErrorText(DWORD err) {
    if (err == 0) return L"";
    LPWSTR buf = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring msg;
    if (len > 0 && buf) {
        msg.assign(buf, len);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
        LocalFree(buf);
    }
    if (msg.empty()) {
        msg = L"Windows 系统拒绝了该操作";
    }
    return msg + L"（错误码 " + std::to_wstring(err) + L"）";
}

bool EnablePrivilege(const wchar_t* privilegeName, std::wstring* outError) {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &rawToken)) {
        if (outError) *outError = L"无法打开当前进程访问令牌：" + FormatWin32ErrorText(GetLastError());
        return false;
    }
    TOKEN_PRIVILEGES tkp{};
    if (!LookupPrivilegeValueW(nullptr, privilegeName, &tkp.Privileges[0].Luid)) {
        const DWORD err = GetLastError();
        CloseHandle(rawToken);
        if (outError) *outError = L"无法查询系统关机权限：" + FormatWin32ErrorText(err);
        return false;
    }
    tkp.PrivilegeCount = 1;
    tkp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(ERROR_SUCCESS);
    const BOOL ok = AdjustTokenPrivileges(rawToken, FALSE, &tkp, 0, nullptr, nullptr);
    const DWORD gle = GetLastError();
    CloseHandle(rawToken);
    if (!ok || gle != ERROR_SUCCESS) {
        if (outError) *outError = L"授予进程关机权限失败（可能受账户权限或组策略限制）：" + FormatWin32ErrorText(gle);
        return false;
    }
    return true;
}

bool TryRunShutdownCliFallback(bool reboot, std::wstring* outError) {
    wchar_t exePath[MAX_PATH]{};
    const DWORD expanded = ExpandEnvironmentStringsW(L"%WINDIR%\\System32\\shutdown.exe", exePath, MAX_PATH);
    if (expanded == 0 || expanded >= MAX_PATH) {
        if (outError) *outError = L"未能定位系统 shutdown.exe 可执行文件。";
        return false;
    }
    std::wstring cmdLine = std::wstring(L"\"") + exePath + L"\" " + (reboot ? L"/r /t 0 /f" : L"/s /t 0 /f");
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exePath, cmdLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &si, &pi)) {
        if (outError) *outError = L"无法启动 shutdown.exe：" + FormatWin32ErrorText(GetLastError());
        return false;
    }
    WaitForSingleObject(pi.hProcess, 1500);
    DWORD exitCode = 0;
    const bool hasExit = (GetExitCodeProcess(pi.hProcess, &exitCode) != FALSE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (hasExit && exitCode != STILL_ACTIVE && exitCode != 0) {
        if (outError) *outError = L"shutdown.exe 返回失败：" + FormatWin32ErrorText(exitCode);
        return false;
    }
    return true;
}

bool ExecuteSystemPowerAction(bool reboot, std::wstring* outError) {
    std::wstring privError;
    const bool privOk = EnablePrivilege(SE_SHUTDOWN_NAME, &privError);

    // 首选 ExitWindowsEx：直接通知 Winlogon 执行当前交互会话的安全重启/关机，并在挂起窗口未响应时安全强制继续
    const UINT flags = (reboot ? EWX_REBOOT : (EWX_SHUTDOWN | EWX_POWEROFF)) | EWX_FORCEIFHUNG;
    const DWORD reason = SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;
    if (ExitWindowsEx(flags, reason)) {
        return true;
    }
    const DWORD ewxErr = GetLastError();

    // 二次兜底：InitiateSystemShutdownExW（适配部分服务器策略或会话边界限制）
    if (InitiateSystemShutdownExW(nullptr, nullptr, 0, TRUE, reboot ? TRUE : FALSE, reason)) {
        return true;
    }
    const DWORD initErr = GetLastError();

    // 三次兜底：显式校验退出码的 shutdown.exe（仅在其确认成功退出时返回 true）
    std::wstring cliError;
    if (TryRunShutdownCliFallback(reboot, &cliError)) {
        return true;
    }

    if (outError) {
        if (!privOk && !privError.empty()) {
            *outError = privError;
        } else {
            *outError = FormatWin32ErrorText(ewxErr != ERROR_SUCCESS ? ewxErr : initErr);
            if (!cliError.empty()) {
                *outError += L"\n备用命令亦失败：" + cliError;
            }
        }
    }
    return false;
}

}  // namespace

bool SystemAudio::LockScreen(std::wstring* outError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (LockWorkStation()) return true;
    if (outError) *outError = FormatWin32ErrorText(GetLastError());
    return false;
#endif
}

bool SystemAudio::SleepSystem(std::wstring* outError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    // Item 18 核心修复：
    // 1) 提前授予 SE_SHUTDOWN_NAME 电源特权（此前遗漏）；
    // 2) 探测 SYSTEM_POWER_CAPABILITIES：在 Win10/11 Modern Standby (S0 Low Power Idle, AoAc=TRUE, SystemS3=FALSE)
    //    设备上调用传统 SetSuspendState(FALSE, ...) 会直接报错码 50 (ERROR_NOT_SUPPORTED)；
    //    此时走现代待机标准路径（对本进程临时消息窗调用 DefWindowProcW(WM_SYSCOMMAND, SC_MONITORPOWER, 2) 零阻塞息屏入睡）！
    EnablePrivilege(SE_SHUTDOWN_NAME, nullptr);

    SYSTEM_POWER_CAPABILITIES caps{};
    const bool hasCaps =
        (CallNtPowerInformation(SystemPowerCapabilities, nullptr, 0, &caps, sizeof(caps)) == 0);
    const SleepStrategy strat =
        hasCaps ? ResolveSleepStrategy(caps.SystemS1 != FALSE, caps.SystemS2 != FALSE,
                                       caps.SystemS3 != FALSE, caps.AoAc != FALSE)
                : SleepStrategy::ClassicSuspend;

    auto triggerModernStandbySleep = []() -> bool {
        // 使用本进程临时顶层窗直接交由 DefWindowProcW 处理 SC_MONITORPOWER=2，
        // 避免 SendMessage(HWND_BROADCAST) 被挂起第三方窗口卡死，且立刻触发 S0 Modern Standby！
        HWND helper = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
        if (helper) {
            DefWindowProcW(helper, WM_SYSCOMMAND, SC_MONITORPOWER, 2);
            DestroyWindow(helper);
            return true;
        }
        return SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, 2) != FALSE;
    };

    if (strat == SleepStrategy::ModernStandbyDisplayOff) {
        if (triggerModernStandbySleep()) return true;
        if (outError) *outError = FormatWin32ErrorText(GetLastError());
        return false;
    }

    if (strat == SleepStrategy::ClassicSuspend) {
        if (SetSuspendState(FALSE, FALSE, FALSE)) return true;
        const DWORD err = GetLastError();
        if (err == ERROR_NOT_SUPPORTED && hasCaps && caps.AoAc != FALSE) {
            if (triggerModernStandbySleep()) return true;
        }
        if (outError) {
            if (err == ERROR_NOT_SUPPORTED) {
                *outError =
                    L"当前设备未启用传统 S3 睡眠（错误码 50），请检查系统电源设置、Modern Standby 或显卡驱动是否支持睡眠。";
            } else {
                *outError = FormatWin32ErrorText(err);
            }
        }
        return false;
    }

    if (outError) {
        *outError =
            L"当前系统固件/显卡驱动未启用睡眠能力（ACPI S3 与 Modern Standby 均不可用），请检查 BIOS 电源模式或更新显卡驱动。";
    }
    return false;
#endif
}

bool SystemAudio::SignOutUser(std::wstring* outError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (ExitWindowsEx(EWX_LOGOFF | EWX_FORCEIFHUNG, 0)) return true;
    if (outError) *outError = FormatWin32ErrorText(GetLastError());
    return false;
#endif
}

bool SystemAudio::RestartSystem(std::wstring* outError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    return ExecuteSystemPowerAction(true, outError);
#endif
}

bool SystemAudio::ShutdownSystem(std::wstring* outError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    return ExecuteSystemPowerAction(false, outError);
#endif
}

// 前向声明后台轻量零唤醒 GPU 快照读取（定义见文件末尾，供 SampleMetrics(true) 0ms 无阻塞读取）
void ReadCachedZeroWakeGpuMetrics(float& outGpuPct, float& outIgpuPct, float& outDgpuPct,
                                  bool& outHasGpu, bool& outHasIgpu, bool& outHasDgpu,
                                  bool& outDgpuSleeping);

SystemMetrics SystemAudio::SampleMetrics(bool includeGpu) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    SystemMetrics m;

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem) && mem.ullTotalPhys > 0) {
        m.ramPercent = static_cast<float>(mem.dwMemoryLoad);
        constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
        m.ramTotalGb = static_cast<float>(mem.ullTotalPhys / kGiB);
        m.ramAvailGb = static_cast<float>(mem.ullAvailPhys / kGiB);
        m.ramUsedGb = static_cast<float>((mem.ullTotalPhys - mem.ullAvailPhys) / kGiB);
    }

    FILETIME idle{}, kernel{}, user{};
    if (GetSystemTimes(&idle, &kernel, &user)) {
        const uint64_t i = FileTimeToU64(idle);
        const uint64_t k = FileTimeToU64(kernel);
        const uint64_t u = FileTimeToU64(user);
        if (m_hasPrevCpu) {
            const uint64_t dIdle = i - m_prevIdle;
            const uint64_t dTotal = (k - m_prevKernel) + (u - m_prevUser);
            if (dTotal > 0) {
                const double busy = static_cast<double>(dTotal - std::min(dIdle, dTotal)) /
                                    static_cast<double>(dTotal);
                m.cpuPercent = mathx::Clamp(static_cast<float>(busy * 100.0), 0.0f, 100.0f);
            }
        }
        m_prevIdle = i;
        m_prevKernel = k;
        m_prevUser = u;
        m_hasPrevCpu = true;
    }

    if (includeGpu) {
        ReadCachedZeroWakeGpuMetrics(m.gpuPercent, m.igpuPercent, m.dgpuPercent,
                                     m.hasGpu, m.hasIgpu, m.hasDgpu, m.dgpuSleeping);
    }

    return m;
#endif
}

namespace {

bool IsMessagingAudioCandidateExe(const std::wstring& exeNameLower) {
    // Item 23 防误报保护：移除 qq.exe / tim.exe 的盲音频峰值触发（QQ 界面音效/群动态音/小程序音频极易在无未读消息时误报红点，
    // 且真实 QQ 新消息已通过 WPN Toast 与去重后的会话闪烁精准同步）。
    static const wchar_t* kImExes[] = {
        L"weixin.exe",       L"wechat.exe",      L"telegram.exe",    L"feishu.exe",
        L"lark.exe",         L"dingtalk.exe",    L"wxwork.exe",      L"discord.exe",
        L"slack.exe",        L"outlook.exe",     L"olk.exe",         L"thunderbird.exe",
        L"aliim.exe",        L"qianniu.exe",     L"aliworkbench.exe", L"workbuddy.exe",
        L"foxmail.exe",      L"hxoutlook.exe",
    };
    for (const wchar_t* k : kImExes) {
        if (exeNameLower == k) return true;
    }
    return false;
}

std::wstring QueryProcessExeFileNameLower(DWORD pid) {
    if (pid <= 4) return {};
    std::wstring res;
    const std::unique_ptr<void, decltype(&CloseHandle)> process(
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), &CloseHandle);
    if (process) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD len = ARRAYSIZE(buf);
        if (QueryFullProcessImageNameW(process.get(), 0, buf, &len) && len > 0)
            res = AppResolver::NormalizeLower(std::filesystem::path(std::wstring(buf, len)).filename().wstring());
    }
    return res;
}

}  // namespace

namespace {
struct CachedAudioEndpointSlot {
    winrt::com_ptr<IMMDevice> device;
    winrt::com_ptr<IAudioMeterInformation> masterMeter;
    winrt::com_ptr<IAudioSessionManager2> sessionMgr;
};
struct AudioPulseHistory {
    int activeTicks = 0;
    ULONGLONG lastAlertMs = 0;
    ULONGLONG lastActiveMs = 0;
    ULONGLONG cooldownUntilMs = 0;
};
struct ThreadAudioPulseCache {
    audio_pulse::RetryGate retry;
    winrt::com_ptr<IMMDeviceEnumerator> enumerator;
    std::vector<CachedAudioEndpointSlot> slots;
    ULONGLONG lastRebindMs = 0;
    std::unordered_map<DWORD, std::wstring> pidExeCache;
    ULONGLONG lastPidCacheTrimMs = 0;
    std::unordered_map<std::wstring, AudioPulseHistory> history;
};
thread_local ThreadAudioPulseCache g_tlsAudioPulseCache;
}  // namespace

void SystemAudio::ReleaseThreadAudioCache() {
    g_tlsAudioPulseCache.slots.clear();
    g_tlsAudioPulseCache.enumerator = nullptr;
    g_tlsAudioPulseCache.pidExeCache.clear();
    g_tlsAudioPulseCache.history.clear();
    g_tlsAudioPulseCache.lastRebindMs = 0;
    g_tlsAudioPulseCache.retry.Ready();
}

std::vector<DWORD> SystemAudio::PollBackgroundMessagingAudioPulses() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    std::vector<DWORD> triggeredPids;

    // 极致省电架构（BUG-11 修复）：线程级复用 IMMDeviceEnumerator / 主输出 IAudioMeterInformation / PID->ExeName / PulseHistory 缓存！
    // 空闲静音期（masterPeak <= 0.002f）仅执行 1 次微秒级 COM 峰值读取即返回，0 次音频会话枚举、0 次 OpenProcess，空闲 CPU 趋近 0%！
    auto& tls = g_tlsAudioPulseCache;

    const ULONGLONG now = GetTickCount64();
    if (!tls.retry.Due(now)) return triggeredPids;
    if (!tls.enumerator) {
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(tls.enumerator.put()));
    }
    if (!tls.enumerator) {
        tls.retry.Unavailable(now);
        return triggeredPids;
    }

    if (tls.slots.empty() || now - tls.lastRebindMs >= 5000ULL) {
        tls.lastRebindMs = now;
        tls.slots.clear();
        std::vector<std::wstring> seenIds;
        const ERole kRoles[] = {eMultimedia, eConsole, eCommunications};
        for (ERole role : kRoles) {
            winrt::com_ptr<IMMDevice> dev;
            if (SUCCEEDED(tls.enumerator->GetDefaultAudioEndpoint(eRender, role, dev.put())) && dev) {
                LPWSTR devId = nullptr;
                std::wstring idStr;
                const HRESULT idResult = dev->GetId(&devId);
                const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(devId, &CoTaskMemFree);
                if (SUCCEEDED(idResult) && id) idStr = id.get();
                if (idStr.empty() || std::find(seenIds.begin(), seenIds.end(), idStr) == seenIds.end()) {
                    if (!idStr.empty()) seenIds.push_back(idStr);
                    CachedAudioEndpointSlot slot;
                    slot.device = dev;
                    dev->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(slot.masterMeter.put()));
                    dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(slot.sessionMgr.put()));
                    if (slot.sessionMgr) tls.slots.push_back(std::move(slot));
                }
            }
        }
    }
    if (tls.slots.empty()) {
        // Audio service restart can leave the old enumerator permanently stale.
        tls.enumerator = nullptr;
        tls.retry.Unavailable(now);
        return triggeredPids;
    }
    tls.retry.Ready();

    auto& history = tls.history;

    // 快速静音短路门控：检查所有默认输出端点总峰值，完全静音时直接归零活跃计数并立即退出（0 次会话枚举！）
    bool anyAudioActivity = false;
    for (const auto& slot : tls.slots) {
        if (!slot.masterMeter) {
            anyAudioActivity = true;
            break;
        }
        float masterPeak = 0.0f;
        if (FAILED(slot.masterMeter->GetPeakValue(&masterPeak))) {
            tls.lastRebindMs = 0;  // 设备热插拔失效，下次重绑
            continue;
        }
        if (masterPeak > 0.002f) {
            anyAudioActivity = true;
            break;
        }
    }
    if (!anyAudioActivity) {
        for (auto& kv : history) kv.second.activeTicks = 0;
        return triggeredPids;
    }

    if (now - tls.lastPidCacheTrimMs >= 30000ULL || tls.pidExeCache.size() > 128) {
        tls.pidExeCache.clear();
        tls.lastPidCacheTrimMs = now;
    }
    auto lookupExeCached = [&](DWORD pid) -> const std::wstring& {
        auto it = tls.pidExeCache.find(pid);
        if (it != tls.pidExeCache.end()) return it->second;
        auto [insIt, _] = tls.pidExeCache.emplace(pid, QueryProcessExeFileNameLower(pid));
        return insIt->second;
    };

    HWND fgHwnd = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fgHwnd) GetWindowThreadProcessId(fgHwnd, &fgPid);
    const std::wstring fgExeLower = (fgPid > 4) ? lookupExeCached(fgPid) : std::wstring{};

    struct ExeAudioSample {
        DWORD primaryPid = 0;
        float maxPeak = 0.0f;
    };
    std::unordered_map<std::wstring, ExeAudioSample> currentSamples;

    for (const auto& slot : tls.slots) {
        winrt::com_ptr<IAudioSessionEnumerator> sessEnum;
        if (FAILED(slot.sessionMgr->GetSessionEnumerator(sessEnum.put())) || !sessEnum) {
            tls.lastRebindMs = 0;
            continue;
        }
        int count = 0;
        if (FAILED(sessEnum->GetCount(&count)) || count <= 0) continue;

        for (int i = 0; i < count; ++i) {
            winrt::com_ptr<IAudioSessionControl> ctrl;
            if (FAILED(sessEnum->GetSession(i, ctrl.put())) || !ctrl) continue;
            winrt::com_ptr<IAudioMeterInformation> meter;
            if (FAILED(ctrl->QueryInterface(IID_PPV_ARGS(meter.put()))) || !meter) continue;
            float peak = 0.0f;
            if (FAILED(meter->GetPeakValue(&peak)) || peak <= 0.004f) continue;

            winrt::com_ptr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl->QueryInterface(IID_PPV_ARGS(ctrl2.put()))) || !ctrl2) continue;
            DWORD pid = 0;
            if (FAILED(ctrl2->GetProcessId(&pid)) || pid <= 4 || pid == fgPid) continue;

            const std::wstring& exeLow = lookupExeCached(pid);
            if (exeLow.empty() || !IsMessagingAudioCandidateExe(exeLow)) continue;
            if (!fgExeLower.empty() && exeLow == fgExeLower) continue;

            auto& s = currentSamples[exeLow];
            if (s.primaryPid == 0) s.primaryPid = pid;
            if (peak > s.maxPeak) {
                s.maxPeak = peak;
                s.primaryPid = pid;
            }
        }
    }

    // Item 10B 核心修复：对齐灵动岛 UX-07 防误报机制！
    // 要求连续静音 >= 2500ms 才允许上升沿触发新消息，连续发声 >= 1.8s (15 ticks) 进入 12s 长音频冷却，
    // 彻底消除 QQ 语音/视频/音效或点击桌面图标失焦瞬间的连续虚假红点暴涨！
    for (auto& [k, h] : history) {
        if (currentSamples.find(k) == currentSamples.end()) {
            h.activeTicks = 0;
        }
    }
    for (const auto& [exeLow, sample] : currentSamples) {
        auto& h = history[exeLow];
        if (sample.maxPeak > 0.008f) {
            const bool wasLongSilent = (h.lastActiveMs == 0) || (now - h.lastActiveMs >= 2500ULL);
            ++h.activeTicks;
            h.lastActiveMs = now;
            if (h.activeTicks >= 15) {
                h.cooldownUntilMs = now + 12000ULL;
            } else if (h.activeTicks == 1 && wasLongSilent && now >= h.cooldownUntilMs &&
                       (now - h.lastAlertMs >= 2500ULL)) {
                h.lastAlertMs = now;
                triggeredPids.push_back(sample.primaryPid);
            }
        } else if (sample.maxPeak <= 0.005f) {
            h.activeTicks = 0;
        }
    }
    return triggeredPids;
#endif
}

std::wstring SystemAudio::FormatNetworkSpeedCompact(double bytesPerSec) {
    if (!(bytesPerSec > 0.0)) return L"0 K/s";
    wchar_t buf[32]{};
    const double kb = bytesPerSec / 1024.0;
    if (kb < 10.0) {
        swprintf_s(buf, L"%.1f K/s", kb);
    } else if (kb < 1000.0) {
        swprintf_s(buf, L"%.0f K/s", kb);
    } else {
        const double mb = kb / 1024.0;
        if (mb < 10.0) {
            swprintf_s(buf, L"%.1f M/s", mb);
        } else if (mb < 1000.0) {
            swprintf_s(buf, L"%.0f M/s", mb);
        } else {
            const double gb = mb / 1024.0;
            swprintf_s(buf, L"%.2f G/s", gb);
        }
    }
    return buf;
}

NetworkSpeedSample SystemAudio::SampleNetworkSpeed() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    NetworkSpeedSample out{};
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) {
        return out;
    }

    // 模块5 #1：按网卡 InterfaceLuid 独立采样与差分（含宽带拨号 IF_TYPE_PPP），根治热插拔网卡瞬间爆 GB/s 尖峰！
    std::unordered_map<ULONG64, std::pair<uint64_t, uint64_t>> curByLuid;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& row = table->Table[i];
        if (row.OperStatus != IfOperStatusUp) continue;
        if (row.InterfaceAndOperStatusFlags.FilterInterface) continue;
        const bool isPppDial = (row.Type == IF_TYPE_PPP);
        if (!isPppDial && !row.InterfaceAndOperStatusFlags.HardwareInterface) continue;
        if (row.Type != IF_TYPE_ETHERNET_CSMACD && row.Type != IF_TYPE_IEEE80211 &&
            row.Type != IF_TYPE_WWANPP && row.Type != IF_TYPE_WWANPP2 && !isPppDial) {
            continue;
        }
        if (IsVirtualAdapterDescription(row.Description) || IsVirtualAdapterDescription(row.Alias)) {
            continue;
        }
        curByLuid[row.InterfaceLuid.Value] = {row.InOctets, row.OutOctets};
    }
    FreeMibTable(table);

    static std::mutex s_netSpdMtx;
    static bool s_hasPrev = false;
    static std::unordered_map<ULONG64, std::pair<uint64_t, uint64_t>> s_prevByLuid;
    static uint64_t s_prevTickMs = 0;

    const uint64_t nowMs = GetTickCount64();
    std::lock_guard<std::mutex> lk(s_netSpdMtx);
    if (s_hasPrev && nowMs > s_prevTickMs) {
        const double dtSec = static_cast<double>(nowMs - s_prevTickMs) / 1000.0;
        if (dtSec >= 0.2 && dtSec <= 15.0) {
            uint64_t dRx = 0;
            uint64_t dTx = 0;
            for (const auto& [luid, octs] : curByLuid) {
                auto itPrev = s_prevByLuid.find(luid);
                if (itPrev == s_prevByLuid.end()) continue;  // 新热插拔网卡首帧仅建基线，不计入历史累计差分
                if (octs.first >= itPrev->second.first) dRx += (octs.first - itPrev->second.first);
                if (octs.second >= itPrev->second.second) dTx += (octs.second - itPrev->second.second);
            }
            out.downloadBytesPerSec = static_cast<double>(dRx) / dtSec;
            out.uploadBytesPerSec = static_cast<double>(dTx) / dtSec;
            out.valid = true;
        }
    }
    s_prevByLuid = std::move(curByLuid);
    s_prevTickMs = nowMs;
    s_hasPrev = true;
    return out;
#endif
}

std::wstring SystemAudio::FormatStorageSizeCompact(uint64_t bytes) {
    wchar_t buf[32]{};
    const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 1024.0) {
        swprintf_s(buf, L"%.2f TB", gb / 1024.0);
    } else if (gb >= 10.0) {
        swprintf_s(buf, L"%.1f GB", gb);
    } else if (gb >= 1.0) {
        swprintf_s(buf, L"%.2f GB", gb);
    } else {
        const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        swprintf_s(buf, L"%.0f MB", mb);
    }
    return buf;
}

std::vector<ExternalDriveInfo> SystemAudio::EnumerateExternalDrives() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    std::vector<ExternalDriveInfo> out;
    const DWORD mask = GetLogicalDrives();
    if (mask == 0) return out;

    wchar_t sysDir[MAX_PATH]{};
    wchar_t sysDriveLetter = L'C';
    if (GetSystemWindowsDirectoryW(sysDir, ARRAYSIZE(sysDir)) >= 2 && sysDir[1] == L':') {
        sysDriveLetter = static_cast<wchar_t>(towupper(sysDir[0]));
    }

    for (int i = 2; i < 26; ++i) {  // 跳过 A/B 软盘
        if ((mask & (1u << i)) == 0) continue;
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        if (letter == sysDriveLetter) continue;

        wchar_t root[4] = {letter, L':', L'\\', L'\0'};
        const UINT dtype = GetDriveTypeW(root);
        if (dtype != DRIVE_REMOVABLE && dtype != DRIVE_FIXED) continue;

        bool isExternal = (dtype == DRIVE_REMOVABLE);
        bool isUsbFixed = false;
        std::wstring busLabel = (dtype == DRIVE_REMOVABLE) ? L"U 盘" : L"外接移动硬盘";

        uint32_t physDiskNum = 0xFFFFFFFFu;
        wchar_t devPath[16]{};
        swprintf_s(devPath, L"\\\\.\\%c:", letter);
        HANDLE hVol = CreateFileW(devPath, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        if (hVol != INVALID_HANDLE_VALUE) {
            STORAGE_DEVICE_NUMBER sdn{};
            DWORD sdnRet = 0;
            if (DeviceIoControl(hVol, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &sdnRet,
                                nullptr)) {
                physDiskNum = sdn.DeviceNumber;
            }
            STORAGE_PROPERTY_QUERY q{};
            q.PropertyId = StorageDeviceProperty;
            q.QueryType = PropertyStandardQuery;
            alignas(8) uint8_t buf[512]{};
            DWORD bytesRet = 0;
            if (DeviceIoControl(hVol, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &bytesRet,
                                nullptr) &&
                bytesRet >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
                const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf);
                if (desc->BusType == BusTypeUsb) {
                    isExternal = true;
                    isUsbFixed = (dtype == DRIVE_FIXED);
                    busLabel = isUsbFixed ? L"USB 移动硬盘" : L"U 盘";
                } else if (desc->BusType == BusTypeSd || desc->BusType == BusTypeMmc) {
                    isExternal = true;
                    isUsbFixed = (dtype == DRIVE_FIXED);
                    busLabel = L"存储卡";
                } else if (desc->BusType == BusType1394) {
                    isExternal = true;
                    isUsbFixed = (dtype == DRIVE_FIXED);
                    busLabel = L"外接存储";
                }
            }
            CloseHandle(hVol);
        }

        if (!isExternal) continue;

        // 校验介质确实在线就绪（过滤空卡槽读卡器）
        ULARGE_INTEGER availBytes{}, totalBytes{}, freeBytes{};
        if (!GetDiskFreeSpaceExW(root, &availBytes, &totalBytes, &freeBytes) || totalBytes.QuadPart == 0) {
            continue;
        }

        wchar_t volName[MAX_PATH]{};
        GetVolumeInformationW(root, volName, ARRAYSIZE(volName), nullptr, nullptr, nullptr, nullptr, 0);

        ExternalDriveInfo info;
        info.driveLetter = letter;
        info.rootPath = root;
        info.volumeLabel = volName[0] ? volName : busLabel;
        info.busLabel = busLabel;
        info.totalBytes = totalBytes.QuadPart;
        info.freeBytes = freeBytes.QuadPart;
        info.isUsbFixed = isUsbFixed;
        info.physicalDiskNumber = physDiskNum;
        out.push_back(std::move(info));
    }
    return out;
#endif
}

bool SystemAudio::EjectExternalDrive(wchar_t driveLetter, std::wstring* outError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (outError) outError->clear();
    const wchar_t letter = static_cast<wchar_t>(towupper(driveLetter));
    if (letter < L'C' || letter > L'Z') {
        if (outError) *outError = L"无效的驱动器盘符";
        return false;
    }

    wchar_t volPath[16]{};
    swprintf_s(volPath, L"\\\\.\\%c:", letter);
    DWORD deviceNumber = static_cast<DWORD>(-1);
    DWORD deviceType = 0;

    // 1. 先探测目标盘符的物理设备编号
    {
        HANDLE hProbe = CreateFileW(volPath, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
        if (hProbe != INVALID_HANDLE_VALUE) {
            STORAGE_DEVICE_NUMBER sdn{};
            DWORD ret = 0;
            if (DeviceIoControl(hProbe, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &ret,
                                nullptr)) {
                deviceNumber = sdn.DeviceNumber;
                deviceType = sdn.DeviceType;
            }
            CloseHandle(hProbe);
        }
    }

    // 模块5 #5：归并同一物理磁盘下的全部逻辑分区，统一冲刷并锁卷卸载，避免同盘多分区并发或漏锁导致 PnP 否决
    std::vector<wchar_t> siblingLetters;
    siblingLetters.push_back(letter);
    if (deviceNumber != static_cast<DWORD>(-1)) {
        const DWORD mask = GetLogicalDrives();
        for (int i = 2; i < 26; ++i) {
            if ((mask & (1u << i)) == 0) continue;
            const wchar_t cand = static_cast<wchar_t>(L'A' + i);
            if (cand == letter) continue;
            wchar_t candPath[16]{};
            swprintf_s(candPath, L"\\\\.\\%c:", cand);
            HANDLE hCand = CreateFileW(candPath, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                       OPEN_EXISTING, 0, nullptr);
            if (hCand != INVALID_HANDLE_VALUE) {
                STORAGE_DEVICE_NUMBER csdn{};
                DWORD cret = 0;
                if (DeviceIoControl(hCand, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &csdn, sizeof(csdn), &cret,
                                    nullptr) &&
                    csdn.DeviceNumber == deviceNumber && (deviceType == 0 || csdn.DeviceType == deviceType)) {
                    siblingLetters.push_back(cand);
                }
                CloseHandle(hCand);
            }
        }
    }

    // 2. 同步打开并持有同物理盘全部卷锁，先冲刷/锁卷/卸载所有分区后再紧贴移交 PnP 弹出，压缩被杀软/索引器抢锁窗口
    bool ioctlEjected = false;
    std::vector<HANDLE> heldVolHandles;
    heldVolHandles.reserve(siblingLetters.size());
    for (wchar_t l : siblingLetters) {
        wchar_t p[16]{};
        swprintf_s(p, L"\\\\.\\%c:", l);
        HANDLE hVol = CreateFileW(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) continue;
        FlushFileBuffers(hVol);
        DWORD ret = 0;
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr)) {
                DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
                PREVENT_MEDIA_REMOVAL pmr{};
                pmr.PreventMediaRemoval = FALSE;
                DeviceIoControl(hVol, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &ret, nullptr);
                if (l == letter &&
                    DeviceIoControl(hVol, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &ret, nullptr)) {
                    ioctlEjected = true;
                }
                break;
            }
            Sleep(80);
        }
        heldVolHandles.push_back(hVol);
    }

    auto releaseAllVolHandles = [&]() {
        for (HANDLE h : heldVolHandles) {
            if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        heldVolHandles.clear();
    };

    // 3. 动态安全加载 SetupAPI + CfgMgr32 请求 Windows PnP 管理器安全删除硬件；
    //    先定位 DevInst，校验 CM_DEVCAP_REMOVABLE 能力避免盲目 CM_Get_Parent 误伤多合一读卡器，紧贴释放卷锁后瞬间发起弹出！
    if (deviceNumber != static_cast<DWORD>(-1)) {
        using SetupDiGetClassDevsWFn = HDEVINFO(WINAPI*)(const GUID*, PCWSTR, HWND, DWORD);
        using SetupDiEnumDeviceInterfacesFn = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, const GUID*, DWORD,
                                                            PSP_DEVICE_INTERFACE_DATA);
        using SetupDiGetDeviceInterfaceDetailWFn = BOOL(WINAPI*)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA,
                                                                 PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD,
                                                                 PSP_DEVINFO_DATA);
        using SetupDiDestroyDeviceInfoListFn = BOOL(WINAPI*)(HDEVINFO);
        using CmGetParentFn = CONFIGRET(WINAPI*)(PDEVINST, DEVINST, ULONG);
        using CmGetDevNodeRegPropWFn = CONFIGRET(WINAPI*)(DEVINST, ULONG, PULONG, PVOID, PULONG, ULONG);
        using CmRequestDeviceEjectWFn = CONFIGRET(WINAPI*)(DEVINST, PPNP_VETO_TYPE, LPWSTR, ULONG, ULONG);

        static HMODULE s_setupApi = LoadLibraryExW(L"setupapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        static HMODULE s_cfgMgr = LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (s_setupApi && s_cfgMgr) {
            auto pGetClassDevs = reinterpret_cast<SetupDiGetClassDevsWFn>(
                GetProcAddress(s_setupApi, "SetupDiGetClassDevsW"));
            auto pEnumIf = reinterpret_cast<SetupDiEnumDeviceInterfacesFn>(
                GetProcAddress(s_setupApi, "SetupDiEnumDeviceInterfaces"));
            auto pGetDetail = reinterpret_cast<SetupDiGetDeviceInterfaceDetailWFn>(
                GetProcAddress(s_setupApi, "SetupDiGetDeviceInterfaceDetailW"));
            auto pDestroy = reinterpret_cast<SetupDiDestroyDeviceInfoListFn>(
                GetProcAddress(s_setupApi, "SetupDiDestroyDeviceInfoList"));
            auto pGetParent = reinterpret_cast<CmGetParentFn>(GetProcAddress(s_cfgMgr, "CM_Get_Parent"));
            auto pGetRegProp = reinterpret_cast<CmGetDevNodeRegPropWFn>(
                GetProcAddress(s_cfgMgr, "CM_Get_DevNode_Registry_PropertyW"));
            auto pReqEject =
                reinterpret_cast<CmRequestDeviceEjectWFn>(GetProcAddress(s_cfgMgr, "CM_Request_Device_EjectW"));

            if (pGetClassDevs && pEnumIf && pGetDetail && pDestroy && pGetParent && pReqEject) {
                static constexpr GUID kGuidDevInterfaceDisk = {
                    0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
                HDEVINFO devInfo = pGetClassDevs(&kGuidDevInterfaceDisk, nullptr, nullptr,
                                                 DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
                if (devInfo != INVALID_HANDLE_VALUE) {
                    DEVINST matchedDevInst = 0;
                    SP_DEVICE_INTERFACE_DATA ifData{};
                    ifData.cbSize = sizeof(ifData);
                    for (DWORD idx = 0; pEnumIf(devInfo, nullptr, &kGuidDevInterfaceDisk, idx, &ifData); ++idx) {
                        DWORD reqSize = 0;
                        pGetDetail(devInfo, &ifData, nullptr, 0, &reqSize, nullptr);
                        if (reqSize == 0 || reqSize > 4096) continue;
                        std::vector<uint8_t> detailBuf(reqSize);
                        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detailBuf.data());
                        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                        SP_DEVINFO_DATA devData{};
                        devData.cbSize = sizeof(devData);
                        if (!pGetDetail(devInfo, &ifData, detail, reqSize, nullptr, &devData)) continue;

                        HANDLE hDisk = CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                                   OPEN_EXISTING, 0, nullptr);
                        if (hDisk != INVALID_HANDLE_VALUE) {
                            STORAGE_DEVICE_NUMBER diskSdn{};
                            DWORD dRet = 0;
                            if (DeviceIoControl(hDisk, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &diskSdn,
                                                sizeof(diskSdn), &dRet, nullptr)) {
                                if (diskSdn.DeviceNumber == deviceNumber &&
                                    (deviceType == 0 || diskSdn.DeviceType == deviceType)) {
                                    matchedDevInst = devData.DevInst;
                                }
                            }
                            CloseHandle(hDisk);
                        }
                        if (matchedDevInst != 0) break;
                    }
                    pDestroy(devInfo);

                    if (matchedDevInst != 0) {
                        // 检查设备自身是否具备 CM_DEVCAP_REMOVABLE (0x00000004)：若自身已可安全移除则直弹自身（保护多合一读卡器）
                        DEVINST targetInst = matchedDevInst;
                        bool selfRemovable = false;
                        if (pGetRegProp) {
                            DWORD caps = 0;
                            ULONG cbCaps = sizeof(caps);
                            ULONG regType = 0;
                            if (pGetRegProp(matchedDevInst, CM_DRP_CAPABILITIES, &regType, &caps, &cbCaps, 0) ==
                                CR_SUCCESS) {
                                selfRemovable = ((caps & CM_DEVCAP_REMOVABLE) != 0);
                            }
                        }
                        if (!selfRemovable) {
                            DEVINST parentInst = 0;
                            if (pGetParent(&parentInst, matchedDevInst, 0) == CR_SUCCESS && parentInst != 0) {
                                targetInst = parentInst;
                            }
                        }
                        // 在发起 PnP 弹出前最后一刻释放全部卷锁（避免本进程句柄触发 PNP_VetoOutstandingOpen）
                        releaseAllVolHandles();
                        for (int tries = 0; tries < 3; ++tries) {
                            PNP_VETO_TYPE vetoType = PNP_VetoTypeUnknown;
                            wchar_t vetoName[MAX_PATH]{};
                            const CONFIGRET cr =
                                pReqEject(targetInst, &vetoType, vetoName, ARRAYSIZE(vetoName), 0);
                            if (cr == CR_SUCCESS && vetoType == PNP_VetoTypeUnknown) {
                                return true;
                            }
                            if (tries == 2 && outError) {
                                *outError = vetoName[0]
                                                ? (std::wstring(L"设备正被占用：") + vetoName)
                                                : L"设备正被其他程序占用，请关闭相关文件后重试";
                            }
                            Sleep(180);
                        }
                    }
                }
            }
        }
    }

    releaseAllVolHandles();
    if (ioctlEjected) {
        return true;
    }
    const DWORD maskAfter = GetLogicalDrives();
    if ((maskAfter & (1u << (letter - L'A'))) == 0) {
        return true;
    }
    if (outError && outError->empty()) {
        *outError = L"安全弹出失败，请确认没有文件正在读写该设备";
    }
    return false;
#endif
}

int SystemAudio::EjectAllExternalDrives(std::wstring* outFirstError) {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return 0;
#else
    if (outFirstError) outFirstError->clear();
    const auto drives = EnumerateExternalDrives();
    std::unordered_set<uint32_t> seenDisks;
    int ejectedCount = 0;
    for (const auto& d : drives) {
        if (d.physicalDiskNumber != 0xFFFFFFFFu && !seenDisks.insert(d.physicalDiskNumber).second) {
            continue;  // 同一物理磁盘的多分区仅弹出一次，避免二次弹出报错
        }
        std::wstring err;
        if (EjectExternalDrive(d.driveLetter, &err)) {
            ++ejectedCount;
        } else if (outFirstError && outFirstError->empty() && !err.empty()) {
            *outFirstError = err;
        }
    }
    return ejectedCount;
#endif
}

// ============================================================================
// 分进程实时流量排行统计引擎（零驱动 / 零特权通用 + 物理网卡真实总流量归一化）
// ============================================================================
std::wstring SystemAudio::FormatTrafficBytesCompact(uint64_t bytes) {
    wchar_t buf[32]{};
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        swprintf_s(buf, mb >= 100.0 ? L"%.0f MB" : L"%.1f MB", mb);
    } else if (bytes >= 1024ULL) {
        swprintf_s(buf, L"%.0f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

namespace {

struct AppTrafficSessionState {
    std::mutex mu;
    bool hasPrevPhys = false;
    std::unordered_map<ULONG64, std::pair<uint64_t, uint64_t>> prevPhysByLuid;
    uint64_t prevTickMs = 0;
    uint64_t sessionTotalUp = 0;
    uint64_t sessionTotalDown = 0;

    struct ConnEstatsSnap {
        uint64_t bytesIn = 0;
        uint64_t bytesOut = 0;
    };
    std::unordered_map<std::string, ConnEstatsSnap> prevConnEstats;
    std::unordered_map<DWORD, uint64_t> prevPidOtherIo;

    struct ExeTotals {
        std::wstring displayName;
        std::wstring exePath;
        uint64_t totalUp = 0;
        uint64_t totalDown = 0;
        double lastUpBps = 0.0;
        double lastDownBps = 0.0;
        int lastConns = 0;
    };
    std::unordered_map<std::wstring, ExeTotals> exeTotals;
};

AppTrafficSessionState& GetTrafficState() {
    static AppTrafficSessionState st;
    return st;
}

std::wstring FriendlyAppNameFromExe(const std::wstring& exeLow, const std::wstring& fullPath) {
    if (exeLow == L"chrome.exe") return L"Google Chrome";
    if (exeLow == L"msedge.exe") return L"Microsoft Edge";
    if (exeLow == L"firefox.exe") return L"Firefox";
    if (exeLow == L"weixin.exe" || exeLow == L"wechat.exe") return L"微信";
    if (exeLow == L"qq.exe") return L"QQ";
    if (exeLow == L"feishu.exe" || exeLow == L"lark.exe") return L"飞书";
    if (exeLow == L"steam.exe" || exeLow == L"steamwebhelper.exe") return L"Steam";
    if (exeLow == L"spotify.exe") return L"Spotify";
    if (exeLow == L"cloudmusic.exe") return L"网易云音乐";
    if (exeLow == L"qqmusic.exe") return L"QQ 音乐";
    if (exeLow == L"code.exe") return L"VS Code";
    if (exeLow == L"clash-verge.exe" || exeLow == L"mihomo.exe" || exeLow == L"verge-mihomo.exe")
        return L"Clash 代理核心";
    if (exeLow == L"karing.exe" || exeLow == L"v2rayn.exe" || exeLow == L"sing-box.exe") return L"代理网络核心";
    if (exeLow == L"douyin.exe") return L"抖音";
    if (exeLow == L"bilibili.exe") return L"哔哩哔哩";
    if (exeLow == L"quarkclouddrive.exe") return L"夸克网盘";
    if (exeLow == L"baidunetdisk.exe" || exeLow == L"baidunetdiskhost.exe") return L"百度网盘";
    if (exeLow == L"antigravity.exe") return L"Antigravity";
    if (exeLow == L"wps.exe") return L"WPS Office";
    if (exeLow == L"svchost.exe" || exeLow == L"system") return L"Windows 系统服务";

    if (!fullPath.empty()) {
        std::wstring stem = std::filesystem::path(fullPath).stem().wstring();
        if (!stem.empty()) {
            stem[0] = static_cast<wchar_t>(towupper(stem[0]));
            return stem;
        }
    }
    if (!exeLow.empty()) {
        std::wstring stem = std::filesystem::path(exeLow).stem().wstring();
        if (!stem.empty()) {
            stem[0] = static_cast<wchar_t>(towupper(stem[0]));
            return stem;
        }
    }
    return L"未知应用";
}

void QueryPhysicalNetworkOctetsByLuid(std::unordered_map<ULONG64, std::pair<uint64_t, uint64_t>>& outByLuid) {
    outByLuid.clear();
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) return;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& row = table->Table[i];
        if (row.OperStatus != IfOperStatusUp) continue;
        if (row.InterfaceAndOperStatusFlags.FilterInterface) continue;
        const bool isPppDial = (row.Type == IF_TYPE_PPP);
        if (!isPppDial && !row.InterfaceAndOperStatusFlags.HardwareInterface) continue;
        if (row.Type != IF_TYPE_ETHERNET_CSMACD && row.Type != IF_TYPE_IEEE80211 &&
            row.Type != IF_TYPE_WWANPP && row.Type != IF_TYPE_WWANPP2 && !isPppDial) {
            continue;
        }
        if (IsVirtualAdapterDescription(row.Description) || IsVirtualAdapterDescription(row.Alias)) continue;
        outByLuid[row.InterfaceLuid.Value] = {row.InOctets, row.OutOctets};
    }
    FreeMibTable(table);
}

struct ActiveNetPidInfo {
    int conns = 0;
    uint64_t realTcpDeltaIn = 0;
    uint64_t realTcpDeltaOut = 0;
};

void CollectActiveNetworkPidsAndTcpEstats(
    std::unordered_map<DWORD, ActiveNetPidInfo>& pidInfo,
    const std::unordered_map<std::string, AppTrafficSessionState::ConnEstatsSnap>& prevEstats,
    std::unordered_map<std::string, AppTrafficSessionState::ConnEstatsSnap>& nextEstats,
    bool& outAnyRealTcpBytes) {
    outAnyRealTcpBytes = false;
    nextEstats.clear();

    // TCP IPv4 + 尝试 GetPerTcpConnectionEStats 真实 socket 字节计数（彻底摆脱磁盘 IO_COUNTERS 假网速）
    {
        ULONG sz = 0;
        if (GetExtendedTcpTable(nullptr, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) ==
                ERROR_INSUFFICIENT_BUFFER &&
            sz > 0) {
            std::vector<BYTE> buf(sz + 2048);
            sz = static_cast<ULONG>(buf.size());
            if (GetExtendedTcpTable(buf.data(), &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) == NO_ERROR) {
                const auto* tbl = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
                    const auto& row = tbl->table[i];
                    if (row.dwOwningPid <= 4) continue;
                    if (row.dwState == MIB_TCP_STATE_ESTAB || row.dwState == MIB_TCP_STATE_SYN_SENT ||
                        row.dwState == MIB_TCP_STATE_CLOSE_WAIT) {
                        auto& pi = pidInfo[row.dwOwningPid];
                        pi.conns += 1;
                        if (row.dwState == MIB_TCP_STATE_ESTAB) {
                            MIB_TCPROW r{};
                            r.dwState = row.dwState;
                            r.dwLocalAddr = row.dwLocalAddr;
                            r.dwLocalPort = row.dwLocalPort;
                            r.dwRemoteAddr = row.dwRemoteAddr;
                            r.dwRemotePort = row.dwRemotePort;
                            TCP_ESTATS_DATA_RW_v0 rw{};
                            TCP_ESTATS_DATA_ROD_v0 rod{};
                            ULONG err = GetPerTcpConnectionEStats(
                                &r, TcpConnectionEstatsData, reinterpret_cast<PUCHAR>(&rw), 0, sizeof(rw),
                                nullptr, 0, 0, reinterpret_cast<PUCHAR>(&rod), 0, sizeof(rod));
                            if (err == NO_ERROR && !rw.EnableCollection) {
                                rw.EnableCollection = TRUE;
                                SetPerTcpConnectionEStats(&r, TcpConnectionEstatsData,
                                                          reinterpret_cast<PUCHAR>(&rw), 0, sizeof(rw), 0);
                            }
                            if (err == NO_ERROR && rw.EnableCollection) {
                                char keyBuf[48]{};
                                snprintf(keyBuf, sizeof(keyBuf), "4:%lu:%08lx:%lu:%08lx:%lu", row.dwOwningPid,
                                         row.dwLocalAddr, row.dwLocalPort, row.dwRemoteAddr, row.dwRemotePort);
                                std::string k(keyBuf);
                                const uint64_t inB = static_cast<uint64_t>(rod.DataBytesIn);
                                const uint64_t outB = static_cast<uint64_t>(rod.DataBytesOut);
                                auto itPrev = prevEstats.find(k);
                                if (itPrev != prevEstats.end()) {
                                    if (inB > itPrev->second.bytesIn) {
                                        pi.realTcpDeltaIn += (inB - itPrev->second.bytesIn);
                                        outAnyRealTcpBytes = true;
                                    }
                                    if (outB > itPrev->second.bytesOut) {
                                        pi.realTcpDeltaOut += (outB - itPrev->second.bytesOut);
                                        outAnyRealTcpBytes = true;
                                    }
                                }
                                nextEstats[std::move(k)] = {inB, outB};
                            }
                        }
                    }
                }
            }
        }
    }
    // TCP IPv6 + GetPerTcp6ConnectionEStats
    {
        ULONG sz = 0;
        if (GetExtendedTcpTable(nullptr, &sz, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_ALL, 0) ==
                ERROR_INSUFFICIENT_BUFFER &&
            sz > 0) {
            std::vector<BYTE> buf(sz + 2048);
            sz = static_cast<ULONG>(buf.size());
            if (GetExtendedTcpTable(buf.data(), &sz, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_ALL, 0) == NO_ERROR) {
                const auto* tbl = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
                    const auto& row = tbl->table[i];
                    if (row.dwOwningPid <= 4) continue;
                    if (row.dwState == MIB_TCP_STATE_ESTAB || row.dwState == MIB_TCP_STATE_SYN_SENT ||
                        row.dwState == MIB_TCP_STATE_CLOSE_WAIT) {
                        auto& pi = pidInfo[row.dwOwningPid];
                        pi.conns += 1;
                        if (row.dwState == MIB_TCP_STATE_ESTAB) {
                            MIB_TCP6ROW r{};
                            r.State = static_cast<MIB_TCP_STATE>(row.dwState);
                            std::memcpy(&r.LocalAddr, row.ucLocalAddr, 16);
                            r.dwLocalScopeId = row.dwLocalScopeId;
                            r.dwLocalPort = row.dwLocalPort;
                            std::memcpy(&r.RemoteAddr, row.ucRemoteAddr, 16);
                            r.dwRemoteScopeId = row.dwRemoteScopeId;
                            r.dwRemotePort = row.dwRemotePort;
                            TCP_ESTATS_DATA_RW_v0 rw{};
                            TCP_ESTATS_DATA_ROD_v0 rod{};
                            ULONG err = GetPerTcp6ConnectionEStats(
                                &r, TcpConnectionEstatsData, reinterpret_cast<PUCHAR>(&rw), 0, sizeof(rw),
                                nullptr, 0, 0, reinterpret_cast<PUCHAR>(&rod), 0, sizeof(rod));
                            if (err == NO_ERROR && !rw.EnableCollection) {
                                rw.EnableCollection = TRUE;
                                SetPerTcp6ConnectionEStats(&r, TcpConnectionEstatsData,
                                                           reinterpret_cast<PUCHAR>(&rw), 0, sizeof(rw), 0);
                            }
                            if (err == NO_ERROR && rw.EnableCollection) {
                                std::string k = "6:" + std::to_string(row.dwOwningPid) + ":" +
                                                std::to_string(row.dwLocalPort) + ":" +
                                                std::to_string(row.dwRemotePort);
                                k.append(reinterpret_cast<const char*>(row.ucRemoteAddr), 16);
                                const uint64_t inB = static_cast<uint64_t>(rod.DataBytesIn);
                                const uint64_t outB = static_cast<uint64_t>(rod.DataBytesOut);
                                auto itPrev = prevEstats.find(k);
                                if (itPrev != prevEstats.end()) {
                                    if (inB > itPrev->second.bytesIn) {
                                        pi.realTcpDeltaIn += (inB - itPrev->second.bytesIn);
                                        outAnyRealTcpBytes = true;
                                    }
                                    if (outB > itPrev->second.bytesOut) {
                                        pi.realTcpDeltaOut += (outB - itPrev->second.bytesOut);
                                        outAnyRealTcpBytes = true;
                                    }
                                }
                                nextEstats[std::move(k)] = {inB, outB};
                            }
                        }
                    }
                }
            }
        }
    }
    // UDP IPv4 (覆盖 QUIC / HTTP3 / 音视频 / 游戏)
    {
        ULONG sz = 0;
        if (GetExtendedUdpTable(nullptr, &sz, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0) ==
                ERROR_INSUFFICIENT_BUFFER &&
            sz > 0) {
            std::vector<BYTE> buf(sz + 2048);
            sz = static_cast<ULONG>(buf.size());
            if (GetExtendedUdpTable(buf.data(), &sz, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0) == NO_ERROR) {
                const auto* tbl = reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
                    if (tbl->table[i].dwOwningPid > 4) {
                        pidInfo[tbl->table[i].dwOwningPid].conns += 1;
                    }
                }
            }
        }
    }
    // UDP IPv6 (补齐 IPv6 QUIC / HTTP3 / 音视频实时流量监测)
    {
        ULONG sz = 0;
        if (GetExtendedUdpTable(nullptr, &sz, FALSE, AF_INET6, UDP_TABLE_OWNER_PID, 0) ==
                ERROR_INSUFFICIENT_BUFFER &&
            sz > 0) {
            std::vector<BYTE> buf(sz + 2048);
            sz = static_cast<ULONG>(buf.size());
            if (GetExtendedUdpTable(buf.data(), &sz, FALSE, AF_INET6, UDP_TABLE_OWNER_PID, 0) == NO_ERROR) {
                const auto* tbl = reinterpret_cast<const MIB_UDP6TABLE_OWNER_PID*>(buf.data());
                for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
                    if (tbl->table[i].dwOwningPid > 4) {
                        pidInfo[tbl->table[i].dwOwningPid].conns += 1;
                    }
                }
            }
        }
    }
}

}  // namespace

void SystemAudio::ResetAppNetworkUsage() {
    auto& st = GetTrafficState();
    std::lock_guard<std::mutex> lk(st.mu);
    st.sessionTotalUp = 0;
    st.sessionTotalDown = 0;
    st.exeTotals.clear();
    st.prevConnEstats.clear();
    st.prevPidOtherIo.clear();
    st.prevPhysByLuid.clear();
    st.hasPrevPhys = false;
}

AppNetworkUsageSnapshot SystemAudio::SampleAppNetworkUsage() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    AppNetworkUsageSnapshot out;
    std::unordered_map<ULONG64, std::pair<uint64_t, uint64_t>> physByLuid;
    QueryPhysicalNetworkOctetsByLuid(physByLuid);

    const uint64_t nowMs = GetTickCount64();
    auto& st = GetTrafficState();
    std::lock_guard<std::mutex> lk(st.mu);

    std::unordered_map<DWORD, ActiveNetPidInfo> pidInfo;
    std::unordered_map<std::string, AppTrafficSessionState::ConnEstatsSnap> nextEstats;
    bool anyRealTcpBytes = false;
    CollectActiveNetworkPidsAndTcpEstats(pidInfo, st.prevConnEstats, nextEstats, anyRealTcpBytes);
    st.prevConnEstats = std::move(nextEstats);

    uint64_t dRx = 0;
    uint64_t dTx = 0;
    double dtSec = 1.0;
    bool validDelta = false;
    if (st.hasPrevPhys && nowMs > st.prevTickMs) {
        dtSec = static_cast<double>(nowMs - st.prevTickMs) / 1000.0;
        if (dtSec >= 0.25 && dtSec <= 15.0) {
            for (const auto& [luid, octs] : physByLuid) {
                auto itPrev = st.prevPhysByLuid.find(luid);
                if (itPrev == st.prevPhysByLuid.end()) continue;
                if (octs.first >= itPrev->second.first) dRx += (octs.first - itPrev->second.first);
                if (octs.second >= itPrev->second.second) dTx += (octs.second - itPrev->second.second);
            }
            validDelta = true;
        }
    }
    st.prevPhysByLuid = std::move(physByLuid);
    st.prevTickMs = nowMs;
    st.hasPrevPhys = true;

    if (validDelta) {
        out.totalDownloadBps = static_cast<double>(dRx) / dtSec;
        out.totalUploadBps = static_cast<double>(dTx) / dtSec;
        st.sessionTotalDown += dRx;
        st.sessionTotalUp += dTx;
    }

    struct ExeActivity {
        std::wstring exePath;
        int conns = 0;
        double rxWeight = 0.0;
        double txWeight = 0.0;
    };
    std::unordered_map<std::wstring, ExeActivity> curByExe;
    std::unordered_map<DWORD, uint64_t> nextPidOtherIo;

    double totalRxWeight = 0.0;
    double totalTxWeight = 0.0;

    for (const auto& [pid, pi] : pidInfo) {
        std::wstring imgPath;
        std::wstring exeLow;
        double rw = 0.0, tw = 0.0;

        if (anyRealTcpBytes) {
            // 优先使用真实 TCP EStats socket 字节计数，0% 磁盘读写污染！
            rw = static_cast<double>(pi.realTcpDeltaIn);
            tw = static_cast<double>(pi.realTcpDeltaOut);
        }

        if (HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t pbuf[MAX_PATH * 2]{};
            DWORD plen = ARRAYSIZE(pbuf);
            if (QueryFullProcessImageNameW(hProc, 0, pbuf, &plen) && plen > 0) {
                imgPath.assign(pbuf, plen);
                exeLow = AppResolver::NormalizeLower(std::filesystem::path(imgPath).filename().wstring());
            }
            // 普通权限下 EStats 不可用时，仅参考非磁盘 OtherTransferCount（严禁把磁盘 Read/Write 500MB/s 算成网速！）
            if (!anyRealTcpBytes) {
                IO_COUNTERS ioc{};
                if (GetProcessIoCounters(hProc, &ioc)) {
                    auto prevIt = st.prevPidOtherIo.find(pid);
                    if (prevIt != st.prevPidOtherIo.end() && ioc.OtherTransferCount >= prevIt->second) {
                        const uint64_t dOther = ioc.OtherTransferCount - prevIt->second;
                        // 对单进程非网络 DeviceIoControl 噪声做封顶（不超过本帧物理网卡总流量的 1.2 倍）
                        const double cap = static_cast<double>(std::max<uint64_t>(dRx + dTx, 4096ULL)) * 1.2;
                        const double eff = std::min(static_cast<double>(dOther), cap);
                        rw = eff;
                        tw = eff;
                    }
                    nextPidOtherIo[pid] = ioc.OtherTransferCount;
                }
            }
            CloseHandle(hProc);
            if (exeLow.empty()) {
                exeLow = workarea_logic::QueryProcessExeNameSafe(pid);
            }
        } else {
            exeLow = workarea_logic::QueryProcessExeNameSafe(pid);
            if (!anyRealTcpBytes && !exeLow.empty()) {
                const double baseW = static_cast<double>(pi.conns) * 64.0;
                rw = baseW;
                tw = baseW * 0.5;
            }
        }

        if (!exeLow.empty()) {
            if (exeLow == L"steamwebhelper.exe") exeLow = L"steam.exe";
            auto& act = curByExe[exeLow];
            if (act.exePath.empty() && !imgPath.empty()) act.exePath = imgPath;
            act.conns += pi.conns;
            act.rxWeight += rw;
            act.txWeight += tw;
            totalRxWeight += rw;
            totalTxWeight += tw;
        }
    }
    st.prevPidOtherIo = std::move(nextPidOtherIo);

    // 若所有进程本帧 IO 增量为 0 但物理网卡有流量（例如内核态/受保护进程），退化为按连接数加权分摊
    double fallbackConnSum = 0.0;
    for (const auto& [k, act] : curByExe) fallbackConnSum += static_cast<double>(std::max(1, act.conns));

    for (auto& [k, tot] : st.exeTotals) {
        tot.lastDownBps = 0.0;
        tot.lastUpBps = 0.0;
        tot.lastConns = 0;
    }

    for (const auto& [exeLow, act] : curByExe) {
        auto& tot = st.exeTotals[exeLow];
        if (tot.exePath.empty() && !act.exePath.empty()) tot.exePath = act.exePath;
        if (tot.displayName.empty()) tot.displayName = FriendlyAppNameFromExe(exeLow, tot.exePath);
        tot.lastConns = act.conns;

        if (validDelta && (dRx > 0 || dTx > 0)) {
            const double rxShare = (totalRxWeight > 1.0)
                                       ? (act.rxWeight / totalRxWeight)
                                       : (fallbackConnSum > 0.0 ? static_cast<double>(act.conns) / fallbackConnSum : 0.0);
            const double txShare = (totalTxWeight > 1.0)
                                       ? (act.txWeight / totalTxWeight)
                                       : (fallbackConnSum > 0.0 ? static_cast<double>(act.conns) / fallbackConnSum : 0.0);
            const uint64_t appDrx = static_cast<uint64_t>(static_cast<double>(dRx) * rxShare + 0.5);
            const uint64_t appDtx = static_cast<uint64_t>(static_cast<double>(dTx) * txShare + 0.5);
            tot.totalDown += appDrx;
            tot.totalUp += appDtx;
            tot.lastDownBps = static_cast<double>(appDrx) / dtSec;
            tot.lastUpBps = static_cast<double>(appDtx) / dtSec;
        }
    }

    out.sessionTotalUpBytes = st.sessionTotalUp;
    out.sessionTotalDownBytes = st.sessionTotalDown;
    out.apps.reserve(st.exeTotals.size());
    for (const auto& [exeLow, tot] : st.exeTotals) {
        if (tot.lastConns <= 0 && tot.totalDown == 0 && tot.totalUp == 0) continue;
        AppNetworkUsageItem item;
        item.exeName = exeLow;
        item.displayName = tot.displayName;
        item.exePath = tot.exePath;
        item.uploadBps = tot.lastUpBps;
        item.downloadBps = tot.lastDownBps;
        item.totalUpBytes = tot.totalUp;
        item.totalDownBytes = tot.totalDown;
        item.activeConnections = tot.lastConns;
        out.apps.push_back(std::move(item));
    }

    std::sort(out.apps.begin(), out.apps.end(), [](const AppNetworkUsageItem& a, const AppNetworkUsageItem& b) {
        const double curA = a.downloadBps + a.uploadBps;
        const double curB = b.downloadBps + b.uploadBps;
        if (std::fabs(curA - curB) > 512.0) return curA > curB;
        const uint64_t totA = a.totalDownBytes + a.totalUpBytes;
        const uint64_t totB = b.totalDownBytes + b.totalUpBytes;
        if (totA != totB) return totA > totB;
        return a.activeConnections > b.activeConnections;
    });
    if (out.apps.size() > 14) out.apps.resize(14);
    return out;
#endif
}

// ============================================================================
// 航空仪表盘系统遥测引擎（CPU/集显/独显/内存/频率/功耗/温度 · 零硬依赖动态探测）
// ============================================================================
namespace {

struct ProcessorPowerInfoWin32 {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
};

std::wstring SimplifyHardwareName(std::wstring raw, bool isCpu) {
    // 清理常见冗长品牌前缀，呈现如 "8940HX" / "i7-14700K" / "610M" / "RTX 5070 Ti"
    const wchar_t* stripTokens[] = {
        L"(R)", L"(TM)", L"Intel", L"Core", L"AMD", L"NVIDIA", L"GeForce", L"Radeon", L"Graphics",
        L"Processor", L"CPU", L"with", L"Laptop GPU", L"Mobile", L"Ryzen 9", L"Ryzen 7", L"Ryzen 5",
        L"12th Gen", L"13th Gen", L"14th Gen", L"Ultra 9", L"Ultra 7", L"Ultra 5",
    };
    if (!isCpu) {
        // 保留 RTX / GTX / RX / Arc 等型号关键前缀
        const wchar_t* gpuStrip[] = {L"(R)", L"(TM)", L"NVIDIA ", L"GeForce ", L"AMD ", L"Radeon ",
                                     L"Intel ", L"Graphics", L"Laptop GPU", L"Series", L"  "};
        for (const wchar_t* tok : gpuStrip) {
            size_t p = 0;
            while ((p = raw.find(tok, p)) != std::wstring::npos) {
                raw.erase(p, wcslen(tok));
            }
        }
    } else {
        size_t atPos = raw.find(L'@');
        if (atPos != std::wstring::npos) raw.resize(atPos);
        for (const wchar_t* tok : stripTokens) {
            size_t p = 0;
            while ((p = raw.find(tok, p)) != std::wstring::npos) {
                raw.erase(p, wcslen(tok));
            }
        }
    }
    raw = Str::Trim(raw);
    while (raw.find(L"  ") != std::wstring::npos) {
        raw.replace(raw.find(L"  "), 2, L" ");
    }
    if (raw.size() > 18) raw.resize(18);
    return raw;
}

struct AviationStaticHwInfo {
    bool probed = false;
    std::wstring cpuShort;
    std::wstring igpuShort;
    std::wstring dgpuShort;
    bool hasIgpu = false;
    bool hasDgpu = false;
    LUID igpuLuid{};
    LUID dgpuLuid{};
    UINT dgpuVendorId = 0;
    UINT dgpuDeviceId = 0;
    float dgpuVramTotalGb = 0.0f;
    DEVINST dgpuDevInst = 0;
    bool dgpuDevInstFound = false;
};

void ResolveDgpuDevInstOnce(AviationStaticHwInfo& hw) {
    if (!hw.hasDgpu || hw.dgpuVendorId == 0) return;
    using SetupDiGetClassDevsWFn = HDEVINFO(WINAPI*)(const GUID*, PCWSTR, HWND, DWORD);
    using SetupDiEnumDeviceInfoFn = BOOL(WINAPI*)(HDEVINFO, DWORD, PSP_DEVINFO_DATA);
    using SetupDiDestroyDeviceInfoListFn = BOOL(WINAPI*)(HDEVINFO);
    using CmGetDeviceIdWFn = CONFIGRET(WINAPI*)(DEVINST, PWSTR, ULONG, ULONG);

    static HMODULE s_setup = LoadLibraryExW(L"setupapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static HMODULE s_cfg = LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s_setup || !s_cfg) return;

    auto pGetDevs = reinterpret_cast<SetupDiGetClassDevsWFn>(GetProcAddress(s_setup, "SetupDiGetClassDevsW"));
    auto pEnumInfo = reinterpret_cast<SetupDiEnumDeviceInfoFn>(GetProcAddress(s_setup, "SetupDiEnumDeviceInfo"));
    auto pDestroy = reinterpret_cast<SetupDiDestroyDeviceInfoListFn>(GetProcAddress(s_setup, "SetupDiDestroyDeviceInfoList"));
    auto pGetId = reinterpret_cast<CmGetDeviceIdWFn>(GetProcAddress(s_cfg, "CM_Get_Device_IDW"));
    if (!pGetDevs || !pEnumInfo || !pDestroy || !pGetId) return;

    // GUID_DEVCLASS_DISPLAY = {4D36E968-E325-11CE-BFC1-08002BE10318}
    static constexpr GUID kDisplayClassGuid = {
        0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
    HDEVINFO hInfo = pGetDevs(&kDisplayClassGuid, nullptr, nullptr, DIGCF_PRESENT);
    if (hInfo == INVALID_HANDLE_VALUE) return;

    wchar_t venTag[32]{};
    wchar_t devTag[32]{};
    swprintf_s(venTag, L"ven_%04x", hw.dgpuVendorId);
    swprintf_s(devTag, L"dev_%04x", hw.dgpuDeviceId);

    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        if (!pEnumInfo(hInfo, i, &did)) break;
        wchar_t instId[512]{};
        if (pGetId(did.DevInst, instId, ARRAYSIZE(instId), 0) != CR_SUCCESS) continue;
        const std::wstring low = AppResolver::NormalizeLower(instId);
        if (low.find(venTag) != std::wstring::npos && low.find(devTag) != std::wstring::npos) {
            hw.dgpuDevInst = did.DevInst;
            hw.dgpuDevInstFound = true;
            break;
        }
    }
    pDestroy(hInfo);
}

// 通过 PnP 配置管理器只读查询设备电源态（DEVPKEY_Device_PowerData）：
// 纯内核设备树属性读取，绝不唤醒处于 D2 / D3cold 休眠态的 NVIDIA Optimus / AMD Switchable 独显！
bool QueryIsDgpuInLowPowerState(const AviationStaticHwInfo& hw) {
    if (!hw.dgpuDevInstFound || hw.dgpuDevInst == 0) return false;
    struct DevPropKeyLocal {
        GUID fmtid;
        ULONG pid;
    };
    using CmGetDevNodePropFn = CONFIGRET(WINAPI*)(DEVINST, const DevPropKeyLocal*, ULONG*, PBYTE, PULONG, ULONG);
    static HMODULE s_cfg = LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s_cfg) return false;
    static auto pGetProp =
        reinterpret_cast<CmGetDevNodePropFn>(GetProcAddress(s_cfg, "CM_Get_DevNode_PropertyW"));
    if (!pGetProp) return false;

    // DEVPKEY_Device_PowerData = {{0x540B947E, 0x8B40, 0x45BC, {0xA8,0xA2,0x6A,0x0B,0x89,0x4C,0xBD,0xA2}}, 9}
    static constexpr DevPropKeyLocal kPkeyPowerData = {
        {0x540b947e, 0x8b40, 0x45bc, {0xa8, 0xa2, 0x6a, 0x0b, 0x89, 0x4c, 0xbd, 0xa2}}, 9};

    CM_POWER_DATA powerData{};
    ULONG propType = 0;
    ULONG cbSize = sizeof(powerData);
    if (pGetProp(hw.dgpuDevInst, &kPkeyPowerData, &propType, reinterpret_cast<PBYTE>(&powerData), &cbSize, 0) ==
            CR_SUCCESS &&
        cbSize >= sizeof(ULONG) + sizeof(DEVICE_POWER_STATE)) {
        return SystemAudio::IsDevicePowerStateLowPower(static_cast<int>(powerData.PD_MostRecentPowerState));
    }
    return false;
}

const AviationStaticHwInfo& QueryAviationStaticHw() {
    static AviationStaticHwInfo hw;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (hw.probed) return hw;
    hw.probed = true;

    // 1. CPU 型号
    wchar_t cpuBuf[256]{};
    DWORD cb = sizeof(cpuBuf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                     L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, cpuBuf, &cb) == ERROR_SUCCESS) {
        hw.cpuShort = SimplifyHardwareName(cpuBuf, true);
    }
    if (hw.cpuShort.empty()) hw.cpuShort = L"多核处理器";

    // 2. 通过 DXGI 枚举真实集显与独显（跳过微软软渲染 WARP）
    winrt::com_ptr<IDXGIFactory4> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) && factory) {
        for (UINT idx = 0;; ++idx) {
            winrt::com_ptr<IDXGIAdapter1> adp;
            if (FAILED(factory->EnumAdapters1(idx, adp.put())) || !adp) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adp->GetDesc1(&desc))) continue;
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            const std::wstring nameLow = AppResolver::NormalizeLower(desc.Description);
            if (nameLow.find(L"microsoft basic") != std::wstring::npos) continue;

            // 模块5 #4：正确识别 Intel Arc 独立显卡（>= 2GB 专用显存即判独显，不再按 VendorId!=0x8086 误杀）
            const bool isDiscrete = (desc.VendorId == 0x10DE) ||  // NVIDIA
                                    (desc.DedicatedVideoMemory >= 2ULL * 1024ULL * 1024ULL * 1024ULL);
            if (isDiscrete && !hw.hasDgpu) {
                hw.hasDgpu = true;
                hw.dgpuShort = SimplifyHardwareName(desc.Description, false);
                hw.dgpuLuid = desc.AdapterLuid;
                hw.dgpuVendorId = desc.VendorId;
                hw.dgpuDeviceId = desc.DeviceId;
                hw.dgpuVramTotalGb = static_cast<float>(static_cast<double>(desc.DedicatedVideoMemory) /
                                                        (1024.0 * 1024.0 * 1024.0));
            } else if (!hw.hasIgpu) {
                hw.hasIgpu = true;
                hw.igpuShort = SimplifyHardwareName(desc.Description, false);
                hw.igpuLuid = desc.AdapterLuid;
            }
        }
    }
    ResolveDgpuDevInstOnce(hw);
    return hw;
}

// 动态探测 NVML（NVIDIA 显卡驱动自带 nvml.dll）以零依赖获取真实独显利用率、功耗(W)、功耗墙(W)与温度(°C)
struct NvmlDynamicProbe {
    HMODULE mod = nullptr;
    bool inited = false;
    bool nvmlSessionActive = false;
    void* device = nullptr;
    using InitFn = int (*)();
    using ShutdownFn = int (*)();
    using GetHandleFn = int (*)(unsigned int, void**);
    using GetUtilFn = int (*)(void*, unsigned int*);
    using GetPowerFn = int (*)(void*, unsigned int*);
    using GetPowerLimitFn = int (*)(void*, unsigned int*);
    using GetTempFn = int (*)(void*, int, unsigned int*);
    ShutdownFn pShutdown = nullptr;
    GetUtilFn pUtil = nullptr;
    GetPowerFn pPower = nullptr;
    GetPowerLimitFn pPowerLimit = nullptr;
    GetTempFn pTemp = nullptr;

    void EnsureInit() {
        if (inited) return;
        inited = true;
        if (!mod) {
            mod = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!mod) {
                wchar_t pfBuf[MAX_PATH]{};
                if (GetEnvironmentVariableW(L"ProgramFiles", pfBuf, ARRAYSIZE(pfBuf)) > 0) {
                    const std::wstring nvsmiPath = std::wstring(pfBuf) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
                    mod = LoadLibraryExW(nvsmiPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                }
            }
        }
        if (!mod) return;
        auto pInit = reinterpret_cast<InitFn>(GetProcAddress(mod, "nvmlInit_v2"));
        if (!pInit) pInit = reinterpret_cast<InitFn>(GetProcAddress(mod, "nvmlInit"));
        pShutdown = reinterpret_cast<ShutdownFn>(GetProcAddress(mod, "nvmlShutdown"));
        auto pGet = reinterpret_cast<GetHandleFn>(GetProcAddress(mod, "nvmlDeviceGetHandleByIndex_v2"));
        if (!pGet) pGet = reinterpret_cast<GetHandleFn>(GetProcAddress(mod, "nvmlDeviceGetHandleByIndex"));
        pUtil = reinterpret_cast<GetUtilFn>(GetProcAddress(mod, "nvmlDeviceGetUtilizationRates"));
        pPower = reinterpret_cast<GetPowerFn>(GetProcAddress(mod, "nvmlDeviceGetPowerUsage"));
        pPowerLimit = reinterpret_cast<GetPowerLimitFn>(GetProcAddress(mod, "nvmlDeviceGetEnforcedPowerLimit"));
        if (!pPowerLimit) {
            pPowerLimit = reinterpret_cast<GetPowerLimitFn>(GetProcAddress(mod, "nvmlDeviceGetPowerManagementLimit"));
        }
        pTemp = reinterpret_cast<GetTempFn>(GetProcAddress(mod, "nvmlDeviceGetTemperature"));
        if (pInit && pGet && pInit() == 0) {
            nvmlSessionActive = true;
            if (pGet(0, &device) != 0 || !device) {
                // 半初始化失败立刻调用 nvmlShutdown，防止引用计数泄漏锁死双显卡笔记本 D3cold 休眠！
                if (pShutdown) pShutdown();
                nvmlSessionActive = false;
                device = nullptr;
            }
        }
    }

    // 当检测到双显卡笔记本独显进入休眠或连续零负载时主动释放 NVML 会话，避免驱动引用计数阻碍进入 D3cold
    void ShutdownIfActive() {
        if (!inited && !nvmlSessionActive) return;
        if (nvmlSessionActive && pShutdown) {
            pShutdown();
        }
        nvmlSessionActive = false;
        device = nullptr;
        inited = false;
    }

    void Query(int& outUtil, int& outPowerW, int& outPowerLimitW, int& outTempC) {
        EnsureInit();
        outUtil = -1;
        outPowerW = -1;
        outPowerLimitW = 0;
        outTempC = -1;
        if (!device) return;
        if (pUtil) {
            unsigned int rates[2]{};  // [0]=gpu, [1]=memory
            if (pUtil(device, rates) == 0) outUtil = static_cast<int>(std::min<unsigned int>(100u, rates[0]));
        }
        if (pPower) {
            unsigned int mw = 0;
            if (pPower(device, &mw) == 0) outPowerW = static_cast<int>((mw + 500u) / 1000u);
        }
        if (pPowerLimit) {
            unsigned int limMw = 0;
            if (pPowerLimit(device, &limMw) == 0 && limMw >= 15000u && limMw <= 1000000u) {
                outPowerLimitW = static_cast<int>((limMw + 500u) / 1000u);
            }
        }
        if (pTemp) {
            unsigned int t = 0;
            if (pTemp(device, 0 /*NVML_TEMPERATURE_GPU*/, &t) == 0 && t > 0 && t < 130) {
                outTempC = static_cast<int>(t);
            }
        }
    }
};

// 动态加载 pdh.dll 采样全 GPU 引擎（3D / Compute / CUDA / VideoEncode / VideoDecode / Copy）占用
struct PdhGpuMonitor {
    HMODULE mod = nullptr;
    void* query = nullptr;
    void* counter = nullptr;
    bool tried = false;
    using OpenFn = LONG(WINAPI*)(LPCWSTR, DWORD_PTR, void**);
    using AddFn = LONG(WINAPI*)(void*, LPCWSTR, DWORD_PTR, void**);
    using CollectFn = LONG(WINAPI*)(void*);
    using GetArrFn = LONG(WINAPI*)(void*, DWORD, LPDWORD, LPDWORD, void*);
    CollectFn pCollect = nullptr;
    GetArrFn pGetArr = nullptr;

    struct PdhFmtCounterItemW {
        LPWSTR szName;
        DWORD CStatus;
        double doubleValue;
    };

    void EnsureInit() {
        if (tried) return;
        tried = true;
        mod = LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return;
        auto pOpen = reinterpret_cast<OpenFn>(GetProcAddress(mod, "PdhOpenQueryW"));
        auto pAdd = reinterpret_cast<AddFn>(GetProcAddress(mod, "PdhAddEnglishCounterW"));
        pCollect = reinterpret_cast<CollectFn>(GetProcAddress(mod, "PdhCollectQueryData"));
        pGetArr = reinterpret_cast<GetArrFn>(GetProcAddress(mod, "PdhGetFormattedCounterArrayW"));
        if (pOpen && pAdd && pCollect && pGetArr) {
            if (pOpen(nullptr, 0, &query) == 0 && query) {
                // 模块5 #4：监控全部 GPU 引擎（覆盖 CUDA/AI 计算、NVENC/剪映编解码与 3D 渲染），彻底根治跑 AI/编解码被误判休眠 0W！
                if (pAdd(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) == 0 && counter) {
                    pCollect(query);  // 预热基线
                }
            }
        }
    }

    void SampleByLuid(const LUID& igpuLuid, bool hasIgpu, const LUID& dgpuLuid, bool hasDgpu,
                      float& outIgpuPct, float& outDgpuPct) {
        EnsureInit();
        outIgpuPct = -1.0f;
        outDgpuPct = -1.0f;
        if (!query || !counter || !pCollect || !pGetArr) return;
        if (pCollect(query) != 0) return;

        DWORD bufSz = 0, itemCnt = 0;
        const LONG st1 = pGetArr(counter, 0x00000200 /*PDH_FMT_DOUBLE*/, &bufSz, &itemCnt, nullptr);
        if (st1 != static_cast<LONG>(0x800007D2L) /*PDH_MORE_DATA*/ || bufSz == 0 || bufSz > 4 * 1024 * 1024) return;
        std::vector<BYTE> buf(bufSz);
        if (pGetArr(counter, 0x00000200, &bufSz, &itemCnt, buf.data()) != 0) return;

        wchar_t igTag[48]{}, dgTag[48]{};
        if (hasIgpu) swprintf_s(igTag, L"luid_0x%08X_0x%08X", igpuLuid.HighPart, igpuLuid.LowPart);
        if (hasDgpu) swprintf_s(dgTag, L"luid_0x%08X_0x%08X", dgpuLuid.HighPart, dgpuLuid.LowPart);
        std::wstring igLow = AppResolver::NormalizeLower(igTag);
        std::wstring dgLow = AppResolver::NormalizeLower(dgTag);

        // 与 Windows 任务管理器算法一致：同一物理显卡按 engtype 分别求和后取各引擎最大值
        std::unordered_map<std::wstring, double> igByEng;
        std::unordered_map<std::wstring, double> dgByEng;
        const auto* items = reinterpret_cast<const PdhFmtCounterItemW*>(buf.data());
        for (DWORD i = 0; i < itemCnt; ++i) {
            if (items[i].CStatus != 0 || !items[i].szName) continue;
            const double val = items[i].doubleValue;
            if (!(val > 0.0)) continue;
            const std::wstring nLow = AppResolver::NormalizeLower(items[i].szName);
            std::wstring engKey = L"other";
            if (size_t ep = nLow.find(L"engtype_"); ep != std::wstring::npos) {
                engKey = nLow.substr(ep);
            }
            if (hasDgpu && !dgLow.empty() && nLow.find(dgLow) != std::wstring::npos) {
                dgByEng[engKey] += val;
            } else if (hasIgpu && !igLow.empty() && nLow.find(igLow) != std::wstring::npos) {
                igByEng[engKey] += val;
            }
        }
        auto maxEng = [](const std::unordered_map<std::wstring, double>& m) -> float {
            double best = 0.0;
            for (const auto& [k, v] : m) best = std::max(best, v);
            return mathx::Clamp(static_cast<float>(best), 0.0f, 100.0f);
        };
        if (hasIgpu) outIgpuPct = maxEng(igByEng);
        if (hasDgpu) outDgpuPct = maxEng(dgByEng);
    }
};

// 单一受管常驻后台 GPU 遥测工作线程（替代原每 1.4s 建 .detach() 线程，零析构期 UAF 风险）
struct AsyncGpuTelemetryCache {
    std::mutex mu;
    std::condition_variable cv;
    std::thread worker;
    bool workerStarted = false;
    bool stopRequested = false;
    bool jobPending = false;
    bool pendingWantFull = false;

    bool hwInited = false;
    bool hasIgpu = false;
    bool hasDgpu = false;
    bool dgpuSleeping = false;
    float igpuPercent = 0.0f;
    float dgpuPercent = 0.0f;
    float dgpuVramUsedGb = 0.0f;
    float dgpuVramTotalGb = 0.0f;
    int dgpuPowerWatts = -1;
    int dgpuPowerLimitWatts = 0;
    int storageOrGpuTempC = -1;
    bool tempIsGpu = false;
    std::wstring cpuShort;
    std::wstring igpuShort;
    std::wstring dgpuShort;
    ULONGLONG lastLightTickMs = 0;
    ULONGLONG lastFullTickMs = 0;

    ~AsyncGpuTelemetryCache() {
        Shutdown();
    }

    void Shutdown() {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lk(mu);
            stopRequested = true;
            if (workerStarted && worker.joinable()) {
                toJoin = std::move(worker);
                workerStarted = false;
            }
        }
        cv.notify_all();
        if (toJoin.joinable()) toJoin.join();
    }
};

AsyncGpuTelemetryCache& GetAsyncTelemetryCache() {
    static AsyncGpuTelemetryCache c;
    return c;
}

void RunGpuTelemetryWorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    PdhGpuMonitor pdh;
    NvmlDynamicProbe nvml;
    int dgpuIdleStreak = 0;
    auto& cache = GetAsyncTelemetryCache();

    for (;;) {
        bool wantFullNvmlDxgi = false;
        {
            std::unique_lock<std::mutex> lk(cache.mu);
            cache.cv.wait(lk, [&]() { return cache.stopRequested || cache.jobPending; });
            if (cache.stopRequested) break;
            wantFullNvmlDxgi = cache.pendingWantFull;
            cache.jobPending = false;
            cache.pendingWantFull = false;
        }

        bool hasIgpu = false, hasDgpu = false, dgpuSleeping = false, tempIsGpu = false;
        float igpuPct = 0.0f, dgpuPct = 0.0f, dgpuVramGb = 0.0f, dgpuVramTotalGb = 0.0f;
        int dgpuPowerW = -1, dgpuPowerLimitW = 0, tempC = -1;
        std::wstring cpuShort, igpuShort, dgpuShort;

        const auto& hw = QueryAviationStaticHw();
        cpuShort = hw.cpuShort;
        igpuShort = hw.igpuShort;
        dgpuShort = hw.dgpuShort;
        hasIgpu = hw.hasIgpu;
        hasDgpu = hw.hasDgpu;
        dgpuVramTotalGb = hw.dgpuVramTotalGb;

        float pdhIgpu = -1.0f, pdhDgpu = -1.0f;
        pdh.SampleByLuid(hw.igpuLuid, hw.hasIgpu, hw.dgpuLuid, hw.hasDgpu, pdhIgpu, pdhDgpu);
        if (pdhIgpu >= 0.0f) igpuPct = pdhIgpu;
        if (pdhDgpu >= 0.0f) dgpuPct = pdhDgpu;

        if (hw.hasDgpu) {
            const bool pnpSleeping = QueryIsDgpuInLowPowerState(hw);
            if (pnpSleeping) {
                nvml.ShutdownIfActive();
                dgpuIdleStreak = 3;
                dgpuSleeping = true;
                dgpuPct = 0.0f;
                dgpuPowerW = 0;
                dgpuVramGb = 0.0f;
            } else if (!wantFullNvmlDxgi || perf_state::ShouldSkipHeavyTelemetry()) {
                if (hw.hasIgpu && pdhDgpu >= 0.0f && pdhDgpu < 0.05f) {
                    ++dgpuIdleStreak;
                    if (dgpuIdleStreak >= 3) {
                        nvml.ShutdownIfActive();
                        dgpuSleeping = true;
                        dgpuPct = 0.0f;
                    }
                } else {
                    dgpuIdleStreak = 0;
                }
            } else if (hw.hasIgpu && pdhDgpu >= 0.0f && pdhDgpu < 0.05f && dgpuIdleStreak >= 3) {
                nvml.ShutdownIfActive();
                dgpuSleeping = true;
                dgpuPct = 0.0f;
                dgpuPowerW = 0;
                dgpuVramGb = 0.0f;
            } else {
                int nvUtil = -1, nvPower = -1, nvLimit = 0, nvTemp = -1;
                nvml.Query(nvUtil, nvPower, nvLimit, nvTemp);
                if (nvUtil >= 0) dgpuPct = std::max(dgpuPct, static_cast<float>(nvUtil));
                if (nvPower >= 0) dgpuPowerW = nvPower;
                if (nvLimit > 0) dgpuPowerLimitW = nvLimit;
                if (nvTemp >= 0) {
                    tempC = nvTemp;
                    tempIsGpu = true;
                }
                if (hw.hasIgpu && dgpuPct < 0.5f) {
                    ++dgpuIdleStreak;
                } else {
                    dgpuIdleStreak = 0;
                }

                winrt::com_ptr<IDXGIFactory4> factory;
                if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) && factory) {
                    winrt::com_ptr<IDXGIAdapter3> adp3;
                    if (SUCCEEDED(factory->EnumAdapterByLuid(hw.dgpuLuid, IID_PPV_ARGS(adp3.put()))) && adp3) {
                        DXGI_QUERY_VIDEO_MEMORY_INFO vmi{};
                        if (SUCCEEDED(adp3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
                            dgpuVramGb = static_cast<float>(static_cast<double>(vmi.CurrentUsage) /
                                                            (1024.0 * 1024.0 * 1024.0));
                        }
                    }
                }
            }
        }

        std::lock_guard<std::mutex> lk(cache.mu);
        cache.hwInited = true;
        cache.cpuShort = std::move(cpuShort);
        cache.igpuShort = std::move(igpuShort);
        cache.dgpuShort = std::move(dgpuShort);
        cache.hasIgpu = hasIgpu;
        cache.hasDgpu = hasDgpu;
        cache.dgpuSleeping = dgpuSleeping;
        cache.igpuPercent = igpuPct;
        cache.dgpuPercent = dgpuPct;
        if (dgpuVramTotalGb > 0.1f) cache.dgpuVramTotalGb = dgpuVramTotalGb;
        if (wantFullNvmlDxgi) {
            cache.dgpuVramUsedGb = dgpuVramGb;
            cache.dgpuPowerWatts = dgpuPowerW;
            if (dgpuPowerLimitW > 0) cache.dgpuPowerLimitWatts = dgpuPowerLimitW;
            cache.storageOrGpuTempC = tempC;
            cache.tempIsGpu = tempIsGpu;
            cache.lastFullTickMs = GetTickCount64();
        }
        cache.lastLightTickMs = GetTickCount64();
    }
    nvml.ShutdownIfActive();
}

void TriggerAsyncGpuTelemetrySample(bool wantFullNvmlDxgi) {
    auto& cache = GetAsyncTelemetryCache();
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(cache.mu);
        if (cache.stopRequested) return;
        const ULONGLONG lastTs = wantFullNvmlDxgi ? cache.lastFullTickMs : cache.lastLightTickMs;
        if (lastTs != 0 && (now - lastTs) < 1400ULL) return;
        if (!cache.workerStarted) {
            cache.workerStarted = true;
            cache.worker = std::thread(RunGpuTelemetryWorkerLoop);
        }
        cache.pendingWantFull = cache.pendingWantFull || wantFullNvmlDxgi;
        cache.jobPending = true;
    }
    cache.cv.notify_one();
}

}  // namespace

void SystemAudio::ShutdownTelemetryWorker() {
    GetAsyncVolumeController().Shutdown();
    GetAsyncTelemetryCache().Shutdown();
}

void ReadCachedZeroWakeGpuMetrics(float& outGpuPct, float& outIgpuPct, float& outDgpuPct,
                                  bool& outHasGpu, bool& outHasIgpu, bool& outHasDgpu,
                                  bool& outDgpuSleeping) {
    TriggerAsyncGpuTelemetrySample(false);
    auto& c = GetAsyncTelemetryCache();
    std::lock_guard<std::mutex> lk(c.mu);
    outHasIgpu = c.hasIgpu;
    outHasDgpu = c.hasDgpu;
    outHasGpu = c.hasIgpu || c.hasDgpu;
    outDgpuSleeping = c.dgpuSleeping;
    outIgpuPct = c.igpuPercent;
    outDgpuPct = c.dgpuSleeping ? 0.0f : c.dgpuPercent;
    if (c.hasDgpu && !c.dgpuSleeping) {
        outGpuPct = c.hasIgpu ? std::max(c.igpuPercent, c.dgpuPercent) : c.dgpuPercent;
    } else if (c.hasIgpu) {
        outGpuPct = c.igpuPercent;
    } else {
        outGpuPct = 0.0f;
    }
}

bool SystemAudio::IsDevicePowerStateLowPower(int devicePowerStateInt) {
    // PowerDeviceD2 = 3, PowerDeviceD3 = 4 (D3hot / D3cold)
    return devicePowerStateInt >= static_cast<int>(PowerDeviceD2);
}

AviationTelemetrySnapshot SystemAudio::SampleAviationTelemetry() {
#if defined(MACDOCK_INTERNAL_VERIFY) || defined(MACDOCK_TEST_SOURCE_ROOT)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    static std::mutex s_mu;
    static SystemAudio s_cpuSampler;
    static int s_sampleCounter = 0;

    std::lock_guard<std::mutex> lk(s_mu);
    ++s_sampleCounter;

    // 1. Item 13 核心修复：CPU 与「可用内存」微秒级直采（GlobalMemoryStatusEx + GetSystemTimes），
    //    严禁再受 ShouldSkipHeavyTelemetry()（省电模式/最佳能效模式）早退冻结！与系统资源监控 100% 同步实时刷新！
    AviationTelemetrySnapshot out;
    out.sampleCount = s_sampleCounter;

    const SystemMetrics bm = s_cpuSampler.SampleMetrics(false);
    out.cpuPercent = bm.cpuPercent;
    out.ramPercent = bm.ramPercent;
    out.ramUsedGb = bm.ramUsedGb;
    out.ramTotalGb = bm.ramTotalGb;
    out.ramAvailGb = bm.ramAvailGb;

    // 2. CPU 实时频率 (MHz)（轻量内核查询）
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const DWORD cpuCnt = std::clamp<DWORD>(si.dwNumberOfProcessors, 1, 128);
    std::vector<ProcessorPowerInfoWin32> ppi(cpuCnt);
    if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, ppi.data(),
                               static_cast<ULONG>(ppi.size() * sizeof(ProcessorPowerInfoWin32))) == 0) {
        uint64_t sumMhz = 0;
        ULONG maxMhz = 0;
        for (const auto& c : ppi) {
            sumMhz += c.CurrentMhz;
            if (c.CurrentMhz > maxMhz) maxMhz = c.CurrentMhz;
        }
        out.cpuFreqMhz = static_cast<int>(maxMhz > 0 ? maxMhz : (sumMhz / cpuCnt));
    }

    // 3. 异步拉起低优先级后台 GPU/NVML/DXGI 采样（UI 主线程 0ms 阻塞，彻底根治 Win10 卡死！）
    const bool allowHeavy = !perf_state::ShouldSkipHeavyTelemetry();
    TriggerAsyncGpuTelemetrySample(allowHeavy);

    auto& cache = GetAsyncTelemetryCache();
    std::lock_guard<std::mutex> clk(cache.mu);
    out.cpuShortName = cache.cpuShort;
    out.igpuShortName = cache.igpuShort;
    out.dgpuShortName = cache.dgpuShort;
    out.hasIgpu = cache.hasIgpu;
    out.hasDgpu = cache.hasDgpu;
    out.igpuPercent = cache.igpuPercent;
    out.dgpuPercent = cache.dgpuSleeping ? 0.0f : cache.dgpuPercent;
    out.dgpuSleeping = cache.dgpuSleeping;
    out.dgpuPowerWatts = cache.dgpuSleeping ? 0 : cache.dgpuPowerWatts;
    out.dgpuPowerLimitWatts = cache.dgpuPowerLimitWatts;
    out.dgpuVramUsedGb = cache.dgpuSleeping ? 0.0f : cache.dgpuVramUsedGb;
    out.dgpuVramTotalGb = cache.dgpuVramTotalGb;
    out.storageOrGpuTempC = cache.storageOrGpuTempC;
    out.tempIsGpu = cache.tempIsGpu;
    return out;
#endif
}
