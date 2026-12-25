#include "pch.h"
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
#include "core/FixtureBoundary.h"
#endif

#include <exdisp.h>
#include <servprov.h>
#include <shldisp.h>

#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/GameWindowLogic.h"
#include "shell/Launcher.h"
#include "shell/TaskbarController.h"
#include "shell/TrayBridge.h"
#include "shell/TrayWakeLogic.h"
#include "shell/ActivationTray.h"
#include "shell/WorkAreaLogic.h"

extern "C" __declspec(dllimport) BOOL WINAPI InternetSetOptionW(LPVOID hInternet, DWORD dwOption, LPVOID lpBuffer,
                                                                DWORD dwBufferLength);

namespace {

struct ScopedComInit {
    HRESULT hr = E_FAIL;
    explicit ScopedComInit(DWORD dwCoInit) : hr(CoInitializeEx(nullptr, dwCoInit)) {}
    ~ScopedComInit() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;
};

struct CachedBgIcon {
    IconBitmap color;
    IconBitmap monoWhite;
    IconBitmap monoDark;
    uint64_t snapHash = 0;
    uint64_t revision = 1;
    uint64_t lastUsedTick = 0;
    bool isGenericFallback = false;
};

std::mutex g_iconCacheMutex;
std::unordered_map<std::wstring, CachedBgIcon> g_bgIconCache;
std::mutex g_bgSnapshotMutex;
std::vector<BackgroundTrayApp> g_lastBgSnapshot;
std::mutex g_lastNativePopupPidsMutex;
activation_policy::WindowKey g_lastNativeTrayPopup;
activation_policy::WindowKey g_menuCommandOwner;
std::unordered_set<int> g_capturedMenuCommands;
uint64_t g_menuCaptureGeneration = 0;

uint64_t ComputeByteHash64(const void* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

// 解码 Windows 11 NotifyIconSettings 注册表中的实时 PNG IconSnapshot（可选输出原始宽高）
IconBitmap DecodePngIconSnapshot(const uint8_t* pngData, DWORD pngLen, int targetSize = 64,
                                 int* outRawW = nullptr, int* outRawH = nullptr) {
    if (outRawW) *outRawW = 0;
    if (outRawH) *outRawH = 0;
    IconBitmap out;
    if (!pngData || pngLen < 24) return out;
    // 校验 PNG Magic: 89 50 4E 47 0D 0A 1A 0A
    if (pngData[0] != 0x89 || pngData[1] != 0x50 || pngData[2] != 0x4E || pngData[3] != 0x47) {
        return out;
    }

    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return out;
    }

    winrt::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.put())) || !stream) return out;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(pngData), pngLen))) return out;

    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad,
                                            decoder.put())) ||
        !decoder) {
        return out;
    }

    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())) || !frame) return out;

    UINT rawW = 0, rawH = 0;
    if (SUCCEEDED(frame->GetSize(&rawW, &rawH))) {
        if (outRawW) *outRawW = static_cast<int>(rawW);
        if (outRawH) *outRawH = static_cast<int>(rawH);
    }

    winrt::com_ptr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(scaler.put())) || !scaler) return out;
    if (FAILED(scaler->Initialize(frame.get(), static_cast<UINT>(targetSize),
                                  static_cast<UINT>(targetSize),
                                  WICBitmapInterpolationModeHighQualityCubic))) {
        return out;
    }

    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.put())) || !conv) return out;
    if (FAILED(conv->Initialize(scaler.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return out;
    }

    out.width = targetSize;
    out.height = targetSize;
    out.bgra.resize(static_cast<size_t>(targetSize) * targetSize * 4, 0);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(targetSize * 4),
                                static_cast<UINT>(out.bgra.size()), out.bgra.data()))) {
        out = {};
    }
    return out;
}

// 质检注册表托盘快照是否为低清/纯灰度陈旧占位（例如 Chrome 16x16 单色麦克风、QQ 16x16 离线灰企鹅）
bool IsLowQualityGrayscaleSnapshot(const IconBitmap& bmp, int rawW, int rawH) {
    if (bmp.Empty() || bmp.width <= 0 || bmp.height <= 0) return true;
    const size_t total = static_cast<size_t>(bmp.width) * bmp.height;
    size_t opaque = 0;
    size_t colorful = 0;
    for (size_t i = 0; i < total; ++i) {
        const uint8_t a = bmp.bgra[i * 4 + 3];
        if (a < 32) continue;
        ++opaque;
        const int b = (static_cast<int>(bmp.bgra[i * 4 + 0]) * 255) / a;
        const int g = (static_cast<int>(bmp.bgra[i * 4 + 1]) * 255) / a;
        const int r = (static_cast<int>(bmp.bgra[i * 4 + 2]) * 255) / a;
        const int mx = std::max(r, std::max(g, b));
        const int mn = std::min(r, std::min(g, b));
        if (mx - mn > 24) ++colorful;
    }
    if (opaque < total / 16) return true;
    const float colorRatio = static_cast<float>(colorful) / static_cast<float>(opaque);
    if (colorRatio < 0.03f && (rawW <= 20 || rawH <= 20)) return true;
    return false;
}

// 为开启节点/系统代理运行中的 Clash（变鲜亮橙色）与 v2rayN（变鲜亮红色）动态重绘托盘图标，保留中心纯白猫咪/V字镂空！
IconBitmap RecolorProxyTrayIcon(const IconBitmap& src, bool isOrange) {
    if (src.Empty()) return src;
    IconBitmap out = src;
    const int w = out.width;
    const int h = out.height;
    for (int y = 0; y < h; ++y) {
        const float v = static_cast<float>(y) / static_cast<float>(std::max(1, h - 1));
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            const uint8_t a = out.bgra[idx + 3];
            if (a == 0) continue;

            // 反预乘提取真实 RGB
            const int b = std::min(255, (static_cast<int>(out.bgra[idx + 0]) * 255) / static_cast<int>(a));
            const int g = std::min(255, (static_cast<int>(out.bgra[idx + 1]) * 255) / static_cast<int>(a));
            const int r = std::min(255, (static_cast<int>(out.bgra[idx + 2]) * 255) / static_cast<int>(a));

            const int maxC = std::max({r, g, b});
            const int minC = std::min({r, g, b});
            const float cw = mathx::Clamp((235.0f - static_cast<float>(minC)) / 110.0f, 0.0f, 1.0f);
            const float lum = mathx::Clamp((static_cast<float>(maxC) / 255.0f) * 1.12f, 0.68f, 1.0f);

            float tr = 0.0f, tg = 0.0f, tb = 0.0f;
            if (isOrange) {
                tr = 255.0f * lum;
                tg = mathx::Lerp(162.0f, 94.0f, v) * lum;
                tb = mathx::Lerp(26.0f, 8.0f, v) * lum;
            } else {
                tr = mathx::Lerp(252.0f, 220.0f, v) * lum;
                tg = mathx::Lerp(56.0f, 32.0f, v) * lum;
                tb = mathx::Lerp(48.0f, 28.0f, v) * lum;
            }

            const int nr = std::clamp(static_cast<int>(std::lround(r * (1.0f - cw) + tr * cw)), 0, 255);
            const int ng = std::clamp(static_cast<int>(std::lround(g * (1.0f - cw) + tg * cw)), 0, 255);
            const int nb = std::clamp(static_cast<int>(std::lround(b * (1.0f - cw) + tb * cw)), 0, 255);

            out.bgra[idx + 0] = static_cast<uint8_t>((nb * static_cast<int>(a)) / 255);
            out.bgra[idx + 1] = static_cast<uint8_t>((ng * static_cast<int>(a)) / 255);
            out.bgra[idx + 2] = static_cast<uint8_t>((nr * static_cast<int>(a)) / 255);
        }
    }
    return out;
}

// 实时检测 Clash / v2rayN / Karing 当前是否已开启系统代理或 TUN 节点运行
bool QueryLiveProxyActiveState(const std::wstring& pinKey, const std::wstring& exePath) {
    const bool isClash = (pinKey == L"clash-verge" || pinKey == L"clash" || pinKey == L"flclash" ||
                          pinKey == L"mihomo-party");
    const bool isV2ray = (pinKey == L"v2rayn");
    const bool isKaring = (pinKey == L"karing");
    if (!isClash && !isV2ray && !isKaring) return false;

    DWORD proxyEnable = 0;
    wchar_t proxyServer[256]{};
    wchar_t autoConfigUrl[256]{};
    HKEY hInet = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", 0, KEY_READ,
                      &hInet) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD cbDword = sizeof(proxyEnable);
        if (RegQueryValueExW(hInet, L"ProxyEnable", nullptr, &type, reinterpret_cast<BYTE*>(&proxyEnable),
                             &cbDword) != ERROR_SUCCESS ||
            type != REG_DWORD) {
            proxyEnable = 0;
        }
        type = 0;
        DWORD cbSrv = sizeof(proxyServer) - sizeof(wchar_t);
        if (RegQueryValueExW(hInet, L"ProxyServer", nullptr, &type, reinterpret_cast<BYTE*>(proxyServer),
                             &cbSrv) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            const size_t chars = std::min<size_t>(cbSrv / sizeof(wchar_t), ARRAYSIZE(proxyServer) - 1);
            proxyServer[chars] = L'\0';
        } else {
            proxyServer[0] = L'\0';
        }
        type = 0;
        DWORD cbPac = sizeof(autoConfigUrl) - sizeof(wchar_t);
        if (RegQueryValueExW(hInet, L"AutoConfigURL", nullptr, &type, reinterpret_cast<BYTE*>(autoConfigUrl),
                             &cbPac) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            const size_t chars = std::min<size_t>(cbPac / sizeof(wchar_t), ARRAYSIZE(autoConfigUrl) - 1);
            autoConfigUrl[chars] = L'\0';
        } else {
            autoConfigUrl[0] = L'\0';
        }
        RegCloseKey(hInet);
    }

    if (isClash) {
        if (proxyEnable != 0 && proxyServer[0] != L'\0') return true;
        if (autoConfigUrl[0] != L'\0') return true;
        // 检查 Clash Verge 的 verge.yaml 中是否开启了 enable_tun_mode: true
        const std::wstring vergeYaml =
            Str::ExpandEnv(L"%APPDATA%\\io.github.clash-verge-rev.clash-verge-rev\\verge.yaml");
        HANDLE hf = CreateFileW(vergeYaml.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            char buf[4096]{};
            DWORD rd = 0;
            if (ReadFile(hf, buf, sizeof(buf) - 1, &rd, nullptr)) {
                buf[std::min<DWORD>(rd, static_cast<DWORD>(sizeof(buf) - 1))] = '\0';
            }
            CloseHandle(hf);
            if (strstr(buf, "enable_tun_mode: true") != nullptr) return true;
        }
        return false;
    }

    if (isKaring) {
        if (proxyEnable != 0 && proxyServer[0] != L'\0') return true;
        if (autoConfigUrl[0] != L'\0') return true;
        return false;
    }

    if (isV2ray) {
        if (proxyEnable != 0 && proxyServer[0] != L'\0') {
            return true;
        }
        if (autoConfigUrl[0] != L'\0') return true;
        if (!exePath.empty()) {
            std::error_code ec;
            const std::filesystem::path cfgPath =
                std::filesystem::path(exePath).parent_path() / L"guiConfigs" / L"guiNConfig.json";
            if (std::filesystem::exists(cfgPath, ec)) {
                HANDLE hf = CreateFileW(cfgPath.c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hf != INVALID_HANDLE_VALUE) {
                    constexpr DWORD kMaxCfgBytes = 256 * 1024;
                    LARGE_INTEGER fileSize{};
                    DWORD toRead = kMaxCfgBytes;
                    if (GetFileSizeEx(hf, &fileSize) && fileSize.QuadPart > 0) {
                        toRead = static_cast<DWORD>(
                            std::min<LONGLONG>(fileSize.QuadPart, static_cast<LONGLONG>(kMaxCfgBytes)));
                    }
                    std::string buf(toRead, '\0');
                    DWORD totalRead = 0;
                    while (totalRead < toRead) {
                        DWORD rd = 0;
                        if (!ReadFile(hf, buf.data() + totalRead, toRead - totalRead, &rd, nullptr) ||
                            rd == 0) {
                            break;
                        }
                        totalRead += rd;
                    }
                    CloseHandle(hf);
                    buf.resize(totalRead);
                    if (buf.find("\"EnableTun\": true") != std::string::npos ||
                        buf.find("\"EnableTun\":true") != std::string::npos ||
                        buf.find("\"SysProxyType\": 1") != std::string::npos ||
                        buf.find("\"SysProxyType\":1") != std::string::npos ||
                        buf.find("\"SysProxyType\": 3") != std::string::npos ||
                        buf.find("\"SysProxyType\":3") != std::string::npos) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    return false;
}

// 为高权限受限或提取失败的微信（Weixin.exe / WeChat.exe）生成 1:1 原生翠绿双气泡高清矢量图标，100% 杜绝微信后台图标变白！
IconBitmap RenderWeChatFallbackColorIcon(int sz = 64) {
    IconBitmap out;
    out.width = sz;
    out.height = sz;
    out.bgra.resize(static_cast<size_t>(sz) * sz * 4, 0);

    const float half = sz * 0.5f;
    const float rad = sz * 0.225f;
    const float ext = half - sz * 0.06f;

    auto insideEllipse = [](float px, float py, float cx, float cy, float rx, float ry) -> float {
        const float dx = (px - cx) / rx;
        const float dy = (py - cy) / ry;
        return 1.0f - (dx * dx + dy * dy);
    };

    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            const float px = x + 0.5f;
            const float py = y + 0.5f;
            const float dx = std::fabs(px - half) - (ext - rad);
            const float dy = std::fabs(py - half) - (ext - rad);
            const float sdf = std::sqrt(std::max(dx, 0.0f) * std::max(dx, 0.0f) +
                                        std::max(dy, 0.0f) * std::max(dy, 0.0f)) +
                              std::min(std::max(dx, dy), 0.0f) - rad;
            const float plateA = mathx::Clamp(0.6f - sdf, 0.0f, 1.0f);
            if (plateA <= 0.004f) continue;

            const float vGrad = static_cast<float>(y) / static_cast<float>(sz);
            float r = mathx::Lerp(46.0f, 7.0f, vGrad);
            float g = mathx::Lerp(218.0f, 193.0f, vGrad);
            float b = mathx::Lerp(108.0f, 96.0f, vGrad);

            // 左上大气泡 + 右下小气泡
            const float b1 = insideEllipse(px, py, sz * 0.43f, sz * 0.43f, sz * 0.23f, sz * 0.19f);
            const float b2 = insideEllipse(px, py, sz * 0.62f, sz * 0.58f, sz * 0.19f, sz * 0.155f);
            if (b2 > 0.0f) {
                const float w = mathx::Clamp(b2 * 5.0f, 0.0f, 1.0f);
                r = mathx::Lerp(r, 245.0f, w * 0.92f);
                g = mathx::Lerp(g, 255.0f, w * 0.92f);
                b = mathx::Lerp(b, 248.0f, w * 0.92f);
            } else if (b1 > 0.0f) {
                const float w = mathx::Clamp(b1 * 5.0f, 0.0f, 1.0f);
                r = mathx::Lerp(r, 255.0f, w);
                g = mathx::Lerp(g, 255.0f, w);
                b = mathx::Lerp(b, 255.0f, w);
            }

            // 气泡眼睛绿点
            if (insideEllipse(px, py, sz * 0.36f, sz * 0.40f, sz * 0.032f, sz * 0.032f) > 0.0f ||
                insideEllipse(px, py, sz * 0.50f, sz * 0.40f, sz * 0.032f, sz * 0.032f) > 0.0f ||
                insideEllipse(px, py, sz * 0.56f, sz * 0.56f, sz * 0.026f, sz * 0.026f) > 0.0f ||
                insideEllipse(px, py, sz * 0.68f, sz * 0.56f, sz * 0.026f, sz * 0.026f) > 0.0f) {
                r = 16.0f;
                g = 185.0f;
                b = 88.0f;
            }

            const uint8_t outA = static_cast<uint8_t>(std::lround(plateA * 255.0f));
            const size_t idx = (static_cast<size_t>(y) * sz + x) * 4;
            out.bgra[idx + 0] = static_cast<uint8_t>((static_cast<int>(b) * outA) / 255);
            out.bgra[idx + 1] = static_cast<uint8_t>((static_cast<int>(g) * outA) / 255);
            out.bgra[idx + 2] = static_cast<uint8_t>((static_cast<int>(r) * outA) / 255);
            out.bgra[idx + 3] = outA;
        }
    }
    return out;
}

bool IsKnownBackgroundTrayExecutable(const std::wstring& exeNameLower) {
    static const wchar_t* kKnown[] = {
        L"weixin.exe",           L"wechat.exe",          L"qq.exe",               L"tim.exe",
        L"aliworkbench.exe",     L"qianniu.exe",         L"aliim.exe",            L"wangwang.exe",
        L"cloudmusic.exe",       L"qqmusic.exe",         L"kugou.exe",            L"kuwomusic.exe",
        L"kwmusic.exe",          L"soda.exe",            L"sodamusic.exe",        L"qishui.exe",
        L"spotify.exe",          L"applemusic.exe",      L"itunes.exe",           L"lx-music-desktop.exe",
        L"douyin.exe",           L"douyin_tray.exe",     L"dingtalk.exe",         L"feishu.exe",
        L"lark.exe",             L"wxwork.exe",          L"telegram.exe",         L"discord.exe",
        L"steam.exe",            L"epicgameslauncher.exe", L"watt toolkit.exe",   L"steam++.exe",
        L"uu.exe",               L"leigod.exe",          L"clash-verge.exe",      L"clash.exe",
        L"flclash.exe",          L"mihomo-party.exe",    L"clash-nyanpasu.exe",   L"sparkle.exe",
        L"karing.exe",           L"nekoray.exe",         L"nekobox.exe",          L"v2rayn.exe",
        L"hiddify.exe",          L"tailscale-ipn.exe",   L"zerotier_desktop_ui.exe",
        L"baidunetdisk.exe",     L"adrive.exe",          L"quark.exe",            L"quarkclouddrive.exe",
        L"onedrive.exe",         L"115chrome.exe",       L"cloud-drive-ui.exe",   L"fn-sync-client.exe",
        L"nutstoreclient.exe",   L"nutstore.exe",        L"everything.exe",
        L"listary.exe",          L"snipaste.exe",        L"pixpin.exe",           L"picrope.exe",
        L"sharex.exe",           L"flameshot.exe",       L"screenbox.exe",        L"pot.exe",
        L"ditto.exe",            L"copyq.exe",           L"quicker.exe",          L"utools.exe",
        L"powertoys.exe",        L"workbuddy.exe",       L"files.exe",            L"trafficmonitor.exe",
        L"translucenttb.exe",    L"eartrumpet.exe",      L"autohotkey.exe",       L"autohotkey64.exe",
        L"sunloginclient.exe",   L"todesk.exe",          L"gameviewer.exe",       L"rustdesk.exe",
        L"radeonsoftware.exe",   L"nvtray.exe",          L"nahimiccompanion.exe", L"pcmanager.exe",
        L"honorpcmanager.exe",   L"idm.exe",             L"idman.exe",            L"motrix.exe",
        L"qbittorrent.exe",      L"obs64.exe",           L"potplayer64.exe",      L"potplayermini64.exe",
        L"foobar2000.exe",       L"musicbee.exe",        L"wallpaper32.exe",      L"wallpaper64.exe",
        L"lively.exe",           L"pddworkbench.exe",    L"pddim.exe",            L"pinduoduo.exe",
        L"pddmerchant.exe",      L"windhawk.exe",        L"360tray.exe",          L"360safe.exe",
        L"360sdtray.exe",        L"360sd.exe",           L"wegame.exe",           L"mumumultiplayer.exe",
        L"mumunxmain.exe",       L"nemumultiplayer.exe", L"mumuplayer.exe",
    };
    for (const wchar_t* k : kKnown) {
        if (exeNameLower == k) return true;
    }
    return false;
}

bool IsMultiAccountCapableTrayExe(const std::wstring& exeNameLower) {
    return exeNameLower == L"aliworkbench.exe" || exeNameLower == L"qianniu.exe" ||
           exeNameLower == L"aliim.exe" || exeNameLower == L"wangwang.exe";
}

bool IsUsefulTrayButton(const std::wstring& name) {
    if (name.empty()) return false;
    if (name == L"通知 V 形" || name == L"Notification Chevron" || name == L"Show Hidden Icons" ||
        name == L"显示隐藏的图标") {
        return false;
    }
    return true;
}

bool IsSystemNoiseProcess(const std::wstring& exeNameLower) {
    static const wchar_t* kSkip[] = {
        L"explorer.exe",
        L"macdock.exe",
        L"macdockisland.exe",
        L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe",
        L"searchhost.exe",
        L"searchapp.exe",
        L"textinputhost.exe",
        L"applicationframehost.exe",
        L"monotificationux.exe",
        L"securityhealthsystray.exe",
        L"backgroundtaskhost.exe",
        L"runtimebroker.exe",
        L"dllhost.exe",
        L"svchost.exe",
        L"conhost.exe",
        L"ctfmon.exe",
        L"sihost.exe",
        L"taskhostw.exe",
        L"widgets.exe",
        L"widgetservice.exe",
        L"msedgewebview2.exe",
        L"nvcontainer.exe",
        L"igfxem.exe",
        L"rtkauduservice64.exe",
        L"baidunetdiskunite.exe",
        L"baidunetdiskrender.exe",
        L"douyin_guard.exe",
        L"crashpad_handler.exe",
        L"alilang_helper.exe",
        L"aliworkbenchrender.exe",
        L"aliworkbenchhelper.exe",
        L"qianniurender.exe",
        L"jucheck.exe",
        L"gameviewerhealthd.exe",
        L"gameviewerserver.exe",
        L"gameviewerservice.exe",
        L"wechatappex.exe",
        L"weixinext.exe",
        L"weixinupdate.exe",
        L"wechatplayer.exe",
        L"wechatutility.exe",
        L"listaryhookhost32.exe",
        L"listaryhookhost64.exe",
        L"listaryservice.exe",
        L"verge-mihomo.exe",
        L"geminicrashpadhandler.exe",
        L"intelgraphicssoftware.overlay.exe",
        L"intelgraphicssoftware.service.exe",
        L"intelgraphicssoftware.service.graphics.exe",
        L"presentmonservice.exe",
        L"officeclicktorun.exe",
        L"endurancegamingprocess.exe",
        L"esrv.exe",
        L"esrv_svc.exe",
        L"sursvc.exe",
        L"telemetry_agent.exe",
        L"collector_service.exe",
        L"dsaservice.exe",
        L"dsaupdateservice.exe",
        L"codex-windows-sandbox-service.exe",
        L"adb.exe",
        L"ffmpeg.exe",
        L"git.exe",
        L"ssh-agent.exe",
        L"powershell.exe",
        L"pwsh.exe",
        L"pushnotificationslongrunningtask.exe",
        L"tabtip.exe",
        L"language_server.exe",
        L"language_server_windows_x64.exe",
        L"node.exe",
        L"crossdeviceresume.exe",
        L"goodixsessionservice.exe",
        L"intel_pie_service.exe",
        L"intelaudioservice.exe",
        L"inteldisplayumservice.exe",
        L"ipf_helper.exe",
        L"ipf_uf.exe",
        L"ipfsvc.exe",
        L"widgetboard.exe",
        L"microsoftstartfeedprovider.exe",
        L"offloaditemservice.exe",
        L"shellhost.exe",
        L"wmiprvse.exe",
        L"wmiregistrationservice.exe",
        L"wudfhost.exe",
        L"dax3api.exe",
        L"aggregatorhost.exe",
        L"rsappui.exe",
        L"applemobiledevicelauncher.exe",
        L"applemobiledeviceprocess.exe",
        L"phoneexperiencehost.exe",
        // 需求 7 & 需求 4 防线：彻底屏蔽输入法后台服务、WPS 云守护及常见无图标更新/崩溃守护进程，
        // 杜绝图 3 中 ImeService 出现两个默认蓝色图标且永远无法消失，以及 wpscloudsvr 劫持 WPS 启动！
        L"imeservice.exe",
        L"sgsmartassistant.exe",
        L"sgtool.exe",
        L"sogoucloud.exe",
        L"sogouimebroker.exe",
        L"sogouimehost.exe",
        L"baiduime.exe",
        L"baiduimeupdate.exe",
        L"baiduimeservice.exe",
        L"iflyimeservice.exe",
        L"iflyserver.exe",
        L"qqpycloud.exe",
        L"qqpyservice.exe",
        L"wximehelper.exe",
        L"chxsmartscreen.exe",
        L"wpscloudsvr.exe",
        L"wpsupdate.exe",
        L"wpsnotify.exe",
        L"wpscloudlaunch.exe",
        L"ksolaunch_helper.exe",
        L"crashhandler.exe",
        L"googleupdate.exe",
        L"microsoftedgeupdate.exe",
        L"doubaolinkrouter.exe",
        L"doubao_update.exe",
        L"doubaoupdater.exe",
        L"doubaoservice.exe",
        // BUG-6/7/8：过滤 MuMu 虚拟化后台服务、ToDesk 守护/会话子进程与 WeGame TGP 辅助守护进程，杜绝托盘污染与串窗误唤醒
        L"mumumanager.exe",
        L"mumuvmmsvc.exe",
        L"mumuvmmheadless.exe",
        L"mumuconsole.exe",
        L"nemuheadless.exe",
        L"nemusvc.exe",
        L"todesk_service.exe",
        L"todesk_session.exe",
        L"todesk_lite.exe",
        L"tgp_daemon.exe",
        L"taslogin.exe",
        L"crossproxy.exe",
        L"wegame_helper.exe",
        L"wegame.external.exe",
        L"tensafe_1.exe",
        L"tensafe_2.exe",
    };
    for (const wchar_t* s : kSkip) {
        if (exeNameLower == s) return true;
    }
    if (exeNameLower.find(L"imeservice") != std::wstring::npos ||
        exeNameLower.find(L"imebroker") != std::wstring::npos ||
        exeNameLower.find(L"crashpad") != std::wstring::npos) {
        return true;
    }
    return false;
}

std::wstring NormalizeNotifyExecutablePath(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring s = Str::ExpandEnv(raw);
    if (!s.empty() && s.front() == L'{') {
        const size_t close = s.find(L'}');
        if (close != std::wstring::npos) {
            const std::wstring guidStr = s.substr(0, close + 1);
            const std::wstring rest = s.substr(close + 1);
            GUID kfid{};
            if (SUCCEEDED(CLSIDFromString(guidStr.c_str(), &kfid))) {
                const std::wstring base = Str::KnownFolder(kfid);
                if (!base.empty()) s = base + rest;
            }
        }
    }
    return s;
}

std::wstring ComputeTrayPinKey(const std::wstring& exePath) {
    const std::filesystem::path p(exePath);
    std::wstring stem = p.stem().wstring();
    const size_t dash = stem.find(L'-');
    if (dash != std::wstring::npos && dash >= 3 && dash + 1 < stem.size() &&
        stem[dash + 1] >= L'0' && stem[dash + 1] <= L'9') {
        stem = stem.substr(0, dash);
    }
    const std::wstring low = AppResolver::NormalizeLower(stem);
    if (low == L"douyin_tray") return L"douyin";
    if (low == L"steamwebhelper") return L"steam";
    if (low == L"wechat") return L"weixin";
    if (low.find(L"gameviewer") == 0) return L"gameviewer";
    if (low == L"league of legends") return L"leagueoflegends_game";
    if (low == L"leagueclientux" || low == L"leagueclient") return L"leagueoflegends_client";
    return low;
}

std::wstring CleanTrayFriendlyName(const std::wstring& exePath, const std::wstring& tooltip) {
    const std::filesystem::path p(exePath);
    std::wstring stem = p.stem().wstring();
    const size_t dash = stem.find(L'-');
    if (dash != std::wstring::npos && dash >= 3 && dash + 1 < stem.size() &&
        stem[dash + 1] >= L'0' && stem[dash + 1] <= L'9') {
        stem = stem.substr(0, dash);
    }
    const std::wstring lower = AppResolver::NormalizeLower(stem);
    if (lower == L"weixin" || lower == L"wechat") return L"微信";
    if (lower == L"league of legends") return L"英雄联盟 · 游戏窗口";
    if (lower == L"leagueclientux" || lower == L"leagueclient") return L"英雄联盟 · 主页";
    if (lower == L"cloudmusic") return L"网易云音乐";
    if (lower == L"qqmusic") return L"QQ音乐";
    if (lower == L"applemusic") return L"Apple Music";
    if (lower == L"clash-verge" || lower == L"clash") return L"Clash Verge";
    if (lower == L"gameviewer") return L"UU远程";
    if (lower == L"douyin_tray" || lower == L"douyin") return L"抖音";
    if (lower == L"steam" || lower == L"steamwebhelper") return L"Steam";
    if (lower == L"chrome") return L"Chrome";
    if (lower == L"antigravity") return L"Antigravity";
    if (lower == L"workbuddy") return L"WorkBuddy";
    if (lower == L"geminiapplauncher") return L"Gemini";
    if (lower == L"intelgraphicssoftware") return L"Intel 显卡";
    if (lower == L"onedrive") return L"OneDrive";
    if (lower == L"everything") return L"Everything";
    if (lower == L"listary") return L"Listary";

    // 清理首行 tooltip（保留千牛子账号「店铺名:客服名」冒号格式，仅剔除系统托盘前缀与盘符路径）
    if (!tooltip.empty()) {
        std::wstring firstLine = tooltip;
        const size_t nl = firstLine.find_first_of(L"\r\n");
        if (nl != std::wstring::npos) firstLine.resize(nl);
        for (const wchar_t* pfx : {L"系统托盘图标 ", L"System Tray Icon "}) {
            if (firstLine.rfind(pfx, 0) == 0) firstLine.erase(0, wcslen(pfx));
        }
        const bool isDrivePath = (firstLine.size() > 3 && firstLine[1] == L':' &&
                                  (firstLine[2] == L'\\' || firstLine[2] == L'/'));
        if (!firstLine.empty() && firstLine.size() <= 32 && !isDrivePath &&
            firstLine.find(L"http://") == std::wstring::npos &&
            firstLine.find(L"https://") == std::wstring::npos) {
            if (lower == L"aliworkbench" || lower == L"qianniu") {
                if (firstLine.find(L"千牛") == std::wstring::npos) {
                    return L"千牛 · " + firstLine;
                }
            }
            return firstLine;
        }
    }
    if (lower == L"aliworkbench" || lower == L"qianniu") return L"千牛工作台";
    if (lower == L"aliim" || lower == L"wangwang") return L"阿里旺旺";
    return stem.empty() ? L"后台应用" : stem;
}

void CollectFromHwnd(IUIAutomation* uia, HWND rootHwnd, bool fromOverflow,
                     std::vector<TrayIconEntry>& out) {
    if (!uia || !rootHwnd || !IsWindow(rootHwnd)) return;

    winrt::com_ptr<IUIAutomationElement> rootEl;
    if (FAILED(uia->ElementFromHandle(rootHwnd, rootEl.put())) || !rootEl) return;

    VARIANT varBtn{};
    varBtn.vt = VT_I4;
    varBtn.lVal = UIA_ButtonControlTypeId;
    winrt::com_ptr<IUIAutomationCondition> cond;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, varBtn, cond.put())) || !cond) return;

    winrt::com_ptr<IUIAutomationElementArray> found;
    if (FAILED(rootEl->FindAll(TreeScope_Descendants, cond.get(), found.put())) || !found) return;

    int count = 0;
    found->get_Length(&count);
    for (int i = 0; i < count && out.size() < 96; ++i) {
        winrt::com_ptr<IUIAutomationElement> el;
        if (FAILED(found->GetElement(i, el.put())) || !el) continue;

        BSTR bName = nullptr;
        el->get_CurrentName(&bName);
        std::wstring name = bName ? std::wstring(bName) : L"";
        if (bName) SysFreeString(bName);
        if (!IsUsefulTrayButton(name)) continue;

        BSTR bAid = nullptr;
        el->get_CurrentAutomationId(&bAid);
        std::wstring aid = bAid ? std::wstring(bAid) : L"";
        if (bAid) SysFreeString(bAid);

        if (!fromOverflow && aid.find(L"Appid:") == 0) continue;
        if (aid == L"StartButton" || aid == L"SearchButton" || aid == L"TaskViewButton" ||
            aid == L"WidgetsButton" || aid == L"SystemTrayIcon" || aid == L"ClockButton" ||
            aid == L"InnerContent" || aid == L"NotificationCenterButton" ||
            aid == L"QuickSettingsButton" || aid == L"LanguageBarButton" ||
            aid == L"PenWorkspaceButton" || aid == L"TouchKeyboardButton") {
            continue;
        }
        if (!fromOverflow && aid.empty() &&
            (name.find(L"网络 ") == 0 || name.find(L"Network ") == 0 ||
             name.find(L"扬声器") == 0 || name.find(L"Speakers") == 0 ||
             name.find(L"电池") == 0 || name.find(L"Battery") == 0 ||
             name.find(L"时钟") == 0 || name.find(L"Clock") == 0)) {
            continue;
        }

        TrayIconEntry entry;
        entry.name = std::move(name);
        entry.automationId = std::move(aid);
        el->get_CurrentBoundingRectangle(&entry.bounds);
        entry.fromOverflow = fromOverflow;

        // 保留同名不同位置的双开托盘按钮（例如双开千牛或双开客户端在托盘中的两个独立按钮！）
        bool dup = false;
        for (const auto& existing : out) {
            if (existing.name == entry.name &&
                std::abs(existing.bounds.left - entry.bounds.left) <= 4 &&
                std::abs(existing.bounds.top - entry.bounds.top) <= 4) {
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back(std::move(entry));
    }
}

// 轻量查询进程镜像路径（仅在少数需要区分空壳托盘类名的分支调用，兼容单测 OpenProcess/QueryFullProcessImageNameW 宏桩）
std::wstring QueryTrayProcessImageNameLower(DWORD pid) {
    if (pid <= 4 || pid == GetCurrentProcessId()) return {};
    winrt::handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    if (!process) return {};
    wchar_t buffer[2048]{};
    DWORD count = ARRAYSIZE(buffer);
    if (!QueryFullProcessImageNameW(process.get(), 0, buffer, &count) || !count) return {};
    return AppResolver::NormalizeLower(std::filesystem::path(std::wstring(buffer, count)).filename().wstring());
}

struct LiveTrayWindows {
    std::unordered_set<DWORD> presencePids;
    std::unordered_map<DWORD, HWND> protocolByPid;
};

// 实时探测系统内拥有真实托盘回调窗口 (HWND_MESSAGE / 顶层隐藏托盘宿主窗) 的全部进程 PID 与已认证协议回调句柄。
// 关键防线：presencePids 仅用于确认进程存在活跃托盘（兼容未知协议软件不丢图标）；
// protocolByPid 严格只收录 ClassifyTrayCallbackWindow 认证且非空壳的真实协议回调窗，
// 防止 HWND_MESSAGE 中的辅助窗（如 DouyinTray_UAM_Window_Class / TrayClientTaskRunnerWindow）抢绑 callbackProof
// 导致 UniqueTrayCallback 永久冲突（blocked=1 / dispatch=1）。
LiveTrayWindows CollectLiveTrayCallbackWindows() {
    LiveTrayWindows out;
    std::unordered_set<DWORD> ambiguousProtocolPids;
    auto inspectHwnd = [&](HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) return;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid <= 4) return;

        wchar_t cls[128]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
        wchar_t title[128]{};
        InternalGetWindowText(hwnd, title, ARRAYSIZE(title));

        if (wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(cls, L"TrayNotifyWnd") == 0) {
            return;
        }
        if (wcscmp(cls, L"Chrome_StatusTrayWindow") == 0 &&
            tray_wake::IsIgnoredDummyTrayWindow(QueryTrayProcessImageNameLower(pid), cls)) {
            return;
        }

        const auto spec = tray_wake::ClassifyTrayCallbackWindow(cls, title, IsWindowVisible(hwnd) != FALSE);
        if (spec.protocol != tray_wake::TrayWakeProtocol::None) {
            out.presencePids.insert(pid);
            if (!ambiguousProtocolPids.contains(pid)) {
                auto [it, inserted] = out.protocolByPid.emplace(pid, hwnd);
                if (!inserted && it->second != hwnd) {
                    out.protocolByPid.erase(it);
                    ambiguousProtocolPids.insert(pid);
                }
            }
            return;
        }

        // 需求 7 防线：不再将任意隐藏的 WindowsForms10.Window.* 一律视作活跃托盘图标，
        // 防止并无托盘图标或已 NIM_DELETE 的 .NET 后台工具/输入法辅助窗永久残留在菜单栏！
        const bool isTrayPresenceHint =
            (wcsstr(cls, L"Tray") != nullptr || wcsstr(cls, L"tray") != nullptr ||
             wcsstr(cls, L"NotifyIcon") != nullptr || wcsstr(cls, L"notifyicon") != nullptr ||
             wcsstr(cls, L"StatusIcon") != nullptr || wcsstr(cls, L"SysTray") != nullptr ||
             wcsstr(cls, L"TaskbarIcon") != nullptr || wcsstr(cls, L"TASKBAR") != nullptr ||
             wcsstr(title, L"Tray") != nullptr || wcsstr(title, L"NotifyIcon") != nullptr);
        if (isTrayPresenceHint) {
            out.presencePids.insert(pid);
        }
    };

    HWND msgChild = nullptr;
    while ((msgChild = FindWindowExW(HWND_MESSAGE, msgChild, nullptr, nullptr)) != nullptr) {
        inspectHwnd(msgChild);
    }
    struct ScanCtx {
        const std::function<void(HWND)>* fn = nullptr;
    };
    std::function<void(HWND)> fnWrap = inspectHwnd;
    ScanCtx sctx{&fnWrap};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            (*reinterpret_cast<ScanCtx*>(lp)->fn)(hwnd);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&sctx));
    return out;
}

