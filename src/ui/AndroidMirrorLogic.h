#pragma once

#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/StringUtil.h"

namespace android_mirror {

struct AdbDeviceInfo {
    std::wstring serial;
    std::wstring state;   // "device" | "unauthorized" | "offline"
    std::wstring model;   // 如 "Pixel 9 Pro" / "23116PN5BC" / "ALN-AL00"
    bool isWireless = false;
    bool isHdc = false;   // HarmonyOS NEXT / 鸿蒙 5 HDC 设备标识

    bool IsAuthorized() const { return state == L"device"; }
    std::wstring DisplayLabel() const {
        const std::wstring name = model.empty() ? serial : (model + L" (" + serial + L")");
        if (isHdc) return L"🌀 鸿蒙 NEXT (HDC)：" + name;
        if (state == L"unauthorized") return L"🔒 待手机授权：" + name;
        if (state == L"offline") return L"⚪ 离线设备：" + name;
        return (isWireless ? L"📡 无线已连：" : L"🔌 USB 已连：") + name;
    }
};

// 解析 HarmonyOS NEXT / 鸿蒙 5 `hdc list targets` 输出，兼容空列表 "[Empty]" 与多设备 USB/TCP 序列号。
inline std::vector<AdbDeviceInfo> ParseHdcTargetsOutput(std::string_view stdoutUtf8) {
    std::vector<AdbDeviceInfo> out;
    std::string text(stdoutUtf8);
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' ||
                                 line.back() == '\t')) {
            line.pop_back();
        }
        size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        std::string trimmed = line.substr(first);
        if (trimmed.empty() || trimmed == "[Empty]" || trimmed.rfind("[Fail]", 0) == 0 ||
            trimmed.rfind("Connect server", 0) == 0) {
            continue;
        }
        AdbDeviceInfo info;
        info.serial = Str::FromUtf8(trimmed);
        info.state = L"device";
        info.model = L"HarmonyOS NEXT";
        info.isWireless = (trimmed.find(':') != std::string::npos);
        info.isHdc = true;
        out.push_back(std::move(info));
    }
    return out;
}

// 粗略识别华为 / 鸿蒙常见机型型号前缀或品牌字样（用于鸿蒙标签页友好提示）。
inline bool IsHuaweiOrHarmonyDevice(const AdbDeviceInfo& dev) {
    if (dev.isHdc) return true;
    std::wstring upper = dev.model;
    for (auto& ch : upper) {
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    }
    if (upper.find(L"HUAWEI") != std::wstring::npos || upper.find(L"HARMONY") != std::wstring::npos ||
        upper.find(L"HONOR") != std::wstring::npos) {
        return true;
    }
    static const wchar_t* kPrefixes[] = {L"ALN-", L"BRA-", L"ALT-", L"HBN-", L"HBP-", L"PLA-",
                                         L"DCO-", L"CET-", L"NOH-", L"TAS-", L"ELS-", L"OCE-",
                                         L"JAD-", L"MNA-", L"LNA-", L"BAL-", L"PAL-", L"VOG-",
                                         L"ELE-", L"LIO-", L"ANA-", L"ABR-", L"FOA-", L"BKY-"};
    for (const wchar_t* p : kPrefixes) {
        if (upper.rfind(p, 0) == 0) return true;
    }
    return false;
}

// 解析 `adb devices -l` 标准输出，兼容多台 USB / Wi-Fi 设备、未授权状态与守护进程启动提示行。
inline std::vector<AdbDeviceInfo> ParseAdbDevicesOutput(std::string_view stdoutUtf8) {
    std::vector<AdbDeviceInfo> out;
    std::string text(stdoutUtf8);
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' ||
                                 line.back() == '\t')) {
            line.pop_back();
        }
        size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        std::string_view sv(line.data() + first, line.size() - first);
        if (sv.empty() || sv[0] == '*') continue;
        if (sv.rfind("List of devices", 0) == 0) continue;
        if (sv.rfind("adb server", 0) == 0) continue;

        std::istringstream ls{std::string(sv)};
        std::string serialUtf8, stateUtf8;
        if (!(ls >> serialUtf8 >> stateUtf8)) continue;
        if (stateUtf8 != "device" && stateUtf8 != "unauthorized" && stateUtf8 != "offline" &&
            stateUtf8 != "recovery") {
            continue;
        }

        AdbDeviceInfo info;
        info.serial = Str::FromUtf8(serialUtf8);
        info.state = Str::FromUtf8(stateUtf8);
        // ADB 37.x Android 11+ 无线调试除 IP:PORT 外还会生成 mDNS TLS 序列号（._adb-tls-connect._tcp / ._adb._tcp）
        info.isWireless = (serialUtf8.find(':') != std::string::npos) ||
                          (serialUtf8.find("._adb-tls-connect.") != std::string::npos) ||
                          (serialUtf8.find("._adb._tcp") != std::string::npos);

        std::string token;
        while (ls >> token) {
            if (token.rfind("model:", 0) == 0 && token.size() > 6) {
                std::string m = token.substr(6);
                for (char& ch : m) {
                    if (ch == '_') ch = ' ';
                }
                info.model = Str::FromUtf8(m);
            } else if (info.model.empty() && token.rfind("device:", 0) == 0 && token.size() > 7) {
                info.model = Str::FromUtf8(token.substr(7));
            }
        }
        out.push_back(std::move(info));
    }
    return out;
}

