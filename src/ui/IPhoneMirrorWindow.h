#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "app/Config.h"
#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "ui/AndroidMirrorLogic.h"

class CompositionHost;
class GraphicsDevice;

// macOS Sequoia 三生态手机屏幕镜像中心（iPhone Mirroring + 安卓 120Hz + 鸿蒙 HarmonyOS 投屏）：
// • 顶部一键切换「🍎 iPhone」「🤖 安卓」「🌀 鸿蒙」三大生态；
// • 安卓 / 鸿蒙 2·3·4 端：内置 scrcpy v5 + ADB 引擎（USB 即插即投、一键转无线、IP 直连、120Hz 键鼠直控、息屏防窥、四物理导航键）；
// • 纯血鸿蒙 HarmonyOS NEXT / 鸿蒙 5：支持一键开启 Windows 原生无线投屏接收（Miracast）+ 自动探测 HDC 设备 + 华为电脑管家联动！
class IPhoneMirrorWindow {
public:
    enum class MirrorPlatform { IPhone = 0, Android = 1, Harmony = 2 };

    struct Callbacks {
        std::function<void(const DockConfig&, bool)> onConfigChanged;
    };

    IPhoneMirrorWindow() = default;
    IPhoneMirrorWindow(const IPhoneMirrorWindow&) = delete;
    IPhoneMirrorWindow& operator=(const IPhoneMirrorWindow&) = delete;
    ~IPhoneMirrorWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, Callbacks callbacks);
    void Show(const DockConfig& cfg, HMONITOR monitor, float dpiScale, const Theme& theme);
    void Hide();
    void Toggle(const DockConfig& cfg, HMONITOR monitor, float dpiScale, const Theme& theme);
    void ApplyTheme(const Theme& theme);
    void SyncConfig(const DockConfig& cfg);
    void ReleaseSurfaces();

    bool IsVisible() const { return m_visible; }
    bool IsEngineRunning() const;
    bool HasActiveVideoWindow() const;
    bool StartEngine(const DockConfig& cfg);
    void StopEngine(bool syncWait = false);

    static std::wstring LocateMirrorEngineExe();
    static std::wstring LocateAndroidScrcpyExe();
    static std::wstring LocateAndroidAdbExe();
    static std::wstring LocateHarmonyHdcExe();
    static bool LaunchWindowsWirelessDisplayReceiver();
    static bool RunCommandCaptureUtf8(const std::wstring& exePath, const std::wstring& cmdArgs,
                                      std::string& outStdout, DWORD timeoutMs = 4500);