bool IsSolidWhitePlaceholderIcon(const IconBitmap& bmp) {
    if (bmp.Empty() || bmp.width <= 0 || bmp.height <= 0) return true;
    if (!IconExtractor::IsSuspiciousBlankWhiteIcon(bmp)) return false;
    // 区分「异常全白实心方块（不透明面积 >= 88%）」与「OneDrive/Steam/蓝牙等透明底纯白矢量图标（不透明面积通常 < 72%）」
    const size_t total = static_cast<size_t>(bmp.width) * bmp.height;
    size_t opaque = 0;
    for (size_t i = 0; i < total; ++i) {
        if (bmp.bgra[i * 4 + 3] > 64) ++opaque;
    }
    return (static_cast<float>(opaque) / static_cast<float>(std::max<size_t>(1, total))) >= 0.88f;
}

bool IsBogusHelperWindow(HWND hwnd, const std::wstring& exeNameLower, bool requireMainSizeWhenHidden) {
    if (!hwnd || !IsWindow(hwnd)) return true;

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0) return true;
    if ((style & WS_DISABLED) != 0) return true;
    if ((ex & WS_EX_TRANSPARENT) != 0) return true;
    if (!IsWindowVisible(hwnd) && (ex & WS_EX_NOACTIVATE) != 0) return true;

    wchar_t preCls[64]{};
    GetClassNameW(hwnd, preCls, ARRAYSIZE(preCls));
    if (game_logic::IsKnownGameWindowClass(preCls)) {
        return false;
    }

    const bool visible = IsWindowVisible(hwnd) != FALSE;
    // Listary 是纯热键搜索栏工具，无常规桌面主窗口，严禁采集其隐藏辅助窗（如 ListaryPreviewPopup）
    if (!visible && exeNameLower == L"listary.exe") return true;

    // 关键修复（专治 QQ 音乐 TXGuiFoundation、网易云 OrpheusBrowserHost、酷狗、钉钉、WPS 等关闭到托盘的隐藏主窗）：
    // 这类客户端收起到托盘时常给主窗挂隐藏 Owner 或临时加上 WS_EX_TOOLWINDOW 以藏匿 Alt+Tab；
    // 仅在窗口不可见且拥有明确的大主窗尺寸时放行，避免误杀真正隐藏主窗！
    const bool hasOwner = (GetWindow(hwnd, GW_OWNER) != nullptr);
    const bool isToolWin = ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0);
    if (visible && (hasOwner || isToolWin)) return true;
    if (!visible && (hasOwner || isToolWin)) {
        WINDOWPLACEMENT wpChk{sizeof(wpChk)};
        RECT rcChk{};
        if (GetWindowPlacement(hwnd, &wpChk)) rcChk = wpChk.rcNormalPosition;
        else if (!GetWindowRect(hwnd, &rcChk)) return true;
        if ((rcChk.right - rcChk.left) < 480 || (rcChk.bottom - rcChk.top) < 320) {
            return true;
        }
    }

    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcsncmp(cls, L"GDI+", 4) == 0 || wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0 ||
        wcscmp(cls, L"SysShadow") == 0 || wcscmp(cls, L"tooltips_class32") == 0 ||
        wcscmp(cls, L"DummyWindowClass") == 0 || wcscmp(cls, L"ToastWnd") == 0 ||
        wcscmp(cls, L"WeChatNotifyWndForPC") == 0 || wcscmp(cls, L"Chrome_WidgetWin_0") == 0 ||
        wcscmp(cls, L"Electron_NotifyIconHostWindow") == 0 || wcscmp(cls, L"Chrome_StatusTrayWindow") == 0 ||
        wcscmp(cls, L"tray_icon_app") == 0 || wcscmp(cls, L"global_hotkey_app") == 0 ||
        wcscmp(cls, L"Tao Thread Event Target") == 0 || wcscmp(cls, L"Winit Thread Event Target") == 0 ||
        wcscmp(cls, L"CrossDeviceResumeWindowClass") == 0 || wcscmp(cls, L"MS_WebcheckMonitor") == 0 ||
        wcscmp(cls, L"OperationStatusWindow") == 0 || wcscmp(cls, L"ConsoleWindowClass") == 0 ||
        wcscmp(cls, L"TRAY_CLASS") == 0 || wcscmp(cls, L"ListaryRustTrayHost") == 0 ||
        wcscmp(cls, L"Gemini.AppLauncher.MessageWindow") == 0 ||
        wcscmp(cls, L"Static") == 0 || wcscmp(cls, L"Button") == 0 || wcscmp(cls, L"Edit") == 0 ||
        wcscmp(cls, L"ComboBox") == 0 || wcscmp(cls, L"ListBox") == 0 || wcscmp(cls, L"ScrollBar") == 0 ||
        wcscmp(cls, L"SysListView32") == 0 || wcscmp(cls, L"SysTreeView32") == 0 ||
        wcscmp(cls, L"MDIClient") == 0 || wcscmp(cls, L"OleMainThreadWndClass") == 0 ||
        wcscmp(cls, L"DDEMLEvent") == 0 || wcscmp(cls, L"Message") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcsncmp(cls, L"msctls_", 7) == 0 || wcsncmp(cls, L"RichEdit", 8) == 0 ||
        wcsncmp(cls, L"H.NotifyIcon_", 13) == 0 ||
        wcsstr(cls, L"TrayIconMessageWindowClass") != nullptr ||
        wcsstr(cls, L"QSystemTrayIconSys") != nullptr) {
        return true;
    }

    wchar_t title[160]{};
    InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
    const bool helperCaption = !title[0] || _wcsnicmp(title, L"GDI+ Window", 11) == 0 ||
        wcsstr(title, L"PreviewPopup") != nullptr ||
        _wcsicmp(title, L"Default IME") == 0 || _wcsicmp(title, L"MSCTFIME UI") == 0 ||
        _wcsicmp(title, L"DesktopWindowXamlSource") == 0 || wcsstr(title, L"BroadcastEventWindow") != nullptr ||
        wcsstr(title, L"TrayIconMessageWindow") != nullptr || _wcsicmp(title, L"HiddenWindow") == 0 ||
        _wcsicmp(title, L"LauncherSearchWindow") == 0 || _wcsicmp(title, L"CrossDeviceResumeWindow") == 0 ||
        _wcsicmp(title, L"MS_WebcheckMonitor") == 0 ||
        wcsstr(title, L"tgp_cross_mgs_wnd") != nullptr || wcsstr(title, L"cross_mgs") != nullptr ||
        _wcsicmp(title, L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20") == 0;
    if (helperCaption) {
        // A document may use one of these captions, or have no caption.
        // Only a visible, usable main-window shape can outweigh weak text.
        const bool hasMainStyle = (ex & WS_EX_APPWINDOW) != 0 ||
            (style & (WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0 ||
            (style & WS_CAPTION) == WS_CAPTION;
        if (!visible || !cls[0] || exeNameLower.empty() || hasOwner || !hasMainStyle ||
            (ex & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) != 0) return true;
        RECT rc{};
        if (IsIconic(hwnd)) {
            WINDOWPLACEMENT placement{sizeof(placement)};
            if (!GetWindowPlacement(hwnd, &placement)) return true;
            rc = placement.rcNormalPosition;
        } else if (!GetWindowRect(hwnd, &rc)) {
            return true;
        }
        if (static_cast<int64_t>(rc.right) - rc.left < 140 ||
            static_cast<int64_t>(rc.bottom) - rc.top < 100) return true;
        if ((ex & WS_EX_LAYERED) != 0) {
            BYTE alpha = 0;
            DWORD flags = 0;
            if (!GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) ||
                (flags & LWA_ALPHA) == 0 || alpha == 0) return true;
        }
    }

    if (!visible && requireMainSizeWhenHidden) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        RECT rc{};
        if (GetWindowPlacement(hwnd, &wp)) {
            rc = wp.rcNormalPosition;
        } else if (!GetWindowRect(hwnd, &rc)) {
            return true;
        }
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        // 兼容 PicRope 等轻量截图/贴图悬浮工具主窗（放宽下限至 140x100，仍过滤 0x0 隐藏消息窗）
        if (w < 140 || h < 100) return true;
        // 真机防线：微信 4.x 存在 175x197 隐藏辅助窗 (cls='Qt51514QWindowIcon', title='Weixin')，严禁误当成主窗！
        if (tray_wake::IsWeChatSmallAuxiliaryWindow(exeNameLower, cls, title, visible, w, h)) {
            return true;
        }
    } else if (exeNameLower == L"weixin.exe" || exeNameLower == L"wechat.exe") {
        WINDOWPLACEMENT wp{sizeof(wp)};
        RECT rc{};
        if (GetWindowPlacement(hwnd, &wp)) {
            rc = wp.rcNormalPosition;
        } else {
            GetWindowRect(hwnd, &rc);
        }
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (tray_wake::IsWeChatSmallAuxiliaryWindow(exeNameLower, cls, title, visible, w, h)) {
            return true;
        }
    }
    return false;
}

// 实时跨多进程查找目标后台应用的最佳主窗口（strictPidOnly=true 时严格限定 hintPid，用于微信/千牛多开隔离）：
enum class TrayProcess { Match, OtherOrGone, Unknown };

TrayProcess VerifyTrayPid(DWORD pid, const std::wstring& expected) {
    if (pid <= 4 || pid == GetCurrentProcessId()) return TrayProcess::OtherOrGone;
    if (expected.empty()) return TrayProcess::Unknown;
    winrt::handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER
                           ? TrayProcess::OtherOrGone : TrayProcess::Unknown;
    const DWORD state = WaitForSingleObject(process.get(), 0);
    if (state == WAIT_OBJECT_0) return TrayProcess::OtherOrGone;
    if (state != WAIT_TIMEOUT) return TrayProcess::Unknown;
    wchar_t buffer[2048]{};
    DWORD count = ARRAYSIZE(buffer);
    if (!QueryFullProcessImageNameW(process.get(), 0, buffer, &count) || !count)
        return TrayProcess::Unknown;
    return activation_tray::CompatibleImage(expected, std::wstring(buffer, count))
               ? TrayProcess::Match : TrayProcess::OtherOrGone;
}

// Selected rows carry the process lifetime as well as HWND/PID/TID epochs. A recycled
// primary PID is never enough to authorize a newly created window or another account.
uint64_t TrayBirth(DWORD pid) {
    if (pid <= 4 || pid == GetCurrentProcessId()) return 0;
    winrt::handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    FILETIME creation{}, exited{}, kernel{}, user{};
    if (!process || !GetProcessTimes(process.get(), &creation, &exited, &kernel, &user)) return 0;
    return (static_cast<uint64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
}

bool SameTrayLifetime(const BackgroundTrayApp& app) {
    return (!app.processBirth || app.processBirth == TrayBirth(app.pid)) &&
           (!app.callbackBirth || app.callbackBirth == TrayBirth(app.callbackProof.pid));
}

bool TrayHasUid(const BackgroundTrayApp& app) {
    return app.notifyUidKnown || app.notifyUid != 0;
}

DWORD TrayUid(const BackgroundTrayApp& app, DWORD missing) {
    return TrayHasUid(app) ? app.notifyUid : missing;
}

uint64_t NextTrayEvent() {
    static std::atomic<uint64_t> next{0};
    return ++next;
}

// Log facts, not application names, user titles, labels, paths, raw process
// IDs, window handles or icon IDs. The event counter is local to this process.
void TraceTraySelection(uint64_t event, const BackgroundTrayApp& app, unsigned action) {
    LOG(L"Tray event=%llu source=%u action=%u cache(pid=%d born=%d main=%d callback=%d uid=%d)",
        event, static_cast<unsigned>(app.origin), action, app.pid != 0, app.processBirth != 0,
        static_cast<bool>(app.mainProof), static_cast<bool>(app.callbackProof), TrayHasUid(app));
}

bool TrayAccountSlot(const BackgroundTrayApp& app) {
    return app.isMultiInstanceAccount || app.pinKey.find(L'#') != std::wstring::npos;
}

// Last, memory-only comparison after any slow identity/provider checks.
// Never keep the snapshot lock across an OS call, a provider or a dispatch.
// A discovered callback can conflict with a new binding even when the
// selected row itself originally had no callback.
bool ScanTraySnapshot(const BackgroundTrayApp& app, bool byLabel, const activation_policy::WindowKey& actual,
                      bool requirePanel, uint64_t& conflict) {
    if (!app.pid || app.exePath.empty()) return false;
    if (actual && app.callbackProof && !activation_policy::Same(app.callbackProof, actual)) return false;
    const auto& callback = actual ? actual : app.callbackProof;
    if (byLabel && TrayAccountSlot(app))
        return false;  // Explorer exposes a label, not the identity of a particular account.
    std::lock_guard lock(g_bgSnapshotMutex);
    for (const auto& other : g_lastBgSnapshot) {
        if (other.pid == app.pid && other.pinKey == app.pinKey &&
            _wcsicmp(other.exePath.c_str(), app.exePath.c_str()) == 0) {
            // Unequal epochs are not ordered. A generic row may be stale,
            // but it can also be a replacement published during a slow check.
            if (app.processBirth && other.processBirth && app.processBirth != other.processBirth) {
                if (TrayAccountSlot(app) || TrayAccountSlot(other) ||
                    (conflict && conflict != other.processBirth)) return false;
                conflict = other.processBirth;
                continue;
            }
            if (requirePanel && other.mainProof && !activation_policy::Same(app.mainProof, other.mainProof))
                return false; // A newer captured panel supersedes this cross-process handoff.
            if (other.notifyUidKnown != app.notifyUidKnown) {
                // 允许源一(注册表)与源二/源三之间的瞬态 UID 补全差异，仅在双方均已知且明确不等时视作冲突
            } else if (app.notifyUidKnown && other.notifyUidKnown && other.notifyUid != app.notifyUid) {
                return false;
            }
            if (callback && other.callbackProof &&
                !activation_policy::Same(callback, other.callbackProof)) return false;
            continue;
        }
        // Strong ownership can conflict across roles, e.g. a stale callback
        // row names the new primary of another account. The family PID list
        // itself contains discovery hints, not proof of ownership.
        const auto claimed = [&](DWORD id) {
            return id && (id == other.pid || (other.mainProof && id == other.mainProof.pid) ||
                          (other.callbackProof && id == other.callbackProof.pid));
        };
        if (claimed(app.pid) || (app.mainProof && claimed(app.mainProof.pid)) ||
            (callback && claimed(callback.pid))) return false;
        if (byLabel && (activation_tray::LabelScore(other.name, app.name, app.tooltip) ||
                        activation_tray::LabelScore(other.tooltip, app.name, app.tooltip))) return false;
    }
    return true;
}

template<class Fresh = std::nullptr_t>
bool TraySnapshotCurrent(const BackgroundTrayApp& app, bool byLabel = false,
                         const activation_policy::WindowKey& actual = {}, bool requirePanel = false,
                         const Fresh& fresh = nullptr) {
    uint64_t conflict = 0;
    if (!ScanTraySnapshot(app, byLabel, actual, requirePanel, conflict)) return false;
    if (!conflict) return true;

    // Only this ambiguous generic case pays for one extra primary lifetime
    // read. The mutex is released. Check the action deadline again, then
    // compare the latest rows once; do not chase another epoch or retry.
    if (TrayBirth(app.pid) != app.processBirth) return false;
    if constexpr (!std::is_same_v<Fresh, std::nullptr_t>) {
        if (!fresh()) return false;
    }
    uint64_t last = 0;
    return ScanTraySnapshot(app, byLabel, actual, requirePanel, last) && (!last || last == conflict);
}

bool TraySlotUnique(const BackgroundTrayApp& app, bool byLabel = false, bool requirePanel = false) {
    return app.pid && !app.exePath.empty() && SameTrayLifetime(app) &&
           TraySnapshotCurrent(app, byLabel, {}, requirePanel);
}

bool IsCurrentTrayWindow(HWND hwnd, const BackgroundTrayApp& app) {
    const auto proof = Launcher::CurrentWindowKey(hwnd);
    if (!proof) return false;
    if ((app.isMultiInstanceAccount || app.pinKey.find(L'#') != std::wstring::npos) &&
        proof.pid != app.pid && std::find(app.pids.begin(), app.pids.end(), proof.pid) == app.pids.end())
        return false;
    if (app.isVirtualGameWindow)
        return proof.pid == app.pid && activation_policy::Same(proof, app.mainProof);
    return VerifyTrayPid(proof.pid, app.exePath) == TrayProcess::Match;
}

void ForgetStaleWindows(BackgroundTrayApp& app) {
    if (app.mainHwnd && (!activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(app.mainHwnd)) ||
                         !IsCurrentTrayWindow(app.mainHwnd, app))) {
        app.mainHwnd = nullptr;
    }
    if (app.trayCallbackHwnd &&
        (!activation_policy::Same(app.callbackProof, Launcher::CurrentWindowKey(app.trayCallbackHwnd)) ||
         !IsCurrentTrayWindow(app.trayCallbackHwnd, app))) {
        app.trayCallbackHwnd = nullptr;
        app.notifyUid = 0;
        app.notifyUidKnown = false;
    }
}

// A detached QQ/TIM conversation is not the application's main panel,
// even when the old panel was destroyed instead of hidden. Keep this in
// sync with the launcher's classification. Do not log a window title.
bool TrayPanelCurrent(HWND hwnd, const std::wstring& lower) {
    if (!hwnd) return false;
    if (activation_tray::IsMainPanelTitle(lower, L"")) return true;
    wchar_t title[32]{};
    return InternalGetWindowText(hwnd, title, ARRAYSIZE(title)) && activation_tray::IsMainPanelTitle(lower, title);
}

// A real tray host may forward to the captured primary in another process.
// This is not permission to scan a family for an arbitrary sibling, nor to
// close that primary. The callback and the original panel must both survive.
bool CapturedTrayPanelCurrent(const BackgroundTrayApp& app, const std::wstring& lower) {
    if (!app.mainHwnd || !app.trayCallbackHwnd || !app.mainProof || !app.callbackProof ||
        app.mainProof.pid != app.pid ||
        !app.processBirth || !app.callbackBirth || !IsWindowVisible(app.mainHwnd)) return false;
    const auto family = activation_tray::ImageFamily(lower);
    if ((app.callbackProof.pid != app.pid && family == 0) ||
        !TrayPanelCurrent(app.mainHwnd, lower) ||
        !IsWindowEnabled(app.mainHwnd) || IsHungAppWindow(app.mainHwnd) ||
        !activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(app.mainHwnd)) ||
        !activation_policy::Same(app.callbackProof, Launcher::CurrentWindowKey(app.trayCallbackHwnd))) return false;
    const auto parent = GetWindow(app.mainHwnd, GW_OWNER);
    const auto owner = Launcher::CurrentWindowKey(parent);
    if (parent && (!owner || owner.pid != app.pid)) return false;
    return IsCurrentTrayWindow(app.mainHwnd, app) && IsCurrentTrayWindow(app.trayCallbackHwnd, app) &&
           !Launcher::IsElevatedWindow(app.mainHwnd) && !Launcher::IsElevatedWindow(app.trayCallbackHwnd) &&
           TraySlotUnique(app, false, true) && TrayPanelCurrent(app.mainHwnd, lower) &&
           GetWindow(app.mainHwnd, GW_OWNER) == parent &&
           (!parent || activation_policy::Same(owner, Launcher::CurrentWindowKey(parent))) &&
           activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(app.mainHwnd)) &&
           activation_policy::Same(app.callbackProof, Launcher::CurrentWindowKey(app.trayCallbackHwnd));
}

HWND FindBestAppMainWindow(const std::wstring& exePath, DWORD hintPid, const std::wstring& preferredTitle = {},
                           bool allowHidden = false, bool strictPidOnly = false) {
    std::wstring targetNameLower =
        AppResolver::NormalizeLower(std::filesystem::path(exePath).filename().wstring());
    if (targetNameLower == L"qqsclauncher.exe" || targetNameLower == L"qqlauncher.exe") {
        targetNameLower = L"qq.exe";
    } else if (targetNameLower == L"timsclauncher.exe") {
        targetNameLower = L"tim.exe";
    }
    const std::wstring prefTitleLower = AppResolver::NormalizeLower(preferredTitle);

    std::unordered_set<DWORD> familyPids;
    if (hintPid != 0) familyPids.insert(hintPid);

    if (strictPidOnly && !hintPid) return nullptr;
    if (!strictPidOnly) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ProcessID <= 4) continue;
                    const std::wstring nmLow = AppResolver::NormalizeLower(pe.szExeFile);
                    bool match = false;
                    if (!targetNameLower.empty() && nmLow == targetNameLower) {
                        match = true;
                    } else if ((targetNameLower == L"douyin_tray.exe" || targetNameLower == L"douyin.exe") &&
                               (nmLow == L"douyin.exe" || nmLow == L"douyin_tray.exe")) {
                        match = true;
                    } else if ((targetNameLower == L"weixin.exe" && nmLow == L"wechat.exe") ||
                               (targetNameLower == L"wechat.exe" && nmLow == L"weixin.exe")) {
                        match = true;
                    } else if ((targetNameLower == L"aliworkbench.exe" || targetNameLower == L"qianniu.exe" ||
                                targetNameLower == L"aliim.exe") &&
                               (nmLow == L"aliworkbench.exe" || nmLow == L"qianniu.exe" || nmLow == L"aliim.exe")) {
                        match = true;
                    } else if ((targetNameLower == L"steam.exe" && nmLow == L"steamwebhelper.exe") ||
                               (targetNameLower == L"steamwebhelper.exe" && nmLow == L"steam.exe")) {
                        match = true;
                    }
                    if (match) familyPids.insert(pe.th32ProcessID);
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    std::erase_if(familyPids, [&](DWORD pid) {
        return VerifyTrayPid(pid, exePath) != TrayProcess::Match;
    });
    if (familyPids.empty()) return nullptr;

    struct SearchCtx {
        const std::unordered_set<DWORD>* pids = nullptr;
        DWORD hintPid = 0;
        std::wstring exeNameLower;
        std::wstring prefTitleLower;
        bool allowHidden = false;
        HWND bestHwnd = nullptr;
        int bestScore = -1;
    } ctx{&familyPids, hintPid, targetNameLower, prefTitleLower, allowHidden, nullptr, -1};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<SearchCtx*>(lp);
            const bool vis = IsWindowVisible(hwnd) != FALSE;
            if (!vis && !c->allowHidden) return TRUE;

            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || c->pids->find(pid) == c->pids->end()) return TRUE;
            if (IsBogusHelperWindow(hwnd, c->exeNameLower, true)) return TRUE;

            int score = 0;
            if (vis) {
                DWORD cloaked = 0;
                const bool isCloaked =
                    SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
                    cloaked != 0;
                if (isCloaked && !c->allowHidden) return TRUE;
                if (!isCloaked) {
                    score = IsIconic(hwnd) ? 80 : 100;
                } else {
                    score = 50;
                }
            } else {
                score = 65;
            }

            if (c->hintPid != 0 && pid == c->hintPid) {
                score += 35;
            }

            wchar_t cls[96]{};
            GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
            wchar_t title[160]{};
            InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
            if (!activation_tray::IsMainPanelTitle(c->exeNameLower, title)) return TRUE;
            if (title[0] && !c->prefTitleLower.empty()) {
                const std::wstring tLow = AppResolver::NormalizeLower(title);
                if (tLow == c->prefTitleLower) score += 55;
                else if (tLow.find(c->prefTitleLower) != std::wstring::npos) score += 30;
            }
            if (c->exeNameLower == L"weixin.exe" || c->exeNameLower == L"wechat.exe") {
                WINDOWPLACEMENT wxWp{sizeof(wxWp)};
                RECT wxRc{};
                if (GetWindowPlacement(hwnd, &wxWp)) wxRc = wxWp.rcNormalPosition;
                else GetWindowRect(hwnd, &wxRc);
                const int wxW = wxRc.right - wxRc.left;
                const int wxH = wxRc.bottom - wxRc.top;
                if (tray_wake::IsWeChatSmallAuxiliaryWindow(c->exeNameLower, cls, title, vis, wxW, wxH)) {
                    return TRUE;
                }
                if (wcscmp(cls, L"WeChatMainWndForPC") == 0 || wcscmp(cls, L"mmui::MainWindow") == 0 ||
                    wcscmp(title, L"微信") == 0 || wcscmp(title, L"WeChat") == 0 ||
                    wcscmp(title, L"微信测试版") == 0) {
                    score += (wxW >= 420 && wxH >= 320) ? 155 : 90;
                } else if (wcscmp(title, L"Weixin") == 0) {
                    score += (wxW >= 420 && wxH >= 320) ? 65 : -80;
                } else if (wcsstr(title, L"登录") != nullptr) {
                    score -= 80;
                }
            } else if (c->exeNameLower == L"qq.exe" || c->exeNameLower == L"tim.exe") {
                // NTQQ 9.9 (Chrome_WidgetWin_1) 与经典 QQ/TIM (TXGuiFoundation) 主面板标题精确为 "QQ" 或 "TIM"
                if (wcscmp(title, L"QQ") == 0 || wcscmp(title, L"TIM") == 0) {
                    score += 140;
                } else if (wcsstr(title, L"登录") != nullptr) {
                    score -= 60;
                }
            } else if (c->exeNameLower == L"aliworkbench.exe" || c->exeNameLower == L"qianniu.exe" ||
                       c->exeNameLower == L"aliim.exe") {
                if (wcscmp(cls, L"StandardFrame") == 0 || wcsstr(title, L"千牛") != nullptr ||
                    wcsstr(title, L"工作台") != nullptr || wcsstr(title, L"接待") != nullptr) {
                    score += 110;
                }
            } else if (c->exeNameLower == L"qqmusic.exe") {
                if (wcsstr(title, L"歌词") != nullptr || wcsstr(title, L"迷你") != nullptr ||
                    wcsstr(title, L"浮窗") != nullptr) {
                    score -= 120;
                } else if (wcscmp(cls, L"TXGuiFoundation") == 0 || wcsstr(title, L"QQ音乐") != nullptr ||
                           wcsstr(title, L"QQMusic") != nullptr) {
                    score += 130;
                }
            } else if (c->exeNameLower == L"cloudmusic.exe") {
                if (wcscmp(cls, L"OrpheusBrowserHost") == 0 || wcsstr(title, L"网易云音乐") != nullptr) {
                    score += 130;
                } else if (wcsstr(title, L"歌词") != nullptr || wcsstr(title, L"迷你") != nullptr) {
                    score -= 120;
                }
            } else if (c->exeNameLower == L"wegame.exe") {
                WINDOWPLACEMENT wgWp{sizeof(wgWp)};
                RECT wgRc{};
                if (GetWindowPlacement(hwnd, &wgWp)) wgRc = wgWp.rcNormalPosition;
                else GetWindowRect(hwnd, &wgRc);
                const int wgW = wgRc.right - wgRc.left;
                const int wgH = wgRc.bottom - wgRc.top;
                if (wgW < 480 || wgH < 340) return TRUE;
                if (_wcsicmp(title, L"WeGame") == 0) {
                    score += 190;
                } else if (wcscmp(cls, L"CefTopWindow") == 0 && title[0] != L'\0' &&
                           wcsstr(title, L"悬浮") == nullptr && wcsstr(title, L"迷你") == nullptr) {
                    score += 110;
                } else {
                    score -= 100;
                }
            } else if (c->exeNameLower == L"todesk.exe") {
                WINDOWPLACEMENT tdWp{sizeof(tdWp)};
                RECT tdRc{};
                if (GetWindowPlacement(hwnd, &tdWp)) tdRc = tdWp.rcNormalPosition;
                else GetWindowRect(hwnd, &tdRc);
                if ((tdRc.right - tdRc.left) < 520 || (tdRc.bottom - tdRc.top) < 360) return TRUE;
                if (_wcsicmp(title, L"ToDesk") == 0) score += 190;
                else if (wcsstr(title, L"远程") != nullptr || wcsstr(title, L"-") != nullptr) score -= 90;
            } else if (c->exeNameLower == L"league of legends.exe") {
                if (wcscmp(cls, L"RiotWindowClass") == 0) {
                    score += 220;
                }
            } else if (c->exeNameLower == L"leagueclientux.exe" || c->exeNameLower == L"leagueclient.exe") {
                if (wcscmp(cls, L"RCLIENT") == 0 || _wcsicmp(title, L"League of Legends") == 0) {
                    score += 180;
                }
            } else if (c->exeNameLower == L"kugou.exe" || c->exeNameLower == L"kwmusic.exe" ||
                       c->exeNameLower == L"kuwomusic.exe" || c->exeNameLower == L"sodamusic.exe" ||
                       c->exeNameLower == L"qishui.exe" || c->exeNameLower == L"dingtalk.exe" ||
                       c->exeNameLower == L"feishu.exe" || c->exeNameLower == L"wxwork.exe" ||
                       c->exeNameLower == L"wps.exe" || c->exeNameLower == L"baidunetdisk.exe" ||
                       c->exeNameLower == L"doubao.exe") {
                if (wcsstr(title, L"歌词") != nullptr || wcsstr(title, L"悬浮") != nullptr ||
                    wcsstr(title, L"迷你") != nullptr) {
                    score -= 100;
                } else {
                    score += 60;
                }
            }

            // 给具备常规主窗口框架样式或现代 GUI 宿主类名的真实主窗加分，避免误选隐藏辅助壳窗
            const LONG_PTR winStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
            if ((winStyle & (WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0 ||
                wcscmp(cls, L"Chrome_WidgetWin_1") == 0 || wcscmp(cls, L"CefTopWindow") == 0 ||
                wcsncmp(cls, L"Qt", 2) == 0) {
                score += 25;
            }

            WINDOWPLACEMENT wp{sizeof(wp)};
            if (GetWindowPlacement(hwnd, &wp) && (wp.rcNormalPosition.right - wp.rcNormalPosition.left) >= 280 &&
                (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) >= 320) {
                score += 15;
            }
            if (score > c->bestScore) {
                c->bestScore = score;
                c->bestHwnd = hwnd;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return ctx.bestHwnd;
}

// 若应用为辅助托盘守护进程或快捷方式启动器（如 douyin_tray.exe / QQScLauncher.exe），映射到真正的主程序！
std::wstring ResolveLaunchableMainExe(const std::wstring& exePath) {
    if (exePath.empty()) return {};
    const std::filesystem::path p(exePath);
    const std::wstring fnLow = AppResolver::NormalizeLower(p.filename().wstring());
    if (fnLow == L"douyin_tray.exe" || fnLow == L"douyin_guard.exe" || fnLow == L"douyin_widget.exe") {
        const std::filesystem::path cand0 = p.parent_path() / L"douyin.exe";
        const std::filesystem::path cand1 = p.parent_path().parent_path() / L"douyin.exe";
        const std::filesystem::path cand2 = p.parent_path().parent_path().parent_path() / L"douyin.exe";
        std::error_code ec;
        if (std::filesystem::exists(cand0, ec)) return cand0.wstring();
        if (std::filesystem::exists(cand1, ec)) return cand1.wstring();
        if (std::filesystem::exists(cand2, ec)) return cand2.wstring();
        return {};
    }
    if (fnLow == L"qqsclauncher.exe" || fnLow == L"qqlauncher.exe") {
        const std::filesystem::path cand0 = p.parent_path() / L"QQ.exe";
        std::error_code ec;
        if (std::filesystem::exists(cand0, ec)) return cand0.wstring();
    }
    if (fnLow == L"steamwebhelper.exe") {
        const std::wstring steamMain = tray_wake::NormalizeSteamExePath(exePath);
        std::error_code ec;
        if (steamMain != exePath && std::filesystem::exists(steamMain, ec)) return steamMain;
    }
    if (fnLow == L"windhawk.exe") {
        const std::wstring whMain = tray_wake::NormalizeWindhawkExePath(exePath);
        std::error_code ec;
        if (whMain != exePath && std::filesystem::exists(whMain, ec)) return whMain;
    }
    if (fnLow == L"doubao.exe" || fnLow == L"doubaowork.exe") {
        const std::wstring dbMain = tray_wake::NormalizeDoubaoLauncherExePath(exePath);
        std::error_code ec;
        if (dbMain != exePath && std::filesystem::exists(dbMain, ec)) return dbMain;
    }
    if (const std::wstring main360 = tray_wake::Resolve360MainExeName(fnLow); !main360.empty()) {
        std::error_code ec;
        for (const auto& baseDir : {p.parent_path(), p.parent_path().parent_path(),
                                    p.parent_path().parent_path().parent_path()}) {
            if (baseDir.empty()) continue;
            const std::filesystem::path cand = baseDir / main360;
            if (std::filesystem::exists(cand, ec)) return cand.wstring();
        }
    }
    if (fnLow == L"qqpctray.exe") {
        std::error_code ec;
        for (const auto& baseDir : {p.parent_path(), p.parent_path().parent_path()}) {
            if (baseDir.empty()) continue;
            if (std::filesystem::exists(baseDir / L"QQPCTray.exe", ec)) {
                return (baseDir / L"QQPCTray.exe").wstring();
            }
            if (std::filesystem::exists(baseDir / L"QQPCMGR.exe", ec)) {
                return (baseDir / L"QQPCMGR.exe").wstring();
            }
        }
    }
    if (fnLow == L"hipstray.exe") {
        std::error_code ec;
        for (const auto& baseDir : {p.parent_path(), p.parent_path().parent_path()}) {
            if (baseDir.empty()) continue;
            if (std::filesystem::exists(baseDir / L"HipsMain.exe", ec)) {
                return (baseDir / L"HipsMain.exe").wstring();
            }
        }
    }
    if (fnLow == L"wpscloudsvr.exe" || fnLow == L"wpsupdate.exe" || fnLow == L"wpsnotify.exe") {
        std::error_code ec;
        for (const auto& baseDir : {p.parent_path(), p.parent_path().parent_path(),
                                    p.parent_path().parent_path().parent_path()}) {
            if (baseDir.empty()) continue;
            if (std::filesystem::exists(baseDir / L"ksolaunch.exe", ec)) {
                return (baseDir / L"ksolaunch.exe").wstring();
            }
            if (std::filesystem::exists(baseDir / L"wps.exe", ec)) {
                return (baseDir / L"wps.exe").wstring();
            }
        }
    }
    return exePath;
}

DWORD QueryProcessIntegrityLevel(HANDLE hProc) {
    if (!hProc) return 0;
    HANDLE hTok = nullptr;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &hTok) || !hTok) return 0;
    winrt::handle token{hTok};
    DWORD len = 0;
    GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD il = 0;
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
        if (GetTokenInformation(hTok, TokenIntegrityLevel, til, len, &len) && til->Label.Sid) {
            const DWORD subCnt = *GetSidSubAuthorityCount(til->Label.Sid);
            if (subCnt > 0) {
                il = *GetSidSubAuthority(til->Label.Sid, subCnt - 1);
            }
        }
    }
    return il;
}