// 从 `adb shell ip route` 输出中提取手机当前局域网 Wi-Fi IPv4 地址（供 USB 一键转无线投屏使用）。
inline std::wstring ExtractAndroidIpv4FromRoute(std::string_view routeUtf8) {
    std::string text(routeUtf8);
    std::istringstream iss(text);
    std::string line;
    std::wstring fallbackIp;
    auto isVpnOrCellularDev = [](const std::string& dev) -> bool {
        return dev.rfind("tun", 0) == 0 || dev.rfind("tap", 0) == 0 || dev.rfind("wg", 0) == 0 ||
               dev.rfind("utun", 0) == 0 || dev.rfind("ppp", 0) == 0 || dev.rfind("rmnet", 0) == 0 ||
               dev.rfind("ccmni", 0) == 0 || dev.rfind("tailscale", 0) == 0 || dev.rfind("lo", 0) == 0;
    };
    auto isWlanDev = [](const std::string& dev) -> bool {
        return dev.rfind("wlan", 0) == 0 || dev.rfind("swlan", 0) == 0 || dev.rfind("wifi", 0) == 0 ||
               dev == "ap0" || dev == "ap1" || dev.rfind("ap_", 0) == 0;
    };
    while (std::getline(iss, line)) {
        std::istringstream ls(line);
        std::string tok;
        std::string devName;
        std::string srcIp;
        while (ls >> tok) {
            if (tok == "dev") {
                ls >> devName;
            } else if (tok == "src") {
                ls >> srcIp;
            }
        }
        if (srcIp.empty() || srcIp.find('.') == std::string::npos || srcIp.rfind("127.", 0) == 0 ||
            srcIp.rfind("169.254.", 0) == 0) {
            continue;
        }
        if (isVpnOrCellularDev(devName)) continue;
        std::wstring wip = Str::FromUtf8(srcIp);
        if (isWlanDev(devName)) return wip;
        if (fallbackIp.empty()) fallbackIp = wip;
    }
    return fallbackIp;
}

// 标准 Win32 CommandLineToArgvW 兼容参数引号转义（正确转义内部双引号与尾部连续反斜杠）。
inline std::wstring QuoteCommandArg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 4);
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, L'\\');
    }
    out.push_back(L'"');
    return out;
}

// 将中文输入法全角数字/冒号/句点归一化为半角 ASCII，避免输入或粘贴「192.168.1.5：38421」时冒号被吞！
inline wchar_t NormalizeEndpointInputChar(wchar_t ch) {
    if (ch == L'：') return L':';
    if (ch == L'。' || ch == L'．') return L'.';
    if (ch >= L'０' && ch <= L'９') return static_cast<wchar_t>(L'0' + (ch - L'０'));
    if (ch >= L'Ａ' && ch <= L'Ｚ') return static_cast<wchar_t>(L'A' + (ch - L'Ａ'));
    if (ch >= L'ａ' && ch <= L'ｚ') return static_cast<wchar_t>(L'a' + (ch - L'ａ'));
    if (ch == L'－' || ch == L'—') return L'-';
    return ch;
}

inline bool IsAllowedWirelessEndpointChar(wchar_t ch) {
    const wchar_t c = NormalizeEndpointInputChar(ch);
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
           c == L'.' || c == L':' || c == L'_' || c == L'-';
}

