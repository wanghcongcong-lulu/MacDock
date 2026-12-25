#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/Theme.h"
#include "core/Spring.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/IconExtractor.h"
#include "shell/MediaSession.h"
#include "shell/SystemAudio.h"
#include "shell/SystemControl.h"

class CompositionHost;
class GraphicsDevice;

enum class ControlPanelMode {
    Main = 0,
    Wifi = 1,
    Bluetooth = 2,
    Display = 3,
    Sound = 4,
    Battery = 5,
    NetSpeed = 6,
};

// 1:1 macOS Tahoe 液态玻璃（Liquid Glass）控制中心与应用内独立快捷面板（Wi-Fi / 蓝牙 / 显示器 / 声音 / 电池）：
// • 主面板参考 macOS 最新液态玻璃悬浮胶囊与水晶圆钮网格布局，带高光折射描边与底部「编辑控制」入口
// • 新增独立「电池」面板：展示剩余电量、电源状态、实时充电功率与预计充满所需时间
class ControlCenterWindow {
public:
    struct State {
        bool stageManagerEnabled = false;
        bool smartHideEnabled = false;
        bool nativeTaskbarHidden = false;
        bool darkMode = true;
        bool desktopBoxesEnabled = false;
        bool desktopWidgetsEnabled = false;
    };

    struct Callbacks {
        std::function<void()> onToggleStageManager;
        std::function<void()> onToggleSmartHide;
        std::function<void()> onToggleNativeTaskbar;
        std::function<void()> onToggleDesktopBoxes;
        std::function<void()> onToggleDesktopWidgets;
        std::function<void()> onToggleDesktopIcons;
        std::function<void(bool dark)> onSetDarkMode;
        std::function<void()> onOpenMusicPlayer;
        std::function<void()> onOpenEditControls;
        std::function<void()> onStatusChanged;
        std::function<void(float level, bool muted)> onVolumeChanged;
    };

    ControlCenterWindow() = default;
    ControlCenterWindow(const ControlCenterWindow&) = delete;
    ControlCenterWindow& operator=(const ControlCenterWindow&) = delete;
    ~ControlCenterWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, MediaSession& media,
                    Callbacks callbacks);

    void ToggleMode(ControlPanelMode mode, HMONITOR monitor, float dpiScale, const Theme& theme,
                    const State& state, int anchorScreenX = -1, int anchorScreenY = -1,
                    const std::wstring& barPosition = L"top");
    void Toggle(HMONITOR monitor, float dpiScale, const Theme& theme, const State& state) {
        ToggleMode(ControlPanelMode::Main, monitor, dpiScale, theme, state, -1, -1, L"top");
    }
    void Hide();
    void ReleaseSurfaces();
    void RefreshBatteryState();
    bool IsVisible() const { return m_visible; }
    ControlPanelMode CurrentMode() const { return m_mode; }