// 通过标准桌面 Explorer COM 接口 (IShellWindows -> IShellDispatch2::ShellExecute) 以中完整性降权拉起应用，
// 完全避免 OpenProcessToken + DuplicateTokenEx + CreateProcessWithTokenW 触发杀软高危启发式误报！
bool TryShellDispatchExecuteViaExplorer(const std::wstring& target, const std::wstring& extraArgs,
                                        const std::wstring& workDir, const std::function<bool()>& confirm) {
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    struct ComScope {
        HRESULT hr = E_FAIL;
        ComScope() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
        ~ComScope() {
            if (SUCCEEDED(hr)) CoUninitialize();
        }
    } com;

    winrt::com_ptr<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                IID_PPV_ARGS(shellWindows.put()))) ||
        !shellWindows) {
        return false;
    }

    VARIANT vtLoc{};
    vtLoc.vt = VT_I4;
    vtLoc.lVal = CSIDL_DESKTOP;
    VARIANT vtEmpty{};
    vtEmpty.vt = VT_EMPTY;
    long desktopHwnd = 0;
    winrt::com_ptr<IDispatch> dispDesktop;
    if (FAILED(shellWindows->FindWindowSW(&vtLoc, &vtEmpty, SWC_DESKTOP, &desktopHwnd, SWFO_NEEDDISPATCH,
                                          dispDesktop.put())) ||
        !dispDesktop) {
        return false;
    }

    winrt::com_ptr<IServiceProvider> sp;
    if (FAILED(dispDesktop->QueryInterface(IID_PPV_ARGS(sp.put()))) || !sp) return false;

    winrt::com_ptr<IShellBrowser> browser;
    if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.put()))) || !browser) return false;

    winrt::com_ptr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(view.put())) || !view) return false;

    winrt::com_ptr<IDispatch> dispView;
    if (FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(dispView.put()))) || !dispView) return false;

    winrt::com_ptr<IShellFolderViewDual> folderView;
    if (FAILED(dispView->QueryInterface(IID_PPV_ARGS(folderView.put()))) || !folderView) return false;

    winrt::com_ptr<IDispatch> dispApp;
    if (FAILED(folderView->get_Application(dispApp.put())) || !dispApp) return false;

    winrt::com_ptr<IShellDispatch2> shellDisp;
    if (FAILED(dispApp->QueryInterface(IID_PPV_ARGS(shellDisp.put()))) || !shellDisp) return false;

    if (!confirm()) return false;
    BSTR bFile = SysAllocString(target.c_str());
    VARIANT vArgs{};
    vArgs.vt = VT_BSTR;
    vArgs.bstrVal = SysAllocString(extraArgs.c_str());
    VARIANT vDir{};
    vDir.vt = VT_BSTR;
    vDir.bstrVal = SysAllocString(workDir.c_str());
    VARIANT vOp{};
    vOp.vt = VT_BSTR;
    vOp.bstrVal = SysAllocString(L"open");
    VARIANT vShow{};
    vShow.vt = VT_I4;
    vShow.lVal = SW_SHOWNORMAL;

    const HRESULT hrExec = shellDisp->ShellExecute(bFile, vArgs, vDir, vOp, vShow);

    SysFreeString(bFile);
    VariantClear(&vArgs);
    VariantClear(&vDir);
    VariantClear(&vOp);
    return SUCCEEDED(hrExec);
#endif
}

// 使用与桌面 Shell (explorer.exe) 一致的完整性级别和正确安装目录拉起单实例应用
bool LaunchDeElevatedViaExplorerToken(const std::wstring& exePath, const std::wstring& extraArgs,
                                     const std::function<bool()>& confirm) {
    const std::wstring target = ResolveLaunchableMainExe(exePath);
    if (target.empty()) return false;
    const std::wstring workDir = Str::ParentDirectory(target);
    const std::wstring fullCmd =
        extraArgs.empty() ? (L"\"" + target + L"\"") : (L"\"" + target + L"\" " + extraArgs);

    HWND shellHwnd = GetShellWindow();
    DWORD shellPid = 0;
    if (shellHwnd) GetWindowThreadProcessId(shellHwnd, &shellPid);
    // Choose one normal launch path. Never fall through from a lower-
    // integrity shell's rejection to a privileged copy of this process.
    const DWORD selfIl = QueryProcessIntegrityLevel(GetCurrentProcess());
    if (!selfIl) return false;
    if (selfIl > SECURITY_MANDATORY_MEDIUM_RID) {
        winrt::handle shell{shellPid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid) : nullptr};
        if (!shell) return false;
        const DWORD shellIl = QueryProcessIntegrityLevel(shell.get());
        if (!shellIl || shellIl > SECURITY_MANDATORY_MEDIUM_RID) return false;
        return TryShellDispatchExecuteViaExplorer(target, extraArgs, workDir, confirm);
    }

    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring cmd = fullCmd;
    if (!confirm()) return false;
    if (CreateProcessW(target.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                       workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }

    return false;
}

// Resolve a single existing accessibility object. Do not show or modify
// Explorer's windows, use a screen coordinate, or synthesize mouse input.
// The shell can have more privileges than the sender. Never use it as a
// way around a denied target, even if no callback HWND was discovered.
bool TrayCanProxy(const BackgroundTrayApp& app) {
    if ((app.mainHwnd && Launcher::IsElevatedWindow(app.mainHwnd)) ||
        (app.trayCallbackHwnd && Launcher::IsElevatedWindow(app.trayCallbackHwnd))) return false;
    const auto allowed = [](DWORD pid) {
        winrt::handle held{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
        if (!held) return false;
        const DWORD sender = QueryProcessIntegrityLevel(GetCurrentProcess());
        const DWORD target = QueryProcessIntegrityLevel(held.get());
        return sender && target && target <= sender;
    };
    return allowed(app.pid) && (!app.callbackProof || app.callbackProof.pid == app.pid ||
                                allowed(app.callbackProof.pid));
}

bool InvokeKnownTrayObject(const BackgroundTrayApp& app, bool contextMenu,
                           const std::function<bool()>& current,
                           const std::function<bool()>& beforeInvoke = {}) {
    if ((app.name.empty() && app.tooltip.empty()) || !current()) return false;
    const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    const auto shell = Launcher::CurrentWindowKey(GetShellWindow());
    const auto trayKey = Launcher::CurrentWindowKey(tray);
    if (!shell || !trayKey || shell.pid != trayKey.pid) return false;
    winrt::com_ptr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(uia.put()))) || !uia) return false;

    VARIANT v{};
    v.vt = VT_I4;
    winrt::com_ptr<IUIAutomationCondition> button, list, condition;
    v.lVal = UIA_ButtonControlTypeId;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, button.put()))) return false;
    v.lVal = UIA_ListItemControlTypeId;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, list.put()))) return false;
    if (FAILED(uia->CreateOrCondition(button.get(), list.get(), condition.put()))) return false;

    auto read = [](IUIAutomationElement* el, auto method) {
        BSTR value = nullptr;
        const HRESULT hr = (el->*method)(&value);
        std::wstring text;
        if (SUCCEEDED(hr) && value) text.assign(value, SysStringLen(value));
        SysFreeString(value);
        return text;
    };
    auto score = [&](IUIAutomationElement* el, bool trayContainer) {
        int pid = 0;
        BOOL enabled = FALSE;
        if (FAILED(el->get_CurrentProcessId(&pid)) || static_cast<DWORD>(pid) != shell.pid ||
            FAILED(el->get_CurrentIsEnabled(&enabled)) || !enabled) return 0;
        const auto label = read(el, &IUIAutomationElement::get_CurrentName);
        int rank = activation_tray::LabelScore(label, app.name, app.tooltip);
        if (!rank && !app.name.empty() && label.size() > app.name.size() &&
            _wcsnicmp(label.c_str(), app.name.c_str(), app.name.size()) == 0) {
            const wchar_t sep = label[app.name.size()];
            if (sep == L' ' || sep == L'-' || sep == L'\u2014' || sep == L':' || sep == L'\uFF1A' ||
                sep == L'(' || sep == L'\uFF08' || sep == L'\n' || sep == L'\r') {
                rank = 1;
            }
        }
        if (!rank) return 0;
        const auto id = read(el, &IUIAutomationElement::get_CurrentAutomationId);
        const auto cls = read(el, &IUIAutomationElement::get_CurrentClassName);
        return activation_tray::AllowedSurface(trayContainer, id, cls) ? rank : 0;
    };
    activation_tray::Selection choice;
    winrt::com_ptr<IUIAutomationElement> best;
    activation_policy::WindowKey saved;
    HWND container = nullptr;
    int selectedRank = 0;
    const HWND roots[]{FindWindowExW(tray, nullptr, L"TrayNotifyWnd", nullptr),
                       FindWindowW(L"NotifyIconOverflowWindow", nullptr),
                       FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr), tray};
    for (HWND root : roots) {
        if (!root) continue;
        const auto key = Launcher::CurrentWindowKey(root);
        if (!key || key.pid != shell.pid || !current()) return false;
        winrt::com_ptr<IUIAutomationElement> element;
        if (FAILED(uia->ElementFromHandle(root, element.put())) || !element) continue;
        winrt::com_ptr<IUIAutomationElementArray> items;
        if (FAILED(element->FindAll(TreeScope_Descendants, condition.get(), items.put())) || !items) continue;
        int count = 0;
        if (FAILED(items->get_Length(&count)) || count < 0 || count > 512) return false;
        for (int i = 0; i < count; ++i) {
            if (!current()) return false;
            winrt::com_ptr<IUIAutomationElement> item;
            if (FAILED(items->GetElement(i, item.put())) || !item) continue;
            const int rank = score(item.get(), root != tray);
            if (rank <= 0) continue;
            BOOL same = FALSE;
            if (best && FAILED(uia->CompareElements(best.get(), item.get(), &same))) return false;
            if (choice.Consider(rank, same != FALSE)) {
                best = item;
                container = root;
                saved = key;
                selectedRank = rank;
            }
        }
    }
    if (!choice.Unique() || !best) return false;
    auto verified = [&] {
        return current() && activation_policy::Same(saved, Launcher::CurrentWindowKey(container)) &&
               activation_policy::Same(trayKey, Launcher::CurrentWindowKey(tray)) &&
               score(best.get(), container != tray) == selectedRank && current();
    };
    if (contextMenu) {
        auto provider = best.try_as<IUIAutomationElement3>();
        return provider && verified() && (!beforeInvoke || beforeInvoke()) &&
               SUCCEEDED(provider->ShowContextMenu());
    }
    winrt::com_ptr<IUIAutomationInvokePattern> invoke;
    return SUCCEEDED(best->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(invoke.put()))) &&
           invoke && verified() && (!beforeInvoke || beforeInvoke()) && SUCCEEDED(invoke->Invoke());
}


}  // namespace

IconBitmap TrayBridge::MakeMonochromeMenuIcon(const IconBitmap& src, bool pureWhite) {
    if (src.Empty() || src.width <= 0 || src.height <= 0) return {};

    const int w = src.width;
    const int h = src.height;
    const size_t total = static_cast<size_t>(w) * h;

    size_t opaqueCount = 0;
    double borderR = 0.0, borderG = 0.0, borderB = 0.0;
    size_t borderSamples = 0;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            const uint8_t a = src.bgra[idx + 3];
            if (a > 40) {
                ++opaqueCount;
                const float nx = std::fabs((x + 0.5f) / w - 0.5f) * 2.0f;
                const float ny = std::fabs((y + 0.5f) / h - 0.5f) * 2.0f;
                const float edgeDist = std::max(nx, ny);
                if (edgeDist >= 0.62f && edgeDist <= 0.84f && a > 180) {
                    const float invA = 255.0f / static_cast<float>(a);
                    borderB += src.bgra[idx + 0] * invA;
                    borderG += src.bgra[idx + 1] * invA;
                    borderR += src.bgra[idx + 2] * invA;
                    ++borderSamples;
                }
            }
        }
    }

    const float coverage = static_cast<float>(opaqueCount) / static_cast<float>(total);
    const bool solidPlateIcon = (coverage > 0.64f && borderSamples > 8);
    const float bgR = solidPlateIcon ? static_cast<float>(borderR / borderSamples) : 0.0f;
    const float bgG = solidPlateIcon ? static_cast<float>(borderG / borderSamples) : 0.0f;
    const float bgB = solidPlateIcon ? static_cast<float>(borderB / borderSamples) : 0.0f;

    const uint8_t fgR = pureWhite ? 250 : 24;
    const uint8_t fgG = pureWhite ? 251 : 25;
    const uint8_t fgB = pureWhite ? 255 : 30;

    IconBitmap out;
    out.width = w;
    out.height = h;
    out.bgra.resize(total * 4, 0);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            const uint8_t a = src.bgra[idx + 3];
            if (a < 12) continue;

            float maskAlpha = 0.0f;
            if (!solidPlateIcon) {
                maskAlpha = (static_cast<float>(a) / 255.0f) * 0.96f;
            } else {
                const float invA = 255.0f / static_cast<float>(std::max<uint8_t>(a, 1));
                const float r = src.bgra[idx + 2] * invA;
                const float g = src.bgra[idx + 1] * invA;
                const float b = src.bgra[idx + 0] * invA;
                const float colorDist =
                    std::sqrt((r - bgR) * (r - bgR) + (g - bgG) * (g - bgG) + (b - bgB) * (b - bgB)) /
                    255.0f;

                bool isRim = false;
                if (x > 1 && x + 2 < w && y > 1 && y + 2 < h && a > 140) {
                    const uint8_t aL = src.bgra[(static_cast<size_t>(y) * w + (x - 2)) * 4 + 3];
                    const uint8_t aR = src.bgra[(static_cast<size_t>(y) * w + (x + 2)) * 4 + 3];
                    const uint8_t aU = src.bgra[(static_cast<size_t>(y - 2) * w + x) * 4 + 3];
                    const uint8_t aD = src.bgra[(static_cast<size_t>(y + 2) * w + x) * 4 + 3];
                    if (aL < 60 || aR < 60 || aU < 60 || aD < 60) isRim = true;
                }

                const float glyphAlpha = mathx::Clamp((colorDist - 0.14f) * 2.6f, 0.0f, 1.0f);
                maskAlpha = isRim ? std::max(glyphAlpha, 0.78f * (a / 255.0f))
                                  : (glyphAlpha * (a / 255.0f));
            }

            const uint8_t outA = static_cast<uint8_t>(std::lround(mathx::Clamp(maskAlpha, 0.0f, 1.0f) * 255.0f));
            if (outA == 0) continue;
            out.bgra[idx + 0] = static_cast<uint8_t>((static_cast<int>(fgB) * outA) / 255);
            out.bgra[idx + 1] = static_cast<uint8_t>((static_cast<int>(fgG) * outA) / 255);
            out.bgra[idx + 2] = static_cast<uint8_t>((static_cast<int>(fgR) * outA) / 255);
            out.bgra[idx + 3] = outA;
        }
    }
    return out;
}

// 当某托盘应用的 exe 图标提取失败或为全白占位块时，生成精致的蓝灰圆角回退徽章，绝不把真实托盘软件静默丢弃！
IconBitmap RenderGenericTrayFallbackIcon(const std::wstring& appName, int sizePx) {
    IconBitmap out;
    out.width = sizePx;
    out.height = sizePx;
    out.bgra.assign(static_cast<size_t>(sizePx) * sizePx * 4, 0);
    // 根据名称确定柔和的 macOS 风格渐变色相
    uint32_t h = 2166136261u;
    for (wchar_t ch : appName) {
        h ^= static_cast<uint32_t>(ch);
        h *= 16777619u;
    }
    static constexpr uint8_t kPal[][3] = {
        {64, 156, 255},  {88, 196, 132}, {154, 118, 255},
        {255, 148, 72},  {64, 198, 214}, {238, 108, 156},
    };
    const auto& rgb = kPal[h % std::size(kPal)];
    const float half = sizePx * 0.5f;
    const float pad = sizePx * 0.08f;
    const float boxHalf = half - pad;
    const float rad = sizePx * 0.24f;
    for (int y = 0; y < sizePx; ++y) {
        for (int x = 0; x < sizePx; ++x) {
            const float dx = std::fabs(x + 0.5f - half) - (boxHalf - rad);
            const float dy = std::fabs(y + 0.5f - half) - (boxHalf - rad);
            const float ox = std::max(dx, 0.0f);
            const float oy = std::max(dy, 0.0f);
            const float sdf = std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - rad;
            const float cov = mathx::Clamp(0.5f - sdf, 0.0f, 1.0f);
            if (cov <= 0.001f) continue;
            // 中间画一个精致的洁白圆点/环状标识
            const float distC = std::hypot(x + 0.5f - half, y + 0.5f - half);
            const float ringCov = mathx::Clamp(1.0f - std::fabs(distC - sizePx * 0.19f) / (sizePx * 0.055f), 0.0f, 1.0f);
            const float grad = 1.0f - 0.18f * (static_cast<float>(y) / static_cast<float>(sizePx));
            const float r = std::clamp(rgb[0] * grad * (1.0f - ringCov * 0.85f) + 255.0f * (ringCov * 0.85f), 0.0f, 255.0f);
            const float g = std::clamp(rgb[1] * grad * (1.0f - ringCov * 0.85f) + 255.0f * (ringCov * 0.85f), 0.0f, 255.0f);
            const float b = std::clamp(rgb[2] * grad * (1.0f - ringCov * 0.85f) + 255.0f * (ringCov * 0.85f), 0.0f, 255.0f);
            const auto a = static_cast<uint8_t>(std::lround(cov * 255.0f));
            const size_t idx = (static_cast<size_t>(y) * sizePx + x) * 4;
            out.bgra[idx + 0] = static_cast<uint8_t>((static_cast<int>(b) * a) / 255);
            out.bgra[idx + 1] = static_cast<uint8_t>((static_cast<int>(g) * a) / 255);
            out.bgra[idx + 2] = static_cast<uint8_t>((static_cast<int>(r) * a) / 255);
            out.bgra[idx + 3] = a;
        }
    }
    return out;
}

bool IsMultiProcNonTrayBrowser(const std::wstring& fileNameLower) {
    return fileNameLower == L"chrome.exe" || fileNameLower == L"msedge.exe" ||
           fileNameLower == L"firefox.exe" || fileNameLower == L"brave.exe" ||
           fileNameLower == L"opera.exe" || fileNameLower == L"code.exe" ||
           fileNameLower == L"windowsterminal.exe" || fileNameLower == L"cmd.exe" ||
           fileNameLower == L"powershell.exe" || fileNameLower == L"pwsh.exe" ||
           fileNameLower == L"explorer.exe";
}

bool ProcessGroupHasVisibleRegularWindow(const std::vector<DWORD>& pids) {
    if (pids.empty()) return false;
    struct VisCtx {
        const std::vector<DWORD>* pids = nullptr;
        bool hasVisible = false;
    } ctx{&pids, false};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<VisCtx*>(lp);
            if (!IsWindowVisible(hwnd)) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (std::find(c->pids->begin(), c->pids->end(), pid) == c->pids->end()) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;
            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
                return TRUE;
            }
            RECT rc{};
            if (GetWindowRect(hwnd, &rc) && (rc.right - rc.left) >= 160 && (rc.bottom - rc.top) >= 100) {
                c->hasVisible = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.hasVisible;
}

// 单次亚毫秒扫描当前会话内拥有任意存活窗口（含 HWND_MESSAGE 隐藏消息宿主窗，排除纯 IME/GDI+ 壳窗口）的 PID 集合：
// 用于精准放行注册在 NotifyIconSettings 中但位于 Win11 折叠溢出区 (IsPromoted==0) 的真实后台应用（如 Tauri/Flutter/Electron/自定义类），
// 同时杜绝零窗口后台守护服务残留上榜！
std::unordered_set<DWORD> CollectPidsWithAnyLiveSessionWindow() {
    std::unordered_set<DWORD> pids;
    auto recordHwnd = [&](HWND h) {
        if (!h || !IsWindow(h)) return;
        wchar_t cls[96]{};
        GetClassNameW(h, cls, ARRAYSIZE(cls));
        if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0 ||
            wcsncmp(cls, L"GDI+ Hook", 9) == 0) {
            return;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid > 4) pids.insert(pid);
    };
    HWND msgChild = nullptr;
    while ((msgChild = FindWindowExW(HWND_MESSAGE, msgChild, nullptr, nullptr)) != nullptr) {
        recordHwnd(msgChild);
    }
    struct LiveWinCtx {
        std::unordered_set<DWORD>* out = nullptr;
    } ctx{&pids};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            if (!h || !IsWindow(h)) return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, ARRAYSIZE(cls));
            if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0 ||
                wcsncmp(cls, L"GDI+ Hook", 9) == 0) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid > 4) reinterpret_cast<LiveWinCtx*>(lp)->out->insert(pid);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return pids;
}

