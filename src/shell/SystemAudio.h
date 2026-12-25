#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "shell/NetworkRoute.h"

struct BatteryInfo {
    bool hasBattery = false;
    bool charging = false;
    bool acConnected = false;
    bool powerSaver = false;    // Windows 省电/节能模式（含最佳能效覆层或系统节电标志）
    int percent = 100;
    int minutesToFull = -1;     // 充电中：预计充满所需分钟数（0 表示已充满，-1 表示未知）
    int minutesRemaining = -1;  // 放电中：预计剩余续航分钟数
    float powerWatts = 0.0f;    // 当前实时充放电功率（W）
    int remainingMwh = 0;
    int maxMwh = 0;
};

enum class NetworkIconKind {
    Wifi,          // 电脑具备 Wi-Fi 无线网卡模块 -> 显示 Wi-Fi 图标
    WiredNetwork,  // 电脑无 Wi-Fi 硬件模块（如纯有线台式机） -> 显示联网标志
};

struct NetworkStatusInfo {
    bool connected = false;
    bool hasWifiAdapter = false;
    bool wifiConnected = false;
    bool ethernetConnected = false;
    int wifiSignal = 0;
    std::wstring adapterName;
    std::wstring wifiSsid;
    std::wstring ethernetName;
    network_route::Medium medium = network_route::Medium::None;
    network_route::Access access = network_route::Access::Unknown;  // system-reported, not an active probe
};

struct NetworkSpeedSample {
    double uploadBytesPerSec = 0.0;
    double downloadBytesPerSec = 0.0;
    bool valid = false;
};

struct AppNetworkUsageItem {
    std::wstring exeName;       // 如 "chrome.exe"
    std::wstring displayName;   // 如 "Google Chrome"
    std::wstring exePath;       // 完整路径（供图标提取）
    double uploadBps = 0.0;     // 实时上传速率 (B/s)
    double downloadBps = 0.0;   // 实时下载速率 (B/s)
    uint64_t totalUpBytes = 0;  // 本次累计上传
    uint64_t totalDownBytes = 0;// 本次累计下载
    int activeConnections = 0;  // 活跃 TCP/UDP 连接数
};

struct AppNetworkUsageSnapshot {
    double totalUploadBps = 0.0;
    double totalDownloadBps = 0.0;
    uint64_t sessionTotalUpBytes = 0;
    uint64_t sessionTotalDownBytes = 0;
    std::vector<AppNetworkUsageItem> apps;
};

struct AviationTelemetrySnapshot {
    std::wstring cpuShortName;     // 如 "Ryzen 9 8940HX" / "i7-13700H"
    std::wstring igpuShortName;    // 如 "610M" / "Iris Xe"
    std::wstring dgpuShortName;    // 如 "RTX 5070 Ti"
    bool hasIgpu = false;
    bool hasDgpu = false;
    bool dgpuSleeping = false;     // true 表示笔记本独显处于 D2/D3 深度休眠，已主动跳过 NVML/DXGI 唤醒
    float cpuPercent = 0.0f;
    float igpuPercent = 0.0f;
    float dgpuPercent = 0.0f;
    float ramPercent = 0.0f;
    float ramUsedGb = 0.0f;
    float ramAvailGb = 0.0f;
    float ramTotalGb = 0.0f;
    int cpuFreqMhz = 0;
    int dgpuPowerWatts = -1;       // >=0 为真实独显功耗 (W)，<0 表示使用显存占用兜底
    int dgpuPowerLimitWatts = 0;   // 显卡额定 TDP 上限 (W)，供航空仪表动态量程
    float dgpuVramUsedGb = 0.0f;
    float dgpuVramTotalGb = 0.0f;  // 显卡总显存 (GB)，供航空仪表动态量程
    int storageOrGpuTempC = -1;    // >=0 为真实温度 (°C)
    bool tempIsGpu = false;
    int sampleCount = 0;
};

struct ExternalDriveInfo {
    wchar_t driveLetter = L'\0';
    std::wstring rootPath;       // 如 "E:\\"
    std::wstring volumeLabel;    // 如 "SanDisk"
    std::wstring busLabel;       // 如 "U 盘" / "外接移动硬盘" / "存储卡"
    uint64_t totalBytes = 0;
    uint64_t freeBytes = 0;
    bool isUsbFixed = false;     // true=USB 移动硬盘 (DRIVE_FIXED+BusTypeUsb), false=可移动介质 (DRIVE_REMOVABLE)
    uint32_t physicalDiskNumber = 0xFFFFFFFFu;
};

inline NetworkIconKind ResolveNetworkIconKind(bool hasWifiAdapter) {
    return hasWifiAdapter ? NetworkIconKind::Wifi : NetworkIconKind::WiredNetwork;
}

namespace network_route {
struct BarPresentation {
    NetworkIconKind kind;
    int bars;
    bool disconnected;
};

inline BarPresentation BarIcon(const NetworkStatusInfo& net) {
    const bool useWifi = net.medium == Medium::Wifi ||
                         (net.medium == Medium::None && net.hasWifiAdapter);
    if (!useWifi) return {NetworkIconKind::WiredNetwork, 0, !net.connected};
    const int bars = net.wifiConnected ? (net.wifiSignal >= 70 ? 3 : (net.wifiSignal >= 35 ? 2 : 1)) : 0;
    return {NetworkIconKind::Wifi, bars, !net.wifiConnected};
}
} // namespace network_route

struct AudioOutputDevice {
    std::wstring id;
    std::wstring name;
    int deviceKind = 0;  // 0=扬声器, 1=耳机/耳麦, 2=显示器/HDMI
    bool isDefault = false;
};

enum class SleepStrategy {
    ClassicSuspend,
    ModernStandbyDisplayOff,
    Unsupported,
};