// 规范化用户输入的无线调试地址：自动转换中文全角符号，校验端口号范围 (1..65535)；
// 当用户按手机「无线调试」页面输入 IP:随机端口 时严格保留原端口；仅无端口时补齐 ":5555"。
inline std::wstring NormalizeWirelessEndpoint(std::wstring_view raw, bool requireExplicitPort = false) {
    std::wstring trimmed = Str::Trim(raw);
    if (trimmed.empty()) return {};
    std::wstring clean;
    clean.reserve(trimmed.size());
    for (wchar_t ch : trimmed) {
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') continue;
        const wchar_t norm = NormalizeEndpointInputChar(ch);
        if (!IsAllowedWirelessEndpointChar(norm)) return {};
        clean.push_back(norm);
        if (clean.size() > 64) return {};
    }
    if (clean.empty()) return {};

    const size_t firstColon = clean.find(L':');
    if (firstColon == std::wstring::npos) {
        if (requireExplicitPort) return {};
        if (clean.size() + 5 > 64) return {};
        clean += L":5555";
        return clean;
    }
    // 禁止多个冒号、空主机或空端口
    if (firstColon == 0 || clean.find(L':', firstColon + 1) != std::wstring::npos) return {};
    const std::wstring portStr = clean.substr(firstColon + 1);
    if (portStr.empty() || portStr.size() > 5) return {};
    int portVal = 0;
    for (wchar_t ch : portStr) {
        if (ch < L'0' || ch > L'9') return {};
        portVal = portVal * 10 + (ch - L'0');
    }
    if (portVal < 1 || portVal > 65535) return {};
    return clean;
}

// 解析配对端点：支持直接输入「IP:配对端口」，或仅输入「配对端口」（自动复用上方主连接框中的局域网 IP）
inline std::wstring ResolvePairingEndpoint(std::wstring_view rawPairInput, std::wstring_view fallbackConnectAddr) {
    std::wstring trimmed = Str::Trim(rawPairInput);
    if (trimmed.empty()) return {};
    std::wstring norm;
    for (wchar_t ch : trimmed) {
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') continue;
        norm.push_back(NormalizeEndpointInputChar(ch));
    }
    bool allDigits = !norm.empty();
    for (wchar_t ch : norm) {
        if (ch < L'0' || ch > L'9') {
            allDigits = false;
            break;
        }
    }
    if (allDigits) {
        const std::wstring baseConn = NormalizeWirelessEndpoint(fallbackConnectAddr, false);
        const size_t colon = baseConn.find(L':');
        if (colon == std::wstring::npos || colon == 0) return {};
        return NormalizeWirelessEndpoint(baseConn.substr(0, colon) + L":" + norm, true);
    }
    return NormalizeWirelessEndpoint(norm, true);
}

// 校验并规范化 Android 11+ 6 位无线配对码（兼容全角数字、全角连字符与空格）
inline std::wstring NormalizePairingCode(std::wstring_view rawCode) {
    std::wstring digits;
    for (wchar_t ch : rawCode) {
        const wchar_t norm = NormalizeEndpointInputChar(ch);
        if (norm == L' ' || norm == L'\t' || norm == L'-') continue;
        if (norm < L'0' || norm > L'9') return {};
        digits.push_back(norm);
        if (digits.size() > 6) return {};
    }
    return (digits.size() == 6) ? digits : L"";
}

// 从 adb connect / adb pair 原始输出提取精确的中文诊断提示
inline std::wstring FormatAdbWirelessErrorHint(std::string_view adbOutUtf8, const std::wstring& endpoint) {
    std::string low(adbOutUtf8);
    for (char& c : low) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (low.find("failed to authenticate") != std::string::npos ||
        low.find("unauthorized") != std::string::npos) {
        return L"🔒 需无线配对/授权：请点手机无线调试「使用配对码配对设备」填下方配对，或在手机点允许";
    }
    if (low.find("cannot connect") != std::string::npos ||
        low.find("actively refused") != std::string::npos ||
        low.find("connection refused") != std::string::npos ||
        low.find("10061") != std::string::npos) {
        return L"连接被拒绝 (" + endpoint + L")：首次用无线调试请先填下方「配对端口 + 6位配对码」完成配对";
    }
    if (low.find("timed out") != std::string::npos || low.find("10060") != std::string::npos ||
        low.find("unreachable") != std::string::npos) {
        return L"连接超时 (" + endpoint + L")：请确认手机与电脑连接同一 Wi-Fi 且无线调试处于开启状态";
    }
    if (low.find("failed to pair") != std::string::npos || low.find("wrong password") != std::string::npos) {
        return L"配对失败：请核对手机弹窗中当前的配对端口与 6 位配对码（关闭弹窗后会立即刷新）";
    }
    return L"无线连接未就绪 (" + endpoint + L")：Android 11+ 请先完成下方「配对码配对」，再用主页面 IP:端口连接";
}