std::vector<BackgroundTrayApp> TrayBridge::EnumerateBackgroundApps(size_t maxCount, bool forceRefresh) {
    struct ProcGroup {
        DWORD primaryPid = 0;
        std::vector<DWORD> pids;
        std::wstring exePath;
        std::wstring nameLower;
    };
    std::unordered_map<std::wstring, ProcGroup> runningByPath;
    std::unordered_map<std::wstring, ProcGroup> runningByName;
    std::unordered_map<DWORD, std::wstring> pidToExePath;
    std::unordered_map<DWORD, std::wstring> pidToNameLower;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID <= 4) continue;
                const std::wstring nameLower = AppResolver::NormalizeLower(pe.szExeFile);
                if (IsSystemNoiseProcess(nameLower)) continue;

                std::wstring fullPath = workarea_logic::QueryProcessImagePathSafe(pe.th32ProcessID);
                if (!fullPath.empty() && fullPath.find_first_of(L"\\/") == std::wstring::npos) {
                    fullPath.clear();
                }

                if (!fullPath.empty()) {
                    const std::wstring pathLower = AppResolver::NormalizeLower(fullPath);
                    if (pathLower.find(L"\\windows\\system32\\") != std::wstring::npos ||
                        pathLower.find(L"\\windows\\syswow64\\") != std::wstring::npos ||
                        pathLower.find(L"\\windows\\systemapps\\") != std::wstring::npos ||
                        pathLower.find(L"\\windows\\immersivecontrolpanel\\") != std::wstring::npos) {
                        continue;
                    }
                    pidToExePath[pe.th32ProcessID] = fullPath;
                    auto& pgPath = runningByPath[pathLower];
                    if (pgPath.primaryPid == 0) {
                        pgPath.primaryPid = pe.th32ProcessID;
                        pgPath.exePath = fullPath;
                        pgPath.nameLower = nameLower;
                    }
                    pgPath.pids.push_back(pe.th32ProcessID);
                }

                pidToNameLower[pe.th32ProcessID] = nameLower;
                auto& pgName = runningByName[nameLower];
                if (pgName.primaryPid == 0) {
                    pgName.primaryPid = pe.th32ProcessID;
                    pgName.nameLower = nameLower;
                }
                if (pgName.exePath.empty() && !fullPath.empty()) {
                    pgName.exePath = fullPath;
                }
                pgName.pids.push_back(pe.th32ProcessID);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    auto mergeGroupPids = [](ProcGroup& dst, const ProcGroup& src) {
        for (DWORD p : src.pids) {
            if (std::find(dst.pids.begin(), dst.pids.end(), p) == dst.pids.end()) {
                dst.pids.push_back(p);
            }
        }
    };
    auto mergeFamily = [&](const wchar_t* a, const wchar_t* b) {
        auto itA = runningByName.find(a);
        auto itB = runningByName.find(b);
        if (itA == runningByName.end() || itB == runningByName.end()) return;
        const bool compat = (itA->second.exePath.empty() || itB->second.exePath.empty())
                                ? true
                                : activation_tray::CompatibleImage(itA->second.exePath, itB->second.exePath);
        if (!compat) return;
        mergeGroupPids(itA->second, itB->second);
        mergeGroupPids(itB->second, itA->second);
        if (!itA->second.exePath.empty() && !itB->second.exePath.empty()) {
            const std::wstring pathA = AppResolver::NormalizeLower(itA->second.exePath);
            const std::wstring pathB = AppResolver::NormalizeLower(itB->second.exePath);
            auto pA = runningByPath.find(pathA);
            auto pB = runningByPath.find(pathB);
            if (pA != runningByPath.end() && pB != runningByPath.end()) {
                mergeGroupPids(pA->second, pB->second);
                mergeGroupPids(pB->second, pA->second);
            }
        }
    };
    mergeFamily(L"weixin.exe", L"wechat.exe");
    mergeFamily(L"douyin_tray.exe", L"douyin.exe");
    mergeFamily(L"steam.exe", L"steamwebhelper.exe");
    mergeFamily(L"aliworkbench.exe", L"qianniu.exe");
    mergeFamily(L"aliworkbench.exe", L"aliim.exe");
    mergeFamily(L"geminiapplauncher.exe", L"gemini.exe");
    mergeFamily(L"listary.exe", L"listaryservice.exe");

    // 实时采集系统内真正存活的托盘回调窗口与会话存活窗口属主集合（零跨进程侵入、亚毫秒完成）
    const auto liveTrayWindows = CollectLiveTrayCallbackWindows();
    const auto& liveTrayPresencePids = liveTrayWindows.presencePids;
    const auto& liveTrayCallbackByPid = liveTrayWindows.protocolByPid;
    const auto pidsWithLiveWindow = CollectPidsWithAnyLiveSessionWindow();
    auto groupHasLiveTrayCallback = [&](const ProcGroup& pg, HWND* outCb = nullptr) -> bool {
        if (outCb) *outCb = nullptr;
        bool hasPresence = false;
        for (DWORD p : pg.pids) {
            auto it = liveTrayCallbackByPid.find(p);
            if (it != liveTrayCallbackByPid.end()) {
                if (outCb) *outCb = it->second;
                return true;
            }
            if (liveTrayPresencePids.contains(p)) hasPresence = true;
        }
        return hasPresence;
    };
    auto groupOwnsAnyLiveWindow = [&](const ProcGroup& pg) -> bool {
        for (DWORD p : pg.pids) {
            if (pidsWithLiveWindow.find(p) != pidsWithLiveWindow.end()) return true;
        }
        return false;
    };

    // 低频（8秒缓存）枚举原生托盘与溢出区按钮名称（覆盖 TrayNotifyWnd / NotifyIconOverflowWindow / TopLevelWindowForOverflowXamlIsland），
    // 由于 UIA 仅向 explorer.exe 的托盘容器读取按钮 Name，不会向微信/CEF 主窗口发 WM_GETOBJECT，同时保证自定义托盘软件 100% 同步显示！
    static std::mutex s_uiaCacheMutex;
    static ULONGLONG s_lastUiaTickMs = 0;
    static std::vector<TrayIconEntry> s_cachedUiaIcons;
    std::vector<TrayIconEntry> uiaIconsSnapshot;
    {
        std::lock_guard<std::mutex> ulk(s_uiaCacheMutex);
        const ULONGLONG nowTick = GetTickCount64();
        if (forceRefresh || s_cachedUiaIcons.empty() || nowTick - s_lastUiaTickMs >= 3000) {
            s_lastUiaTickMs = nowTick;
            s_cachedUiaIcons = EnumerateTrayIcons();
        }
        uiaIconsSnapshot = s_cachedUiaIcons;
    }

    std::vector<BackgroundTrayApp> result;
    std::unordered_set<std::wstring> seenKeys;
    std::unordered_set<std::wstring> seenPinKeys;
    std::unordered_set<std::wstring> seenFriendlyNames;

    auto populateAppIcons = [&](BackgroundTrayApp& app, const std::wstring& cacheKey,
                                const std::wstring& resolvedExe, bool isWeChat,
                                const std::vector<uint8_t>& iconSnapPng) -> bool {
        const bool isClash = (app.pinKey == L"clash-verge" || app.pinKey == L"clash" ||
                              app.pinKey == L"flclash" || app.pinKey == L"mihomo-party");
        const bool isV2ray = (app.pinKey == L"v2rayn");
        app.proxyActive = (isClash || isV2ray) ? QueryLiveProxyActiveState(app.pinKey, app.exePath) : false;

        const uint64_t snapHash =
            !iconSnapPng.empty() ? ComputeByteHash64(iconSnapPng.data(), iconSnapPng.size()) : 0;

        std::lock_guard<std::mutex> lock(g_iconCacheMutex);
        auto cIt = g_bgIconCache.find(cacheKey);
        uint64_t nextRevision = 1;
        const bool snapChanged =
            (cIt != g_bgIconCache.end() && snapHash != 0 && cIt->second.snapHash != snapHash);
        const bool retryFallback =
            (cIt != g_bgIconCache.end() && cIt->second.isGenericFallback &&
             (snapHash != 0 || (app.mainHwnd && IsWindow(app.mainHwnd))));
        if (cIt != g_bgIconCache.end() && (cIt->second.color.Empty() || snapChanged || retryFallback)) {
            nextRevision = cIt->second.revision + 1;
            g_bgIconCache.erase(cIt);
            cIt = g_bgIconCache.end();
        }
        if (cIt == g_bgIconCache.end()) {
            constexpr size_t kMaxBgIconCacheEntries = 256;
            if (g_bgIconCache.size() >= kMaxBgIconCacheEntries) {
                auto oldest = g_bgIconCache.begin();
                for (auto it = g_bgIconCache.begin(); it != g_bgIconCache.end(); ++it) {
                    if (it->second.lastUsedTick < oldest->second.lastUsedTick) {
                        oldest = it;
                    }
                }
                if (oldest != g_bgIconCache.end()) g_bgIconCache.erase(oldest);
            }
            CachedBgIcon ci;
            ci.snapHash = snapHash;
            ci.revision = nextRevision;
            ci.lastUsedTick = GetTickCount64();

            auto isUsableTrayBmp = [](const IconBitmap& b) -> bool {
                return !b.Empty() && !IsSolidWhitePlaceholderIcon(b) &&
                       !IconExtractor::IsDefaultStockApplicationIcon(b);
            };

            // 需求 7 核心修复：禁用 ExtractForWindow 退化回 SIID_APPLICATION 默认蓝框图标，
            // 使真正有效的 NotifyIconSettings PNG 快照、回调窗口 HICON 与同目录主程序图标回退通道全面恢复生效！
            if (!resolvedExe.empty()) {
                ci.color = IconExtractor::ExtractForWindow(app.mainHwnd, resolvedExe, L"", 64, false);
            } else if (app.mainHwnd) {
                ci.color = IconExtractor::ExtractForWindow(app.mainHwnd, L"", L"", 64, false);
            }
            if (!isUsableTrayBmp(ci.color) && !resolvedExe.empty()) {
                const std::wstring mainExe = ResolveLaunchableMainExe(resolvedExe);
                if (!mainExe.empty() && _wcsicmp(mainExe.c_str(), resolvedExe.c_str()) != 0) {
                    IconBitmap mainBmp = IconExtractor::ExtractForWindow(app.mainHwnd, mainExe, L"", 64, false);
                    if (isUsableTrayBmp(mainBmp)) {
                        ci.color = std::move(mainBmp);
                    }
                }
            }
            if (!isUsableTrayBmp(ci.color) && !iconSnapPng.empty()) {
                int rawW = 0, rawH = 0;
                IconBitmap snapBmp = DecodePngIconSnapshot(iconSnapPng.data(),
                                                           static_cast<DWORD>(iconSnapPng.size()), 64,
                                                           &rawW, &rawH);
                if (isUsableTrayBmp(snapBmp) && !IsLowQualityGrayscaleSnapshot(snapBmp, rawW, rawH)) {
                    ci.color = std::move(snapBmp);
                } else if (ci.color.Empty() && isUsableTrayBmp(snapBmp)) {
                    ci.color = std::move(snapBmp);
                }
            }
            if (!isUsableTrayBmp(ci.color) && app.trayCallbackHwnd && IsWindow(app.trayCallbackHwnd)) {
                HICON cbIcon = reinterpret_cast<HICON>(GetClassLongPtrW(app.trayCallbackHwnd, GCLP_HICONSM));
                if (!cbIcon) cbIcon = reinterpret_cast<HICON>(GetClassLongPtrW(app.trayCallbackHwnd, GCLP_HICON));
                if (cbIcon) {
                    IconBitmap cbBmp = IconExtractor::FromHIcon(cbIcon, 64);
                    if (!cbBmp.Empty()) {
                        IconExtractor::NormalizeOpticalSize(cbBmp, 64);
                        if (isUsableTrayBmp(cbBmp)) {
                            ci.color = std::move(cbBmp);
                        }
                    }
                }
            }
            if (isWeChat && !isUsableTrayBmp(ci.color)) {
                ci.color = RenderWeChatFallbackColorIcon(64);
            }
            if (!isUsableTrayBmp(ci.color)) {
                ci.color = RenderGenericTrayFallbackIcon(app.name, 64);
                ci.isGenericFallback = true;
            }
            ci.monoWhite = MakeMonochromeMenuIcon(ci.color, true);
            ci.monoDark = MakeMonochromeMenuIcon(ci.color, false);
            cIt = g_bgIconCache.emplace(cacheKey, std::move(ci)).first;
        } else {
            cIt->second.lastUsedTick = GetTickCount64();
        }

        if (cIt->second.color.Empty()) {
            return false;
        }

        const uint64_t rawColorPixelHash =
            ComputeByteHash64(cIt->second.color.bgra.data(), cIt->second.color.bgra.size());
        if (app.proxyActive && (isClash || isV2ray)) {
            app.colorIcon = RecolorProxyTrayIcon(cIt->second.color, /*isOrange=*/isClash);
        } else {
            app.colorIcon = cIt->second.color;
        }
        app.monoWhiteIcon = cIt->second.monoWhite;
        app.monoDarkIcon = cIt->second.monoDark;
        const uint64_t baseRev = ((cIt->second.snapHash != 0) ? cIt->second.snapHash : rawColorPixelHash) ^
                                 (cIt->second.revision * 0x9E3779B97F4A7C15ULL);
        app.iconRevision = (baseRev << 2) | (app.proxyActive ? (isClash ? 2ULL : 1ULL) : 0ULL);
        return true;
    };

    // 专项支持：千牛 (AliWorkbench.exe / Qianniu.exe / AliIM.exe) 多账号同时登录独立托盘项（BUG-17 根治）！
    // 千牛单账号在线时往往同时运行 AliWorkbench.exe（工作台 PID 1）与 AliIM.exe/附属宿主（旺旺接待中心 PID 2），
    // 必须按 tray_wake::ExtractQianniuAccountKey(title) 跨 PID 合并同一账号并聚合全部关联 PID + 真实托盘回调句柄，
    // 确保登录 2 个账号严格只显示 2 个图标（不再裂变为 4 个），且单开/双开均可精准点击唤起！
    {
        std::unordered_set<DWORD> qnPids;
        std::unordered_set<DWORD> qnWorkbenchPids;
        std::wstring qnExePath;
        for (const wchar_t* qnName : {L"aliworkbench.exe", L"qianniu.exe", L"aliim.exe"}) {
            auto it = runningByName.find(qnName);
            if (it != runningByName.end()) {
                const bool isWb = (wcscmp(qnName, L"aliim.exe") != 0);
                if (isWb && qnExePath.empty() && !it->second.exePath.empty()) qnExePath = it->second.exePath;
                for (DWORD p : it->second.pids) {
                    qnPids.insert(p);
                    if (isWb) qnWorkbenchPids.insert(p);
                }
            }
        }
        if (qnExePath.empty()) {
            if (auto itIm = runningByName.find(L"aliim.exe"); itIm != runningByName.end()) {
                qnExePath = itIm->second.exePath;
            }
        }
        if (!qnPids.empty()) {
            struct QnAccountWin {
                HWND hwnd = nullptr;
                DWORD pid = 0;
                std::vector<DWORD> pids;
                std::wstring title;
                std::wstring accountKey;
                int score = 0;
            };
            struct QnEnumCtx {
                const std::unordered_set<DWORD>* pids = nullptr;
                const std::unordered_set<DWORD>* workbenchPids = nullptr;
                std::vector<QnAccountWin> accounts;
            } qnCtx{&qnPids, &qnWorkbenchPids, {}};

            EnumWindows(
                [](HWND hwnd, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<QnEnumCtx*>(lp);
                    if (!IsWindow(hwnd)) return TRUE;
                    DWORD pid = 0;
                    GetWindowThreadProcessId(hwnd, &pid);
                    if (pid == 0 || c->pids->find(pid) == c->pids->end()) return TRUE;
                    if (IsBogusHelperWindow(hwnd, L"aliworkbench.exe", /*requireMainSizeWhenHidden=*/true)) {
                        return TRUE;
                    }
                    wchar_t cls[96]{};
                    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
                    wchar_t title[192]{};
                    InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
                    if (!title[0]) return TRUE;
                    if (wcsstr(title, L"登录") != nullptr || wcsstr(title, L"设置") != nullptr ||
                        wcsstr(title, L"更新") != nullptr) {
                        return TRUE;
                    }
                    const bool looksMain =
                        (wcscmp(cls, L"StandardFrame") == 0 || wcsstr(title, L"千牛") != nullptr ||
                         wcsstr(title, L"工作台") != nullptr || wcsstr(title, L"接待") != nullptr ||
                         wcsstr(title, L"旺旺") != nullptr || wcsncmp(cls, L"Chrome_WidgetWin_", 17) == 0 ||
                         wcsncmp(cls, L"Qt", 2) == 0);
                    if (!looksMain) return TRUE;
                    std::wstring acctKey = tray_wake::ExtractQianniuAccountKey(title);
                    if (acctKey.empty()) {
                        acctKey = L"pid#" + std::to_wstring(pid);
                    }
                    int score = 0;
                    if (c->workbenchPids && c->workbenchPids->count(pid) > 0) score += 75;
                    if (wcscmp(cls, L"StandardFrame") == 0) score += 100;
                    if (IsWindowVisible(hwnd)) score += 60;
                    if (wcsstr(title, L"工作台") != nullptr) score += 45;
                    else if (wcsstr(title, L"千牛") != nullptr) score += 25;
                    WINDOWPLACEMENT wp{sizeof(wp)};
                    RECT rc{};
                    if (GetWindowPlacement(hwnd, &wp)) {
                        rc = wp.rcNormalPosition;
                    } else {
                        GetWindowRect(hwnd, &rc);
                    }
                    const int w = std::max(0, static_cast<int>(rc.right - rc.left));
                    const int h = std::max(0, static_cast<int>(rc.bottom - rc.top));
                    score += std::min(50, (w * h) / 40000);

                    // 核心去重：同一账号标识 (accountKey) 或同一 PID 严格归并为唯一千牛账号，并聚合其所有关联进程 PID！
                    for (auto& existing : c->accounts) {
                        const bool sameAccount =
                            (existing.hwnd == hwnd) || (existing.pid == pid) ||
                            (!acctKey.empty() && existing.accountKey == acctKey);
                        if (sameAccount) {
                            if (std::find(existing.pids.begin(), existing.pids.end(), pid) == existing.pids.end()) {
                                existing.pids.push_back(pid);
                            }
                            if (score > existing.score) {
                                auto mergedPids = std::move(existing.pids);
                                existing = {hwnd, pid, std::move(mergedPids), title, acctKey, score};
                            }
                            return TRUE;
                        }
                    }
                    c->accounts.push_back({hwnd, pid, {pid}, title, acctKey, score});
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&qnCtx));

            // 无论单账号还是多账号，一律屏蔽附属 aliim.exe 再次在下方扫描中独立冒出第 2 个重复千牛/旺旺托盘图标！
            seenPinKeys.insert(L"aliim");
            for (const auto& [imPid, imExe] : pidToExePath) {
                if (AppResolver::NormalizeLower(std::filesystem::path(imExe).filename().wstring()) == L"aliim.exe") {
                    seenKeys.insert(AppResolver::NormalizeLower(imExe));
                }
            }

            if (!qnCtx.accounts.empty()) {
                // 先移除 NotifyIconSettings 阶段可能已推入的旧千牛/旺旺散装项，统一由已校验存活窗口的账号列表接管！
                result.erase(
                    std::remove_if(result.begin(), result.end(),
                                   [](const BackgroundTrayApp& item) {
                                       return item.pinKey == L"aliworkbench" || item.pinKey == L"qianniu" ||
                                              item.pinKey == L"aliim" || item.pinKey == L"wangwang" ||
                                              item.pinKey.rfind(L"aliworkbench#", 0) == 0;
                                   }),
                    result.end());
                seenPinKeys.insert(L"aliworkbench");
                seenPinKeys.insert(L"qianniu");
                if (!qnExePath.empty()) seenKeys.insert(AppResolver::NormalizeLower(qnExePath));

                const bool multiAccounts = (qnCtx.accounts.size() >= 2);
                for (const auto& acct : qnCtx.accounts) {
                    if (result.size() >= maxCount) break;
                    BackgroundTrayApp app;
                    DWORD primaryPid = acct.pid;
                    for (DWORD candP : acct.pids) {
                        if (qnWorkbenchPids.count(candP) > 0) {
                            primaryPid = candP;
                            break;
                        }
                    }
                    const auto itP = pidToExePath.find(primaryPid);
                    app.exePath = (itP != pidToExePath.end() && !itP->second.empty())
                                      ? itP->second
                                      : (!qnExePath.empty() ? qnExePath : L"AliWorkbench.exe");
                    app.pid = primaryPid;
                    app.pids = acct.pids;
                    if (! multiAccounts) {
                        for (DWORD p : qnPids) {
                            if (std::find(app.pids.begin(), app.pids.end(), p) == app.pids.end()) {
                                app.pids.push_back(p);
                            }
                        }
                    }
                    app.mainHwnd = acct.hwnd;
                    for (DWORD candP : app.pids) {
                        auto cbIt = liveTrayCallbackByPid.find(candP);
                        if (cbIt != liveTrayCallbackByPid.end() && IsWindow(cbIt->second)) {
                            app.trayCallbackHwnd = cbIt->second;
                            break;
                        }
                    }
                    app.tooltip = !acct.accountKey.empty() && acct.accountKey.rfind(L"pid#", 0) != 0
                                      ? acct.accountKey
                                      : acct.title;
                    app.name = acct.title;
                    if (app.name.find(L"千牛") == std::wstring::npos) {
                        app.name = L"千牛 - " + app.name;
                    }
                    // 使用稳定的规范化账号键构造 pinKey（而非易随窗口隐藏重建变化的裸 HWND），杜绝固定状态丢失与死句柄残留！
                    app.pinKey = multiAccounts ? (L"aliworkbench#" + acct.accountKey) : L"aliworkbench";
                    app.isMultiInstanceAccount = multiAccounts;
                    seenPinKeys.insert(app.pinKey);
                    seenFriendlyNames.insert(AppResolver::NormalizeLower(app.name));
                    if (populateAppIcons(app, AppResolver::NormalizeLower(app.exePath), app.exePath,
                                         false, {})) {
                        result.push_back(std::move(app));
                    }
                }
            }
        }
    }

    // 专项支持：微信 (Weixin.exe / WeChat.exe) 多开独立托盘项！
    // 每个独立微信实例进程按 PID 各自生成专属托盘图标与回调句柄，点击可精准唤醒第 1 / 第 2 / 第 N 个微信！
    {
        std::vector<DWORD> wxCandidatePids;
        std::wstring wxExePath;
        for (const wchar_t* wxName : {L"weixin.exe", L"wechat.exe"}) {
            auto it = runningByName.find(wxName);
            if (it != runningByName.end()) {
                if (wxExePath.empty() && !it->second.exePath.empty()) wxExePath = it->second.exePath;
                for (DWORD p : it->second.pids) {
                    if (std::find(wxCandidatePids.begin(), wxCandidatePids.end(), p) == wxCandidatePids.end()) {
                        wxCandidatePids.push_back(p);
                    }
                }
            }
        }
        if (wxCandidatePids.size() >= 2) {
            struct WxInstInfo {
                DWORD pid = 0;
                HWND mainHwnd = nullptr;
                HWND trayCbHwnd = nullptr;
                std::wstring title;
            };
            std::vector<WxInstInfo> wxInstances;
            std::sort(wxCandidatePids.begin(), wxCandidatePids.end());
            for (DWORD p : wxCandidatePids) {
                auto cbIt = liveTrayCallbackByPid.find(p);
                HWND cbHwnd = (cbIt != liveTrayCallbackByPid.end() && IsWindow(cbIt->second)) ? cbIt->second : nullptr;
                // 关键修复：微信 4.x 单账号登录会派生 4~6 个 Weixin.exe 子进程（含内嵌 Chromium/XWeb 渲染进程），
                // 子进程中的 Chrome_StatusTrayWindow 或辅助窗绝不能被误判为“多开第 2 个微信账号”！
                // 仅当该 PID 拥有真正的微信托盘回调窗（WxTrayIconMessageWindow / QTrayIconMessageWindow）
                // 或真正的微信主窗/登录窗（mmui::MainWindow / WeChatMainWndForPC / WeChatLoginWndForPC）时才计为独立账号实例！
                bool hasTrueWxTrayCb = false;
                if (cbHwnd) {
                    wchar_t cbCls[96]{};
                    wchar_t cbTitle[96]{};
                    GetClassNameW(cbHwnd, cbCls, ARRAYSIZE(cbCls));
                    InternalGetWindowText(cbHwnd, cbTitle, ARRAYSIZE(cbTitle));
                    hasTrueWxTrayCb =
                        (wcscmp(cbTitle, L"WxTrayIconMessageWindow") == 0 ||
                         wcscmp(cbTitle, L"QTrayIconMessageWindow") == 0 ||
                         wcsstr(cbTitle, L"TrayIconMessageWindow") != nullptr ||
                         wcsstr(cbCls, L"WxTrayIconMessageWindowClass") != nullptr ||
                         wcsstr(cbCls, L"QSystemTrayIconSys") != nullptr);
                    if (!hasTrueWxTrayCb) cbHwnd = nullptr;
                }
                const auto itP = pidToExePath.find(p);
                const std::wstring pExe = (itP != pidToExePath.end() && !itP->second.empty()) ? itP->second : wxExePath;
                HWND mainH = FindBestAppMainWindow(pExe, p, L"微信", /*allowHidden=*/true, /*strictPidOnly=*/true);
                bool hasTrueWxMain = false;
                std::wstring tStr;
                if (mainH && IsWindow(mainH)) {
                    wchar_t mCls[96]{};
                    wchar_t tBuf[160]{};
                    GetClassNameW(mainH, mCls, ARRAYSIZE(mCls));
                    InternalGetWindowText(mainH, tBuf, ARRAYSIZE(tBuf));
                    tStr = tBuf;
                    hasTrueWxMain =
                        (wcscmp(mCls, L"WeChatMainWndForPC") == 0 ||
                         wcscmp(mCls, L"WeChatLoginWndForPC") == 0 ||
                         wcscmp(mCls, L"mmui::MainWindow") == 0 ||
                         wcscmp(mCls, L"mmui::LoginWindow") == 0 ||
                         wcscmp(tBuf, L"微信") == 0 || wcscmp(tBuf, L"WeChat") == 0 ||
                         wcscmp(tBuf, L"Weixin") == 0 || wcscmp(tBuf, L"微信测试版") == 0);
                    if (!hasTrueWxMain) mainH = nullptr;
                }
                if (hasTrueWxTrayCb || hasTrueWxMain) {
                    wxInstances.push_back({p, mainH, cbHwnd, std::move(tStr)});
                }
            }
            if (wxInstances.size() >= 2) {
                seenPinKeys.insert(L"weixin");
                seenPinKeys.insert(L"wechat");
                if (!wxExePath.empty()) seenKeys.insert(AppResolver::NormalizeLower(wxExePath));
                for (size_t i = 0; i < wxInstances.size() && result.size() < maxCount; ++i) {
                    const auto& inst = wxInstances[i];
                    BackgroundTrayApp app;
                    const auto itP = pidToExePath.find(inst.pid);
                    app.exePath = (itP != pidToExePath.end() && !itP->second.empty())
                                      ? itP->second
                                      : (!wxExePath.empty() ? wxExePath : L"Weixin.exe");
                    app.pid = inst.pid;
                    app.pids = {inst.pid};
                    app.mainHwnd = inst.mainHwnd;
                    app.trayCallbackHwnd = inst.trayCbHwnd;
                    app.isMultiInstanceAccount = true;
                    app.pinKey = L"weixin#" + std::to_wstring(inst.pid);
                    app.name = L"微信 (" + std::to_wstring(i + 1) + L")";
                    app.tooltip = app.name;
                    seenPinKeys.insert(app.pinKey);
                    seenFriendlyNames.insert(AppResolver::NormalizeLower(app.name));
                    if (populateAppIcons(app, AppResolver::NormalizeLower(app.exePath), app.exePath,
                                         /*isWeChat=*/true, {})) {
                        result.push_back(std::move(app));
                    }
                }
            }
        }
    }

    auto appendAppFromGroup = [&](const ProcGroup& pg, const std::wstring& tip,
                                  const std::wstring& fallbackExe = {}, DWORD notifyUid = 0,
                                  const std::vector<uint8_t>& iconSnapPng = {},
                                  HWND explicitTrayCb = nullptr, bool uidKnown = false) {
        if (result.size() >= maxCount || pg.primaryPid == 0) return;
        const std::wstring resolvedExe = !pg.exePath.empty() ? pg.exePath : fallbackExe;
        const std::wstring effectivePath = !resolvedExe.empty() ? resolvedExe : pg.nameLower;
        if (effectivePath.empty()) return;

        std::wstring pinKey = ComputeTrayPinKey(effectivePath);
        if (pinKey == L"wechat") pinKey = L"weixin";
        if (pinKey == L"qianniu" || pinKey == L"aliim") pinKey = L"aliworkbench";
        const std::wstring dedupKey = AppResolver::NormalizeLower(effectivePath);
        if (seenKeys.count(dedupKey)) return;
        // A pin or a label can be shared by distinct installations. Retain
        // each independently verified callback and never donate a UID, title,
        // icon or HWND to a different path or an older registration.
        const bool distinct = explicitTrayCb && !pinKey.empty() &&
            std::any_of(result.begin(), result.end(), [&](const BackgroundTrayApp& other) {
                return other.pinKey == pinKey && other.trayCallbackHwnd &&
                       other.trayCallbackHwnd != explicitTrayCb &&
                       AppResolver::NormalizeLower(other.exePath) != dedupKey;
            });
        if (!distinct && !pinKey.empty() && seenPinKeys.count(pinKey)) return;
        seenKeys.insert(dedupKey);
        if (!pinKey.empty()) seenPinKeys.insert(pinKey);

        BackgroundTrayApp app;
        app.exePath = effectivePath;
        app.pid = pg.primaryPid;
        app.pids = pg.pids;
        if (app.pids.empty()) app.pids.push_back(pg.primaryPid);
        app.tooltip = tip;
        app.pinKey = pinKey;
        app.notifyUid = notifyUid;
        app.notifyUidKnown = uidKnown || notifyUid != 0;
        app.trayCallbackHwnd = explicitTrayCb;
        if (!app.trayCallbackHwnd) {
            groupHasLiveTrayCallback(pg, &app.trayCallbackHwnd);
        }
        app.name = CleanTrayFriendlyName(effectivePath, tip);
        const std::wstring friendlyNameLow = AppResolver::NormalizeLower(app.name);
        if (!friendlyNameLow.empty() && !seenFriendlyNames.insert(friendlyNameLow).second && !explicitTrayCb) {
            return;
        }

        app.mainHwnd = FindBestAppMainWindow(effectivePath, pg.primaryPid, app.name);
        if (!app.mainHwnd) {
            app.mainHwnd = FindBestAppMainWindow(effectivePath, pg.primaryPid, app.name, /*allowHidden=*/true);
        }
        if (app.mainHwnd && IsWindow(app.mainHwnd)) {
            DWORD mainPid = 0;
            GetWindowThreadProcessId(app.mainHwnd, &mainPid);
            if (mainPid != 0) app.pid = mainPid;
        }

        const bool isWeChat =
            (pinKey == L"weixin" || pg.nameLower == L"weixin.exe" || pg.nameLower == L"wechat.exe");
        if (!populateAppIcons(app, dedupKey, resolvedExe, isWeChat, iconSnapPng)) {
            return;
        }
        result.push_back(std::move(app));
    };

    // 2. 源一：交叉比对 HKCU\Control Panel\NotifyIconSettings 注册表（Windows 11 22H2+）
    // Registration evidence belongs to a live exact path. Keep the chosen
    // row intact; stale rows for a same-named executable are not aliases.
    struct RegTrayCandidate {
        const ProcGroup* pg = nullptr;
        std::wstring normExe;
        std::wstring tip;
        DWORD notifyUid = 0;
        std::vector<uint8_t> snapPng;
        HWND cbHwnd = nullptr;
        int score = 0;
        bool uidKnown = false;
    };
    std::unordered_map<std::wstring, RegTrayCandidate> bestRegByPin;
    std::vector<std::wstring> bestRegOrder;
    HKEY hNotify = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hNotify) ==
        ERROR_SUCCESS) {
        wchar_t subName[128]{};
        for (DWORD idx = 0; idx < 512; ++idx) {
            DWORD subLen = ARRAYSIZE(subName);
            const LONG enumRes =
                RegEnumKeyExW(hNotify, idx, subName, &subLen, nullptr, nullptr, nullptr, nullptr);
            if (enumRes == ERROR_NO_MORE_ITEMS) break;
            if (enumRes != ERROR_SUCCESS) continue;
            HKEY sub = nullptr;
            if (RegOpenKeyExW(hNotify, subName, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;

            wchar_t exeBuf[MAX_PATH * 2]{};
            DWORD exeType = 0;
            DWORD cbExe = sizeof(exeBuf) - sizeof(wchar_t);
            if (RegQueryValueExW(sub, L"ExecutablePath", nullptr, &exeType,
                                 reinterpret_cast<BYTE*>(exeBuf), &cbExe) == ERROR_SUCCESS &&
                (exeType == REG_SZ || exeType == REG_EXPAND_SZ)) {
                const size_t chars = std::min<size_t>(cbExe / sizeof(wchar_t), ARRAYSIZE(exeBuf) - 1);
                exeBuf[chars] = L'\0';
            } else {
                exeBuf[0] = L'\0';
            }

            wchar_t tipBuf[256]{};
            DWORD tipType = 0;
            DWORD cbTip = sizeof(tipBuf) - sizeof(wchar_t);
            if (RegQueryValueExW(sub, L"InitialTooltip", nullptr, &tipType,
                                 reinterpret_cast<BYTE*>(tipBuf), &cbTip) == ERROR_SUCCESS &&
                (tipType == REG_SZ || tipType == REG_EXPAND_SZ)) {
                const size_t chars = std::min<size_t>(cbTip / sizeof(wchar_t), ARRAYSIZE(tipBuf) - 1);
                tipBuf[chars] = L'\0';
            } else {
                tipBuf[0] = L'\0';
            }

            DWORD notifyUid = 0;
            DWORD uidType = 0;
            DWORD cbUid = sizeof(notifyUid);
            const bool uidKnown = RegQueryValueExW(sub, L"UID", nullptr, &uidType,
                reinterpret_cast<BYTE*>(&notifyUid), &cbUid) == ERROR_SUCCESS &&
                uidType == REG_DWORD && cbUid == sizeof(notifyUid);
            if (!uidKnown) notifyUid = 0;
            DWORD isPromoted = 0;
            DWORD promType = 0;
            DWORD cbPromoted = sizeof(isPromoted);
            if (RegQueryValueExW(sub, L"IsPromoted", nullptr, &promType,
                                 reinterpret_cast<BYTE*>(&isPromoted), &cbPromoted) != ERROR_SUCCESS ||
                promType != REG_DWORD) {
                isPromoted = 0;
            }

            std::vector<uint8_t> snapPng;
            DWORD cbSnap = 0;
            if (RegQueryValueExW(sub, L"IconSnapshot", nullptr, nullptr, nullptr, &cbSnap) == ERROR_SUCCESS &&
                cbSnap >= 24 && cbSnap <= 256 * 1024) {
                snapPng.resize(cbSnap);
                if (RegQueryValueExW(sub, L"IconSnapshot", nullptr, nullptr, snapPng.data(), &cbSnap) ==
                    ERROR_SUCCESS) {
                    snapPng.resize(cbSnap);
                } else {
                    snapPng.clear();
                }
            }
            RegCloseKey(sub);

            if (!exeBuf[0]) continue;
            const std::wstring normExe = NormalizeNotifyExecutablePath(exeBuf);
            const std::wstring normLower = AppResolver::NormalizeLower(normExe);
            const std::wstring fileNameLower =
                AppResolver::NormalizeLower(std::filesystem::path(normExe).filename().wstring());
            if (IsSystemNoiseProcess(fileNameLower)) continue;

            const auto itPath = runningByPath.find(normLower);
            if (itPath == runningByPath.end()) continue;
            const ProcGroup* pgPtr = &itPath->second;

            HWND cbHwnd = nullptr;
            bool isLiveTray =
                !IsMultiProcNonTrayBrowser(fileNameLower) &&
                (groupHasLiveTrayCallback(*pgPtr, &cbHwnd) ||
                 IsKnownBackgroundTrayExecutable(fileNameLower));
            if (!isLiveTray && tipBuf[0] != L'\0') {
                const std::wstring tipLow = AppResolver::NormalizeLower(tipBuf);
                for (const auto& ui : uiaIconsSnapshot) {
                    const std::wstring uiLow = AppResolver::NormalizeLower(ui.name);
                    if (!uiLow.empty() &&
                        (uiLow.find(tipLow) != std::wstring::npos || tipLow.find(uiLow) != std::wstring::npos)) {
                        isLiveTray = true;
                        break;
                    }
                }
            }
            // 兼顾「不丢 Win11 折叠溢出区 (IsPromoted==0) 后台应用」与「防 ImeService/已退出软件幽灵残留」双红线：
            // 只要该进程：(1) 当前真实存活且非系统噪音/多进程浏览器，(2) 在 NotifyIconSettings 中有真实图标快照或提示名/UID，
            // 且 (3) 当前会话内拥有存活窗口句柄（Shell_NotifyIconW 必绑存活 HWND，已退出软件与无窗口后台服务均为 false），即完整收录！
            if (!isLiveTray && !IsMultiProcNonTrayBrowser(fileNameLower) &&
                (!snapPng.empty() || tipBuf[0] != L'\0' || isPromoted != 0 || uidKnown) &&
                groupOwnsAnyLiveWindow(*pgPtr)) {
                isLiveTray = true;
            }
            if (!isLiveTray) continue;

            const int sc = (!snapPng.empty() ? 30 : 0) + (tipBuf[0] ? 15 : 0) +
                           (isPromoted ? 10 : 0) + (uidKnown ? 5 : 0);
            const auto itBest = bestRegByPin.find(normLower);
            if (itBest == bestRegByPin.end()) {
                bestRegOrder.push_back(normLower);
                bestRegByPin.emplace(normLower, RegTrayCandidate{pgPtr, normExe, tipBuf, notifyUid,
                                                                std::move(snapPng), cbHwnd, sc, uidKnown});
            } else if (sc > itBest->second.score) {
                itBest->second = RegTrayCandidate{pgPtr, normExe, tipBuf, notifyUid,
                                                  std::move(snapPng), cbHwnd, sc, uidKnown};
            }
        }
        RegCloseKey(hNotify);
    }
    for (const auto& pk : bestRegOrder) {
        if (result.size() >= maxCount) break;
        const auto& c = bestRegByPin[pk];
        appendAppFromGroup(*c.pg, c.tip, c.normExe, c.notifyUid, c.snapPng, c.cbHwnd, c.uidKnown);
    }

    // 3. 源二：扫描当前拥有真实实时托盘回调窗口 (HWND_MESSAGE / 顶层隐藏托盘窗) 的所有存活进程！
    //    注意：普通多进程浏览器（Chrome / Edge / Firefox / VSCode）自带空壳 Chrome_StatusTrayWindow，
    //    若未在系统托盘实际出现可见/溢出按钮则严格过滤，彻底杜绝顶部菜单栏出现无菜单的幽灵浏览器图标！
    for (const DWORD cbPid : liveTrayPresencePids) {
        if (result.size() >= maxCount) break;
        auto itNm = pidToNameLower.find(cbPid);
        if (itNm == pidToNameLower.end() || IsSystemNoiseProcess(itNm->second)) continue;
        const auto image = pidToExePath.find(cbPid);
        if (image == pidToExePath.end()) continue;
        if (itNm->second == L"steamwebhelper.exe") {
            const auto itSteam = runningByName.find(L"steam.exe");
            if (itSteam != runningByName.end() &&
                (itSteam->second.exePath.empty() ||
                 activation_tray::CompatibleImage(itSteam->second.exePath, image->second))) {
                continue;
            }
        }
        if (IsMultiProcNonTrayBrowser(itNm->second)) {
            const std::wstring stem = std::filesystem::path(itNm->second).stem().wstring();
            bool hasRealUiaBtn = false;
            for (const auto& ui : uiaIconsSnapshot) {
                const std::wstring uiLow = AppResolver::NormalizeLower(ui.name);
                if (!uiLow.empty() && stem.size() >= 3 && uiLow.find(stem) != std::wstring::npos) {
                    hasRealUiaBtn = true;
                    break;
                }
            }
            if (!hasRealUiaBtn) continue;
        }
        const auto byPath = runningByPath.find(AppResolver::NormalizeLower(image->second));
        if (byPath != runningByPath.end()) {
            const auto itProto = liveTrayCallbackByPid.find(cbPid);
            HWND explicitCb = (itProto != liveTrayCallbackByPid.end()) ? itProto->second : nullptr;
            appendAppFromGroup(byPath->second, L"", L"", 0, {}, explicitCb);
        }
    }

    // 4. 源三：扫描当前存活的已知常驻托盘进程（兼容 Windows 10、管理员权限进程及自定义托盘框架）
    for (const auto& [nameLow, pg] : runningByName) {
        if (result.size() >= maxCount) break;
        if (IsKnownBackgroundTrayExecutable(nameLow)) {
            appendAppFromGroup(pg, L"");
        }
    }

    // 5. 源四：补充匹配原生托盘与溢出区 (TrayNotifyWnd + NotifyIconOverflowWindow + TopLevelWindowForOverflowXamlIsland) 按钮！
    for (const auto& ui : uiaIconsSnapshot) {
        if (result.size() >= maxCount) break;
        const std::wstring uiLow = AppResolver::NormalizeLower(ui.name);
        if (uiLow.empty()) continue;
        for (const auto& [nameLow, pg] : runningByName) {
            if (IsSystemNoiseProcess(nameLow) || IsMultiProcNonTrayBrowser(nameLow)) continue;
            const std::wstring stem = std::filesystem::path(nameLow).stem().wstring();
            bool matched = (stem.size() >= 3 && uiLow.find(stem) != std::wstring::npos);
            if (!matched && !pg.exePath.empty()) {
                const std::wstring friendlyLow =
                    AppResolver::NormalizeLower(AppResolver::FriendlyNameForPath(pg.exePath));
                if (friendlyLow.size() >= 2 &&
                    (uiLow.find(friendlyLow) != std::wstring::npos ||
                     friendlyLow.find(uiLow) != std::wstring::npos)) {
                    matched = true;
                }
            }
            if (matched) {
                appendAppFromGroup(pg, ui.name);
                break;
            }
        }
    }

    // 6. 源五（工单 #134 专项适配）：英雄联盟对局游戏窗口 (League of Legends.exe / RiotWindowClass)
    //    游戏进程本身从不注册系统 NotifyIcon，且遭 Tencent ACE / Vanguard 剥离 OpenProcess 权限；
    //    在托盘列表显式提供独立「英雄联盟 · 游戏窗口」直达入口，点击即可毫秒切回对局而无需 Alt+Tab！
    if (result.size() < maxCount && seenPinKeys.count(L"leagueoflegends_game") == 0) {
        HWND riotHwnd = FindWindowW(L"RiotWindowClass", nullptr);
        auto itLolGame = runningByName.find(L"league of legends.exe");
        if (riotHwnd && IsWindow(riotHwnd)) {
            DWORD riotPid = 0;
            GetWindowThreadProcessId(riotHwnd, &riotPid);
            std::wstring gameExePath;
            if (itLolGame != runningByName.end() && !itLolGame->second.exePath.empty()) {
                gameExePath = itLolGame->second.exePath;
            } else if (riotPid > 4) {
                std::wstring p = workarea_logic::QueryProcessImagePathSafe(riotPid);
                if (p.find_first_of(L"\\/") != std::wstring::npos) gameExePath = std::move(p);
            }
            if (gameExePath.empty()) {
                for (const wchar_t* sibName : {L"leagueclientux.exe", L"leagueclient.exe", L"client.exe"}) {
                    auto itSib = runningByName.find(sibName);
                    if (itSib == runningByName.end() || itSib->second.exePath.empty()) continue;
                    if (sibName[0] == L'c' && !game_logic::IsLolClientExecutable(itSib->second.exePath)) continue;
                    for (const auto& cand : game_logic::BuildSiblingLolGameExeCandidates(itSib->second.exePath)) {
                        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                            gameExePath = cand;
                            break;
                        }
                    }
                    if (!gameExePath.empty()) break;
                }
            }
            BackgroundTrayApp gameApp;
            gameApp.name = L"英雄联盟 · 游戏窗口";
            gameApp.tooltip = L"英雄联盟 · 游戏窗口（点击切回对局）";
            gameApp.pinKey = L"leagueoflegends_game";
            gameApp.exePath = !gameExePath.empty() ? gameExePath : L"League of Legends.exe";
            gameApp.pid = (riotPid > 4) ? riotPid : (itLolGame != runningByName.end() ? itLolGame->second.primaryPid : 0);
            if (itLolGame != runningByName.end()) gameApp.pids = itLolGame->second.pids;
            if (gameApp.pid != 0 && std::find(gameApp.pids.begin(), gameApp.pids.end(), gameApp.pid) == gameApp.pids.end()) {
                gameApp.pids.push_back(gameApp.pid);
            }
            gameApp.mainHwnd = riotHwnd;
            gameApp.isVirtualGameWindow = true;
            seenPinKeys.insert(gameApp.pinKey);
            seenFriendlyNames.insert(AppResolver::NormalizeLower(gameApp.name));
            if (populateAppIcons(gameApp, L"lol_game_virtual:" + AppResolver::NormalizeLower(gameApp.exePath),
                                 gameExePath, false, {})) {
                result.push_back(std::move(gameApp));
            }
        }
    }

    for (auto& app : result) {
        app.mainProof = Launcher::CurrentWindowKey(app.mainHwnd);
        app.callbackProof = Launcher::CurrentWindowKey(app.trayCallbackHwnd);
        app.processBirth = TrayBirth(app.pid);
        app.callbackBirth = app.callbackProof.pid == app.pid ? app.processBirth : TrayBirth(app.callbackProof.pid);
    }
    std::sort(result.begin(), result.end(),
              [](const BackgroundTrayApp& a, const BackgroundTrayApp& b) { return a.name < b.name; });

    {
        std::lock_guard<std::mutex> lk(g_bgSnapshotMutex);
        g_lastBgSnapshot = result;
    }
    return result;
}