private:
    enum class HitId {
        None = 0,
        CloseBtn,
        FoldToggleBtn,
        TabIPhone,
        TabAndroid,
        TabHarmony,
        StartStopBtn,
        ModeQuality,
        ModeBalanced,
        ModePerf,
        ToggleOpt1,
        ToggleOpt2,
        InstallUsbBtn,
        FirewallBtn,
        AndroidIpInput,
        AndroidConnectWifiBtn,
        AndroidPairAddrInput,
        AndroidPairCodeInput,
        AndroidPairBtn,
        AndroidUsbToWifiBtn,
        AndroidRefreshDevicesBtn,
        HarmonyWirelessDisplayBtn,
        AndroidNavBack,
        AndroidNavHome,
        AndroidNavRecents,
        AndroidNavPower,
        AndroidDirectTextInput,
        AndroidDirectTextSendBtn,
        AndroidKeyboardModeBtn,
        AndroidFoldKeyboardBtn,
    };

    struct BtnZone {
        HitId id = HitId::None;
        D2D1_RECT_F rc{};
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    MirrorPlatform ActivePlatform() const {
        if (m_cfg.phoneMirrorTab == L"android") return MirrorPlatform::Android;
        if (m_cfg.phoneMirrorTab == L"harmony") return MirrorPlatform::Harmony;
        return MirrorPlatform::IPhone;
    }
    bool IsAndroidTab() const { return ActivePlatform() == MirrorPlatform::Android; }
    bool IsHarmonyTab() const { return ActivePlatform() == MirrorPlatform::Harmony; }
    bool IsScrcpyTab() const {
        const auto p = ActivePlatform();
        return p == MirrorPlatform::Android || p == MirrorPlatform::Harmony;
    }
    bool StartIPhoneEngine(const DockConfig& cfg);
    bool StartAndroidEngine(const DockConfig& cfg, bool isHarmony, bool allowWirelessFallback = true);
    void AdaptIPhoneVideoWindowOrientation();
    void RefreshAndroidDevicesAsync(bool autoStartIfAuthorized = false);
    void SwitchAndroidUsbToWirelessAsync();
    void ConnectAndroidWirelessAsync(const std::wstring& rawAddr);
    void PairAndroidWirelessAsync(const std::wstring& rawPairAddr, const std::wstring& rawPairCode);
    void SendAndroidKeyEventAsync(int androidKeyCode);
    void SendAndroidDirectTextAsync(const std::wstring& rawText);
    HWND FindActiveVideoWindowHwnd() const;
    void SyncDirectInputImePosition();
    void SetFoldedState(bool folded, bool byUser);
    void ReconfigureCardGeometry(bool preserveTopRight = true);
    void Redraw();
    void ApplyVideoWindowStayOnTop(bool stayOnTop);
    void ConfigureFirewallRuleElevatedAsync(HWND ownerHwnd, const std::wstring& exePath);
    void EnsureFirewallRuleAsync(const std::wstring& exePath);
    std::wstring BestDeviceLabelForUi() const;

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;

    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_subFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bodyFmt;
    winrt::com_ptr<IDWriteTextFormat> m_guideFmt;
    winrt::com_ptr<IDWriteTextFormat> m_btnFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallFmt;

    DockConfig m_cfg;
    HMONITOR m_monitor = nullptr;
    float m_dpiScale = 1.0f;
    Theme m_theme{};
    bool m_visible = false;
    bool m_folded = false;
    bool m_userExpandedOverride = false;
    bool m_editingAndroidIp = false;
    int m_editingAndroidField = 0;  // 0=无, 1=连接 IP:端口, 2=配对 IP:端口, 3=6位配对码, 4=电脑键盘中英文直输栏
    bool m_editSelectAll = false;
    std::wstring m_androidPairAddr;
    std::wstring m_androidPairCode;
    std::wstring m_directInputText;
    std::wstring m_directInputImeComp;
    D2D1_RECT_F m_directInputDipRect{18.0f, 412.0f, 304.0f, 442.0f};
    std::wstring m_preferredWirelessEndpoint;
    HitId m_hoverId = HitId::None;
    std::vector<BtnZone> m_zones;
    std::wstring m_statusMsg = L"就绪 · 在 iPhone 控制中心点击「屏幕镜像」选择本机即可投屏";
    std::wstring m_androidStatusMsg = L"就绪 · 插入安卓 USB 数据线或输入无线 IP 即可开启 120Hz 触控投屏";
    std::wstring m_harmonyStatusMsg = L"就绪 · 鸿蒙 2/3/4 支持 USB/无线 120Hz 触控直投；纯血鸿蒙 5/NEXT 点下方一键无线投屏";
    std::wstring m_cachedLocalIp = L"同一局域网 Wi-Fi";
    std::vector<android_mirror::AdbDeviceInfo> m_adbDevices;
    std::wstring m_activeAndroidSerial;
    std::shared_ptr<std::atomic<bool>> m_adbBusy = std::make_shared<std::atomic<bool>>(false);

    bool m_dragging = false;
    POINT m_dragStartPt{};
    RECT m_dragStartWndRc{};

    HANDLE m_jobHandle = nullptr;
    HANDLE m_procHandle = nullptr;
    DWORD m_enginePid = 0;
    MirrorPlatform m_runningPlatform = MirrorPlatform::IPhone;
    bool m_firewallConfigured = false;
    bool m_adbUsed = false;
    int m_lastAdaptedVideoOrientation = 0;  // 0: unknown, 1: portrait, 2: landscape
    std::shared_ptr<std::atomic<bool>> m_firewallBusy = std::make_shared<std::atomic<bool>>(false);
};