private:
    struct RectF {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool Contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    enum class HitKind {
        None,
        BackToMain,
        WifiToggleCircle,
        WifiOpenSub,
        BtToggleCircle,
        BtOpenSub,
        TaskbarRow,
        MediaOpenPlayer,
        MediaPrev,
        MediaPlay,
        MediaNext,
        StageTile,
        DesktopBoxesOrb,
        DesktopIconsOrb,
        HotspotTile,
        DarkModeTile,
        NightShiftTile,
        IslandOrb,
        WidgetsOrb,
        TrueToneTile,
        DisplayOpenSub,
        BrightnessSlider,
        SoundOpenSub,
        VolumeMute,
        VolumeSlider,
        EditControlsBtn,
        SubMasterToggle,
        SubRefresh,
        WifiDisconnect,
        WifiNetworkRow,
        WifiPwdConnect,
        WifiPwdCancel,
        BluetoothDeviceRow,
        DisplayHzPill,
        DisplayResRow,
        SoundPresetMute,
        SoundPreset50,
        SoundPreset100,
        AudioDeviceRow,
        BatteryPowerSaverToggle,
        OpenNetworkSettings,
        OpenLocationSettings,
        NetSpeedReset,
    };

    struct HitZone {
        HitKind kind = HitKind::None;
        int index = 0;
        RectF rc{};
    };

    // A visible zone index is not an action identity: async refresh can
    // repopulate that same rectangle between down and up.
    struct InputBinding {
        HitKind kind{};
        int zone = -1, row = -1;
        ControlPanelMode mode{};
        HMONITOR monitor{};
        int anchorX{}, anchorY{};
        float dpi{}, scroll{}, x{}, y{}, w{}, h{};
        bool right{}, enteringPwd{};
        // Only the target and the state that changes this particular action.
        std::wstring key, detail;
        uint64_t id{};
        int width{}, height{}, hz{}, currentW{}, currentH{}, currentHz{};
        bool enabled{}, supported{}, connected{}, available{};
        bool operator==(const InputBinding&) const = default;
    };
    std::optional<InputBinding> BindInput(int zone, bool right = false) const;
    void CancelInput(bool release = true);

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void ConfigurePanelSizeAndPosition();
    void RefreshLiveValues();
    void RefreshLiveValuesAsync(bool forceWifiRefresh = false);
    void ClearWifiPasswordBuffer();
    void ClampListScroll();
    void SubmitWifiPassword();
    void RebuildZones();
    void Redraw();
    void DrawMainView(ID2D1DeviceContext* ctx, float s);
    void DrawWifiView(ID2D1DeviceContext* ctx, float s);
    void DrawBluetoothView(ID2D1DeviceContext* ctx, float s);
    void DrawDisplayView(ID2D1DeviceContext* ctx, float s);
    void DrawSoundView(ID2D1DeviceContext* ctx, float s);
    void DrawBatteryView(ID2D1DeviceContext* ctx, float s);
    void DrawNetSpeedView(ID2D1DeviceContext* ctx, float s);
    int HitTestIndex(float lx, float ly) const;
    void UpdateSlider(HitKind kind, float lx);

    HWND m_hwnd = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    MediaSession* m_media = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;

    winrt::com_ptr<IDWriteTextFormat> m_headerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bigPctFmt;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_subFmt;
    winrt::com_ptr<IDWriteTextFormat> m_centerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_rightFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallFmt;
    winrt::com_ptr<IDWriteTextFormat> m_appleHeaderFmt;
    winrt::com_ptr<IDWriteTextFormat> m_appleSpeedFmt;
    winrt::com_ptr<IDWriteTextFormat> m_appleTitleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_appleSubFmt;
    winrt::com_ptr<IDWriteTextFormat> m_appleRightFmt;

    HMONITOR m_monitor = nullptr;
    float m_dpiScale = 1.0f;
    Theme m_theme{};
    State m_state{};
    bool m_visible = false;
    ControlPanelMode m_mode = ControlPanelMode::Main;
    bool m_drilledFromMain = false;
    int m_anchorScreenX = -1;
    int m_anchorScreenY = -1;
    std::wstring m_barPosition = L"top";
    float m_panelW = 348.0f;
    float m_panelH = 492.0f;

    struct AsyncLiveBundle {
        ControlPanelMode mode = ControlPanelMode::Main;
        bool hasNetUsage = false;
        AppNetworkUsageSnapshot netUsage{};
        std::unordered_map<std::wstring, IconBitmap> newIcons;
        bool hasHardware = false;
        WifiStateSnapshot wifi{};
        uint64_t wifiRevision = 0;
        DisplayStateSnapshot display{};
        BatteryInfo battery{};
        bool desktopIconsVisible = true;
        std::vector<AudioOutputDevice> audioDevices;
        bool valid = false;
    };
    struct AsyncRefreshState {
        std::mutex mu;
        std::atomic<bool> busy{false};
        std::atomic<bool> shuttingDown{false};
        AsyncLiveBundle pending{};
    };
    std::shared_ptr<AsyncRefreshState> m_asyncRefresh = std::make_shared<AsyncRefreshState>();

    // UI-owned. An explicit request invalidates older Wi-Fi samples even if
    // their message is already posted. Multiple busy requests share one read.
    uint64_t m_wifiRevision = 0;
    bool m_forceWifiPending = false;
    WifiStateSnapshot m_wifi{};
    BluetoothStateSnapshot m_bt{};
    HotspotStateSnapshot m_hotspot{};
    DisplayStateSnapshot m_display{};
    BatteryInfo m_battery{};
    MediaSnapshot m_mediaSnap{};
    AppNetworkUsageSnapshot m_netUsage{};
    std::unordered_map<std::wstring, IconBitmap> m_netAppIcons;
    std::vector<AudioOutputDevice> m_audioDevices;
    std::wstring m_defaultAudioName;
    float m_volume = 0.6f;
    bool m_muted = false;
    bool m_desktopIconsVisible = true;

    std::wstring m_statusHint;
    float m_listScrollDip = 0.0f;
    bool m_enteringWifiPwd = false;
    std::wstring m_pwdTargetSsid;
    std::wstring m_pwdInput;

    std::vector<HitZone> m_zones;
    int m_hoverZone = -1;
    int m_pressedZone = -1;
    std::optional<InputBinding> m_press;
    uint64_t m_pressEpoch = 0;
    ULONGLONG m_lastHideTickMs = 0;
    ControlPanelMode m_lastHideMode = ControlPanelMode::Main;
    HitKind m_dragSlider = HitKind::None;
    RectF m_activeBriTrack{};
    RectF m_activeVolTrack{};
};