std::vector<BackgroundTrayApp> TrayBridge::GetCachedBackgroundApps() {
    std::lock_guard<std::mutex> lk(g_bgSnapshotMutex);
    return g_lastBgSnapshot;
}

bool TrayBridge::HasUniqueTrayMain(const BackgroundTrayApp& app) {
    const auto main = app.mainProof;
    if (!main || !activation_policy::Same(main, Launcher::CurrentWindowKey(app.mainHwnd)) ||
        main.pid != app.pid || !TraySlotUnique(app) || Launcher::IsElevatedWindow(app.mainHwnd))
        return false;
    const auto name = AppResolver::NormalizeLower(std::filesystem::path(app.exePath).filename().wstring());
    if (app.callbackProof && app.callbackProof.pid != main.pid) {
        if (activation_tray::ImageFamily(name) == 0 ||
            !app.trayCallbackHwnd || !IsCurrentTrayWindow(app.trayCallbackHwnd, app) ||
            Launcher::IsElevatedWindow(app.trayCallbackHwnd)) {
            return false;
        }
    }
    return IsCurrentTrayWindow(app.mainHwnd, app) && TrayPanelCurrent(app.mainHwnd, name) &&
           activation_policy::Same(main, Launcher::CurrentWindowKey(app.mainHwnd)) &&
           TraySnapshotCurrent(app, false, {}, true);
}

namespace {
bool SameExitImageOrCompanion(const BackgroundTrayApp& app, const std::wstring& liveImage) {
    if (activation_close::ExactImage(app.exePath, liveImage)) return true;
    const auto name = AppResolver::NormalizeLower(std::filesystem::path(app.exePath).filename().wstring());
    return activation_tray::ImageFamily(name) != 0 &&
           activation_tray::CompatibleImage(app.exePath, liveImage);
}
bool IsProtectedHostOrSelfExe(const std::wstring& exeNameLower) {
    if (exeNameLower.empty()) return true;
    static constexpr const wchar_t* kProtected[] = {
        L"explorer.exe", L"svchost.exe", L"csrss.exe", L"winlogon.exe", L"dwm.exe",
        L"wininit.exe", L"services.exe", L"lsass.exe", L"smss.exe", L"system",
        L"applicationframehost.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe",
        L"searchhost.exe", L"searchapp.exe", L"runtimebroker.exe", L"textinputhost.exe",
        L"systemsettings.exe", L"sihost.exe", L"ctfmon.exe", L"taskhostw.exe",
        L"macdock.exe", L"macdockisland.exe",
    };
    for (const wchar_t* p : kProtected) {
        if (exeNameLower == p) return true;
    }
    return false;
}

bool TerminateExactImageFamily(const BackgroundTrayApp& app, DWORD primaryPid, HANDLE primaryObserved) {
    const std::wstring exeNameLow =
        AppResolver::NormalizeLower(std::filesystem::path(app.exePath).filename().wstring());
    if (primaryPid <= 4 || primaryPid == GetCurrentProcessId() || IsProtectedHostOrSelfExe(exeNameLow) ||
        IsSystemNoiseProcess(exeNameLow)) {
        return false;
    }
    const DWORD selfPid = GetCurrentProcessId();
    auto terminateOne = [&](DWORD pid, bool allowCompanion = false) -> bool {
        if (pid <= 4 || pid == selfPid) return false;
        winrt::handle proc{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                                       FALSE, pid)};
        if (!proc) return false;
        wchar_t candImg[2048]{};
        DWORD candLen = ARRAYSIZE(candImg);
        if (!QueryFullProcessImageNameW(proc.get(), 0, candImg, &candLen) || !candLen) return false;
        const std::wstring liveImg(candImg, candLen);
        const std::wstring liveNameLow =
            AppResolver::NormalizeLower(std::filesystem::path(liveImg).filename().wstring());
        if (IsProtectedHostOrSelfExe(liveNameLow) || IsSystemNoiseProcess(liveNameLow)) return false;
        const bool okImg = allowCompanion ? SameExitImageOrCompanion(app, liveImg)
                                          : activation_close::ExactImage(app.exePath, liveImg);
        if (!okImg) return false;
        if (WaitForSingleObject(proc.get(), 0) == WAIT_OBJECT_0) return true;
        return TerminateProcess(proc.get(), 0) != FALSE;
    };

    const bool hasCompanionFamily = activation_tray::ImageFamily(exeNameLow) != 0;
    const bool primaryKilled = terminateOne(primaryPid, hasCompanionFamily);
    if (!primaryKilled) return false;

    const bool primaryExited = (WaitForSingleObject(primaryObserved, 600) == WAIT_OBJECT_0);
    // 多账号实例严禁波及其他独立实例进程；单实例 Electron/Chromium（如豆包工作）仅清理同路径残留子进程，
    // 已知主/托盘分离家族（如抖音 douyin.exe + douyin_tray.exe、Steam steam.exe + steamwebhelper.exe）同步清理同安装根伴侣进程
    if (!app.isMultiInstanceAccount && app.pinKey.find(L'#') == std::wstring::npos) {
        if (hasCompanionFamily && app.callbackProof && app.callbackProof.pid != primaryPid) {
            terminateOne(app.callbackProof.pid, true);
        }
        if (hasCompanionFamily) {
            for (DWORD p : app.pids) {
                if (p != primaryPid) terminateOne(p, true);
            }
        }
        Sleep(120);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ProcessID <= 4 || pe.th32ProcessID == selfPid || pe.th32ProcessID == primaryPid)
                        continue;
                    const std::wstring candName = AppResolver::NormalizeLower(pe.szExeFile);
                    const bool matchName = (candName == exeNameLow) ||
                        (hasCompanionFamily && activation_tray::ImageFamily(candName) ==
                                                   activation_tray::ImageFamily(exeNameLow));
                    if (!matchName) continue;
                    terminateOne(pe.th32ProcessID, hasCompanionFamily);
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    return primaryExited || (WaitForSingleObject(primaryObserved, 200) == WAIT_OBJECT_0);
}

bool RequestTrayExit(const BackgroundTrayApp& app, const std::wstring& liveImage) {
    // Never send a close to a tray callback, an unrelated application family, or an alias
    // chosen solely by basename. Validate the exact captured window at submission.
    return SameExitImageOrCompanion(app, liveImage) &&
           TrayBridge::HasUniqueTrayMain(app) &&
           Launcher::CloseIfCurrent(app.mainProof);
}

bool IsDocumentEditorExe(const std::wstring& exeNameLower) {
    return exeNameLower == L"wps.exe" || exeNameLower == L"ksolaunch.exe" ||
           exeNameLower == L"wpsoffice.exe" || exeNameLower == L"et.exe" ||
           exeNameLower == L"wpp.exe" || exeNameLower == L"winword.exe" ||
           exeNameLower == L"excel.exe" || exeNameLower == L"powerpnt.exe" ||
           exeNameLower == L"notepad.exe" || exeNameLower == L"code.exe" ||
           exeNameLower == L"cursor.exe" || exeNameLower == L"sublime_text.exe";
}

DWORD ExitState(const BackgroundTrayApp& app, uint64_t event = 0) {
    const HWND main = app.mainHwnd;
    if (!main || !app.mainProof) {
        // 无主窗口的纯后台托盘应用（非文档编辑器、非多账号、非高权、身份与生存期均核验通过）：
        // 直接按同路径精确退出，不再直接弹「没有可关闭的主窗口」导致用户点退出毫无反应！
        const std::wstring exeLow =
            AppResolver::NormalizeLower(std::filesystem::path(app.exePath).filename().wstring());
        if (!app.exePath.empty() && app.pid > 4 && !IsDocumentEditorExe(exeLow) &&
            !TrayAccountSlot(app) && !IsProtectedHostOrSelfExe(exeLow) &&
            VerifyTrayPid(app.pid, app.exePath) == TrayProcess::Match &&
            SameTrayLifetime(app) && TrayCanProxy(app)) {
            winrt::handle observed{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                               FALSE, app.pid)};
            wchar_t image[2048]{};
            DWORD count = ARRAYSIZE(image);
            if (observed && QueryFullProcessImageNameW(observed.get(), 0, image, &count) && count &&
                WaitForSingleObject(observed.get(), 0) == WAIT_TIMEOUT &&
                SameExitImageOrCompanion(app, std::wstring(image, count))) {
                const bool wasProxy = (app.pinKey == L"clash-verge" || app.pinKey == L"clash" ||
                                       app.pinKey == L"flclash" || app.pinKey == L"mihomo-party" ||
                                       app.pinKey == L"v2rayn" || app.pinKey == L"karing");
                const bool proxyWasOn = wasProxy && QueryLiveProxyActiveState(app.pinKey, app.exePath);
                const bool killed = TerminateExactImageFamily(app, app.pid, observed.get());
                LOG(L"Tray event=%llu tray_only_exit=1 exact_terminate=%d", event, killed);
                if (killed) {
                    if (proxyWasOn) TrayBridge::SetSystemProxyEnabled(false, app.exePath);
                    return ERROR_SUCCESS;
                }
            }
        }
        return Launcher::kExitNoWindow;
    }
    if (!TrayBridge::HasUniqueTrayMain(app)) return Launcher::kExitUnverified;
    winrt::handle observed{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                       FALSE, app.mainProof.pid)};
    wchar_t image[2048]{};
    DWORD count = ARRAYSIZE(image);
    if (!observed || !QueryFullProcessImageNameW(observed.get(), 0, image, &count) || !count ||
        WaitForSingleObject(observed.get(), 0) != WAIT_TIMEOUT) return Launcher::kExitUnverified;

    const auto prompted = [&] {
        if (!activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(main)) ||
            IsWindowEnabled(main)) return false;
        const auto dialog = GetLastActivePopup(main);
        return dialog && dialog != main && IsWindowVisible(dialog) && IsWindowEnabled(dialog) &&
               Launcher::CurrentWindowKey(dialog).pid == app.mainProof.pid;
    };
    if (prompted()) return Launcher::kExitPrompt;
    const std::wstring liveImage(image, count);
    const std::wstring liveExeLow =
        AppResolver::NormalizeLower(std::filesystem::path(liveImage).filename().wstring());
    const bool isDocEditor = IsDocumentEditorExe(liveExeLow);
    const bool wasVisibleAtStart = (IsWindowVisible(main) != FALSE);
    const bool posted = RequestTrayExit(app, liveImage);
    LOG(L"Tray event=%llu verify=window+image close_posted=%d was_vis=%d doc=%d",
        event, posted, wasVisibleAtStart, isDocEditor);
    if (!posted) return Launcher::kExitUnverified;

    // 数据安全与退出体验平衡（TB-02）：
    // • 文档/办公软件（WPS/ET/WPP/Word/Excel/PPT/VSCode/Cursor/Notepad 等）一律只走优雅关闭，绝不自动强杀；
    // • 检测到真实模态保存确认框 (#32770 prompted()) 时一律让用户决定，绝不强杀；
    // • 非文档软件用户显式点击 Finder 栏「退出」后：
    //   - 主窗口隐藏/最小化到托盘（含 IsIconic）宽限 900/1000ms，
    //   - 主窗口销毁但进程仍驻留（如抖音/Electron 销毁 BrowserWindow 留后台）宽限 1200ms 供落盘，
    //   - 忽略 WM_CLOSE 或弹内嵌托盘确认页但无模态保存框宽限 1600ms，
    //   随后复核 processBirth + 非高权限执行精确家族退出并同步清理代理/PAC。
    const ULONGLONG startMs = GetTickCount64();
    ULONGLONG hiddenSinceMs = 0;
    ULONGLONG destroyedSinceMs = 0;
    auto tryTerminateResident = [&](const wchar_t* reasonTag) -> DWORD {
        const bool canAutoTerminate = !isDocEditor &&
            (!app.processBirth || TrayBirth(app.mainProof.pid) == app.processBirth) &&
            !Launcher::IsElevatedWindow(main);
        if (!canAutoTerminate) return Launcher::kExitResident;
        const bool wasProxy = (app.pinKey == L"clash-verge" || app.pinKey == L"clash" ||
                               app.pinKey == L"flclash" || app.pinKey == L"mihomo-party" ||
                               app.pinKey == L"v2rayn" || app.pinKey == L"karing");
        const bool proxyWasOn = wasProxy && QueryLiveProxyActiveState(app.pinKey, app.exePath);
        const bool killed = TerminateExactImageFamily(app, app.mainProof.pid, observed.get());
        LOG(L"Tray event=%llu close_to_tray_detected=1 reason=%ls exact_terminate=%d", event, reasonTag, killed);
        if (killed) {
            if (proxyWasOn) {
                TrayBridge::SetSystemProxyEnabled(false, app.exePath);
            }
            return ERROR_SUCCESS;
        }
        return Launcher::kExitResident;
    };
    for (;;) {
        const DWORD state = WaitForSingleObject(observed.get(), 60);
        if (state == WAIT_OBJECT_0) return ERROR_SUCCESS;
        if (state != WAIT_TIMEOUT) return Launcher::kExitPending;
        if (prompted()) return Launcher::kExitPrompt;

        const ULONGLONG nowMs = GetTickCount64();
        const bool sameHandle = activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(main));
        const bool hidToTray = sameHandle && (!IsWindowVisible(main) || IsIconic(main));
        if (!sameHandle) {
            if (destroyedSinceMs == 0) destroyedSinceMs = nowMs;
            hiddenSinceMs = 0;
            if (!isDocEditor && (nowMs - destroyedSinceMs) >= 1200ULL) {
                return tryTerminateResident(L"destroyed-resident");
            }
        } else if (hidToTray) {
            if (hiddenSinceMs == 0) hiddenSinceMs = nowMs;
            destroyedSinceMs = 0;
            if (!isDocEditor && (nowMs - hiddenSinceMs) >= (wasVisibleAtStart ? 900ULL : 1000ULL)) {
                return tryTerminateResident(L"hidden-or-iconic");
            }
        } else {
            hiddenSinceMs = 0;
            destroyedSinceMs = 0;
            if (!isDocEditor && (nowMs - startMs) >= 1600ULL) {
                return tryTerminateResident(L"ignored-wm-close");
            }
        }
        if ((nowMs - startMs) >= 2200ULL) break;
    }
    if (prompted()) return Launcher::kExitPrompt;
    if (!activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(main)) || !IsWindowVisible(main))
        return Launcher::kExitResident;
    return Launcher::kExitPending;
}
}

void TrayBridge::QuitBackgroundApp(const BackgroundTrayApp& app, std::function<void()> onCompleted) {
    struct Pending {
        std::mutex mutex;
        std::unordered_set<uintptr_t> windows;
    };
    static const auto state = std::make_shared<Pending>();
    const auto pending = state;
    const auto window = app.mainProof.hwnd;
    {
        std::lock_guard lock(pending->mutex);
        if (window && !pending->windows.insert(window).second) return;
    }
    const auto release = [pending, window] {
        std::lock_guard lock(pending->mutex);
        if (window) pending->windows.erase(window);
    };
    try {
        std::thread([app, cb = onCompleted, release] {
            DWORD result = Launcher::kExitUnverified;
            const auto event = NextTrayEvent();
            try {
                TraceTraySelection(event, app, 4);
                result = ExitState(app, event);
            } catch (...) { LOG(L"Tray event=%llu close_exception=1", event); }
            release();
            if (result == ERROR_SUCCESS) {
                // 立即从缓存快照剔除已退出槽位并率先通知 Finder 栏瞬间移除（消除 ~5 秒残留）
                {
                    std::lock_guard<std::mutex> lk(g_bgSnapshotMutex);
                    std::erase_if(g_lastBgSnapshot, [&](const BackgroundTrayApp& row) {
                        if (app.mainProof && row.mainProof &&
                            activation_policy::Same(app.mainProof, row.mainProof)) {
                            return true;
                        }
                        if (app.pid && row.pid == app.pid && !app.exePath.empty() &&
                            SameExitImageOrCompanion(app, row.exePath)) {
                            return true;
                        }
                        return false;
                    });
                }
                if (cb) cb();
            } else {
                Launcher::ReportTrayStatus(result);
            }
            LOG(L"Tray event=%llu verified_process_exit=%d terminal=0x%08lX",
                event, result == ERROR_SUCCESS, result);
            try {
                ScopedComInit comInit(COINIT_APARTMENTTHREADED);
                EnumerateBackgroundApps(96, true);
            } catch (...) {
                // Snapshot failures are not another outcome of the close request.
                LOG(L"Tray: post-close refresh unavailable");
            }
            if (cb) cb();
        }).detach();
    } catch (...) {
        release();
        Launcher::ReportExitUnverified();
        if (onCompleted) onCompleted();
    }
}

std::unordered_set<DWORD> CollectAppFamilyPids(const std::wstring& exePath, DWORD hintPid,
                                              const std::vector<DWORD>& knownPids);
std::unordered_set<DWORD> CollectAppFamilyPids(const std::wstring& exePath, DWORD hintPid,
                                              const std::vector<DWORD>& knownPids) {
    std::unordered_set<DWORD> familyPids(knownPids.begin(), knownPids.end());
    if (hintPid != 0) familyPids.insert(hintPid);

    std::filesystem::path targetPath(exePath);
    std::wstring targetNameLower = AppResolver::NormalizeLower(targetPath.filename().wstring());
    const std::wstring targetDirLower =
        exePath.empty() ? L"" : AppResolver::NormalizeLower(targetPath.parent_path().wstring());
    const bool allowSameDirFamily = tray_wake::IsDedicatedAppInstallDir(targetDirLower);

    if (targetNameLower == L"qqsclauncher.exe" || targetNameLower == L"qqlauncher.exe") {
        targetNameLower = L"qq.exe";
    } else if (targetNameLower == L"timsclauncher.exe") {
        targetNameLower = L"tim.exe";
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID <= 4) continue;
                const std::wstring nmLow = AppResolver::NormalizeLower(pe.szExeFile);
                bool match = false;
                if (!targetNameLower.empty() && nmLow == targetNameLower) {
                    match = true;
                } else if ((targetNameLower == L"douyin_tray.exe" && nmLow == L"douyin.exe") ||
                           (targetNameLower == L"douyin.exe" && nmLow == L"douyin_tray.exe")) {
                    match = true;
                } else if ((targetNameLower == L"weixin.exe" && nmLow == L"wechat.exe") ||
                           (targetNameLower == L"wechat.exe" && nmLow == L"weixin.exe")) {
                    match = true;
                } else if ((targetNameLower == L"aliworkbench.exe" || targetNameLower == L"qianniu.exe" ||
                            targetNameLower == L"aliim.exe") &&
                           (nmLow == L"aliworkbench.exe" || nmLow == L"qianniu.exe" || nmLow == L"aliim.exe")) {
                    match = true;
                } else if ((targetNameLower == L"360tray.exe" && nmLow == L"360safe.exe") ||
                           (targetNameLower == L"360safe.exe" && nmLow == L"360tray.exe") ||
                           (targetNameLower == L"360sdtray.exe" && nmLow == L"360sd.exe") ||
                           (targetNameLower == L"360sd.exe" && nmLow == L"360sdtray.exe") ||
                           (targetNameLower == L"steam.exe" && nmLow == L"steamwebhelper.exe") ||
                           (targetNameLower == L"steamwebhelper.exe" && nmLow == L"steam.exe") ||
                           (tray_wake::IsPddMerchantExeName(targetNameLower) &&
                            tray_wake::IsPddMerchantExeName(nmLow))) {
                    match = true;
                } else if ((targetNameLower == L"wps.exe" || targetNameLower == L"ksolaunch.exe" ||
                            targetNameLower == L"wpsoffice.exe" || targetNameLower == L"et.exe" ||
                            targetNameLower == L"wpp.exe") &&
                           (nmLow == L"wps.exe" || nmLow == L"wpsoffice.exe" || nmLow == L"et.exe" ||
                            nmLow == L"wpp.exe")) {
                    match = true;
                } else if (allowSameDirFamily &&
                           !IsSystemNoiseProcess(nmLow) &&
                           !tray_wake::IsIndependentSiblingMainExeInSameDir(targetNameLower, nmLow) &&
                           familyPids.find(pe.th32ProcessID) == familyPids.end()) {
                    // 归并独立安装子目录内的同套件守护/覆盖层进程（如 IntelGraphicsSoftware.exe 与 Overlay/Service、Steam 等）
                    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                        wchar_t pbuf[MAX_PATH * 2]{};
                        DWORD plen = ARRAYSIZE(pbuf);
                        if (QueryFullProcessImageNameW(hp, 0, pbuf, &plen) && plen > 0) {
                            const std::wstring candDirLower =
                                AppResolver::NormalizeLower(std::filesystem::path(pbuf).parent_path().wstring());
                            if (candDirLower == targetDirLower) {
                                match = true;
                            }
                        }
                        CloseHandle(hp);
                    }
                }
                if (match) familyPids.insert(pe.th32ProcessID);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    return familyPids;
}

namespace {
// Limit slow COM providers without waiting on a UI thread. Under pressure
// one latest request replaces all pending work; the intent invalidates older work.
struct NativeWakeQueue {
    std::mutex mutex;
    unsigned active = 0;
    std::function<void()> latest;
};

struct NativeWakeTicket {
    std::shared_ptr<NativeWakeQueue> queue;
    std::function<void()> body;

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context) noexcept {
        std::unique_ptr<NativeWakeTicket> job(static_cast<NativeWakeTicket*>(context));
        auto& state = *job->queue;
        for (;;) {
            try {
                job->body();
            } catch (...) {
                LOG(L"Tray wake: unexpected worker failure");
            }
            job->body = {};
            std::lock_guard lock(state.mutex);
            if (!state.latest) {
                --state.active;
                return;
            }
            job->body.swap(state.latest);
        }
    }
};

std::shared_ptr<NativeWakeQueue> WakeQueue() {
    static const auto queue = std::make_shared<NativeWakeQueue>();
    return queue;
}

template<typename Fn>
bool ScheduleTrayWake(Fn&& body) noexcept {
    try {
        auto job = std::make_unique<NativeWakeTicket>();
        const auto state = WakeQueue();
        job->queue = state;
        job->body = std::forward<Fn>(body);
        std::lock_guard lock(state->mutex);
        if (state->active >= 2) {
            state->latest.swap(job->body);
            return true;
        }
        auto* ticket = job.release();
        if (!TrySubmitThreadpoolCallback(NativeWakeTicket::Run, ticket, nullptr)) {
            delete ticket;
            return false;
        }
        ++state->active;
        return true;
    } catch (...) {
        return false;
    }
}
}  // namespace

// Discovery includes cached PID hints and sibling processes. They are not
// proof that the selected app is still running or owns a callback window.
std::unordered_set<DWORD> LiveTrayFamily(const BackgroundTrayApp& app, bool& uncertain) {
    const bool specific = app.isMultiInstanceAccount || app.pinKey.find(L'#') != std::wstring::npos;
    auto pids = specific ? std::unordered_set<DWORD>{app.pids.begin(), app.pids.end()}
                         : CollectAppFamilyPids(app.exePath, app.pid, app.pids);
    if (app.pid) pids.insert(app.pid);
    uncertain = false;
    std::erase_if(pids, [&](DWORD pid) {
        const auto result = VerifyTrayPid(pid, app.exePath);
        if (result == TrayProcess::Unknown &&
            (pid == app.pid || std::find(app.pids.begin(), app.pids.end(), pid) != app.pids.end()))
            uncertain = true;
        return result != TrayProcess::Match;
    });
    return pids;
}

// A process may host several tray callbacks (different accounts or plug-ins).
// Do not guess the first message window, or send the same action to all of them.
activation_policy::WindowKey UniqueTrayCallback(const BackgroundTrayApp& app,
        const std::unordered_set<DWORD>& verifiedPids, const std::function<bool(HWND)>& accepts,
        bool* refused = nullptr) {
    if (refused) *refused = true;
    activation_policy::WindowKey found;
    bool conflict = false;
    std::function<bool(HWND)> visit = [&](HWND hwnd) {
        const auto key = Launcher::CurrentWindowKey(hwnd);
        if (!key || !verifiedPids.contains(key.pid)) return true;
        // A second live installation or login is not an alternative recipient.
        // When we know the user's callback owner, restrict discovery to that
        // one process, but still reject two competing hosts inside it.
        if (app.callbackProof && app.callbackProof.pid != key.pid) return true;
        if (!accepts(hwnd)) return true;
        if (found && !activation_policy::Same(found, key)) {
            conflict = true;
            return false;
        }
        found = key;
        return true;
    };
    HWND child = nullptr;
    for (unsigned i = 0; ; ++i) {
        if (i >= 4096) return {};
        const HWND next = FindWindowExW(HWND_MESSAGE, child, nullptr, nullptr);
        if (!next) break;
        if (child == next || !visit(next)) return {};
        child = next;
    }
    const auto enumerate = [](HWND hwnd, LPARAM lp) -> BOOL {
        const auto* f = reinterpret_cast<const std::function<bool(HWND)>*>(lp);
        return (*f)(hwnd) ? TRUE : FALSE;
    };
    if (!EnumWindows(enumerate, reinterpret_cast<LPARAM>(&visit)) || conflict) return {};
    if (!found) {
        if (refused) *refused = false;
        return {};
    }
    const HWND hwnd = reinterpret_cast<HWND>(found.hwnd);
    if ((!app.trayCallbackHwnd && found.pid != app.pid &&
         (TrayAccountSlot(app) || !verifiedPids.contains(found.pid))) ||
        (app.trayCallbackHwnd && !activation_policy::Same(found, app.callbackProof)) ||
        !IsCurrentTrayWindow(hwnd, app) || Launcher::IsElevatedWindow(hwnd) ||
        !activation_policy::Same(found, Launcher::CurrentWindowKey(hwnd))) return {};
    if (refused) *refused = false;
    return found;
}

enum class TrayDispatch { Unavailable, Refused, Partial, Posted, AccessDenied, Changed };

struct NativeWakeProof {
    activation_policy::WindowKey callback;
    activation_policy::WindowKey dispatchedCallback;
    tray_wake::TrayWakeProtocol protocol = tray_wake::TrayWakeProtocol::None;
    UINT callbackMsg = 0;
    uint64_t birth{};
};

bool ElevatedTrayRecipient(HWND hwnd, const activation_policy::WindowKey& selected) {
    return hwnd && activation_policy::Same(selected, Launcher::CurrentWindowKey(hwnd)) &&
           Launcher::IsElevatedWindow(hwnd);
}

DWORD CheckTraySelection(const BackgroundTrayApp& app) {
    if (app.isVirtualGameWindow) return ERROR_SUCCESS;
    if (ElevatedTrayRecipient(app.trayCallbackHwnd, app.callbackProof))
        return Launcher::kTrayAccessDenied;
    if (!TraySlotUnique(app) || (app.trayCallbackHwnd &&
        (!activation_policy::Same(app.callbackProof, Launcher::CurrentWindowKey(app.trayCallbackHwnd)) ||
         !IsCurrentTrayWindow(app.trayCallbackHwnd, app)))) return Launcher::kTrayChanged;
    return ERROR_SUCCESS;
}