// 规范化安卓/鸿蒙 scrcpy 电脑物理键盘转发模式："uhid"（Linux UHID 物理硬件键盘模拟，默认推荐）| "sdk"（InputManager 系统兼容模式）
inline std::wstring NormalizeAndroidKeyboardMode(std::wstring_view raw) {
    if (raw == L"sdk") return L"sdk";
    return L"uhid";
}

// 解析 `adb shell "test -w /dev/uhid && echo UHID_OK"` 探测输出，确认设备内核是否开放 /dev/uhid 写入权限
inline bool IsUhidProbeSupported(std::string_view stdoutUtf8) {
    return stdoutUtf8.find("UHID_OK") != std::string::npos;
}

// 判断文本是否可零剪贴板、零焦点切换直接走 `adb shell input text`（仅限纯安全 ASCII 字符且不含 "%s" 字面量与 Shell 元字符）
inline bool TryEncodeSafeAdbAsciiText(std::wstring_view text, std::wstring& outEncoded) {
    outEncoded.clear();
    if (text.empty() || text.size() > 160) return false;
    outEncoded.reserve(text.size() + 16);
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch == L' ') {
            outEncoded += L"%s";
            continue;
        }
        const bool isAlnum = (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
        const bool isSafePunct =
            (ch == L'.' || ch == L',' || ch == L'_' || ch == L'-' || ch == L':' || ch == L'/' || ch == L'@' ||
             ch == L'+' || ch == L'=');
        if (!isAlnum && !isSafePunct) {
            outEncoded.clear();
            return false;
        }
        outEncoded.push_back(ch);
    }
    return !outEncoded.empty();
}

// 清洗电脑键盘直输栏文本（过滤控制字符，上限 512 字符）
inline std::wstring SanitizeMirrorDirectText(std::wstring_view raw) {
    std::wstring out;
    out.reserve(std::min<size_t>(512, raw.size()));
    for (wchar_t ch : raw) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            if (!out.empty() && out.back() != L' ') out.push_back(L' ');
            continue;
        }
        if (ch >= 0x20) {
            out.push_back(ch);
            if (out.size() >= 512) break;
        }
    }
    return out;
}

// 构建 scrcpy v5.x 高帧低延迟启动命令行（支持 --keyboard=uhid 物理键盘模拟与 --mouse=sdk 无缝鼠标进入）。
inline std::wstring BuildScrcpyCommandLine(const std::wstring& scrcpyExe, const std::wstring& serial,
                                           const std::wstring& mode, bool turnScreenOff, bool stayOnTop,
                                           const std::wstring& windowTitle = L"安卓手机镜像 - MacDock",
                                           const std::wstring& keyboardMode = L"sdk",
                                           bool uhidSupported = false) {
    std::wstring cmd = QuoteCommandArg(scrcpyExe);
    if (!serial.empty()) {
        cmd += L" -s " + QuoteCommandArg(serial);
    }
    cmd += L" --window-title=" + QuoteCommandArg(windowTitle);

    if (mode == L"balanced") {
        cmd += L" --video-bit-rate=8M --max-fps=60 --max-size=1920";
    } else if (mode == L"performance") {
        cmd += L" --video-bit-rate=4M --max-fps=60 --max-size=1280 --audio-buffer=35";
    } else {
        // 默认 quality：120Hz 超清原画
        cmd += L" --video-bit-rate=16M --max-fps=120";
    }

    if (NormalizeAndroidKeyboardMode(keyboardMode) == L"uhid" && uhidSupported) {
        // UHID 物理键盘直连 + SDK 绝对坐标无缝鼠标（不锁死电脑鼠标指针，手机端识别为真实外接键盘支持原生手机输入法打字！）
        cmd += L" --keyboard=uhid --mouse=sdk";
    } else if (keyboardMode == L"uhid" || keyboardMode == L"sdk") {
        cmd += L" --keyboard=sdk";
    }

    if (turnScreenOff) {
        cmd += L" --turn-screen-off --stay-awake";
    }
    if (stayOnTop) {
        cmd += L" --always-on-top";
    }
    return cmd;
}

}  // namespace android_mirror