inline SleepStrategy ResolveSleepStrategy(bool hasS1, bool hasS2, bool hasS3, bool hasAoAc) {
    if (hasAoAc && !hasS3) return SleepStrategy::ModernStandbyDisplayOff;
    if (hasS1 || hasS2 || hasS3) return SleepStrategy::ClassicSuspend;
    if (hasAoAc) return SleepStrategy::ModernStandbyDisplayOff;
    return SleepStrategy::Unsupported;
}

struct SystemMetrics {
    float cpuPercent = 0.0f;
    float ramPercent = 0.0f;
    float ramUsedGb = 0.0f;
    float ramTotalGb = 0.0f;
    float ramAvailGb = 0.0f;
    float gpuPercent = 0.0f;
    float igpuPercent = 0.0f;
    float dgpuPercent = 0.0f;
    bool hasGpu = false;
    bool hasIgpu = false;
    bool hasDgpu = false;
    bool dgpuSleeping = false;
};

class SystemAudio {
public:
    // 系统主音量 [0.0, 1.0] 与静音状态（Core Audio IAudioEndpointVolume）
    // UI-safe snapshot: false during cold start or an unavailable endpoint,
    // leaving both outputs untouched. Setters report queue acceptance only.
    static bool GetVolume(float& outLevel, bool& outMuted);
    static bool SetVolume(float level);
    static bool SetMute(bool muted);
    static bool AdjustVolume(float delta);

    // 音频输出设备枚举与默认输出设备一键切换（Core Audio IMMDeviceEnumerator + IPolicyConfig）
    static std::vector<AudioOutputDevice> EnumerateOutputDevices();
    static std::wstring GetDefaultOutputDeviceName();
    static bool SetDefaultOutputDevice(const std::wstring& deviceId);

    // 物理显示器亮度 [0.0, 1.0]（DDC/CI dxva2，部分笔记本/虚拟屏可能返回 false）
    static bool GetBrightness(HMONITOR monitor, float& outLevel);
    static bool SetBrightness(HMONITOR monitor, float level);

    // 媒体控制快捷键
    static void SendMediaPrev();
    static void SendMediaPlayPause();
    static void SendMediaNext();

    // 网络与电池状态（含剩余电量、省电模式切换、充电功率、预计充满时间与有线/无线硬件区分）
    static bool IsNetworkConnected();
    static NetworkStatusInfo QueryNetworkStatus(bool forceRefresh = false);
    static std::optional<bool> CachedWifiHardware();  // no provider calls; unknown if cold/stale
    static NetworkSpeedSample SampleNetworkSpeed();
    static std::wstring FormatNetworkSpeedCompact(double bytesPerSec);
    static std::wstring FormatTrafficBytesCompact(uint64_t bytes);
    static AppNetworkUsageSnapshot SampleAppNetworkUsage();
    static void ResetAppNetworkUsage();

    // 航空仪表盘系统监控全量遥测（CPU/集显/独显/内存/频率/功耗/温度，零阻塞安全采样）
    static AviationTelemetrySnapshot SampleAviationTelemetry();
    // 退出期优雅停止常驻硬件遥测工作线程，杜绝析构/退出期 UAF
    static void ShutdownTelemetryWorker();
    // 纯函数判定 Windows DEVICE_POWER_STATE 是否处于 D2/D3 低功耗休眠态（PowerDeviceD2=3, PowerDeviceD3=4）
    static bool IsDevicePowerStateLowPower(int devicePowerStateInt);

    // 外接存储设备（U 盘 / USB 移动硬盘 / SD 卡）识别与 Windows 安全弹出
    static std::vector<ExternalDriveInfo> EnumerateExternalDrives();
    static bool EjectExternalDrive(wchar_t driveLetter, std::wstring* outError = nullptr);
    static int EjectAllExternalDrives(std::wstring* outFirstError = nullptr);
    static std::wstring FormatStorageSizeCompact(uint64_t bytes);

    static BatteryInfo QueryBattery();
    static bool QueryPowerSaverEnabled();
    static bool SetPowerSaverEnabled(bool enabled);
    static std::wstring FormatBatteryTimeSummary(const BatteryInfo& bat);
    static std::wstring FormatBatteryStatusHeader(const BatteryInfo& bat);

    // 系统深浅色切换（写入 Personalize 注册表并广播 WM_SETTINGCHANGE）
    static bool SetSystemDarkTheme(bool dark);

    // 锁屏、睡眠、注销、重启与关机（返回是否成功发起系统调用，失败时填充错误说明）
    static bool LockScreen(std::wstring* outError = nullptr);
    static bool SleepSystem(std::wstring* outError = nullptr);
    static bool SignOutUser(std::wstring* outError = nullptr);
    static bool RestartSystem(std::wstring* outError = nullptr);
    static bool ShutdownSystem(std::wstring* outError = nullptr);

    // CPU、内存与可选零唤醒 GPU 实时占用采样（按需调用，平时不耗 CPU）
    SystemMetrics SampleMetrics(bool includeGpu = false);

    // 探测后台即时通讯/办公软件（微信 Weixin.exe、QQ、Telegram、飞书、钉钉、企业微信、Discord 等）
    // 在收起至托盘或后台时发出的新消息提示音脉冲（上升沿触发，自动过滤连续语音通话与前台窗口）
    static std::vector<DWORD> PollBackgroundMessagingAudioPulses();
    // 线程退出且 CoUninitialize 前显式释放线程级 COM 音频缓存，杜绝退出时释放悬空 COM 代理崩溃
    static void ReleaseThreadAudioCache();

private:
    uint64_t m_prevIdle = 0;
    uint64_t m_prevKernel = 0;
    uint64_t m_prevUser = 0;
    bool m_hasPrevCpu = false;
};