TrayDispatch TryTriggerNativeTrayCallbackWindow(const std::unordered_set<DWORD>& familyPids,
        const BackgroundTrayApp& app, const activation_policy::Intent& intent,
        TrayBridge::TrayGesture gesture, const std::function<bool()>& active,
        NativeWakeProof* proof = nullptr) {
    if (familyPids.empty()) return TrayDispatch::Unavailable;
    const auto classify = [](HWND hwnd) {
        wchar_t cls[128]{}, title[128]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
        InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
        if (wcscmp(cls, L"Chrome_StatusTrayWindow") == 0) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (tray_wake::IsIgnoredDummyTrayWindow(QueryTrayProcessImageNameLower(pid), cls)) {
                return tray_wake::TrayWakeSpec{};
            }
        }
        return tray_wake::ClassifyTrayCallbackWindow(cls, title, IsWindowVisible(hwnd) != FALSE);
    };
    bool refused = false;
    const auto key = UniqueTrayCallback(app, familyPids, [&](HWND h) {
        return classify(h).protocol != tray_wake::TrayWakeProtocol::None;
    }, &refused);
    if (!key) return refused ? TrayDispatch::Refused : TrayDispatch::Unavailable;
    const HWND hwnd = reinterpret_cast<HWND>(key.hwnd);
    if (!active() || !TraySlotUnique(app) || Launcher::IsElevatedWindow(hwnd) ||
        !activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd))) return TrayDispatch::Refused;
    // A callback found at dispatch time may vouch for the original same-PID
    // panel only, never for a replacement, an account, or another app.
    const bool bindForReceipt = proof && gesture == TrayBridge::TrayGesture::Wake &&
        !TrayAccountSlot(app) && !app.trayCallbackHwnd && !app.callbackProof && !app.callbackBirth &&
        app.mainHwnd && app.mainProof && app.mainProof.pid == app.pid && app.pid == key.pid &&
        key.hwnd != app.mainProof.hwnd && app.processBirth;
    const uint64_t callbackBirth = bindForReceipt ? TrayBirth(key.pid) : 0;
    if (callbackBirth && callbackBirth != app.processBirth) return TrayDispatch::Refused;
    const auto spec = classify(hwnd);
    const auto uid = app.notifyUid;
    using Protocol = tray_wake::TrayWakeProtocol;
    if (uid > 0xffffu && (spec.protocol == Protocol::WeChat4NotifyV4 ||
                         spec.protocol == Protocol::QtTrayNotifyV4 ||
                         spec.protocol == Protocol::ListaryNotifyV4)) return TrayDispatch::Refused;
    POINT pt{};
    GetCursorPos(&pt);
    const WPARAM point = MAKEWPARAM(pt.x, pt.y);
    const bool dbl = gesture == TrayBridge::TrayGesture::Double && spec.allowPhase2Fallback;
    const auto post = [&](UINT msg, WPARAM wp, LPARAM lp) {
        if (!active() || !Launcher::TrayIntentCurrent(intent, hwnd) ||
            !activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd))) return TrayDispatch::Refused;
        if (!TraySnapshotCurrent(app, false, key, false, active)) return TrayDispatch::Changed;
        SetLastError(ERROR_SUCCESS);
        if (PostMessageW(hwnd, msg, wp, lp)) return TrayDispatch::Posted;
        return GetLastError() == ERROR_ACCESS_DENIED ? TrayDispatch::AccessDenied : TrayDispatch::Refused;
    };
    const auto once = [&](WPARAM wp, LPARAM lp) { return post(spec.callbackMsg, wp, lp); };
    const auto button = [&](WPARAM id) {
        if (dbl) return once(id, WM_LBUTTONDBLCLK);
        const auto first = once(id, WM_LBUTTONDOWN);
        if (first != TrayDispatch::Posted) return first;
        return once(id, WM_LBUTTONUP) == TrayDispatch::Posted ? TrayDispatch::Posted : TrayDispatch::Partial;
    };
    // Reading the process lifetime can outlive the ticket. A proven stale
    // target must not receive either a foreground grant or an input packet.
    if (!activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd)) || !active())
        return TrayDispatch::Refused;
    if (!TraySnapshotCurrent(app, false, key, false, active)) return TrayDispatch::Changed;
    AllowSetForegroundWindow(key.pid);
    const auto send = [&] {
        switch (spec.protocol) {
            case Protocol::WeChat4NotifyV4:
            case Protocol::QtTrayNotifyV4:
                return once(point, MAKELPARAM(NIN_SELECT, static_cast<WORD>(uid)));
            case Protocol::ElectronChromiumTray:
            case Protocol::WinFormsTray:
                return button(TrayUid(app, 1));
            case Protocol::ListaryNotifyV4:
                return once(point, MAKELPARAM(WM_LBUTTONUP, static_cast<WORD>(TrayUid(app, 1))));
            case Protocol::TauriTray:
                return button(TrayUid(app, 2));
            case Protocol::GeminiTray:
            case Protocol::MochiTray:
                return once(TrayUid(app, 1), WM_LBUTTONUP);
            case Protocol::DouyinTray:
                return once(TrayUid(app, 0x65), WM_LBUTTONUP);
            case Protocol::GameViewerTray:
                return once(TrayUid(app, 1), dbl ? WM_LBUTTONDBLCLK : WM_LBUTTONUP);
            case Protocol::HNotifyIconTray:
            case Protocol::WpfTaskbarIconTray:
                return button(uid);
            case Protocol::WeChat3Restore:
                return post(WM_SYSCOMMAND, SC_RESTORE, 0);
            default:
                return TrayDispatch::Refused;
        }
    };
    const auto sent = send();
    if (proof && sent == TrayDispatch::Posted) {
        proof->dispatchedCallback = key;
        proof->protocol = spec.protocol;
        proof->callbackMsg = spec.callbackMsg;
        if (callbackBirth && callbackBirth == app.processBirth) {
            proof->callback = key;
            proof->birth = callbackBirth;
        }
    }
    return sent;
}

bool TrayBridge::ActivateOrLaunchBackgroundApp(const BackgroundTrayApp& cached, HMONITOR monitor,
        TrayGesture gesture, std::shared_ptr<const activation_policy::Intent> pending) {
    // A launcher request keeps its original generation until the queue has
    // finished. Re-entering BeginIntent here would invalidate coalesced clicks.
    const auto event = NextTrayEvent();
    TraceTraySelection(event, cached, static_cast<unsigned>(gesture));
    if (pending && !Launcher::TrayIntentCurrent(*pending)) {
        LOG(L"Tray event=%llu terminal=superseded", event);
        return true;
    }
    auto app = cached;
    const auto activate = [&](HWND hwnd) {
        const bool live = IsCurrentTrayWindow(hwnd, app);
        if (app.trayInputAt && GetTickCount64() - app.trayInputAt >= 3000) {
            LOG(L"Tray event=%llu route=visible terminal=input-expired", event);
            Launcher::ReportTrayStatus(Launcher::kTrayInputExpired);
            return true;
        }
        if (!live) {
            LOG(L"Tray event=%llu route=visible verified=0 terminal=stale", event);
            return false;
        }
        // A queued activation has its own Launcher receipt. Do not call
        // submission proof of focus or display another error here.
        const bool accepted = pending
            ? Launcher::TrayIntentCurrent(*pending, hwnd) &&
              Launcher::ActivateTrayIfCurrent(Launcher::CurrentWindowKey(hwnd), *pending, monitor)
            : Launcher::ActivateWindow(hwnd, monitor);
        LOG(L"Tray event=%llu route=visible verified=1 terminal=activation-handoff accepted=%d", event, accepted);
        return pending || accepted;
    };
    if (const auto result = CheckTraySelection(app); result != ERROR_SUCCESS) {
        LOG(L"Tray event=%llu verified=0 terminal=0x%08lX", event, result);
        Launcher::ReportTrayStatus(result);
        return true;
    }
    ForgetStaleWindows(app);
    if (app.isVirtualGameWindow && !app.mainHwnd) {
        LOG(L"Tray event=%llu verified=0 terminal=no-virtual-window", event);
        Launcher::ReportTrayActionDenied();
        return false;
    }
    RecordUserTrayInteraction();
    if (app.isVirtualGameWindow && app.mainHwnd && IsWindow(app.mainHwnd)) {
        return activate(app.mainHwnd);
    }
    std::wstring fnLow =
        AppResolver::NormalizeLower(std::filesystem::path(app.exePath).filename().wstring());
    if (fnLow == L"qqsclauncher.exe" || fnLow == L"qqlauncher.exe") fnLow = L"qq.exe";
    else if (fnLow == L"timsclauncher.exe") fnLow = L"tim.exe";

    const bool isWeChatFamily =
        (app.pinKey == L"weixin" || app.pinKey.rfind(L"weixin#", 0) == 0 ||
         fnLow == L"weixin.exe" || fnLow == L"wechat.exe");
    const bool isQqFamily =
        (app.pinKey == L"qq" || app.pinKey == L"tim" || fnLow == L"qq.exe" || fnLow == L"tim.exe");
    const bool isSpecificMultiAccountSlot = TrayAccountSlot(app);
    // Identity constraints for a bound tray entry are not the same as an
    // account-specific prohibition on the app's own single-instance IPC.
    const bool strictMain = isSpecificMultiAccountSlot || app.callbackProof || app.mainProof ||
                            gesture != TrayGesture::Wake;
    const DWORD targetPid = app.callbackProof ? app.callbackProof.pid : app.pid;

    HWND visibleMain = nullptr;
    if (strictMain && app.mainHwnd &&
        (app.mainProof.pid == targetPid || CapturedTrayPanelCurrent(app, fnLow)) &&
        IsWindowVisible(app.mainHwnd) && !IsBogusHelperWindow(app.mainHwnd, fnLow, true)) {
        visibleMain = app.mainHwnd;
    } else {
        visibleMain = FindBestAppMainWindow(app.exePath, targetPid, app.name, /*allowHidden=*/false, strictMain);
    }
    if (isWeChatFamily && visibleMain && IsWindow(visibleMain)) {
        wchar_t cls[96]{};
        GetClassNameW(visibleMain, cls, ARRAYSIZE(cls));
        wchar_t title[160]{};
        InternalGetWindowText(visibleMain, title, ARRAYSIZE(title));
        WINDOWPLACEMENT wxWp{sizeof(wxWp)};
        RECT wxRc{};
        if (GetWindowPlacement(visibleMain, &wxWp)) wxRc = wxWp.rcNormalPosition;
        else GetWindowRect(visibleMain, &wxRc);
        if (!tray_wake::IsWeChatTrueMainWindowCandidate(cls, title, wxRc.right - wxRc.left,
                                                        wxRc.bottom - wxRc.top)) {
            visibleMain = nullptr;
        }
    } else if (visibleMain && !TrayPanelCurrent(visibleMain, fnLow)) {
        visibleMain = nullptr;
    }
    if (visibleMain && IsWindow(visibleMain) && IsWindowVisible(visibleMain) && !IsHungAppWindow(visibleMain)) {
        return activate(visibleMain);
    }

    // Only a live verified process may receive a tray request. No joining
    // input queues or granting every process foreground permission.
    const auto intent = pending ? *pending : Launcher::BeginIntent();
    const auto started = app.trayInputAt ? app.trayInputAt : GetTickCount64();
    if (!ScheduleTrayWake([copy = std::move(app), pending = std::move(pending), event, fnLow, isWeChatFamily, isQqFamily,
                          isSpecificMultiAccountSlot, strictMain, targetPid, intent, monitor, started, gesture]() {
        // The same deadline applies while queued and after dispatch. Once a
        // request may have reached the target, expiry cannot mean refusal.
        bool submitted = false, finished = false;
        const auto finish = [&](const wchar_t* reason, DWORD code = ERROR_SUCCESS) {
            if (finished) return;
            finished = true;
            LOG(L"Tray event=%llu submitted=%d terminal=%ls status=0x%08lX ms=%llu",
                event, submitted, reason, code, GetTickCount64() - started);
            if (code != ERROR_SUCCESS) Launcher::ReportTrayStatus(code);
        };
        const auto uncertainResult = [&] {
            return submitted ? Launcher::kTrayRequestUnconfirmed : Launcher::kTrayActionDenied;
        };
        try {
            (void)pending; // keep the weak coalescing token alive across dispatch and observation
            NativeWakeProof nativeProof;
            auto finishVisible = [&](HWND hwnd, bool requireCaptured = false,
                                     const BackgroundTrayApp* afterDispatch = nullptr) {
                if (afterDispatch && (!CapturedTrayPanelCurrent(*afterDispatch, fnLow) ||
                    GetForegroundWindow() != hwnd || GetTickCount64() - started >= 3000)) return false;
                const auto key = Launcher::CurrentWindowKey(hwnd);
                if (!key || !IsWindowVisible(hwnd) ||
                    (requireCaptured && !activation_policy::Same(key, copy.mainProof)) ||
                    (strictMain && key.pid != targetPid &&
                     (!activation_policy::Same(key, copy.mainProof) || !CapturedTrayPanelCurrent(copy, fnLow))) ||
                    !IsCurrentTrayWindow(hwnd, copy) || !TrayPanelCurrent(hwnd, fnLow) ||
                    !TraySlotUnique(afterDispatch ? *afterDispatch : copy, false, afterDispatch != nullptr)) return false;
                LOG(L"Tray event=%llu confirmation=visible", event);
                if (Launcher::TrayIntentCurrent(intent, hwnd)) {
                    if (!submitted && GetTickCount64() - started >= 3000) {
                        finish(L"expired", copy.trayInputAt ? Launcher::kTrayInputExpired : uncertainResult());
                        return true;
                    }
                    const bool accepted = Launcher::ActivateTrayIfCurrent(key, intent, monitor);
                    finish(accepted ? L"activation-handoff" : L"activation-not-accepted");
                } else {
                    finish(L"superseded");
                }
                return true;  // Never toggle or launch again after finding a real window.
            };
            bool observingWake = false;
            const auto current = [&] {
                if (finished) return false;
                if (!Launcher::TrayIntentCurrent(intent)) {
                    // The exact selected primary can become visible and gain
                    // focus between the visibility and foreground samples.
                    // Reconcile this one race only after a wake was submitted.
                    // Never discover a replacement or re-enter dispatch here.
                    if (observingWake && copy.mainHwnd && GetTickCount64() - started < 3000 &&
                        GetForegroundWindow() == copy.mainHwnd &&
                        Launcher::TrayIntentCurrent(intent, copy.mainHwnd) &&
                        GetForegroundWindow() == copy.mainHwnd && GetTickCount64() - started < 3000) {
                        if (nativeProof.callback) {
                            // This is a local observation record, not a cache repair.
                            auto observed = copy;
                            observed.trayCallbackHwnd = reinterpret_cast<HWND>(nativeProof.callback.hwnd);
                            observed.callbackProof = nativeProof.callback;
                            observed.callbackBirth = nativeProof.birth;
                            if (finishVisible(copy.mainHwnd, true, &observed)) return false;
                        } else if (finishVisible(copy.mainHwnd, true, &copy)) return false;
                    }
                    finish(L"superseded");
                    return false;
                }
                if (GetTickCount64() - started < 3000) return true;
                finish(L"expired", !submitted && copy.trayInputAt
                    ? Launcher::kTrayInputExpired : uncertainResult());
                return false;
            };
            if (!current()) return;
            bool uncertain = false;
            auto familyPids = LiveTrayFamily(copy, uncertain);
            if (!current()) return;
            LOG(L"Tray event=%llu intent=%llu live_primary=%d live_callback=%d family=%zu unknown=%d",
                event, intent.serial, familyPids.contains(copy.pid), familyPids.contains(copy.callbackProof.pid),
                familyPids.size(), uncertain);
            if (!TraySlotUnique(copy) || (copy.callbackProof && !familyPids.contains(copy.callbackProof.pid)) ||
                (gesture != TrayGesture::Wake && !familyPids.contains(copy.pid)) ||
                (uncertain && familyPids.empty())) {
                finish(L"identity", Launcher::kTrayActionDenied);
                return;
            }
            auto checkWokenWindow = [&]() -> HWND {
                if (strictMain) {
                    if (copy.mainHwnd && IsWindowVisible(copy.mainHwnd) &&
                        (copy.mainProof.pid == targetPid || CapturedTrayPanelCurrent(copy, fnLow)) &&
                        activation_policy::Same(copy.mainProof, Launcher::CurrentWindowKey(copy.mainHwnd)) &&
                        IsCurrentTrayWindow(copy.mainHwnd, copy) && TrayPanelCurrent(copy.mainHwnd, fnLow)) {
                        return copy.mainHwnd;
                    }
                    return FindBestAppMainWindow(copy.exePath, targetPid, copy.name,
                                                 /*allowHidden=*/false, /*strictPidOnly=*/true);
                }
                const std::wstring prefTitle = isQqFamily
                                                   ? ((fnLow == L"tim.exe") ? L"TIM" : L"QQ")
                                                   : ((fnLow == L"cloudmusic.exe") ? L"网易云音乐" : copy.name);
                return FindBestAppMainWindow(copy.exePath, copy.pid, prefTitle, /*allowHidden=*/false);
            };

            auto waitForWindow = [&](int samples, DWORD interval) {
                observingWake = submitted && gesture == TrayGesture::Wake;
                for (int i = 0; i < samples; ++i) {
                    if (finishVisible(checkWokenWindow()) || !current()) return true;
                    if (i + 1 < samples) Sleep(interval);
                }
                return false;
            };
            const std::wstring pinKeyLow = AppResolver::NormalizeLower(copy.pinKey);
            const std::wstring exePathLow = AppResolver::NormalizeLower(copy.exePath);
            const bool restrictedTarget = (copy.mainHwnd && Launcher::IsElevatedWindow(copy.mainHwnd)) ||
                (copy.trayCallbackHwnd && Launcher::IsElevatedWindow(copy.trayCallbackHwnd));
            const bool selfProtectedSecurityApp =
                !restrictedTarget && activation_tray::IsSecurityTrayLauncher(fnLow) && !isSpecificMultiAccountSlot;
            if (restrictedTarget || (familyPids.contains(copy.pid) && !TrayCanProxy(copy))) {
                if (selfProtectedSecurityApp) {
                    // 电脑管家 / 360 / 火绒等安全软件内核自保护常拦截 OpenProcess；
                    // 经桌面 Explorer 中完整性安全拉起其主界面（不提权、不绕过 UAC）。
                    const std::wstring launchExe = ResolveLaunchableMainExe(copy.exePath);
                    if (!launchExe.empty() && current()) {
                        const bool launched = LaunchDeElevatedViaExplorerToken(launchExe, {}, current);
                        submitted = launched;
                        LOG(L"Tray event=%llu route=security-shell accepted=%d", event, launched);
                        if (launched) {
                            finish(L"security-shell-posted");
                            return;
                        }
                    }
                }
                finish(L"authority", restrictedTarget ? Launcher::kTrayAccessDenied
                                                        : Launcher::kTrayActionDenied);
                return;
            }
            // Resolution, placement and COM acquisition can outlive this row.
            // Recheck at the last handoff, not just when the work was queued.
            const auto fallbackCurrent = [&] {
                if (finished) return false;
                DWORD status = CheckTraySelection(copy);
                if (status == ERROR_SUCCESS && ElevatedTrayRecipient(copy.mainHwnd, copy.mainProof))
                    status = Launcher::kTrayAccessDenied;
                if (status == ERROR_SUCCESS && ((copy.mainHwnd &&
                        !activation_policy::Same(copy.mainProof, Launcher::CurrentWindowKey(copy.mainHwnd))) ||
                    (familyPids.contains(copy.pid) && VerifyTrayPid(copy.pid, copy.exePath) != TrayProcess::Match)))
                    status = Launcher::kTrayChanged;
                if (status == ERROR_SUCCESS && familyPids.contains(copy.pid) && !TrayCanProxy(copy))
                    status = Launcher::kTrayActionDenied;
                // Token queries can pump or block too. Observe visibility only
                // after them. A visible panel is not proof of interactivity.
                HWND panel = nullptr;
                if (status == ERROR_SUCCESS) {
                    if (copy.mainHwnd && IsWindowVisible(copy.mainHwnd)) panel = copy.mainHwnd;
                    else if (targetPid && familyPids.contains(targetPid))
                        panel = FindBestAppMainWindow(copy.exePath, targetPid, copy.name, false, true);
                }
                if (panel) {
                    const auto key = Launcher::CurrentWindowKey(panel);
                    // A different unowned panel in that same PID cannot replace
                    // a still-live captured window. Do not wake the old one either.
                    if (!key || (copy.mainHwnd && !activation_policy::Same(key, copy.mainProof)) ||
                        (key.pid != targetPid && !CapturedTrayPanelCurrent(copy, fnLow)) ||
                        IsBogusHelperWindow(panel, fnLow, true) || IsHungAppWindow(panel))
                        status = Launcher::kTrayChanged;
                    else if (Launcher::IsElevatedWindow(panel))
                        status = Launcher::kTrayAccessDenied;
                    else if (GetTickCount64() - started < 3000 && finishVisible(panel, copy.mainHwnd != nullptr))
                        return false; // Launcher owns restore, modal validation and the focus receipt.
                    else
                        status = Launcher::kTrayChanged;
                }
                if (!current()) return false;
                // Token checks are external calls. Re-read the slot after them,
                // never retaining the snapshot lock across a Win32 handoff.
                if (status == ERROR_SUCCESS && TraySlotUnique(copy)) return current();
                finish(L"fallback-invalidated", status == ERROR_SUCCESS ? Launcher::kTrayChanged : status);
                return false;
            };
            const bool knownSingle = activation_tray::KnownSingleInstance(fnLow) &&
                tray_wake::CanRelaunchExeWhenProcessAlive(fnLow, pinKeyLow, isSpecificMultiAccountSlot);
            const bool preferElectronSingleInstance =
                knownSingle && tray_wake::IsElectronSingleInstanceRelaunchPreferred(fnLow, L"");

            // 豆包 / 豆包工作 / 飞书等 Chromium/Electron 单实例应用防卡死快路径：
            // 严禁先用硬编码 uid=0/1/2 轰炸托盘回调窗或走 Stage B2 跨进程强显隐藏 Chrome_WidgetWin_1（必发白屏/无响应死锁）；
            // 直接经桌面 Explorer 中完整性安全重拉起外层引导器，由其原生单实例 IPC 干净恢复渲染器与交互！
            if (gesture == TrayGesture::Wake && preferElectronSingleInstance && !uncertain && current()) {
                const std::wstring launchExe = ResolveLaunchableMainExe(copy.exePath);
                if (!launchExe.empty() && current()) {
                    const bool launched = LaunchDeElevatedViaExplorerToken(launchExe, {}, fallbackCurrent);
                    submitted = launched;
                    LOG(L"Tray event=%llu route=ipc accepted=%d", event, launched);
                    if (!launched) {
                        if (current()) finish(L"ipc-refused", Launcher::kTrayActionDenied);
                    } else if (!waitForWindow(22, 65) && current()) {
                        finish(L"ipc-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                    }
                    return; // even a failure may be a privilege refusal
                }
            }

            if (finishVisible(checkWokenWindow()) || !current()) return;

            // A tray gesture promises its protocol's callback, not that a main
            // window will appear. A Dock wake has the stronger restore contract.
            // Never infer a second click from a slow, absent or hidden surface.
            if (!familyPids.empty() && current()) {
                // Do not finalize inside a two-packet adapter: DOWN may
                // already have succeeded when UP notices the deadline.
                const auto sent = TryTriggerNativeTrayCallbackWindow(familyPids, copy, intent, gesture, [&] {
                    return GetTickCount64() - started < 3000 && Launcher::TrayIntentCurrent(intent);
                }, &nativeProof);
                submitted = sent == TrayDispatch::Posted || sent == TrayDispatch::Partial;
                LOG(L"Tray event=%llu route=callback dispatch=%d require_visible=%d",
                    event, static_cast<int>(sent), gesture == TrayGesture::Wake);
                if (sent == TrayDispatch::Changed) {
                    if (current()) finish(L"callback-changed", Launcher::kTrayChanged);
                    return;
                }
                if (sent == TrayDispatch::Refused || sent == TrayDispatch::Partial ||
                    sent == TrayDispatch::AccessDenied) {
                    if (current()) finish(L"callback-incomplete", sent == TrayDispatch::Partial
                        ? Launcher::kTrayRequestUnconfirmed : sent == TrayDispatch::AccessDenied
                        ? Launcher::kTrayAccessDenied : Launcher::kTrayActionDenied);
                    return;
                }
                if (sent == TrayDispatch::Posted) {
                    if (gesture != TrayGesture::Wake) {
                        finish(L"callback-posted");
                    } else if (nativeProof.protocol == tray_wake::TrayWakeProtocol::TauriTray &&
                               nativeProof.dispatchedCallback && nativeProof.callbackMsg) {
                        // 部分 Tauri/WRY tray-icon 应用（如 Oink 0.3.7）忽略左键单击，仅在双击时唤醒主窗；
                        // 先等待 540ms（Clash Verge / Cockpit Tools 约 25~150ms 即弹出，不触发补发），
                        // 仍未见主窗且目标未变更时再补发一次 WM_LBUTTONDBLCLK。
                        if (!waitForWindow(9, 60) && current()) {
                            const HWND cbHwnd = reinterpret_cast<HWND>(nativeProof.dispatchedCallback.hwnd);
                            const auto fresh = [&] { return GetTickCount64() - started < 3000 && Launcher::TrayIntentCurrent(intent); };
                            if (activation_policy::Same(nativeProof.dispatchedCallback, Launcher::CurrentWindowKey(cbHwnd)) &&
                                !Launcher::IsElevatedWindow(cbHwnd) &&
                                TraySlotUnique(copy) &&
                                TraySnapshotCurrent(copy, false, nativeProof.dispatchedCallback, false, fresh) &&
                                Launcher::TrayIntentCurrent(intent, cbHwnd)) {
                                AllowSetForegroundWindow(nativeProof.dispatchedCallback.pid);
                                if (PostMessageW(cbHwnd, nativeProof.callbackMsg, TrayUid(copy, 2), WM_LBUTTONDBLCLK)) {
                                    LOG(L"Tray event=%llu route=callback fallback=tauri-dblclk", event);
                                    if (!waitForWindow(14, 60) && current()) {
                                        finish(L"callback-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                                    }
                                } else if (current()) {
                                    finish(L"callback-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                                }
                            } else if (current()) {
                                finish(L"callback-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                            }
                        }
                    } else if (!waitForWindow(22, 60) && current()) {
                        finish(L"callback-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                    }
                    return;
                }
            }

            // A provider may have delivered the click before returning an error.
            // Only a failure *before* entering Invoke can take another route.
            if (!familyPids.empty() && current() && TraySlotUnique(copy, true)) {
                ScopedComInit comInit(COINIT_MULTITHREADED);
                bool entered = false;
                const auto beforeInvoke = [&] {
                    if (!TraySlotUnique(copy, true) || !TrayCanProxy(copy) ||
                        VerifyTrayPid(copy.pid, copy.exePath) != TrayProcess::Match ||
                        (copy.trayCallbackHwnd && (!activation_policy::Same(copy.callbackProof,
                            Launcher::CurrentWindowKey(copy.trayCallbackHwnd)) ||
                            Launcher::IsElevatedWindow(copy.trayCallbackHwnd))) || !current()) return false;
                    if (!TraySnapshotCurrent(copy, true, {}, false, current)) {
                        finish(L"provider-changed", Launcher::kTrayChanged);
                        return false;
                    }
                    entered = submitted = true;
                    return true;
                };
                const bool accepted = InvokeKnownTrayObject(copy, false, current, beforeInvoke);
                if (entered) {
                    LOG(L"Tray event=%llu route=provider entered=1 accepted=%d", event, accepted);
                    if (accepted && gesture != TrayGesture::Wake) {
                        finish(L"provider-accepted");
                    } else if (!waitForWindow(22, 60) && current()) {
                        finish(L"provider-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                    }
                    return;
                }
            }
            if (!current()) return;
            const bool isMsixApp =
                tray_wake::IsMsixProtectedExePath(exePathLow) || fnLow == L"chatgpt.exe";
            const bool skipDirectHiddenWake =
                tray_wake::ShouldSkipDirectHiddenWindowShow(fnLow, pinKeyLow, exePathLow);

            // 需求 4 核心防线（ChatGPT 等 MSIX/WindowsApps 应用）：
            // 严禁走 Stage B2 强显隐藏 Electron 伴侣窗或 Stage C 裸启受保护 WindowsApps exe（会触发拒访或崩溃闪退）；
            // 直接读取存活进程的包 AUMID 并经 Out-of-Proc COM IApplicationActivationManager 干净唤醒！
            if (isMsixApp) {
                // A package ID identifies an application, not an account. Prefer
                // the captured primary. Only an explicit, still-bound callback
                // may supply an ID when that primary has no application ID.
                // Family discovery (including a same-image sibling) is not proof.
                DWORD failure = Launcher::kTrayActionDenied;
                const DWORD delegate = copy.trayCallbackHwnd && copy.callbackProof && copy.callbackBirth &&
                    copy.callbackProof.pid != copy.pid ? copy.callbackProof.pid : 0;
                for (DWORD p : {copy.pid, delegate}) {
                    if (isSpecificMultiAccountSlot || !copy.processBirth || !p ||
                        !familyPids.contains(p) || !fallbackCurrent()) break;
                    winrt::handle hp{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, p)};
                    if (!hp) {
                        if (GetLastError() == ERROR_ACCESS_DENIED) failure = Launcher::kTrayAccessDenied;
                        break;
                    }
                    UINT32 length = 0;
                    const LONG query = GetApplicationUserModelId(hp.get(), &length, nullptr);
                    if (query == APPMODEL_ERROR_NO_APPLICATION || query == APPMODEL_ERROR_NO_PACKAGE ||
                        query == ERROR_NOT_FOUND) continue;
                    if (query != ERROR_INSUFFICIENT_BUFFER || length <= 1) {
                        if (query == ERROR_ACCESS_DENIED) failure = Launcher::kTrayAccessDenied;
                        break;
                    }
                    std::wstring id(length, L'\0');
                    const LONG read = GetApplicationUserModelId(hp.get(), &length, id.data());
                    if (read != ERROR_SUCCESS) {
                        if (read == ERROR_ACCESS_DENIED) failure = Launcher::kTrayAccessDenied;
                        break;
                    }
                    while (!id.empty() && id.back() == L'\0') id.pop_back();
                    if (id.empty() || id.find(L'\0') != std::wstring::npos || !current()) break;
                    ScopedComInit comInit(COINIT_APARTMENTTHREADED);
                    winrt::com_ptr<IApplicationActivationManager> aam;
                    const auto created = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr,
                                                         CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(aam.put()));
                    if (FAILED(created) || !aam) {
                        if (created == E_ACCESSDENIED) failure = Launcher::kTrayAccessDenied;
                        break;
                    }
                    if (WaitForSingleObject(hp.get(), 0) != WAIT_TIMEOUT ||
                        VerifyTrayPid(p, copy.exePath) != TrayProcess::Match || !fallbackCurrent()) break;
                    DWORD activatedPid = 0;
                    const auto result = aam->ActivateApplication(id.c_str(), nullptr, AO_NONE, &activatedPid);
                    if (FAILED(result)) {
                        if (result == E_ACCESSDENIED) failure = Launcher::kTrayAccessDenied;
                        break;
                    }
                    submitted = true;
                    LOG(L"Tray event=%llu route=msix delegated=%d accepted=1", event, p != copy.pid);
                    if (!waitForWindow(22, 65) && current())
                        finish(L"msix-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                    return;
                }
                if (current()) finish(L"msix-unavailable", failure);
                return;
            }

            // 阶段 B2（架构铁律：必须排在 Stage C ReLaunch 之前！直接唤醒同进程已存在的隐藏主窗口，绝不先盲目重启 .exe 弹新登录窗！）
            // 需求 2 防线：对飞书/Lark 等 Electron 单实例应用跳过跨进程暴力 ShowWindow 隐藏 Chrome_WidgetWin_1，
            // 防止绕过其内部托盘/渲染恢复状态机导致弹出后完全无法操作！
            if (!skipDirectHiddenWake) {
                const std::wstring wantTitle = isQqFamily
                                                   ? ((fnLow == L"tim.exe") ? L"TIM" : L"QQ")
                                                   : ((fnLow == L"qqmusic.exe") ? L"QQ音乐"
                                                      : (fnLow == L"cloudmusic.exe") ? L"网易云音乐"
                                                      : (isWeChatFamily ? L"微信" : copy.name));
                HWND hiddenMain = (copy.mainHwnd && copy.mainProof.pid == targetPid &&
                                   activation_policy::Same(copy.mainProof, Launcher::CurrentWindowKey(copy.mainHwnd)) &&
                                   IsCurrentTrayWindow(copy.mainHwnd, copy) &&
                                   !IsBogusHelperWindow(copy.mainHwnd, fnLow, true))
                                      ? copy.mainHwnd
                                      : FindBestAppMainWindow(copy.exePath, targetPid, wantTitle,
                                                              /*allowHidden=*/true, strictMain);
                if (hiddenMain && IsWindow(hiddenMain)) {
                    const auto key = Launcher::CurrentWindowKey(hiddenMain);
                    wchar_t hCls[96]{};
                    if (!key || !GetClassNameW(hiddenMain, hCls, ARRAYSIZE(hCls))) {
                        if (current()) finish(L"hidden-stale", Launcher::kTrayChanged);
                        return;
                    }
                    // 架构级硬防线（BUG-6/8/16/17）：对所有现代自绘/GPU 托管框架隐藏窗
                    // （Chromium/Electron、Avalonia UI、WPF HwndWrapper、Qt QWindow、CEF CefTopWindow、Tauri、WinUI3）
                    // 严禁跨进程裸调 SW_SHOW / SC_RESTORE，彻底消灭绕过框架 Show() 生命周期导致的死黑屏、空壳与白屏卡死！
                    if (finishVisible(hiddenMain) || !current()) return;
                    if (!tray_wake::IsModernGpuManagedHiddenWindowClass(hCls) &&
                        IsCurrentTrayWindow(hiddenMain, copy) && TrayPanelCurrent(hiddenMain, fnLow) &&
                        !Launcher::IsElevatedWindow(hiddenMain) &&
                        !IsHungAppWindow(hiddenMain) && activation_policy::Same(key, Launcher::CurrentWindowKey(hiddenMain))) {
                        WINDOWPLACEMENT wp{sizeof(wp)};
                        const bool restoreMax = GetWindowPlacement(hiddenMain, &wp) &&
                                                (wp.flags & WPF_RESTORETOMAXIMIZED) != 0;
                        if (!fallbackCurrent()) return;
                        if (!activation_policy::Same(key, Launcher::CurrentWindowKey(hiddenMain)) ||
                            !TraySlotUnique(copy)) {
                            finish(L"hidden-replaced", Launcher::kTrayChanged);
                            return;
                        }
                        if (IsWindowVisible(hiddenMain)) {
                            if (!finishVisible(hiddenMain, copy.mainHwnd != nullptr) && current())
                                finish(L"hidden-replaced", Launcher::kTrayChanged);
                            return;
                        }
                        if (!current()) return;
                        SetLastError(ERROR_SUCCESS);
                        if (ShowWindowAsync(hiddenMain, restoreMax ? SW_SHOWMAXIMIZED : SW_RESTORE)) {
                            submitted = true;
                            for (int i = 0; i < 8; ++i) {
                                if (!activation_policy::Same(key, Launcher::CurrentWindowKey(hiddenMain))) break;
                                if (finishVisible(hiddenMain) || !current()) return;
                                Sleep(35);
                            }
                            if (current()) finish(L"hidden-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                        } else {
                            const bool denied = GetLastError() == ERROR_ACCESS_DENIED;
                            if (current()) finish(L"hidden-refused", denied ? Launcher::kTrayAccessDenied
                                                                            : Launcher::kTrayActionDenied);
                        }
                        return; // no new process after a refused restore
                    }
                }
            }

            // The PID set gathered before a callback may now be entirely
            // stale. Re-query before relaunching, and fail closed when access
            // is denied or when the selection names a specific account.
            if (finishVisible(checkWokenWindow()) || !current()) return;
            familyPids = LiveTrayFamily(copy, uncertain);
            const std::wstring launchExe = ResolveLaunchableMainExe(copy.exePath);
            const bool allowSafeSingleInstanceRelaunch =
                !launchExe.empty() && current() &&
                activation_tray::CanRelaunch(isSpecificMultiAccountSlot, !familyPids.empty(), uncertain, knownSingle);
            if (allowSafeSingleInstanceRelaunch) {
                const std::wstring relaunchArgs = (fnLow == L"cloudmusic.exe") ? L"--orpheus" : L"";
                const bool launched = LaunchDeElevatedViaExplorerToken(launchExe, relaunchArgs, fallbackCurrent);
                submitted = launched;
                LOG(L"Tray event=%llu route=relaunch accepted=%d", event, launched);
                if (launched) {
                    if (!waitForWindow((fnLow == L"cloudmusic.exe") ? 14 : 22, 65) && current())
                        finish(L"relaunch-unconfirmed", Launcher::kTrayRequestUnconfirmed);
                    return;
                }
            }
            if (current()) finish(L"no-route", Launcher::kTrayActionDenied);
        } catch (...) {
            if (Launcher::TrayIntentCurrent(intent)) finish(L"exception", uncertainResult());
            else finish(L"superseded");
        }
    })) {
        // Consume the user request even on a scheduling failure: callers
        // must not interpret a busy service as a reason to launch a duplicate.
        LOG(L"Tray event=%llu terminal=queue-unavailable", event);
        Launcher::ReportTrayActionDenied();
    }
    return true;
}

bool TrayBridge::ToggleBackgroundApp(const BackgroundTrayApp& cached, TrayGesture gesture) {
    auto app = cached;
    if (const auto result = CheckTraySelection(app); result != ERROR_SUCCESS) {
        const auto event = NextTrayEvent();
        TraceTraySelection(event, app, static_cast<unsigned>(gesture));
        LOG(L"Tray event=%llu verified=0 terminal=0x%08lX", event, result);
        Launcher::ReportTrayStatus(result);
        return true;
    }
    ForgetStaleWindows(app);
    RecordUserTrayInteraction();
    const std::wstring fnLow =
        AppResolver::NormalizeLower(std::filesystem::path(app.exePath).filename().wstring());
    const bool isWeChatFamily = (fnLow == L"weixin.exe" || fnLow == L"wechat.exe" ||
                                 app.pinKey.rfind(L"weixin", 0) == 0);
    const bool isSpecificMultiAccountSlot = TrayAccountSlot(app);
    // Identity constraints for a bound tray entry are not the same as an
    // account-specific prohibition on the app's own single-instance IPC.
    const bool strictMain = isSpecificMultiAccountSlot || app.callbackProof || app.mainProof ||
                            gesture != TrayGesture::Wake;
    const DWORD targetPid = app.callbackProof ? app.callbackProof.pid : app.pid;

    HWND visibleMain = nullptr;
    if (strictMain && app.mainHwnd &&
        (app.mainProof.pid == targetPid || CapturedTrayPanelCurrent(app, fnLow)) && IsWindowVisible(app.mainHwnd) &&
        !IsIconic(app.mainHwnd) && !IsBogusHelperWindow(app.mainHwnd, fnLow, true)) {
        visibleMain = app.mainHwnd;
    } else {
        visibleMain = FindBestAppMainWindow(app.exePath, targetPid, app.name, /*allowHidden=*/false, strictMain);
    }

    if (isWeChatFamily && visibleMain && IsWindow(visibleMain)) {
        wchar_t cls[96]{};
        GetClassNameW(visibleMain, cls, ARRAYSIZE(cls));
        wchar_t title[160]{};
        InternalGetWindowText(visibleMain, title, ARRAYSIZE(title));
        WINDOWPLACEMENT wxWp{sizeof(wxWp)};
        RECT wxRc{};
        if (GetWindowPlacement(visibleMain, &wxWp)) wxRc = wxWp.rcNormalPosition;
        else GetWindowRect(visibleMain, &wxRc);
        if (!tray_wake::IsWeChatTrueMainWindowCandidate(cls, title, wxRc.right - wxRc.left,
                                                        wxRc.bottom - wxRc.top)) {
            visibleMain = nullptr;
        }
    } else if (visibleMain && !TrayPanelCurrent(visibleMain, fnLow)) {
        visibleMain = nullptr;
    }
    if (visibleMain && IsWindow(visibleMain) && IsWindowVisible(visibleMain) && !IsIconic(visibleMain)) {
        DWORD cloaked = 0;
        const bool isCloaked = SUCCEEDED(DwmGetWindowAttribute(visibleMain, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
                               cloaked != 0;
        if (!isCloaked) {
            if (Launcher::CanCollapseWindow(visibleMain) && IsCurrentTrayWindow(visibleMain, app)) {
                const auto event = NextTrayEvent();
                TraceTraySelection(event, app, static_cast<unsigned>(gesture));
                if (app.trayInputAt && GetTickCount64() - app.trayInputAt >= 3000) {
                    LOG(L"Tray event=%llu terminal=input-expired", event);
                    Launcher::ReportTrayStatus(Launcher::kTrayInputExpired);
                    return true;
                }
                const bool minimized = Launcher::MinimizeWindow(visibleMain);
                LOG(L"Tray event=%llu verified=1 terminal=minimize-handoff accepted=%d", event, minimized);
                if (minimized) return true;
                Launcher::ReportTrayActionDenied();
                return false;
            }
        }
    }
    return ActivateOrLaunchBackgroundApp(app, nullptr, gesture);
}

std::vector<TrayIconEntry> TrayBridge::EnumerateTrayIcons() {
    std::vector<TrayIconEntry> out;
    winrt::com_ptr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(uia.put()))) ||
        !uia) {
        return out;
    }

    if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        if (HWND notify = FindWindowExW(tray, nullptr, L"TrayNotifyWnd", nullptr)) {
            CollectFromHwnd(uia.get(), notify, false, out);
        }
        // Windows 11 22H2~25H2 固定托盘图标直接承载于 Shell_TrayWnd 下 XAML DesktopWindowContentBridge
        CollectFromHwnd(uia.get(), tray, false, out);
    }
    if (HWND overflow = FindWindowW(L"NotifyIconOverflowWindow", nullptr)) {
        CollectFromHwnd(uia.get(), overflow, true, out);
    }
    if (HWND topOverflow = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr)) {
        CollectFromHwnd(uia.get(), topOverflow, true, out);
    }
    return out;
}

bool TrayBridge::InvokeTrayIcon(const std::wstring& name) {
    BackgroundTrayApp app{};
    app.name = name;
    const auto intent = Launcher::BeginIntent();
    return InvokeKnownTrayObject(app, false, [&] { return Launcher::IntentCurrent(intent); });
}

namespace {

constexpr int kNativeCmdIdBase = 100000;

std::wstring CleanWin32MenuLabel(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'\t') break;
        // 剥离 (&X) 形式的 Win32 助记符括号
        if (raw[i] == L'(' && i + 3 < raw.size() && raw[i + 1] == L'&' && raw[i + 3] == L')') {
            i += 3;
            continue;
        }
        if (raw[i] == L'&') {
            if (i + 1 < raw.size() && raw[i + 1] == L'&') {
                out.push_back(L'&');
                ++i;
            }
            continue;
        }
        out.push_back(raw[i]);
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\r' || out.back() == L'\n')) {
        out.pop_back();
    }
    return out;
}

void ExtractWin32HMenuTree(HMENU hMenu, int depth, std::vector<ContextMenuItem>& outItems) {
    if (!hMenu || depth > 3) return;
    const int count = GetMenuItemCount(hMenu);
    if (count <= 0) return;

    for (int i = 0; i < count; ++i) {
        const UINT state = GetMenuState(hMenu, static_cast<UINT>(i), MF_BYPOSITION);
        if (state == 0xFFFFFFFF) continue;

        if ((state & MF_SEPARATOR) != 0) {
            if (!outItems.empty() && !outItems.back().separator) {
                outItems.push_back(ContextMenuItem::Separator());
            }
            continue;
        }

        wchar_t textBuf[256]{};
        GetMenuStringW(hMenu, static_cast<UINT>(i), textBuf, ARRAYSIZE(textBuf), MF_BYPOSITION);
        const std::wstring label = CleanWin32MenuLabel(textBuf);
        if (label.empty()) {
            if (!outItems.empty() && !outItems.back().separator) {
                outItems.push_back(ContextMenuItem::Separator());
            }
            continue;
        }

        ContextMenuItem item;
        item.label = label;
        item.enabled = ((state & (MF_DISABLED | MF_GRAYED)) == 0);
        item.checked = ((state & MF_CHECKED) != 0);
        item.destructive = (label == L"退出" || label == L"Exit" || label == L"Quit");

        HMENU hSub = GetSubMenu(hMenu, i);
        if (hSub != nullptr) {
            ExtractWin32HMenuTree(hSub, depth + 1, item.children);
            item.id = 0;
        } else {
            const UINT rawId = GetMenuItemID(hMenu, i);
            if (rawId == 0 || rawId > 0xFFFFu) {
                item.enabled = false;
            } else {
                item.id = kNativeCmdIdBase + static_cast<int>(rawId);
            }
        }
        outItems.push_back(std::move(item));
    }

    while (!outItems.empty() && outItems.back().separator) {
        outItems.pop_back();
    }
}

struct TrayRightClickTarget {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    UINT callbackMsg = 0;
    WPARAM uid = 0;
    bool supportsWin32HMenu = false;
    bool usesContextMenuLParam = false;
    bool upOnly = false;
    bool fallbackContextMenuV4 = false;
};

TrayRightClickTarget FindTrayRightClickTarget(const BackgroundTrayApp& app,
        const std::unordered_set<DWORD>* verified = nullptr, bool* blocked = nullptr) {
    bool uncertain = false;
    const auto queried = verified ? std::unordered_set<DWORD>{} : LiveTrayFamily(app, uncertain);
    const auto& familyPids = verified ? *verified : queried;
    TrayRightClickTarget found{};
    if (familyPids.empty()) return found;

    auto matchHwnd = [&](HWND hwnd) -> bool {
        if (!hwnd || !IsWindow(hwnd)) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || familyPids.find(pid) == familyPids.end()) return false;

        wchar_t title[128]{};
        InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
        wchar_t cls[128]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));

        // 1. Tauri / WRY tray_icon_app (如 Clash Verge / Cockpit Tools 走 WM_RBUTTONUP，Oink 0.3.7 走 NOTIFYICON_VERSION_4 WM_CONTEXTMENU -> #32768 原生 HMENU)
        if (wcscmp(cls, L"tray_icon_app") == 0) {
            found = {hwnd, pid, 0x1772, TrayUid(app, 2), true, false, false, true};
            return true;
        }
        // 2. Electron / Chromium / OwlElectron (如 WorkBuddy / Antigravity / ChatGPT / Chrome)
        if (wcscmp(cls, L"Chrome_StatusTrayWindow") == 0) {
            if (tray_wake::IsIgnoredDummyTrayWindow(QueryTrayProcessImageNameLower(pid), cls)) {
                return false;
            }
            found = {hwnd, pid, WM_APP + 1 /*0x8001*/, TrayUid(app, 1), true, false};
            return true;
        }
        if (wcsstr(cls, L"NotifyIconHostWindow") != nullptr) {
            found = {hwnd, pid, WM_APP + 1 /*0x8001*/, TrayUid(app, 1), true, false};
            return true;
        }
        // 3. 抖音托盘守护 (douyin_tray.exe, Cls="TRAY_CLASS")
        // 真机实证（8.8.1）：WM_CONTEXTMENU 零响应；发送 (uid, WM_RBUTTONUP) 立即弹出 LynxContextMenu！
        if (wcscmp(cls, L"TRAY_CLASS") == 0) {
            found = {hwnd, pid, 0x041B, TrayUid(app, 0x65), false, false, true};
            return true;
        }
        // 4. 网易 UU 远程 (GameViewer.exe, Title="CA4BDE8A-7139-44FE-96B2-9CF79E381B20")
        if (_wcsicmp(title, L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20") == 0) {
            found = {hwnd, pid, 0x07E9, TrayUid(app, 1), false, false};
            return true;
        }
        // 5. 微信 4.2 / Qt5/Qt6 ("WxTrayIconMessageWindow" / "QTrayIconMessageWindow")
        if (wcscmp(title, L"WxTrayIconMessageWindow") == 0 ||
            wcsstr(cls, L"WxTrayIconMessageWindowClass") != nullptr) {
            found = {hwnd, pid, 0x8385, app.notifyUid, false, true};
            return true;
        }
        if (wcscmp(title, L"QTrayIconMessageWindow") == 0 ||
            wcsstr(title, L"TrayIconMessageWindow") != nullptr ||
            wcsstr(cls, L"QSystemTrayIconSys") != nullptr) {
            found = {hwnd, pid, WM_APP + 101 /*0x8065*/, app.notifyUid, false, true};
            return true;
        }
        // 6. H.NotifyIcon (如 v2rayN.exe, Cls="H.NotifyIcon_*")
        if (wcsncmp(cls, L"H.NotifyIcon_", 13) == 0) {
            found = {hwnd, pid, WM_USER + 1 /*0x0401*/, app.notifyUid, false, true};
            return true;
        }
        // 7. Listary ("ListaryRustTrayHost") — 机器码实证 uCallbackMessage = 0x8055 (NOTIFYICON_VERSION_4, LOWORD(lParam)==0x7B)
        if (wcscmp(cls, L"ListaryRustTrayHost") == 0) {
            found = {hwnd, pid, 0x8055, TrayUid(app, 1), true, true};
            return true;
        }
        // 7B. Google Gemini ("Gemini.AppLauncher.MessageWindow") — 机器码实证 uCallbackMessage = WM_APP (0x8000), LOWORD(lParam)==0x205
        if (wcscmp(cls, L"Gemini.AppLauncher.MessageWindow") == 0) {
            found = {hwnd, pid, WM_APP /*0x8000*/, TrayUid(app, 1), true, false};
            return true;
        }
        // 7C. 噜噜伴伴 ("HwndWrapper[Mochi.Desktop;;...]") — IL 实证 uCallbackMessage = 0x042A (WM_USER+42), 挂在无 Owner 的根窗口上
        if (wcsncmp(cls, L"HwndWrapper[Mochi.Desktop", 25) == 0 && GetWindow(hwnd, GW_OWNER) == nullptr) {
            found = {hwnd, pid, 0x042A /*WM_USER+42*/, TrayUid(app, 1), false, false};
            return true;
        }
        // 8. Everything ("EVERYTHING_TASKBAR_NOTIFICATION")
        if (wcscmp(cls, L"EVERYTHING_TASKBAR_NOTIFICATION") == 0) {
            found = {hwnd, pid, WM_USER, 0, true, false};
            return true;
        }
        // 9. .NET WinForms NotifyIcon ("WindowsForms10.Window.*") -> 微软官方固定常量 WM_USER + 1024 (0x0800)
        if (wcsncmp(cls, L"WindowsForms10.Window.", 22) == 0 && !IsWindowVisible(hwnd)) {
            found = {hwnd, pid, WM_USER + 1024 /*0x0800*/, TrayUid(app, 1), false, false};
            return true;
        }
        // 10. Wallpaper Engine ("WPTray" / "WallpaperEngine*") -> 标准托盘消息窗口
        if (wcscmp(cls, L"WPTray") == 0 || wcsncmp(cls, L"WallpaperEngineTray", 19) == 0) {
            found = {hwnd, pid, WM_USER + 1 /*0x0401*/, TrayUid(app, 1), true, false};
            return true;
        }
        return false;
    };

    // UX-01 安全红线：严禁对未知协议的自定义托盘窗口（如网易云 orpheus_trayicon_window）或 app.mainHwnd
    // 盲猜并群发 WM_USER / WM_APP 消息（极易命中目标软件内部退出/销毁消息或空指针解引用导致第三方软件瞬间闪退！）
    // 仅放行明确遵循 Hardcodet.NotifyIcon.Wpf 协议的 WindowMessageSink / WPFTaskbarIcon，其余未登记协议一律返回空，
    // 交由安全验证后的 Explorer 原生代理或 MacDock 安全兜底菜单处理。
    auto matchKnownWpfSink = [&](HWND hwnd) -> bool {
        if (!hwnd || !IsWindow(hwnd)) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || familyPids.find(pid) == familyPids.end()) return false;
        wchar_t cls[128]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
        if (wcscmp(cls, L"WindowMessageSink") == 0 || wcsncmp(cls, L"WPFTaskbarIcon", 14) == 0) {
            found = {hwnd, pid, WM_USER /*0x0400*/, app.notifyUid, false, false};
            return true;
        }
        return false;
    };
    const auto selected = UniqueTrayCallback(app, familyPids, [&](HWND h) {
        return matchHwnd(h) || matchKnownWpfSink(h);
    }, blocked);
    if (!selected) return {};
    if ((found.usesContextMenuLParam && found.uid > 0xffffu) ||
        !activation_policy::Same(selected, Launcher::CurrentWindowKey(found.hwnd))) {
        if (blocked) *blocked = true;
        return {};
    }
    return found;
}

std::atomic<int> g_explorerTrayProxyDepth{0};
// One superseding request can wait for a cancelled provider without
// producing an unbounded queue or racing an extra local menu.
std::atomic<unsigned> g_nativeMenuWorkers{0};

}  // namespace

namespace {

std::atomic<uint64_t> g_lastUserTrayInteractionMs{0};

void GrantForegroundPermissionToTarget(DWORD targetPid) {
    if (targetPid > 4) AllowSetForegroundWindow(targetPid);
}

}  // namespace

bool TrayBridge::IsExplorerTrayProxyActive() {
    return g_explorerTrayProxyDepth.load(std::memory_order_acquire) > 0;
}

void TrayBridge::RecordUserTrayInteraction() {
    g_lastUserTrayInteractionMs.store(GetTickCount64(), std::memory_order_relaxed);
}

bool TrayBridge::IsWithinUserTrayClickSuppressionWindow(uint64_t windowMs) {
    const uint64_t last = g_lastUserTrayInteractionMs.load(std::memory_order_relaxed);
    if (last == 0) return false;
    const uint64_t now = GetTickCount64();
    return (now >= last) && (now - last <= windowMs);
}

namespace {
// Protected alongside g_lastNativeTrayPopup by g_lastNativePopupPidsMutex.
activation_policy::WindowKey g_lastNativeTrayOwner;

bool NativeTrayOwnerCurrent(HWND popup, const activation_policy::WindowKey& expected) {
    const HWND actual = GetWindow(popup, GW_OWNER);
    if (!actual) return !expected;
    return activation_policy::Same(expected, Launcher::CurrentWindowKey(actual));
}
}  // namespace

void TrayBridge::DismissActiveNativeTrayPopup() {
    activation_policy::WindowKey old, parent;
    {
        std::lock_guard lock(g_lastNativePopupPidsMutex);
        old = g_lastNativeTrayPopup;
        parent = g_lastNativeTrayOwner;
        g_lastNativeTrayPopup = {};
        g_lastNativeTrayOwner = {};
    }
    // The first #32768 on the desktop may belong to another application.
    // Never close an unrelated menu or every popup in a process family.
    const HWND hwnd = reinterpret_cast<HWND>(old.hwnd);
    if (!old || !IsWindowVisible(hwnd) ||
        !activation_policy::Same(old, Launcher::CurrentWindowKey(hwnd))) return;
    wchar_t cls[128]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return;
    if ((wcscmp(cls, L"#32768") == 0 ||
         wcscmp(cls, L"LynxContextMenu") == 0 ||
         (wcsncmp(cls, L"Qt", 2) == 0 && wcsstr(cls, L"QWindowPopupSaveBits"))) &&
        NativeTrayOwnerCurrent(hwnd, parent) &&
        activation_policy::Same(old, Launcher::CurrentWindowKey(hwnd))) {
        PostMessageW(hwnd, WM_CANCELMODE, 0, 0);
        // 实证原生 Win32 #32768 菜单会忽略 WM_CANCELMODE，需补发 VK_ESCAPE 才能真正关闭
        if (wcscmp(cls, L"#32768") == 0) {
            PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
            PostMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
        }
    }
}

std::vector<ContextMenuItem> TrayBridge::CaptureNativeTrayMenu(const BackgroundTrayApp& app,
                                                               HWND& outCallbackHwnd) {
    RecordUserTrayInteraction();
    outCallbackHwnd = nullptr;
    std::vector<ContextMenuItem> captured;
    uint64_t generation = 0;
    {
        std::lock_guard lock(g_lastNativePopupPidsMutex);
        generation = ++g_menuCaptureGeneration;
        g_menuCommandOwner = {};
        g_capturedMenuCommands.clear();
    }

    const TrayRightClickTarget target = FindTrayRightClickTarget(app);
    if (!target.hwnd || !target.supportsWin32HMenu) return captured;

    const auto callback = Launcher::CurrentWindowKey(target.hwnd);
    if (!callback || callback.pid != target.pid || Launcher::IsElevatedWindow(target.hwnd) ||
        !IsCurrentTrayWindow(target.hwnd, app)) return captured;
    std::unordered_set<HWND> visibleMenus;
    HWND current = nullptr;
    while ((current = FindWindowExW(nullptr, current, L"#32768", nullptr)) != nullptr) {
        if (IsWindowVisible(current)) visibleMenus.insert(current);
    }

    DismissActiveNativeTrayPopup();
    if (app.isVirtualGameWindow) {
        return captured;
    }
    const auto stillOwned = [&] {
        return activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd));
    };
    if (!stillOwned()) return captured;
    GrantForegroundPermissionToTarget(target.pid);
    if (!stillOwned() || !PostMessageW(target.hwnd, target.callbackMsg, target.uid, WM_RBUTTONDOWN) ||
        !stillOwned() || !PostMessageW(target.hwnd, target.callbackMsg, target.uid, WM_RBUTTONUP))
        return captured;

    HWND hPopup = nullptr;
    activation_policy::WindowKey menuProof;
    auto scanPopup = [&](int maxWait) -> HWND {
        for (int wait = 0; wait < maxWait; ++wait) {
            Sleep(3);
            HWND cand = nullptr;
            while ((cand = FindWindowExW(nullptr, cand, L"#32768", nullptr)) != nullptr) {
                if (!IsWindowVisible(cand)) continue;
                DWORD popPid = 0;
                GetWindowThreadProcessId(cand, &popPid);
                if (popPid == target.pid && !visibleMenus.contains(cand) &&
                    activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd))) {
                    menuProof = Launcher::CurrentWindowKey(cand);
                    if (!menuProof || menuProof.pid != callback.pid) continue;
                    return cand;
                }
            }
        }
        return nullptr;
    };
    hPopup = scanPopup(42);
    if (!hPopup && target.fallbackContextMenuV4 && target.uid <= 0xffffu && stillOwned()) {
        POINT pt{};
        GetCursorPos(&pt);
        GrantForegroundPermissionToTarget(target.pid);
        if (stillOwned() &&
            PostMessageW(target.hwnd, target.callbackMsg, MAKEWPARAM(pt.x, pt.y),
                         MAKELPARAM(WM_CONTEXTMENU, static_cast<WORD>(target.uid)))) {
            hPopup = scanPopup(42);
        }
    }

    if (hPopup) {
        const auto popupCurrent = [&] {
            return stillOwned() && IsWindowVisible(hPopup) &&
                   activation_policy::Same(menuProof, Launcher::CurrentWindowKey(hPopup));
        };
        DWORD_PTR menuRes = 0;
        if (popupCurrent() &&
            SendMessageTimeoutW(hPopup, 0x01E1 /*MN_GETHMENU*/, 0, 0, SMTO_ABORTIFHUNG, 200, &menuRes) &&
            menuRes && popupCurrent()) {
            ExtractWin32HMenuTree(reinterpret_cast<HMENU>(menuRes), 0, captured);
        }
        if (!popupCurrent()) return {};
        PostMessageW(hPopup, WM_CANCELMODE, 0, 0);
        PostMessageW(hPopup, WM_KEYDOWN, VK_ESCAPE, 0);
        PostMessageW(hPopup, WM_KEYUP, VK_ESCAPE, 0);
        if (!captured.empty() && stillOwned()) {
            // Never map a disabled, stale or out-of-range item to another command.
            std::unordered_set<int> allowed;
            const auto collect = [&](auto&& self, const std::vector<ContextMenuItem>& items) -> void {
                for (const auto& item : items) {
                    if (!item.enabled || item.separator) continue;
                    if (!item.children.empty()) self(self, item.children);
                    else if (item.id > kNativeCmdIdBase && item.id <= kNativeCmdIdBase + 0xFFFF)
                        allowed.insert(item.id);
                }
            };
            collect(collect, captured);
            std::lock_guard lock(g_lastNativePopupPidsMutex);
            if (generation != g_menuCaptureGeneration) return {};
            g_capturedMenuCommands = std::move(allowed);
            g_menuCommandOwner = callback;
            outCallbackHwnd = target.hwnd;
        } else {
            captured.clear();
        }
    }
    return captured;
}

