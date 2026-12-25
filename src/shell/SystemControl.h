#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "shell/NetworkRoute.h"

struct WifiNetworkItem {
    std::wstring ssid;
    std::wstring profileName;
    int signalQuality = 0;  // 0..100
    bool connected = false;
    bool secured = true;
    bool hasProfile = false;
};

struct WifiStateSnapshot {
    bool hasAdapter = false;
    bool radioOn = false;
    bool connected = false;
    bool ethernetConnected = false;
    bool locationPermissionDenied = false;
    std::wstring ethernetName;
    std::wstring connectedSsid;
    int connectedSignal = 0;
    std::vector<WifiNetworkItem> networks;
    network_route::Access ethernetAccess = network_route::Access::Unknown;
};

enum class BluetoothListState { Loading, Ready, Partial, Unavailable };

struct BluetoothDeviceItem {
    std::wstring name;
    uint64_t address = 0;
    bool connected = false;
    bool remembered = false;
    int deviceKind = 3;  // 0=Audio, 1=Input, 2=Phone, 3=Other
    bool cached = false;  // Last successful pairing list; not a live connection.
};

struct BluetoothStateSnapshot {
    bool hasAdapter = false;
    bool radioOn = false;
    int connectedCount = 0;
    std::wstring primaryConnectedName;
    std::vector<BluetoothDeviceItem> devices;
    BluetoothListState listState = BluetoothListState::Loading;
    bool radioKnown = false;
};

struct HotspotStateSnapshot {
    bool probed = false;
    bool supported = false;
    bool enabled = false;
    bool transitioning = false;
    int clientCount = 0;
    std::wstring statusText;
};

struct DisplayModeOption {
    int width = 0;
    int height = 0;
    int refreshHz = 60;
    bool current = false;
};

struct DisplayStateSnapshot {
    bool hardwareBrightnessSupported = false;
    float brightness = 1.0f;  // 0.0 .. 1.0（仅 hardwareBrightnessSupported=true 时为真实硬件亮度）
    bool nightShiftEnabled = false;
    bool trueToneEnabled = false;
    std::wstring monitorName = L"内建显示器";
    int currentWidth = 1920;
    int currentHeight = 1080;
    int currentHz = 60;
    std::vector<int> availableRefreshRates;
    std::vector<DisplayModeOption> resolutionOptions;
};

// 全原生应用内硬件与系统控制后端（零跳转 Windows 系统设置/原生弹窗）：
// • 显示器：WMI 笔记本真实硬件背光 + DDC/CI 外接显示器背光 + 夜览/原彩 Gamma 色温 + 刷新率与分辨率切换
// • Wi-Fi：Native Win32 wlanapi.dll（实时连接状态/附近网络扫描/一键连接与断开）+ WinRT Radio 开关
// • 蓝牙：WinRT Radio 开关 + Native BluetoothAPIs 真实已配对与已连接设备枚举
namespace SystemControl {

// ---- 显示器与亮度 ----
bool QueryHardwareBrightness(HMONITOR monitor, float& outLevel);
bool SetHardwareBrightness(HMONITOR monitor, float level);
DisplayStateSnapshot QueryDisplayState(HMONITOR monitor);
bool SetNightShiftEnabled(bool enabled);
bool IsNightShiftEnabled();
bool SetTrueToneEnabled(bool enabled);
bool IsTrueToneEnabled();
bool SwitchDisplayMode(int width, int height, int refreshHz, HMONITOR monitor = nullptr);
void RestoreGammaRamp();

// ---- Wi-Fi ----
WifiStateSnapshot QueryWifiState(bool forceNetworkRefresh = true);
bool SetWifiRadioEnabled(bool on);
bool TriggerWifiScan();
bool ConnectWifiProfile(const std::wstring& ssid, const std::wstring& profileName,
                        const std::wstring& optionalPassword = L"",
                        std::wstring* outError = nullptr);
bool DisconnectWifi();

// ---- 蓝牙 ----
BluetoothStateSnapshot QueryBluetoothState(HWND notifyHwnd = nullptr, UINT notifyMsg = 0);
void CancelBluetoothNotifications(HWND notifyHwnd);
void RequestBluetoothRefresh(HWND notifyHwnd = nullptr, UINT notifyMsg = 0);
bool SetBluetoothRadioEnabled(bool on);

// ---- 电脑移动热点（个人热点 · WinRT NetworkOperatorTetheringManager 零阻塞异步引擎） ----
HotspotStateSnapshot QueryHotspotState();
void CancelHotspotNotifications(HWND notifyHwnd);
void RequestHotspotRefresh(HWND notifyHwnd = nullptr, UINT notifyMsg = 0);
void SetHotspotEnabledAsync(bool enable, HWND notifyHwnd = nullptr, UINT notifyMsg = 0);

// ---- 桌面图标一键纯净隐藏/恢复 ----
bool AreDesktopIconsVisible();
bool SetDesktopIconsVisible(bool visible);
bool ToggleDesktopIcons();

}  // namespace SystemControl