bool TrayBridge::InvokeNativeTrayMenuCommand(HWND callbackHwnd, int commandId) {
    RecordUserTrayInteraction();
    const auto callback = Launcher::CurrentWindowKey(callbackHwnd);
    if (!callback || commandId <= kNativeCmdIdBase || commandId > kNativeCmdIdBase + 0xFFFF ||
        Launcher::IsElevatedWindow(callbackHwnd)) return false;
    {
        std::lock_guard lock(g_lastNativePopupPidsMutex);
        if (!activation_policy::Same(g_menuCommandOwner, callback) ||
            !g_capturedMenuCommands.contains(commandId)) return false;
        g_menuCommandOwner = {};
        g_capturedMenuCommands.clear();
    }
    const UINT rawId = static_cast<UINT>(commandId - kNativeCmdIdBase);
    GrantForegroundPermissionToTarget(callback.pid);
    if (!activation_policy::Same(callback, Launcher::CurrentWindowKey(callbackHwnd))) return false;
    return PostMessageW(callbackHwnd, WM_COMMAND /*0x0111*/, MAKEWPARAM(rawId, 0), 0) != FALSE;
}

std::function<void()> TrayBridge::RefreshSignal(HWND owner, UINT message, WPARAM payload,
                                                  const std::shared_ptr<std::atomic<bool>>& lifetime) {
    const auto proof = Launcher::CurrentWindowKey(owner);
    return [owner, proof, message, payload, lifetime] {
        if (lifetime && lifetime->load() && activation_policy::Same(proof, Launcher::CurrentWindowKey(owner)))
            PostMessageW(owner, message, payload, 0);
    };
}

void TrayBridge::TrayPress::Bind(bool context, int action, const BackgroundTrayApp* app) {
    *this = {};
    right = context;
    part = action;
    armed = action > 0;
    if (!app) return;
    appTarget = true;
    pin = app->pinKey;
    image = app->exePath;
    pid = app->pid;
    uid = app->notifyUid;
    uidKnown = TrayHasUid(*app);
    processBirth = app->processBirth;
    callbackBirth = app->callbackBirth;
    main = app->mainProof;
    callback = app->callbackProof;
    if ((!pid && image.empty()) || (app->mainHwnd && !main && !(action == 1 && callback)) ||
        (app->trayCallbackHwnd && !callback)) armed = false;
}

bool TrayBridge::TrayPress::Matches(bool context, int action, const BackgroundTrayApp* app) const {
    if (!armed || action != part || context != right || appTarget != (app != nullptr)) return false;
    if (!app) return true;
    const auto same = [](activation_policy::WindowKey expected, activation_policy::WindowKey fresh,
                         HWND hwnd) {
        if (!expected) return !fresh && !hwnd;
        return activation_policy::Same(expected, fresh) &&
               activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd));
    };
    if (pin != app->pinKey || image != app->exePath || pid != app->pid || uid != app->notifyUid ||
        uidKnown != TrayHasUid(*app) || processBirth != app->processBirth ||
        callbackBirth != app->callbackBirth) return false;
    const bool callbackStable = same(callback, app->callbackProof, app->trayCallbackHwnd);
    const bool mainStable = same(main, app->mainProof, app->mainHwnd);
    if (callbackStable && mainStable) return true;
    // A hidden application can tear down its main surface while the selected
    // icon is still live. A close/pin request never gets this exception.
    if (action != 1 || app->isVirtualGameWindow) return false;
    if (mainStable && callback && app->callbackProof &&
        processBirth && callbackBirth && uidKnown && !TrayAccountSlot(*app) &&
        app->callbackProof.pid == callback.pid && callback.pid == pid &&
        !Launcher::CurrentWindowKey(reinterpret_cast<HWND>(callback.hwnd)) &&
        activation_policy::Same(app->callbackProof, Launcher::CurrentWindowKey(app->trayCallbackHwnd)) &&
        TraySlotUnique(*app)) {
        // The selected live process replaced its message window during a
        // refresh. Never follow a reused HWND, changed UID, account or PID.
        return true;
    }
    if (callback && callbackStable) {
        if (!main) return !app->mainHwnd || (app->mainProof.pid == pid &&
            activation_policy::Same(app->mainProof, Launcher::CurrentWindowKey(app->mainHwnd)));
        return !Launcher::CurrentWindowKey(reinterpret_cast<HWND>(main.hwnd)) &&
               (!app->mainHwnd || activation_policy::Same(main, app->mainProof) ||
                (app->mainProof.pid == main.pid &&
                 activation_policy::Same(app->mainProof, Launcher::CurrentWindowKey(app->mainHwnd))));
    }
    return false;
}

void TrayBridge::TrayClicks::CaptureDown() noexcept {
    // A synchronous call (even same-thread SendMessage) can see the timestamp
    // of a previous dispatch. Capture only pointer-origin input, before a
    // redraw, a capture change or a nested message pump can replace its clock.
    m_downAt = 0;
    INPUT_MESSAGE_SOURCE source{};
    if (InSendMessageEx(nullptr) != ISMEX_NOSEND || !GetCurrentInputMessageSource(&source) ||
        (source.deviceType != IMDT_MOUSE && source.deviceType != IMDT_PEN && source.deviceType != IMDT_TOUCH) ||
        (source.originId != IMO_HARDWARE && source.originId != IMO_SYSTEM)) return;
    const auto stamp = static_cast<DWORD>(GetMessageTime());
    const auto now = GetTickCount64();
    const DWORD age = static_cast<DWORD>(now) - stamp; // also correct at low-word wrap
    if (age < 0x80000000u && now >= age) m_downAt = now - age;
}

void TrayBridge::TrayClicks::ObserveDown(HWND owner, UINT_PTR timer, const TrayPress& next,
                                          const BackgroundTrayApp* row) {
    // A completed second tap on B already supersedes an undecided A. If
    // B's release misses its row, that must not revive A's pending timer.
    // Keep a completed/immediate action, an independent later click, and a
    // same-row double-click intact. Never treat an unbound hit as a new slot.
    if (!m_pending || !owner || !m_press.armed || !next.armed || !next.pid ||
        next.right || next.part != 1 || !row || (!next.main && !next.callback) ||
        (next.pid == m_press.pid && next.pin == m_press.pin)) return;
    const bool comparable = m_downAt && m_started;
    const auto first = comparable ? m_started : m_consumed;
    const auto last = comparable ? m_downAt : GetTickCount64();
    if (last < first || last - first > m_interval || !next.Matches(false, 1, row)) return;
    const auto down = m_downAt;
    Cancel(owner, timer);
    m_downAt = down; // preserve B's input time, not A's intent or timer
}

void TrayBridge::TrayClicks::Cancel(HWND owner, UINT_PTR timer) noexcept {
    ++m_epoch;
    m_downAt = 0;
    m_yielded = false;
    m_expired = false;
    if (owner && m_pending) KillTimer(owner, timer);
    m_press.Cancel();
    m_pending = false;
}

TrayBridge::TrayClicks::Result TrayBridge::TrayClicks::Press(
    HWND owner, UINT_PTR timer, const BackgroundTrayApp& app, POINT point) {
    const ULONGLONG now = GetTickCount64();
    const auto at = m_downAt;
    // A mixed pair without two comparable input clocks keeps the old
    // processing-time rule. Do not turn a negative gap into a double.
    const bool comparable = at && m_started;
    const auto first = comparable ? m_started : m_consumed;
    const auto last = comparable ? at : now;
    const int tolX = std::max(4, GetSystemMetrics(SM_CXDOUBLECLK));
    const int tolY = std::max(4, GetSystemMetrics(SM_CYDOUBLECLK));
    const bool second = m_press.Matches(false, 1, &app) && last >= first && last - first <= m_interval &&
        std::abs(static_cast<long long>(point.x) - m_point.x) <= tolX &&
        std::abs(static_cast<long long>(point.y) - m_point.y) <= tolY;
    const bool queued = m_pending;
    const bool expired = at && now - at >= 3000;
    const bool sameAction = second && expired == m_expired;
    Cancel(owner, timer);
    m_started = at;
    if (sameAction) {
        if (queued) {
            return Launcher::TrayIntentCurrent(m_intent) ? Result::Double : Result::Ignore;
        }
        // 非双击协议（微信/抖音/Qt/Tauri 等）不再误吞 500ms 内第 2 次有意单击，仅拦截 <120ms 物理连击抖动
        if (!expired && last >= first && (last - first) < 120) {
            return Result::Ignore;
        }
    }

    m_press.Bind(false, 1, &app);
    if (!m_press.armed) return Result::Ignore;
    m_point = point;
    m_consumed = now;
    m_interval = GetDoubleClickTime();
    m_expired = expired;
    if (expired) {
        Launcher::ReportTrayStatus(Launcher::kTrayInputExpired);
        return Result::Ignore;
    }
    const HWND cb = app.trayCallbackHwnd;
    if (!cb || !activation_policy::Same(app.callbackProof, Launcher::CurrentWindowKey(cb)) ||
        (app.mainHwnd && IsWindowVisible(app.mainHwnd)) || !m_interval) return Result::Single;
    wchar_t cls[128]{}, title[128]{};
    GetClassNameW(cb, cls, ARRAYSIZE(cls));
    InternalGetWindowText(cb, title, ARRAYSIZE(title));
    const auto spec = tray_wake::ClassifyTrayCallbackWindow(cls, title, IsWindowVisible(cb) != FALSE);
    if (!spec.allowPhase2Fallback) return Result::Single;
    // Defer just this user's single vs double decision, never sleep the UI or poll
    // the application to guess whether another callback would be appropriate.
    m_intent = Launcher::BeginIntent();
    // The queue already consumed part of the physical double-click interval.
    // Give an already queued second tap one turn, not a second full interval.
    const auto due = (at ? at : now) + m_interval;
    const UINT left = due > now ? static_cast<UINT>(due - now) : 1u;
    m_dueAt = now + left;
    m_pending = SetTimer(owner, timer, left, nullptr) != 0;
    return m_pending ? Result::Pending : Result::Single;
}

bool TrayBridge::TrayClicks::Poll(HWND owner, UINT_PTR timer,
                                 const std::vector<BackgroundTrayApp>& rows, BackgroundTrayApp& selected) {
    if (!m_pending) return false;
    const auto now = GetTickCount64();
    if (now < m_dueAt) {
        // A stale WM_TIMER may already be queued from a previous press.
        const auto left = static_cast<UINT>(m_dueAt - now);
        if (SetTimer(owner, timer, left, nullptr)) return false;
        // Failed re-arm: consume this verified single once.
    } else if (owner && m_started && !m_yielded) {
        // WM_TIMER may have materialized before an already queued second tap.
        // Yield only once and never consume, dispatch or peek another owner's
        // input. The actual down/up path still checks capture and slot identity.
        const auto epoch = m_epoch;
        MSG next{};
        const bool waiting = PeekMessageW(&next, owner, WM_LBUTTONDOWN, WM_LBUTTONDOWN,
                                          PM_NOREMOVE | PM_NOYIELD | PM_QS_INPUT) != FALSE;
        if (epoch != m_epoch || !m_pending) return false;
        if (waiting && next.hwnd == owner && next.message == WM_LBUTTONDOWN) {
            m_yielded = true;
            if (SetTimer(owner, timer, 1, nullptr)) return false;
        }
    }
    const auto press = std::move(m_press);
    Cancel(owner, timer);
    if (!owner || !IsWindowVisible(owner) || !Launcher::TrayIntentCurrent(m_intent)) return false;
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& app) {
        return press.Matches(false, 1, &app);
    });
    if (it == rows.end() || !TraySlotUnique(*it)) {
        Launcher::ReportTrayStatus(Launcher::kTrayChanged);
        return false;
    }
    if (m_started && GetTickCount64() - m_started >= 3000) {
        Launcher::ReportTrayStatus(Launcher::kTrayInputExpired);
        return false;
    }
    selected = *it;
    selected.trayInputAt = m_started;
    return true;
}

// The worker owns values only. It never receives a UI object or a callback
// capturing one. A late completion is discarded instead of posted to an HWND.
struct TrayBridge::NativeMenuRequest::Work {
    enum class Phase { Checking, Issuing, Opened, Failed, Refused, Uncertain, Cancelled, AccessDenied, Changed };
    std::atomic<Phase> phase{Phase::Checking};
    std::atomic<bool> proxy{false};
    HWND owner = nullptr;
    activation_policy::WindowKey ownerKey;
    activation_policy::Intent intent;
    TrayPress row;
    BackgroundTrayApp selection;
    int screenX = 0, screenY = 0;
    ULONGLONG started = 0;
    uint64_t event = NextTrayEvent();

    bool Expired() const { return GetTickCount64() - started >= 1800; }
    bool OwnerCurrent() const {
        return activation_policy::Same(ownerKey, Launcher::CurrentWindowKey(owner)) &&
               IsWindowVisible(owner);
    }
    bool Current() const {
        return phase.load() == Phase::Checking && !Expired() && OwnerCurrent() &&
               Launcher::TrayIntentCurrent(intent) && row.Matches(true, 1, &selection);
    }
    bool Submit(const activation_policy::WindowKey& callback = {}) {
        if (!Current()) return false;
        auto expected = Phase::Checking;
        const auto fresh = [this] { return phase.load() == Phase::Checking && !Expired(); };
        if (!TraySnapshotCurrent(selection, !callback, callback, false, fresh)) {
            phase.compare_exchange_strong(expected, Phase::Changed);
            return false;
        }
        return phase.compare_exchange_strong(expected, Phase::Issuing);
    }
    bool Observing() const {
        return phase.load() == Phase::Issuing && !Expired() && OwnerCurrent();
    }
    void ReleaseProxy() noexcept {
        if (proxy.exchange(false)) --g_explorerTrayProxyDepth;
    }
    // Keep UI cancellation, row refresh and Poll independent of the log
    // lock, disk latency and a worker writing this event's first record.
    // Only anonymous scalar facts ever enter this bounded queue.
    struct Receipt {
        uint64_t event = 0, elapsed = 0;
        Phase result = Phase::Cancelled;
        unsigned source = 0;
        bool pid = false, born = false, main = false, callback = false, uid = false, emitStart = false;
    };
    struct Receipts {
        struct Slot {
            std::atomic<unsigned> state{0}; // empty, producer-owned, published
            Receipt value;
        } slots[16];
        std::atomic<bool> scheduled{false};
        std::atomic<unsigned> deferred{0}, dropped{0}, failures{0};

        void Write(const Receipt& r) noexcept {
            try {
                if (r.emitStart)
                    LOG(L"Tray event=%llu source=%u action=3 cache(pid=%d born=%d main=%d callback=%d uid=%d)",
                        r.event, r.source, r.pid, r.born, r.main, r.callback, r.uid);
                LOG(L"Tray event=%llu action=menu terminal=%d ms=%llu trace_failures=%u deferred=%u dropped=%u",
                    r.event, static_cast<int>(r.result), r.elapsed, failures.load(), deferred.load(), dropped.load());
            } catch (...) {
                // A diagnostic failure must neither abort a worker nor retry a user action.
                ++failures;
            }
        }
        static void CALLBACK Drain(PTP_CALLBACK_INSTANCE, void* context) noexcept {
            auto& q = *static_cast<Receipts*>(context);
            for (auto& slot : q.slots) {
                if (slot.state.load() != 2) continue;
                q.Write(slot.value);
                slot.state.store(0);
            }
            q.scheduled.store(false);
            q.Retry(); // cover arrivals behind the scan; no idle polling
        }
        void Retry() noexcept {
            if (scheduled.load()) return;
            for (auto& slot : slots) {
                if (slot.state.load() != 2) continue;
                if (scheduled.exchange(true)) return;
                if (!TrySubmitThreadpoolCallback(Drain, this, nullptr)) {
                    ++deferred; // retry only on later traffic
                    scheduled.store(false);
                }
                return;
            }
        }
        void Publish(const Receipt& r) noexcept {
            for (auto& slot : slots) {
                unsigned empty = 0;
                if (!slot.state.compare_exchange_strong(empty, 1)) continue;
                slot.value = r;
                slot.state.store(2);
                Retry();
                return;
            }
            ++dropped;
            Retry();
        }
    };
    static Receipts& Sink() noexcept {
        // Process-lifetime POD storage only; no UI pointer, Work, callback
        // capture, handle, filename, caption or shutdown wait.
        static constinit Receipts sink{};
        return sink;
    }
    enum class TraceState { New, Writing, Written, Closed };
    std::atomic<TraceState> trace{TraceState::New};
    Receipt receipt;
    void Trace() noexcept {
        Sink().Retry();
        auto first = TraceState::New;
        if (!trace.compare_exchange_strong(first, TraceState::Writing)) return;
        try {
            TraceTraySelection(event, selection, 3);
        } catch (...) {
            ++Sink().failures;
        }
        if (trace.exchange(TraceState::Written) == TraceState::Closed)
            Sink().Write(receipt); // UI handed off while source was being written
    }
    void Close(Phase result) noexcept {
        phase.store(Phase::Cancelled);
        ReleaseProxy();
        // Only the UI consumes the pending reference. Publish fields before
        // the state change so a racing writer can finish in source order.
        receipt = {event, GetTickCount64() - started, result, static_cast<unsigned>(selection.origin),
                   selection.pid != 0, selection.processBirth != 0, static_cast<bool>(selection.mainProof),
                   static_cast<bool>(selection.callbackProof), TrayHasUid(selection)};
        const auto old = trace.exchange(TraceState::Closed);
        if (old == TraceState::Writing || old == TraceState::Closed) return;
        receipt.emitStart = old == TraceState::New;
        Sink().Publish(receipt);
    }
    bool Open();
    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context) noexcept {
        std::unique_ptr<std::shared_ptr<Work>> hold(static_cast<std::shared_ptr<Work>*>(context));
        auto& job = **hold;
        bool opened = false;
        try {
            ScopedComInit init(COINIT_MULTITHREADED);
            job.Trace();
            if (job.Current()) opened = job.Open();
        } catch (...) {
            auto inFlight = Phase::Issuing;
            job.phase.compare_exchange_strong(inFlight, Phase::Uncertain);
        }
        job.ReleaseProxy();
        auto phaseNow = job.phase.load();
        if (phaseNow == Phase::Checking || phaseNow == Phase::Issuing) {
            const auto result = opened ? Phase::Opened :
                (phaseNow == Phase::Issuing ? Phase::Uncertain : Phase::Failed);
            job.phase.compare_exchange_strong(phaseNow, result);
        }
        --g_nativeMenuWorkers;
    }
};

void TrayBridge::NativeMenuRequest::Cancel() noexcept {
    auto old = std::move(m_pending);
    if (old) old->Close(Work::Phase::Cancelled);
}

bool TrayBridge::NativeMenuRequest::ForSameTarget(const BackgroundTrayApp& app) const {
    const auto work = m_pending;
    if (!work || work->Expired() || !work->OwnerCurrent()) return false;
    const auto state = work->phase.load();
    return state != Work::Phase::Cancelled && work->row.Matches(true, 1, &app) &&
           Launcher::TrayIntentCurrent(work->intent, work->selection.trayCallbackHwnd);
}

bool TrayBridge::NativeMenuRequest::Start(HWND owner, const BackgroundTrayApp& app, int x, int y) {
    if (m_pending && owner == m_pending->owner && ForSameTarget(app)) return true;
    Cancel();
    RecordUserTrayInteraction();
    const auto intent = Launcher::BeginIntent();
    if (app.isVirtualGameWindow || !owner) return false;
    try {
        auto work = std::make_shared<Work>();
        work->owner = owner;
        work->ownerKey = Launcher::CurrentWindowKey(owner);
        work->selection = app;
        work->row.Bind(true, 1, &app);
        work->screenX = x;
        work->screenY = y;
        work->intent = intent;
        work->started = GetTickCount64();
        auto ticket = std::make_unique<std::shared_ptr<Work>>(work);
        if (g_nativeMenuWorkers.fetch_add(1) >= 2) {
            --g_nativeMenuWorkers;
            return false; // 并发忙时直接回退本地安全兜底菜单，不再死拒报 kTrayActionDenied
        }
        if (TrySubmitThreadpoolCallback(Work::Run, ticket.get(), nullptr)) {
            (void)ticket.release();
            m_pending = std::move(work);
            return true;
        }
        --g_nativeMenuWorkers;
        work->Close(Work::Phase::Failed);
    } catch (...) {
        // No request was queued. The caller can still use the local menu.
    }
    return false;
}

void TrayBridge::NativeMenuRequest::ObserveRows(const std::vector<BackgroundTrayApp>& rows) {
    const auto work = m_pending;
    if (!work) return;
    if (!work->OwnerCurrent()) { Cancel(); return; }
    const auto phase = work->phase.load();
    // Refresh affects authority to submit or show a local fallback. Once
    // actually sent, observe the addressed menu even if its row disappears.
    if (phase != Work::Phase::Checking && phase != Work::Phase::Failed) return;
    if (std::none_of(rows.begin(), rows.end(), [&](const auto& row) {
            return work->row.Matches(true, 1, &row);
        })) {
        auto old = phase;
        if (work->phase.compare_exchange_strong(old, Work::Phase::Cancelled)) Cancel();
    }
}

TrayBridge::NativeMenuRequest::Result TrayBridge::NativeMenuRequest::Poll(
    const std::vector<BackgroundTrayApp>& visibleApps, BackgroundTrayApp& selected, int& x, int& y) {
    ObserveRows(visibleApps);
    const auto work = m_pending;
    if (!work) return Result::Cancelled;
    using Phase = Work::Phase;
    auto phase = work->phase.load();
    if (phase == Phase::Checking || phase == Phase::Issuing) {
        if (!work->Expired()) return Result::Waiting;
        // 仅在仍处于 Checking/Issuing 时CAS切换，防止竞态覆写刚刚落地的 Phase::Opened！
        auto expected = phase;
        if (!work->phase.compare_exchange_strong(expected, Phase::Cancelled)) {
            phase = expected;
        } else {
            // 若已提交消息但超时未确认，记录为 Uncertain(5) 而非令人误解的 Issuing(1)
            phase = (expected == Phase::Issuing) ? Phase::Uncertain : Phase::Cancelled;
        }
    }
    m_pending.reset();
    work->Close(phase);
    if (phase == Phase::Opened) return Result::Opened;
    if (phase == Phase::Cancelled || !Launcher::TrayIntentCurrent(work->intent,
            work->selection.trayCallbackHwnd)) return Result::Cancelled;
    if (phase == Phase::Changed) {
        Launcher::ReportTrayStatus(Launcher::kTrayChanged);
        return Result::Cancelled;
    }
    if (phase == Phase::Refused || phase == Phase::AccessDenied) {
        Launcher::ReportTrayStatus(phase == Phase::AccessDenied ? Launcher::kTrayAccessDenied
                                                               : Launcher::kTrayActionDenied);
        return Result::Cancelled;
    }
    if (phase == Phase::Issuing || phase == Phase::Uncertain) {
        Launcher::ReportTrayStatus(Launcher::kTrayMenuUnconfirmed);
        return Result::Cancelled;
    }
    selected = work->selection;
    x = work->screenX;
    y = work->screenY;
    return Result::Fallback;
}

bool TrayBridge::NativeMenuRequest::Work::Open() {
    auto app = selection;
    if (app.isVirtualGameWindow || !Current()) return false;
    const auto refuse = [&](Phase why = Phase::Refused) {
        auto old = Phase::Checking;
        phase.compare_exchange_strong(old, why);
        return false;
    };
    const auto checked = CheckTraySelection(app);
    if (checked == Launcher::kTrayAccessDenied || ElevatedTrayRecipient(app.mainHwnd, app.mainProof))
        return refuse(Phase::AccessDenied);
    if (checked != ERROR_SUCCESS) return refuse();
    ForgetStaleWindows(app);
    bool uncertain = false;
    const auto family = LiveTrayFamily(app, uncertain);
    if (family.empty() || !family.contains(app.pid) || !TrayCanProxy(app)) return refuse();
    bool blocked = false;
    const auto target = FindTrayRightClickTarget(app, &family, &blocked);
    const auto callback = Launcher::CurrentWindowKey(target.hwnd);
    LOG(L"Tray event=%llu intent=%llu action=menu callback=%d family=%zu unknown=%d blocked=%d",
        event, intent.serial, target.hwnd != nullptr, family.size(), uncertain, blocked);
    if (blocked || (target.hwnd && (!callback || !family.contains(callback.pid) || callback.pid != target.pid ||
        Launcher::IsElevatedWindow(target.hwnd) || !IsCurrentTrayWindow(target.hwnd, app)))) return refuse();
    if (!Current()) return false;
    DismissActiveNativeTrayPopup();

    // A pre-existing menu, a save prompt, a notification or another account's
    // popup must not satisfy the request or be moved to our icon.
    std::unordered_set<HWND> before;
    if (!EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        if (IsWindowVisible(hwnd)) reinterpret_cast<std::unordered_set<HWND>*>(lp)->insert(hwnd);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&before))) return refuse();

    const DWORD expectedPid = callback ? callback.pid : (app.callbackProof ? app.callbackProof.pid : app.pid);
    // A known callback child can marshal a menu back to its primary.
    // Require the exact pre-existing main owner, never just a family PID.
    const bool delegated = callback && app.mainHwnd && app.mainProof &&
        app.mainProof.pid == app.pid && app.pid != expectedPid && family.contains(app.pid) &&
        activation_policy::Same(app.mainProof, Launcher::CurrentWindowKey(app.mainHwnd));
    activation_policy::WindowKey popup, popupOwner;
    const auto findMenu = [&]() -> activation_policy::WindowKey {
        struct Scan {
            const std::unordered_set<HWND>* before;
            const std::unordered_set<DWORD>* familyPids;
            DWORD pid;
            int anchorX, anchorY;
            activation_policy::WindowKey callback, main, match, parent;
            int matchRank = -1;
            int matchArea = 0;
            bool allowPrimary;
        } scan{&before, &family, expectedPid, screenX, screenY, callback, app.mainProof, {}, {}, -1, 0, delegated};
        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            auto& ctx = *reinterpret_cast<Scan*>(lp);
            if (ctx.before->contains(hwnd) || !IsWindowVisible(hwnd)) return TRUE;
            const auto proof = Launcher::CurrentWindowKey(hwnd);
            if (!proof) return TRUE;
            const bool inPrimary = ctx.allowPrimary && proof.pid == ctx.main.pid;
            const bool inFamily = ctx.familyPids && ctx.familyPids->contains(proof.pid);
            if (proof.pid != ctx.pid && !inPrimary && !inFamily) return TRUE;
            wchar_t cls[128]{};
            if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return TRUE;
            const bool isWin32Menu = (wcscmp(cls, L"#32768") == 0);
            const bool isQtMenu = (wcsncmp(cls, L"Qt", 2) == 0 &&
                                   (wcsstr(cls, L"QWindowPopupSaveBits") || wcsstr(cls, L"QMenu")));
            const bool isLynxMenu = (wcscmp(cls, L"LynxContextMenu") == 0);
            const bool isCustomMenuClass =
                wcsstr(cls, L"FLUTTER") != nullptr || wcsncmp(cls, L"HwndWrapper[", 12) == 0 ||
                wcsstr(cls, L"ToolStripDropDown") != nullptr || wcsstr(cls, L"DuiHost") != nullptr ||
                wcsstr(cls, L"SOUI") != nullptr || wcsstr(cls, L"SkinUI") != nullptr ||
                wcsstr(cls, L"Menu") != nullptr;
            RECT rc{};
            const bool hasRect = GetWindowRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top;
            const int w = hasRect ? static_cast<int>(rc.right - rc.left) : 0;
            const int h = hasRect ? static_cast<int>(rc.bottom - rc.top) : 0;
            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            const bool looksPopupMenu = isLynxMenu || isCustomMenuClass ||
                (((style & WS_POPUP) != 0) && !(style & WS_CHILD) &&
                 ((exStyle & (WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0) &&
                 w >= 60 && w <= 560 && h >= 30 && h <= 820);
            if (!isWin32Menu && !isQtMenu && !looksPopupMenu) return TRUE;
            if (!isWin32Menu && !isQtMenu && !isLynxMenu) {
                wchar_t title[96]{};
                InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
                if (wcsstr(title, L"通知") || wcsstr(title, L"Notification") || wcsstr(title, L"Toast")) {
                    return TRUE;
                }
                if (hasRect) {
                    const int dx = std::max({0, static_cast<int>(rc.left) - ctx.anchorX,
                                             ctx.anchorX - static_cast<int>(rc.right)});
                    const int dy = std::max({0, static_cast<int>(rc.top) - ctx.anchorY,
                                             ctx.anchorY - static_cast<int>(rc.bottom)});
                    if (dx > 520 || dy > 520) return TRUE;
                }
            }
            const HWND ownerHwnd = GetWindow(hwnd, GW_OWNER);
            const auto parent = Launcher::CurrentWindowKey(ownerHwnd);
            if (ownerHwnd && (!parent || (parent.pid != proof.pid &&
                              (!ctx.familyPids || !ctx.familyPids->contains(parent.pid))))) {
                return TRUE;
            }
            int rank = 1;
            if (isWin32Menu || isQtMenu || isLynxMenu) {
                rank = (proof.pid == ctx.pid && (!ctx.callback || proof.tid == ctx.callback.tid)) ? 4 :
                       (activation_policy::Same(parent, ctx.callback) || activation_policy::Same(parent, ctx.main)) ? 3 : 2;
            } else if (isCustomMenuClass) {
                rank = 2;
            }
            const int area = w * h;
            if (rank > ctx.matchRank || (rank == ctx.matchRank && area > ctx.matchArea)) {
                ctx.match = proof;
                ctx.parent = parent;
                ctx.matchRank = rank;
                ctx.matchArea = area;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&scan));
        if (!scan.match) return {};
        if (!popup) popupOwner = scan.parent;
        return scan.match;
    };

    if (target.hwnd) {
        if (!activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd)) ||
            !IsCurrentTrayWindow(target.hwnd, app) || !TraySlotUnique(app) ||
            Launcher::IsElevatedWindow(target.hwnd)) return refuse();
        if (!Submit(callback)) return false;
        GrantForegroundPermissionToTarget(target.pid);
        bool anyPost = false;
        const auto post = [&](WPARAM wp, LPARAM lp) {
            auto reason = Phase::Refused;
            if (Observing() && Launcher::TrayIntentCurrent(intent, target.hwnd) &&
                activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd))) {
                const auto fresh = [this] { return phase.load() == Phase::Issuing && !Expired(); };
                if (!TraySnapshotCurrent(app, false, callback, false, fresh)) {
                    reason = Phase::Changed;
                } else {
                    SetLastError(ERROR_SUCCESS);
                    if (PostMessageW(target.hwnd, target.callbackMsg, wp, lp)) {
                        anyPost = true;
                        return true;
                    }
                    if (GetLastError() == ERROR_ACCESS_DENIED) reason = Phase::AccessDenied;
                }
            }
            if (!anyPost) {
                auto old = Phase::Issuing;
                phase.compare_exchange_strong(old, reason);
            }
            return false;
        };
        // Exactly one terminal gesture. Version 4 uses the original screen
        // coordinates and icon ID; legacy hosts get their down/up sequence.
        if (target.usesContextMenuLParam) {
            if (!post(MAKEWPARAM(screenX, screenY),
                      MAKELPARAM(WM_CONTEXTMENU, static_cast<WORD>(target.uid)))) return false;
        } else if (target.upOnly) {
            if (!post(target.uid, WM_RBUTTONUP)) return false;
        } else if (!post(target.uid, WM_RBUTTONDOWN) || !post(target.uid, WM_RBUTTONUP)) {
            return false;
        }
    } else {
        if (uncertain || !TraySlotUnique(app, true)) return false;
        ++g_explorerTrayProxyDepth;
        proxy.store(true);
        if (!Current()) { ReleaseProxy(); return false; }
        bool entered = false;
        const auto submitProvider = [&] {
            if (!TraySlotUnique(app, true) || !TrayCanProxy(app) ||
                VerifyTrayPid(expectedPid, app.exePath) != TrayProcess::Match ||
                (app.trayCallbackHwnd && (!activation_policy::Same(app.callbackProof,
                    Launcher::CurrentWindowKey(app.trayCallbackHwnd)) ||
                    Launcher::IsElevatedWindow(app.trayCallbackHwnd))) || !Submit()) return false;
            entered = true;
            return true;
        };
        const bool accepted = InvokeKnownTrayObject(app, true, [this] { return Current(); }, submitProvider);
        LOG(L"Tray event=%llu action=menu provider=%d accepted=%d", event, entered, accepted);
        if (!entered) return false;
        // A late provider may return a failure after the menu is already up.
        // Observe it, but never request a second display or an automatic close.
    }

    LOG(L"Tray event=%llu action=menu submitted=1", event);
    auto address = [&] { return reinterpret_cast<HWND>(popup.hwnd); };
    const ULONGLONG menuSubmittedAt = GetTickCount64();
    bool triedContextV4 = false;
    while (Observing()) {
        if (callback && !activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd))) return false;
        const auto candidate = findMenu();
        if (candidate) {
            // Stay bound to the first identified popup. A fresh unrelated HWND
            // must never inherit a late relocation or dismissal.
            if (popup && !activation_policy::Same(candidate, popup)) return false;
            popup = candidate;
            if (!NativeTrayOwnerCurrent(address(), popupOwner)) return false;
            RECT r{};
            if (IsWindowVisible(address()) && GetWindowRect(address(), &r) &&
                r.right > r.left && r.bottom > r.top) break;
        } else if (!popup && !triedContextV4 && target.hwnd && target.fallbackContextMenuV4 &&
                   target.uid <= 0xffffu && GetTickCount64() - menuSubmittedAt >= 160) {
            // 现代 Tauri/WRY tray-icon 应用（如 Oink 0.3.7）忽略 WM_RBUTTONUP，仅响应 NOTIFYICON_VERSION_4
            // 格式的 WM_CONTEXTMENU；先发 RBtn 并在 160ms 无菜单时补发一次，避免影响 Clash Verge/Cockpit Tools。
            triedContextV4 = true;
            const auto fresh = [this] { return phase.load() == Phase::Issuing && !Expired(); };
            if (Observing() && Launcher::TrayIntentCurrent(intent, target.hwnd) &&
                activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd)) &&
                TraySnapshotCurrent(app, false, callback, false, fresh)) {
                GrantForegroundPermissionToTarget(target.pid);
                if (PostMessageW(target.hwnd, target.callbackMsg, MAKEWPARAM(screenX, screenY),
                                 MAKELPARAM(WM_CONTEXTMENU, static_cast<WORD>(target.uid)))) {
                    LOG(L"Tray event=%llu action=menu fallback=context-v4", event);
                }
            }
        }
        Sleep(12); // Worker only. Both phases share the original 1800 ms deadline.
    }
    const auto hPopup = address();
    if (!popup || !Observing() || !IsCurrentTrayWindow(hPopup, app) || !TraySlotUnique(app) ||
        !NativeTrayOwnerCurrent(hPopup, popupOwner) ||
        !activation_policy::Same(popup, Launcher::CurrentWindowKey(hPopup))) return false;
    if (popup.pid != expectedPid) {
        if (!delegated || !activation_policy::Same(popupOwner, app.mainProof) ||
            !IsCurrentTrayWindow(app.mainHwnd, app) || Launcher::IsElevatedWindow(app.mainHwnd) ||
            Launcher::IsElevatedWindow(hPopup) || !Observing() ||
            !activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd)) ||
            !activation_policy::Same(popup, findMenu()) || !NativeTrayOwnerCurrent(hPopup, popupOwner))
            return false;
        LOG(L"Tray event=%llu confirmation=menu delegated=1", event);
        return true; // Observed only: never move or later dismiss a delegated popup.
    }
    LOG(L"Tray event=%llu confirmation=menu", event);

    // A visible, correctly owned menu and an authorized placement are separate
    // facts. Neither a failed move nor a late readback may open a second menu.
    const auto mayPosition = [&] {
        return Observing() && (Launcher::TrayIntentCurrent(intent, hPopup) ||
                (callback && Launcher::TrayIntentCurrent(intent, target.hwnd))) &&
               (!callback || (callback.tid == popup.tid &&
                activation_policy::Same(callback, Launcher::CurrentWindowKey(target.hwnd)))) &&
               NativeTrayOwnerCurrent(hPopup, popupOwner) &&
               activation_policy::Same(popup, Launcher::CurrentWindowKey(hPopup));
    };
    if (!mayPosition()) return true;
    {
        std::lock_guard lock(g_lastNativePopupPidsMutex);
        if (!Observing()) return false;
        g_lastNativeTrayPopup = popup;
        g_lastNativeTrayOwner = popupOwner;
    }
    MONITORINFO mi{sizeof(mi)};
    const POINT anchor{screenX, screenY};
    if (!GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &mi)) return true;
    const auto& area = mi.rcWork;
    const int l = area.left + 6, t = area.top + 6;
    RECT sentFrom{};
    unsigned attempts = 0;
    bool transitioned = false;
    // #32768 may briefly report a provisional rectangle, hide, then be laid out
    // at the application's original anchor. Re-read the *actual* rectangle.
    // An asynchronous TRUE alone is not confirmation. No blind retry if the
    // original request is still pending, no escalation or alternative channel.
    for (unsigned sample = 0; sample < 10; ++sample) {
        if (sample) {
            if (!mayPosition() || GetTickCount64() - started + 12 >= 1800) break;
            Sleep(12);
        }
        if (!mayPosition()) break;
        RECT rc{};
        if (!IsWindowVisible(hPopup) || !GetWindowRect(hPopup, &rc) ||
            rc.right <= rc.left || rc.bottom <= rc.top) {
            transitioned = true;
            continue;
        }
        const int w = std::max(80, static_cast<int>(rc.right - rc.left));
        const int h = std::max(40, static_cast<int>(rc.bottom - rc.top));
        const int x = std::clamp(screenX - w / 3, l, std::max(l, static_cast<int>(area.right) - w - 6));
        const int y = std::clamp(screenY, t, std::max(t, static_cast<int>(area.bottom) - h - 6));
        const bool acceptable = rc.left >= area.left && rc.top >= area.top &&
            rc.right <= area.right && rc.bottom <= area.bottom &&
            std::abs(rc.top - y) <= 8 && std::abs(rc.left - x) <= 80;
        if ((!attempts && acceptable) || (rc.left == x && rc.top == y)) {
            if (mayPosition() && IsWindowVisible(hPopup)) {
                LOG(L"Tray event=%llu placement=verified attempts=%u", event, attempts);
            }
            return true;
        }
        const bool changed = rc.left != sentFrom.left || rc.top != sentFrom.top ||
                             rc.right != sentFrom.right || rc.bottom != sentFrom.bottom;
        if (attempts >= 2 || (attempts && !transitioned && !changed)) continue;
        if (!TraySlotUnique(app) || !IsCurrentTrayWindow(hPopup, app) ||
            Launcher::IsElevatedWindow(hPopup) || !mayPosition()) break;
        if (!IsWindowVisible(hPopup)) {
            transitioned = true;
            continue;
        }
        // Recheck the exact owner, menu type and uniqueness at submission.
        if (!activation_policy::Same(popup, findMenu()) || !mayPosition()) continue;
        sentFrom = rc;
        transitioned = false;
        ++attempts;
        SetLastError(ERROR_SUCCESS);
        if (!SetWindowPos(hPopup, nullptr, x, y, 0, 0,
                          SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS)) {
            const DWORD error = GetLastError();
            if (error != ERROR_SUCCESS) {
                LOG(L"Tray event=%llu placement=refused reason=0x%08lX", event, error);
                return true;
            }
            transitioned = !IsWindowVisible(hPopup);
        }
    }
    LOG(L"Tray event=%llu placement=unconfirmed attempts=%u", event, attempts);
    return true;
}

bool TrayBridge::SetSystemProxyEnabled(bool enable, const std::wstring& exePath) {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    HKEY hInet = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", 0,
                      KEY_READ | KEY_WRITE, &hInet) != ERROR_SUCCESS) {
        return false;
    }

    const DWORD val = enable ? 1 : 0;
    RegSetValueExW(hInet, L"ProxyEnable", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));

    if (!enable) {
        RegDeleteValueW(hInet, L"AutoConfigURL");
    }
    if (enable) {
        wchar_t curSrv[256]{};
        DWORD srvType = 0;
        DWORD cbSrv = sizeof(curSrv) - sizeof(wchar_t);
        if (RegQueryValueExW(hInet, L"ProxyServer", nullptr, &srvType, reinterpret_cast<BYTE*>(curSrv),
                             &cbSrv) == ERROR_SUCCESS &&
            (srvType == REG_SZ || srvType == REG_EXPAND_SZ)) {
            const size_t chars = std::min<size_t>(cbSrv / sizeof(wchar_t), ARRAYSIZE(curSrv) - 1);
            curSrv[chars] = L'\0';
        } else {
            curSrv[0] = L'\0';
        }
        if (!curSrv[0]) {
            const std::wstring fnLow =
                AppResolver::NormalizeLower(std::filesystem::path(exePath).filename().wstring());
            const wchar_t* defSrv = (fnLow == L"v2rayn.exe") ? L"127.0.0.1:10808" : L"127.0.0.1:7897";
            RegSetValueExW(hInet, L"ProxyServer", 0, REG_SZ, reinterpret_cast<const BYTE*>(defSrv),
                           static_cast<DWORD>((wcslen(defSrv) + 1) * sizeof(wchar_t)));
        }
    }
    RegCloseKey(hInet);
    constexpr DWORD kInternetOptionRefresh = 37;
    constexpr DWORD kInternetOptionSettingsChanged = 39;
    InternetSetOptionW(nullptr, kInternetOptionSettingsChanged, nullptr, 0);
    InternetSetOptionW(nullptr, kInternetOptionRefresh, nullptr, 0);
    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                       reinterpret_cast<LPARAM>(L"Internet Settings"));
    return true;
#endif
}

