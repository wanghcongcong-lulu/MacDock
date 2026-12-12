#include "pch.h"

#include "core/MathUtil.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/IconExtractor.h"
#include "shell/Launcher.h"
#include "ui/ContextMenuWindow.h"
#include "ui/DesktopBoxLogic.h"
#include "ui/DesktopWidgetsWindow.h"
#include "ui/DesktopZOrder.h"
#include "ui/MacAppIcons.h"
#include "ui/MacIcons.h"
#include "ui/WidgetLayoutLogic.h"
#include "widgets/WidgetCardLayout.h"
#include "ui/LunarCalendarLogic.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kWidgetsClass[] = L"MacDockDesktopWidgetItem";
constexpr float kShadowPad = 12.0f;
constexpr float kDocsRowHeightDip = 36.0f;
constexpr float kClipRowHeightDip = 44.0f;
constexpr UINT_PTR kTimerWidgetTick = 301;
constexpr UINT_PTR kTimerNoteCaret = 302;

void WidgetDimensions(const std::wstring& type, const std::wstring& size, float& outW, float& outH) {
    const auto dim = widget_layout::DimensionsFor(type, size);
    outW = dim.width;
    outH = dim.height;
}

uint64_t WidgetFileTimeToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

bool PathExistsDocAny(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring NormalizeDocPathForCompare(const std::wstring& p) {
    if (p.empty()) return L"";
    std::error_code ec;
    std::filesystem::path fp = std::filesystem::weakly_canonical(std::filesystem::path(p), ec);
    std::wstring s = ec ? p : fp.wstring();
    for (auto& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return Str::ToLower(s);
}

bool IsSameOrSubDocPath(const std::wstring& ancestor, const std::wstring& candidate) {
    const std::wstring a = NormalizeDocPathForCompare(ancestor);
    const std::wstring c = NormalizeDocPathForCompare(candidate);
    if (a.empty() || c.empty()) return false;
    if (a == c) return true;
    return c.size() > a.size() && c.compare(0, a.size(), a) == 0 && c[a.size()] == L'\\';
}

bool MovePathSafeForDocs(const std::wstring& src, const std::wstring& dst) {
    if (src.empty() || dst.empty()) return false;
    const DWORD srcAttr = GetFileAttributesW(src.c_str());
    if (srcAttr == INVALID_FILE_ATTRIBUTES) return false;
    // 防祖先目录向自身或子目录自递归移动，杜绝目录结构损毁
    if (IsSameOrSubDocPath(src, dst)) return false;
    // 目标已存在时直接拒绝，确保绝不误覆盖且跨卷复制失败回滚仅清理本次新建目标
    if (PathExistsDocAny(dst)) return false;

    const bool isDir = (srcAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isReparsePoint = (srcAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    // 符号链接/联接仅允许同卷原子重命名，严禁跨卷递归深拷贝外部目录
    if (isReparsePoint) {
        return MoveFileExW(src.c_str(), dst.c_str(), 0) != FALSE;
    }

    // 目录同卷原子瞬移（不走跨卷破坏性半移）；文件支持跨卷安全复制移动
    const DWORD moveFlags = isDir ? 0u : (MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH);
    if (MoveFileExW(src.c_str(), dst.c_str(), moveFlags)) {
        return true;
    }

    const DWORD err = GetLastError();
    if (!isDir || err != ERROR_NOT_SAME_DEVICE) {
        return false;
    }

    // 跨卷普通目录：仅当 dst 确认尚不存在时执行只读递归复制；
    // 100% 复制成功才删源目录；复制失败时源目录毫发无损，仅安全清理本次新建的半截 dst
    if (PathExistsDocAny(dst)) return false;
    std::error_code ec;
    std::filesystem::copy(std::filesystem::path(src), std::filesystem::path(dst),
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::copy_symlinks,
                          ec);
    if (!ec && PathExistsDocAny(dst)) {
        std::error_code rmEc;
        std::filesystem::remove_all(std::filesystem::path(src), rmEc);
        if (!rmEc && !PathExistsDocAny(src)) {
            return true;
        }
        return false;
    }
    if (PathExistsDocAny(dst)) {
        std::error_code cleanEc;
        std::filesystem::remove_all(std::filesystem::path(dst), cleanEc);
    }
    return false;
}

std::wstring FormatDocShortMeta(bool isDir, uint64_t fileBytes, const FILETIME& ftWrite) {
    if (isDir) return L"文件夹";
    SYSTEMTIME stUtc{}, stLoc{}, stNow{};
    FileTimeToSystemTime(&ftWrite, &stUtc);
    SystemTimeToTzSpecificLocalTime(nullptr, &stUtc, &stLoc);
    GetLocalTime(&stNow);

    wchar_t szBuf[32]{};
    if (fileBytes >= 1024ULL * 1024ULL) {
        swprintf_s(szBuf, L"%.1fM", static_cast<double>(fileBytes) / (1024.0 * 1024.0));
    } else if (fileBytes >= 1024ULL) {
        swprintf_s(szBuf, L"%lluK", static_cast<unsigned long long>(fileBytes / 1024ULL));
    } else {
        swprintf_s(szBuf, L"%lluB", static_cast<unsigned long long>(fileBytes));
    }

    wchar_t tmBuf[32]{};
    if (stLoc.wYear == stNow.wYear && stLoc.wMonth == stNow.wMonth && stLoc.wDay == stNow.wDay) {
        swprintf_s(tmBuf, L"%02u:%02u", stLoc.wHour, stLoc.wMinute);
    } else {
        swprintf_s(tmBuf, L"%u/%u", stLoc.wMonth, stLoc.wDay);
    }
    return std::wstring(szBuf) + L" · " + tmBuf;
}

void PopLastUtf16(std::wstring& s) {
    if (s.empty()) return;
    if (s.size() >= 2 && s.back() >= 0xDC00 && s.back() <= 0xDFFF) {
        const wchar_t prev = s[s.size() - 2];
        if (prev >= 0xD800 && prev <= 0xDBFF) s.pop_back();
    }
    s.pop_back();
}

int DaysInMonth(int y, int m) {
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int d = kDays[std::clamp(m - 1, 0, 11)];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) d = 29;
    return d;
}

int FirstWeekdayOfMonth(int y, int m) {
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + 1) % 7;
}

void DrawProgressRing(ID2D1DeviceContext* ctx, float cx, float cy, float rad, float stroke, float ratio,
                      ID2D1Brush* trackB, ID2D1Brush* fillB) {
    ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), trackB, stroke);
    const int segs = 40;
    const int active = static_cast<int>(std::lround(segs * mathx::Clamp(ratio, 0.0f, 1.0f)));
    for (int i = 0; i < active; ++i) {
        const float a0 = -mathx::kPi * 0.5f + (2.0f * mathx::kPi * i) / segs;
        const float a1 = -mathx::kPi * 0.5f + (2.0f * mathx::kPi * (i + 1)) / segs;
        ctx->DrawLine(D2D1::Point2F(cx + std::cos(a0) * rad, cy + std::sin(a0) * rad),
                      D2D1::Point2F(cx + std::cos(a1) * rad, cy + std::sin(a1) * rad), fillB, stroke);
    }
}

void DrawAviationGaugeArc(ID2D1DeviceContext* ctx, float cx, float cy, float rad, float stroke, float ratio,
                          ID2D1Brush* trackB, ID2D1Brush* fillB) {
    // 204° 上开口半圆弧表盘（左 192° 至右 -12°，顺时针扫过顶弧，贴合航空仪表视觉）
    constexpr float kStartRad = 192.0f * mathx::kPi / 180.0f;
    constexpr float kSweepRad = 204.0f * mathx::kPi / 180.0f;
    constexpr int kSegs = 44;
    winrt::com_ptr<ID2D1Factory> factory;
    ctx->GetFactory(factory.put());
    winrt::com_ptr<ID2D1StrokeStyle> capStyle;
    if (factory) {
        D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        factory->CreateStrokeStyle(props, nullptr, 0, capStyle.put());
    }
    auto drawArcRange = [&](int segCount, ID2D1Brush* br) {
        if (!br || segCount <= 0) return;
        for (int i = 0; i < segCount; ++i) {
            const float a0 = kStartRad - (kSweepRad * i) / kSegs;
            const float a1 = kStartRad - (kSweepRad * (i + 1)) / kSegs;
            ctx->DrawLine(D2D1::Point2F(cx + std::cos(a0) * rad, cy - std::sin(a0) * rad),
                          D2D1::Point2F(cx + std::cos(a1) * rad, cy - std::sin(a1) * rad),
                          br, stroke, capStyle.get());
        }
    };
    drawArcRange(kSegs, trackB);
    const int active = static_cast<int>(std::lround(kSegs * mathx::Clamp(ratio, 0.0f, 1.0f)));
    drawArcRange(active, fillB);
}

void PlayPomodoroCompletionChime() {
    static const std::vector<uint8_t> kWav = []() {
        constexpr uint32_t kRate = 22050;
        constexpr uint32_t kSamples = static_cast<uint32_t>(kRate * 1.35f);
        constexpr uint32_t kDataBytes = kSamples * 2;
        std::vector<uint8_t> buf(44 + kDataBytes, 0);
        auto w32 = [&](size_t off, uint32_t v) {
            buf[off + 0] = static_cast<uint8_t>(v & 0xFF);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
        };
        auto w16 = [&](size_t off, uint16_t v) {
            buf[off + 0] = static_cast<uint8_t>(v & 0xFF);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        };
        std::memcpy(buf.data() + 0, "RIFF", 4);
        w32(4, 36 + kDataBytes);
        std::memcpy(buf.data() + 8, "WAVEfmt ", 8);
        w32(16, 16);
        w16(20, 1);
        w16(22, 1);
        w32(24, kRate);
        w32(28, kRate * 2);
        w16(32, 2);
        w16(34, 16);
        std::memcpy(buf.data() + 36, "data", 4);
        w32(40, kDataBytes);
        constexpr double kTwoPi = 6.283185307179586;
        struct Note { double t0, dur, f1, f2, amp; };
        constexpr Note kNotes[3] = {
            {0.12, 0.36, 1046.50, 2093.00, 0.35},
            {0.34, 0.38, 1318.51, 2637.02, 0.37},
            {0.58, 0.72, 1567.98, 2093.00, 0.45},
        };
        auto* pcm = reinterpret_cast<int16_t*>(buf.data() + 44);
        for (uint32_t i = 0; i < kSamples; ++i) {
            const double t = static_cast<double>(i) / kRate;
            double v = 0.0;
            // 前 120ms 柔和唤醒蓝牙耳机/DAC，避免首音被硬件省电吞掉
            if (t < 0.12) {
                v += 0.018 * std::sin(kTwoPi * 440.0 * t);
            }
            for (const auto& n : kNotes) {
                if (t >= n.t0 && t < n.t0 + n.dur) {
                    const double dt = t - n.t0;
                    const double atk = std::min(1.0, dt / 0.012);
                    const double dec = std::exp(-dt * 5.0);
                    v += n.amp * atk * dec *
                         (0.72 * std::sin(kTwoPi * n.f1 * dt) + 0.28 * std::sin(kTwoPi * n.f2 * dt));
                }
            }
            v = std::clamp(v, -0.95, 0.95);
            pcm[i] = static_cast<int16_t>(v * 32767.0);
        }
        return buf;
    }();
    using FnPlaySoundW = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);
    static FnPlaySoundW pPlaySound = []() -> FnPlaySoundW {
        HMODULE h = LoadLibraryW(L"winmm.dll");
        return h ? reinterpret_cast<FnPlaySoundW>(GetProcAddress(h, "PlaySoundW")) : nullptr;
    }();
    constexpr DWORD kSndMemory = 0x0004;
    constexpr DWORD kSndAsync = 0x0001;
    constexpr DWORD kSndNoDefault = 0x0002;
    if (!pPlaySound || !pPlaySound(reinterpret_cast<LPCWSTR>(kWav.data()), nullptr, kSndMemory | kSndAsync | kSndNoDefault)) {
        MessageBeep(MB_ICONASTERISK);
    }
}

void DrawWeatherVectorIcon(ID2D1DeviceContext* ctx, int kind, bool isDay, float cx, float cy, float s) {
    winrt::com_ptr<ID2D1Factory> factory;
    ctx->GetFactory(factory.put());

    auto drawSun = [&](float sx, float sy, float r) {
        // 柔和径向外光晕 + 暖金至琥珀立体渐变太阳核心（贴合 macOS 原生 Weather 图标）
        const D2D1_GRADIENT_STOP glowStops[2] = {
            {0.0f, D2D1::ColorF(1.0f, 0.88f, 0.35f, 0.48f)},
            {1.0f, D2D1::ColorF(1.0f, 0.72f, 0.12f, 0.0f)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> gCol;
        winrt::com_ptr<ID2D1RadialGradientBrush> gBr;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(glowStops, 2, gCol.put())) &&
            SUCCEEDED(ctx->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(sx, sy), D2D1::Point2F(0, 0), r * 1.95f, r * 1.95f),
                gCol.get(), gBr.put()))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), r * 1.95f, r * 1.95f), gBr.get());
        }
        const D2D1_GRADIENT_STOP coreStops[2] = {
            {0.0f, D2D1::ColorF(1.0f, 0.94f, 0.50f, 1.0f)},
            {1.0f, D2D1::ColorF(1.0f, 0.64f, 0.08f, 1.0f)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> cCol;
        winrt::com_ptr<ID2D1LinearGradientBrush> cBr;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(coreStops, 2, cCol.put())) &&
            SUCCEEDED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(sx - r * 0.5f, sy - r),
                                                    D2D1::Point2F(sx + r * 0.5f, sy + r)),
                cCol.get(), cBr.put()))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), r, r), cBr.get());
        }
    };

    auto drawMoon = [&](float mx, float my, float r) {
        // 精致 macOS 夜间弯月 + 闪耀星芒
        const D2D1_GRADIENT_STOP glowStops[2] = {
            {0.0f, D2D1::ColorF(0.76f, 0.86f, 1.0f, 0.34f)},
            {1.0f, D2D1::ColorF(0.50f, 0.68f, 1.0f, 0.0f)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> gCol;
        winrt::com_ptr<ID2D1RadialGradientBrush> gBr;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(glowStops, 2, gCol.put())) &&
            SUCCEEDED(ctx->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(mx, my), D2D1::Point2F(0, 0), r * 1.85f, r * 1.85f),
                gCol.get(), gBr.put()))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), r * 1.85f, r * 1.85f), gBr.get());
        }
        if (factory) {
            winrt::com_ptr<ID2D1EllipseGeometry> outerG, cutG;
            winrt::com_ptr<ID2D1PathGeometry> cresG;
            factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(mx, my), r, r), outerG.put());
            factory->CreateEllipseGeometry(
                D2D1::Ellipse(D2D1::Point2F(mx + r * 0.44f, my - r * 0.28f), r * 0.86f, r * 0.86f), cutG.put());
            if (outerG && cutG && SUCCEEDED(factory->CreatePathGeometry(cresG.put())) && cresG) {
                winrt::com_ptr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(cresG->Open(sink.put())) && sink) {
                    outerG->CombineWithGeometry(cutG.get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.get());
                    sink->Close();
                    const D2D1_GRADIENT_STOP mStops[2] = {
                        {0.0f, D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f)},
                        {1.0f, D2D1::ColorF(0.75f, 0.85f, 1.0f, 0.96f)},
                    };
                    winrt::com_ptr<ID2D1GradientStopCollection> mCol;
                    winrt::com_ptr<ID2D1LinearGradientBrush> mBr;
                    if (SUCCEEDED(ctx->CreateGradientStopCollection(mStops, 2, mCol.put())) &&
                        SUCCEEDED(ctx->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(mx - r, my - r),
                                                                D2D1::Point2F(mx + r, my + r)),
                            mCol.get(), mBr.put()))) {
                        ctx->FillGeometry(cresG.get(), mBr.get());
                    }
                }
            }
        }
        // 右上角微星点
        winrt::com_ptr<ID2D1SolidColorBrush> starB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.98f, 0.84f, 0.92f), starB.put());
        if (starB) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx + r * 0.92f, my - r * 0.56f), r * 0.14f, r * 0.14f),
                             starB.get());
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx + r * 0.58f, my - r * 0.98f), r * 0.09f, r * 0.09f),
                             starB.get());
        }
    };

    auto drawCloud = [&](float ox, float oy, float cs, bool stormTone) {
        winrt::com_ptr<ID2D1SolidColorBrush> shB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.10f, 0.22f, stormTone ? 0.26f : 0.14f), shB.put());
        if (shB) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(ox - 14.5f * cs, oy + 3.0f * cs, ox + 16.0f * cs, oy + 12.2f * cs),
                                  4.8f * cs, 4.8f * cs),
                shB.get());
        }
        const D2D1_GRADIENT_STOP clStops[2] = {
            {0.0f, stormTone ? D2D1::ColorF(0.92f, 0.95f, 1.0f, 0.98f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f)},
            {1.0f, stormTone ? D2D1::ColorF(0.68f, 0.76f, 0.88f, 0.96f) : D2D1::ColorF(0.84f, 0.91f, 0.99f, 0.95f)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> clCol;
        winrt::com_ptr<ID2D1LinearGradientBrush> clBr;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(clStops, 2, clCol.put())) &&
            SUCCEEDED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(ox, oy - 12.0f * cs),
                                                    D2D1::Point2F(ox, oy + 11.0f * cs)),
                clCol.get(), clBr.put()))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox - 8.2f * cs, oy + 2.6f * cs), 7.8f * cs, 7.6f * cs),
                             clBr.get());
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + 0.8f * cs, oy - 2.6f * cs), 10.2f * cs, 9.6f * cs),
                             clBr.get());
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + 10.2f * cs, oy + 2.8f * cs), 7.2f * cs, 7.0f * cs),
                             clBr.get());
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(ox - 14.2f * cs, oy + 1.8f * cs, ox + 15.8f * cs, oy + 10.4f * cs),
                                  4.5f * cs, 4.5f * cs),
                clBr.get());
        }
    };

    if (kind == 0) {
        if (isDay) drawSun(cx, cy, 11.2f * s);
        else drawMoon(cx, cy, 10.8f * s);
        return;
    }

    if (kind == 1) {
        if (isDay) drawSun(cx + 7.2f * s, cy - 6.8f * s, 7.4f * s);
        else drawMoon(cx + 7.2f * s, cy - 6.6f * s, 7.2f * s);
        drawCloud(cx - 1.5f * s, cy + 2.0f * s, s, false);
        return;
    }

    drawCloud(cx, cy - 1.0f * s, s, kind == 4);

    if (kind == 2) {
        winrt::com_ptr<ID2D1SolidColorBrush> dropB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.42f, 0.80f, 1.0f, 0.96f), dropB.put());
        if (dropB) {
            for (int i = -1; i <= 1; ++i) {
                const float rx = cx + i * 7.8f * s;
                const float ry = cy + (i == 0 ? 13.5f : 11.8f) * s;
                ctx->DrawLine(D2D1::Point2F(rx, ry), D2D1::Point2F(rx - 2.2f * s, ry + 5.6f * s), dropB.get(),
                              std::max(1.2f, 2.0f * s));
            }
        }
    } else if (kind == 3) {
        winrt::com_ptr<ID2D1SolidColorBrush> snowB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.98f, 1.0f, 0.96f), snowB.put());
        if (snowB) {
            for (int i = -1; i <= 1; ++i) {
                const float sx = cx + i * 8.2f * s;
                const float sy = cy + (i == 0 ? 15.2f : 13.4f) * s;
                const float sr = 2.4f * s;
                ctx->DrawLine(D2D1::Point2F(sx - sr, sy), D2D1::Point2F(sx + sr, sy), snowB.get(), std::max(1.0f, 1.2f * s));
                ctx->DrawLine(D2D1::Point2F(sx, sy - sr), D2D1::Point2F(sx, sy + sr), snowB.get(), std::max(1.0f, 1.2f * s));
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), 1.4f * s, 1.4f * s), snowB.get());
            }
        }
    } else if (kind == 4) {
        winrt::com_ptr<ID2D1SolidColorBrush> boltB, dropB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.86f, 0.22f, 0.98f), boltB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.46f, 0.82f, 1.0f, 0.92f), dropB.put());
        if (boltB) {
            ctx->DrawLine(D2D1::Point2F(cx + 1.2f * s, cy + 9.5f * s), D2D1::Point2F(cx - 2.6f * s, cy + 14.8f * s),
                          boltB.get(), std::max(1.2f, 2.1f * s));
            ctx->DrawLine(D2D1::Point2F(cx - 2.6f * s, cy + 14.8f * s), D2D1::Point2F(cx + 1.6f * s, cy + 14.8f * s),
                          boltB.get(), std::max(1.1f, 1.8f * s));
            ctx->DrawLine(D2D1::Point2F(cx + 1.6f * s, cy + 14.8f * s), D2D1::Point2F(cx - 2.0f * s, cy + 20.5f * s),
                          boltB.get(), std::max(1.1f, 1.9f * s));
        }
        if (dropB) {
            ctx->DrawLine(D2D1::Point2F(cx - 8.5f * s, cy + 12.2f * s), D2D1::Point2F(cx - 10.6f * s, cy + 17.0f * s),
                          dropB.get(), std::max(1.1f, 1.7f * s));
            ctx->DrawLine(D2D1::Point2F(cx + 8.5f * s, cy + 12.2f * s), D2D1::Point2F(cx + 6.4f * s, cy + 17.0f * s),
                          dropB.get(), std::max(1.1f, 1.7f * s));
        }
    }
}

}  // namespace

DesktopWidgetsWindow::~DesktopWidgetsWindow() {
    DestroyAllInstances();
}

void DesktopWidgetsWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                      WeatherService& weather, MediaSession& media,
                                      ContextMenuWindow& contextMenu, Callbacks callbacks,
                                      ClipboardService* clipboard) {
    m_hInst = hInst;
    m_host = &host;
    m_gfx = &gfx;
    m_weather = &weather;
    m_media = &media;
    m_clipboard = clipboard;
    m_contextMenu = &contextMenu;
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DesktopWidgetsWindow::WndProc;
    wc.lpszClassName = kWidgetsClass;
    RegisterClassExW(&wc);
}

void DesktopWidgetsWindow::PruneClipboardThumbCache(WidgetInstance& w) {
    if (w.clipThumbGpu.empty()) return;
    if (!m_clipboard) {
        w.clipThumbGpu.clear();
        return;
    }
    const auto allItems = m_clipboard->Items(clipboard_logic::ClipboardCategory::All);
    std::unordered_set<std::wstring> aliveIds;
    aliveIds.reserve(allItems.size());
    for (const auto& it : allItems) {
        aliveIds.insert(it.id);
    }
    for (auto it = w.clipThumbGpu.begin(); it != w.clipThumbGpu.end();) {
        if (aliveIds.find(it->first) == aliveIds.end()) {
            it = w.clipThumbGpu.erase(it);
        } else {
            ++it;
        }
    }
}

void DesktopWidgetsWindow::RefreshClipboardWidgets() {
    if (!m_enabled) return;
    for (auto& inst : m_instances) {
        if (!inst) continue;
        PruneClipboardThumbCache(*inst);
        if (inst->cfg.type == L"clipboard") {
            RedrawWidget(*inst);
        }
    }
}

void DesktopWidgetsWindow::RefreshBatteryWidgets() {
    if (!m_enabled) return;
    m_battery = SystemAudio::QueryBattery();
    for (auto& inst : m_instances) {
        if (inst && inst->cfg.type == L"battery") {
            RedrawWidget(*inst);
        }
    }
}

void DesktopWidgetsWindow::ReleaseSurfaces() {
    for (auto& inst : m_instances) {
        if (!inst) continue;
        inst->providerImageBmp = nullptr;
        inst->providerImageKey.clear();
        inst->clipThumbGpu.clear();
        for (auto& de : inst->docEntries) {
            de.gpuBmp = nullptr;
        }
        inst->glass.ReleaseSurfaces();
    }
    // 面板实例同样持有旧设备上的位图与无窗口玻璃表面；设备丢失时一并释放，
    // 通知中心随后 InvalidateGpuResources -> release 销毁实例，下次 Sync 用新设备重建。
    for (auto& inst : m_panelInstances) {
        if (!inst) continue;
        inst->providerImageBmp = nullptr;
        inst->providerImageKey.clear();
        inst->clipThumbGpu.clear();
        for (auto& de : inst->docEntries) {
            de.gpuBmp = nullptr;
        }
        inst->glass.ReleaseSurfaces();
    }
}

DesktopWidgetsWindow::WidgetInstance* DesktopWidgetsWindow::FindInstanceByWidgetId(const std::wstring& widgetId) {
    if (widgetId.empty()) return nullptr;
    for (auto& inst : m_instances) {
        if (!inst) continue;
        if (inst->cfg.id == widgetId) return inst.get();
        for (const auto& m : inst->members) {
            if (m.id == widgetId) return inst.get();
        }
    }
    return nullptr;
}

std::vector<AiQuotaStatusItem> DesktopWidgetsWindow::BuildEffectiveAiList() const {
    std::vector<AiQuotaStatusItem> list;
    for (const auto& it : m_aiSnap.aiItems) {
        if (it.enabled) list.push_back(it);
    }
    if (list.empty()) list = m_aiSnap.aiItems;
    if (list.empty()) {
        for (const auto& def : DockConfig::DefaultAiProviders()) {
            AiQuotaStatusItem item;
            item.name = def.name;
            item.unit = def.unit;
            item.total = (std::max)(0.01, def.totalQuota);
            item.used = def.usedQuota;
            item.remaining = (std::max)(0.0, item.total - item.used);
            item.remainingPct = static_cast<float>(item.remaining * 100.0 / item.total);
            item.enabled = def.enabled;
            list.push_back(std::move(item));
        }
    }
    return list;
}

void DesktopWidgetsWindow::EnsureAboveDesktopLayer() {
    if (!m_enabled) return;
    for (auto& inst : m_instances) {
        if (inst && inst->hwnd && !inst->editingNote) {
            desktop_zorder::EnsureWindowAnchoredAboveDesktop(inst->hwnd);
        }
    }
}

void DesktopWidgetsWindow::SyncPomodoroFromClock(WidgetInstance& w) {
    if (!w.pomoRunning) return;
    const ULONGLONG now = GetTickCount64();
    if (w.pomoEndTickMs == 0) {
        w.pomoEndTickMs = now + static_cast<ULONGLONG>(std::max(0, w.pomoRemainSec)) * 1000ULL;
    }
    if (now >= w.pomoEndTickMs) {
        // v4.0.0：番茄钟归零后播放苹果清脆风铃提示音并自动切换 5 分钟休息 / 25 分钟专注阶段，不再静默死停在 00:00！
        w.pomoRunning = false;
        w.pomoEndTickMs = 0;
        PlayPomodoroCompletionChime();
        if (!w.pomoBreakMode) {
            w.pomoBreakMode = true;
            w.pomoRemainSec = 5 * 60;
        } else {
            w.pomoBreakMode = false;
            w.pomoRemainSec = 25 * 60;
        }
    } else {
        w.pomoRemainSec = static_cast<int>((w.pomoEndTickMs - now + 999ULL) / 1000ULL);
    }
}

void DesktopWidgetsWindow::SavePomodoroState(const WidgetInstance& w) {
    if (w.cfg.type != L"pomodoro" || w.cfg.id.empty()) return;
    PomodoroState st;
    st.running = w.pomoRunning;
    st.breakMode = w.pomoBreakMode;
    st.remainSec = w.pomoRemainSec;
    st.endTickMs = w.pomoEndTickMs;
    if (st.running && st.endTickMs > 0) {
        const ULONGLONG now = GetTickCount64();
        if (now >= st.endTickMs) {
            st.running = false;
            st.remainSec = st.breakMode ? 25 * 60 : 5 * 60;
            st.breakMode = !st.breakMode;
            st.endTickMs = 0;
            PlayPomodoroCompletionChime();
        } else {
            st.remainSec = static_cast<int>((st.endTickMs - now + 999ULL) / 1000ULL);
        }
    }
    m_pomoStates[w.cfg.id] = st;
}

void DesktopWidgetsWindow::CheckBackgroundPomodoroAlarms() {
    if (m_pomoStates.empty()) return;
    const ULONGLONG now = GetTickCount64();
    for (auto& kv : m_pomoStates) {
        auto& st = kv.second;
        if (!st.running || st.endTickMs == 0 || now < st.endTickMs) continue;
        // 避免与前台可见番茄钟实例重复触发（前台可见由 SyncPomodoroFromClock 负责）
        bool visibleActive = false;
        for (const auto& inst : m_instances) {
            if (inst && inst->cfg.type == L"pomodoro" && inst->cfg.id == kv.first) {
                visibleActive = true;
                break;
            }
        }
        if (visibleActive) continue;
        st.running = false;
        st.remainSec = st.breakMode ? 25 * 60 : 5 * 60;
        st.breakMode = !st.breakMode;
        st.endTickMs = 0;
        PlayPomodoroCompletionChime();
    }
}

void DesktopWidgetsWindow::SampleAndPushAviation() {
    m_aviation = SystemAudio::SampleAviationTelemetry();
    auto pushHist = [](std::vector<float>& vec, float v) {
        vec.push_back(mathx::Clamp(v, 0.0f, 100.0f));
        if (vec.size() > 120) vec.erase(vec.begin());
    };
    pushHist(m_avHistRam, m_aviation.ramPercent);
    pushHist(m_avHistCpu, m_aviation.cpuPercent);
    pushHist(m_avHistDgpu, m_aviation.dgpuPercent);
    pushHist(m_avHistIgpu, m_aviation.igpuPercent);
}

void DesktopWidgetsWindow::LoadPomodoroState(WidgetInstance& w) {
    if (w.cfg.type != L"pomodoro" || w.cfg.id.empty()) return;
    auto it = m_pomoStates.find(w.cfg.id);
    if (it == m_pomoStates.end()) {
        w.pomoRunning = false;
        w.pomoBreakMode = false;
        w.pomoRemainSec = 25 * 60;
        w.pomoEndTickMs = 0;
        return;
    }
    w.pomoRunning = it->second.running;
    w.pomoBreakMode = it->second.breakMode;
    w.pomoRemainSec = it->second.remainSec;
    w.pomoEndTickMs = it->second.endTickMs;
    SyncPomodoroFromClock(w);
}

void DesktopWidgetsWindow::DestroyAllInstances() {
    for (auto& inst : m_instances) {
        if (inst) {
            SavePomodoroState(*inst);
            if (inst->hwnd) {
                KillTimer(inst->hwnd, kTimerWidgetTick);
                KillTimer(inst->hwnd, kTimerNoteCaret);
                DestroyWindow(inst->hwnd);
                inst->hwnd = nullptr;
            }
        }
    }
    m_instances.clear();
}

size_t DesktopWidgetsWindow::ActiveWidgetCount() const {
    return m_instances.size();
}

void DesktopWidgetsWindow::BeginEditNote(WidgetInstance& w) {
    if (w.cfg.type != L"note" || !w.hwnd) return;
    w.enteringEditNote = true;
    w.editingNote = true;
    w.caretVisible = true;
    w.selectingNote = false;
    w.noteEdit.ResetToEnd(m_quickNote.size());
    if (!w.noteEditFmt) {
        w.noteEditFmt =
            w.glass.CreateTextFormat(12.2f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        if (w.noteEditFmt) {
            w.noteEditFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            w.noteEditFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    }
    const LONG_PTR ex = GetWindowLongPtrW(w.hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(w.hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
    // BUG-P2-25：先以 SWP_NOACTIVATE 刷新样式帧并置顶至普通窗口层，再统一走单次 SetForegroundWindow 激活，
    // 避免 SWP_SHOWWINDOW + AttachThreadInput 制造重复激活/失焦消息把便签刚打开的编辑态踢掉！
    SetWindowPos(w.hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    const HWND fgHwnd = GetForegroundWindow();
    const DWORD fgTid = fgHwnd ? GetWindowThreadProcessId(fgHwnd, nullptr) : 0;
    const DWORD curTid = GetCurrentThreadId();
    bool attached = false;
    if (fgTid != 0 && fgTid != curTid) {
        attached = (AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
    }
    AllowSetForegroundWindow(ASFW_ANY);
    BringWindowToTop(w.hwnd);
    SetForegroundWindow(w.hwnd);
    SetActiveWindow(w.hwnd);
    SetFocus(w.hwnd);
    ImmAssociateContextEx(w.hwnd, nullptr, IACE_DEFAULT);
    if (attached) {
        AttachThreadInput(curTid, fgTid, FALSE);
    }
    w.enteringEditNote = false;
    // UX-18：若前一个前台窗口为管理员窗口，SetForegroundWindow 可能受 UIPI 瞬时限制，
    // 仍保留编辑态并允许后续点击/键入，交由真实失焦 WA_INACTIVE 或点「完成」退出，不再立即自退打不开便签！
    SetTimer(w.hwnd, kTimerNoteCaret, 500, nullptr);
    RedrawWidget(w);
}

void DesktopWidgetsWindow::EndEditNote(WidgetInstance& w) {
    if (!w.editingNote || !w.hwnd) return;
    w.editingNote = false;
    w.selectingNote = false;
    w.noteEdit.imeComp.clear();
    KillTimer(w.hwnd, kTimerNoteCaret);
    const LONG_PTR ex = GetWindowLongPtrW(w.hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(w.hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
    SetWindowPos(w.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(w.hwnd), 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    RedrawWidget(w);
}

void DesktopWidgetsWindow::BeginEditWeatherCity(WidgetInstance& w) {
    if (w.cfg.type != L"weather" || !w.hwnd) return;
    w.enteringWeatherEdit = true;
    w.editingWeatherCity = true;
    w.caretVisible = true;
    w.weatherCityDraft = m_weatherCity;
    w.weatherEdit.ResetToEnd(w.weatherCityDraft.size());
    text_edit::SelectAll(w.weatherCityDraft, w.weatherEdit);
    if (!w.weatherEditFmt) {
        w.weatherEditFmt =
            w.glass.CreateTextFormat(11.6f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    }
    const LONG_PTR ex = GetWindowLongPtrW(w.hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(w.hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
    SetWindowPos(w.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    const HWND fgHwnd = GetForegroundWindow();
    const DWORD fgTid = fgHwnd ? GetWindowThreadProcessId(fgHwnd, nullptr) : 0;
    const DWORD curTid = GetCurrentThreadId();
    bool attached = false;
    if (fgTid != 0 && fgTid != curTid) {
        attached = (AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
    }
    AllowSetForegroundWindow(ASFW_ANY);
    BringWindowToTop(w.hwnd);
    SetForegroundWindow(w.hwnd);
    SetActiveWindow(w.hwnd);
    SetFocus(w.hwnd);
    ImmAssociateContextEx(w.hwnd, nullptr, IACE_DEFAULT);
    if (attached) {
        AttachThreadInput(curTid, fgTid, FALSE);
    }
    w.enteringWeatherEdit = false;
    SetTimer(w.hwnd, kTimerNoteCaret, 500, nullptr);
    RedrawWidget(w);
}

void DesktopWidgetsWindow::EndEditWeatherCity(WidgetInstance& w, bool commit) {
    if (!w.editingWeatherCity || !w.hwnd) return;
    w.editingWeatherCity = false;
    w.weatherEdit.imeComp.clear();
    KillTimer(w.hwnd, kTimerNoteCaret);
    const LONG_PTR ex = GetWindowLongPtrW(w.hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(w.hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
    SetWindowPos(w.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(w.hwnd), 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (commit) {
        const std::wstring nextCity = Str::Trim(w.weatherCityDraft);
        m_weatherCity = nextCity;
        w.lastWeatherSig.clear();
        if (m_weather) {
            m_weather->RequestRefresh(m_weatherCity, true);
        }
        if (m_callbacks.onWeatherCityChanged) {
            m_callbacks.onWeatherCityChanged(m_weatherCity);
        }
    }
    RedrawWidget(w);
}

std::wstring DesktopWidgetsWindow::EffectiveDocFolderPath() const {
    if (!m_docFolderPath.empty()) {
        const std::wstring exp = Str::ExpandEnv(m_docFolderPath);
        const DWORD attr = GetFileAttributesW(exp.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return exp;
        }
    }
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &raw)) && raw) {
        std::wstring res(raw);
        CoTaskMemFree(raw);
        return res;
    }
    return Str::ExpandEnv(L"%USERPROFILE%\\Documents");
}

void DesktopWidgetsWindow::SetDocFolderPath(const std::wstring& docFolderPath) {
    m_docFolderPath = docFolderPath;
    for (auto& inst : m_instances) {
        if (inst && inst->cfg.type == L"docs") {
            RefreshDocsWidgetEntries(*inst, true);
            RedrawWidget(*inst);
        }
    }
}

void DesktopWidgetsWindow::ChooseDocsMappedFolder(HWND ownerHwnd) {
    BROWSEINFOW bi{};
    bi.hwndOwner = ownerHwnd;
    bi.lpszTitle = L"选择要映射到 macOS 桌面文档小组件的文件夹：";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t selected[MAX_PATH * 2]{};
    const BOOL ok = SHGetPathFromIDListW(pidl, selected);
    CoTaskMemFree(pidl);
    if (ok && selected[0] != L'\0') {
        m_docFolderPath = selected;
        if (m_callbacks.onDocFolderChanged) {
            m_callbacks.onDocFolderChanged(m_docFolderPath);
        }
        for (auto& inst : m_instances) {
            if (inst && inst->cfg.type == L"docs") {
                inst->docScrollDip = 0.0f;
                RefreshDocsWidgetEntries(*inst, true);
                RedrawWidget(*inst);
            }
        }
    }
}

void DesktopWidgetsWindow::RefreshDocsWidgetEntries(WidgetInstance& w, bool forceReload) {
    const std::wstring folder = EffectiveDocFolderPath();
    if (folder.empty()) return;

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((folder + L"\\*").c_str(), &fd);
    uint64_t sig = 14695981039346656037ULL;
    for (wchar_t c : folder) {
        sig ^= static_cast<uint64_t>(c);
        sig *= 1099511628211ULL;
    }

    struct RawDocNode {
        std::wstring name;
        std::wstring fullPath;
        bool isDir = false;
        uint64_t bytes = 0;
        FILETIME ftWrite{};
        uint64_t modKey = 0;
    };
    std::vector<RawDocNode> rawNodes;

    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) continue;
            if (_wcsicmp(fd.cFileName, L"desktop.ini") == 0 || _wcsicmp(fd.cFileName, L"thumbs.db") == 0) continue;

            const uint64_t mk = WidgetFileTimeToU64(fd.ftLastWriteTime);
            for (const wchar_t* p = fd.cFileName; *p; ++p) {
                sig ^= static_cast<uint64_t>(*p);
                sig *= 1099511628211ULL;
            }
            sig ^= mk;
            sig *= 1099511628211ULL;

            RawDocNode rn;
            rn.name = fd.cFileName;
            rn.fullPath = folder + L"\\" + fd.cFileName;
            rn.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            rn.bytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            rn.ftWrite = fd.ftLastWriteTime;
            rn.modKey = mk;
            rawNodes.push_back(std::move(rn));
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    if (!forceReload && sig == w.docDirSig) return;
    w.docDirSig = sig;

    std::sort(rawNodes.begin(), rawNodes.end(), [](const RawDocNode& a, const RawDocNode& b) {
        if (a.modKey != b.modKey) return a.modKey > b.modKey;
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    if (rawNodes.size() > 24) rawNodes.resize(24);

    std::unordered_map<std::wstring, DocMappedEntry> prevMap;
    for (auto& old : w.docEntries) {
        prevMap.emplace(Str::ToLower(old.fullPath), std::move(old));
    }

    const int iconPx = std::clamp(static_cast<int>(std::ceil(28.0f * m_dpiScale)), 32, 64);
    std::vector<DocMappedEntry> fresh;
    fresh.reserve(rawNodes.size());
    for (const auto& rn : rawNodes) {
        DocMappedEntry item;
        item.name = rn.name;
        if (!rn.isDir && item.name.size() > 4 && _wcsicmp(item.name.c_str() + item.name.size() - 4, L".lnk") == 0) {
            item.name.resize(item.name.size() - 4);
        }
        item.fullPath = rn.fullPath;
        item.isDirectory = rn.isDir;
        item.writeTimeKey = rn.modKey;
        item.metaText = FormatDocShortMeta(rn.isDir, rn.bytes, rn.ftWrite);

        auto itOld = prevMap.find(Str::ToLower(rn.fullPath));
        if (!forceReload && itOld != prevMap.end() && itOld->second.writeTimeKey == rn.modKey &&
            !itOld->second.icon.Empty()) {
            item.icon = std::move(itOld->second.icon);
            item.gpuBmp = std::move(itOld->second.gpuBmp);
        } else {
            if (rn.isDir) {
                item.icon = MacAppIcons::TryRenderForTarget(rn.fullPath, rn.name, iconPx, true);
            }
            if (item.icon.Empty()) {
                item.icon = IconExtractor::Extract(rn.fullPath, iconPx);
            }
        }
        fresh.push_back(std::move(item));
    }
    w.docEntries = std::move(fresh);
}

bool DesktopWidgetsWindow::IsInstanceTransparent(const WidgetInstance& w) const {
    return m_globalTransparent || w.cfg.transparent || (m_widgetOpacity < 0.012f);
}

void DesktopWidgetsWindow::ComputeCardBlurAndAlpha(const WidgetInstance& w, float& outBlurDip,
                                                   float& outCardAlpha) const {
    if (IsInstanceTransparent(w)) {
        outBlurDip = 0.0f;
        outCardAlpha = 0.0f;
        return;
    }
    if (m_pureLiquidStyle && m_theme.transparency) {
        outBlurDip = 9.5f;
        outCardAlpha = std::clamp(m_widgetOpacity * 0.22f, 0.038f, 0.14f);
        return;
    }
    outBlurDip = m_theme.transparency ? 26.0f : 0.0f;
    outCardAlpha = std::clamp(m_widgetOpacity, m_theme.transparency ? 0.10f : 0.18f, 0.85f);
}

void DesktopWidgetsWindow::SwitchStackMember(WidgetInstance& w, int nextIdx) {
    if (w.members.empty() || !w.hwnd) return;
    if (w.editingNote) EndEditNote(w);
    SavePomodoroState(w);

    const int n = static_cast<int>(w.members.size());
    w.activeMember = ((nextIdx % n) + n) % n;
    const float prevW = w.widthDip;
    const float prevH = w.heightDip;
    w.cfg = w.members[w.activeMember];
    WidgetDimensions(w.cfg.type, w.cfg.size, w.widthDip, w.heightDip);
    if (w.cfg.type == L"docs") {
        RefreshDocsWidgetEntries(w, false);
    } else if (w.cfg.type == L"pomodoro") {
        LoadPomodoroState(w);
    } else if (w.cfg.type == L"aviation" && m_aviation.sampleCount == 0) {
        SampleAndPushAviation();
    }

    float blurDip = 26.0f;
    float cardAlpha = 0.24f;
    ComputeCardBlurAndAlpha(w, blurDip, cardAlpha);
    if (std::fabs(w.widthDip - prevW) > 0.5f || std::fabs(w.heightDip - prevH) > 0.5f) {
        RECT wr{};
        GetWindowRect(w.hwnd, &wr);
        w.glass.ConfigureCard(w.widthDip, w.heightDip, kShadowPad, 24.0f, m_dpiScale, m_theme, blurDip,
                              cardAlpha, true);
        const int padPx = static_cast<int>(w.glass.ShadowPadPx());
        const int winW = w.glass.WindowWidthPx();
        const int winH = w.glass.WindowHeightPx();
        const int cardW = winW - padPx * 2;
        const int cardH = winH - padPx * 2;
        const int minLeft = m_workLeftPx - padPx;
        const int minTop = m_workTopPx - padPx;
        const int maxLeft = std::max(minLeft, m_workRightPx - cardW - padPx);
        const int maxTop = std::max(minTop, m_workBottomPx - cardH - padPx);
        const int clampedLeft = std::clamp(static_cast<int>(wr.left), minLeft, maxLeft);
        const int clampedTop = std::clamp(static_cast<int>(wr.top), minTop, maxTop);
        SetWindowPos(w.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(w.hwnd), clampedLeft, clampedTop, winW, winH,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        const float xDip = static_cast<float>(clampedLeft - m_monLeftPx + padPx) / m_dpiScale;
        const float yDip = static_cast<float>(clampedTop - m_monTopPx + padPx) / m_dpiScale;
        w.cfg.x = xDip;
        w.cfg.y = yDip;
        for (auto& m : w.members) {
            m.x = xDip;
            m.y = yDip;
        }
    } else {
        w.glass.ConfigureCard(w.widthDip, w.heightDip, kShadowPad, 24.0f, m_dpiScale, m_theme, blurDip,
                              cardAlpha, true);
    }

    UINT tickMs = 2400;
    if (w.cfg.type == L"clock" || w.cfg.type == L"pomodoro" || w.cfg.type == L"music") tickMs = 1000;
    else if (w.cfg.type == L"aviation") tickMs = 2000;
    SetTimer(w.hwnd, kTimerWidgetTick, tickMs, nullptr);
    RedrawWidget(w);
}

void DesktopWidgetsWindow::CreateInstanceFormats(WidgetInstance& w) {
    w.bigFmt =
        w.glass.CreateTextFormat(32.0f, DWRITE_FONT_WEIGHT_LIGHT, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    w.titleFmt =
        w.glass.CreateTextFormat(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    w.bodyFmt =
        w.glass.CreateTextFormat(11.8f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    if (w.bodyFmt) {
        w.bodyFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        w.bodyFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    w.smallFmt =
        w.glass.CreateTextFormat(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    w.tinyFmt =
        w.glass.CreateTextFormat(10.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    w.centerFmt =
        w.glass.CreateTextFormat(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
}

void DesktopWidgetsWindow::ConfigurePanel(const std::vector<WidgetConfig>& widgets,
                                          const std::vector<std::pair<float, float>>& sizesDip, float dpiScale,
                                          std::function<void(size_t index)> onDirty) {
    m_panelInstances.clear();
    m_panelDpiScale = std::max(1.0f, dpiScale);
    m_onPanelWidgetDirty = [this, cb = std::move(onDirty)](WidgetInstance& w) {
        for (size_t i = 0; i < m_panelInstances.size(); ++i) {
            if (m_panelInstances[i].get() == &w) {
                if (cb) cb(i);
                return;
            }
        }
    };
    if (!m_gfx) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    for (size_t i = 0; i < widgets.size() && i < sizesDip.size(); ++i) {
        auto inst = std::make_unique<WidgetInstance>();
        inst->owner = this;
        inst->cfg = widgets[i];
        inst->members = {widgets[i]};
        inst->activeMember = 0;
        inst->widthDip = sizesDip[i].first;
        inst->heightDip = sizesDip[i].second;
        inst->calYear = now.wYear;
        inst->calMonth = now.wMonth;
        if (inst->cfg.type == L"pomodoro") {
            LoadPomodoroState(*inst);
        } else if (inst->cfg.type == L"aviation" && m_aviation.sampleCount == 0) {
            SampleAndPushAviation();
        }
        inst->glass.ConfigureHeadless(*m_gfx, inst->widthDip, inst->heightDip, m_panelDpiScale);
        CreateInstanceFormats(*inst);
        LoadProviderInstance(*inst);
        if (inst->cfg.type == L"docs") RefreshDocsWidgetEntries(*inst, true);
        m_panelInstances.push_back(std::move(inst));
    }
}

void DesktopWidgetsWindow::ReleasePanel() {
    m_panelInstances.clear();
    m_onPanelWidgetDirty = nullptr;
}

void DesktopWidgetsWindow::DrawPanelWidget(size_t index, ID2D1DeviceContext* ctx, float wPx, float hPx) {
    if (!ctx || index >= m_panelInstances.size() || !m_panelInstances[index]) return;
    DrawWidgetContent(ctx, *m_panelInstances[index], m_panelDpiScale, wPx, hPx);
}

void DesktopWidgetsWindow::TickPanelWidgets() {
    // 面板宿主每拍统一重绘，这里只把共享数据刷新到最新，避免逐实例触发多次整面板重绘。
    if (m_media) m_mediaSnap = m_media->Snapshot();
    if (m_weather) m_weather->RequestRefresh(m_weatherCity, false);
    m_metrics = m_sampler.SampleMetrics();
    m_battery = SystemAudio::QueryBattery();
    for (auto& inst : m_panelInstances) {
        if (!inst) continue;
        if (inst->cfg.type == L"pomodoro") SyncPomodoroFromClock(*inst);
        if (!inst->cfg.provider.empty()) RefreshProviderCard(*inst, false);
    }
}

void DesktopWidgetsWindow::PanelWidgetClick(size_t index, float localX, float localY) {
    if (index >= m_panelInstances.size() || !m_panelInstances[index]) return;
    WidgetInstance& w = *m_panelInstances[index];
    const float rightSafeDip = 14.0f;

    if (w.cfg.type == L"calendar") {
        const widget_card_layout::CalendarLayout cal = widget_card_layout::Calendar(
            w.widthDip, w.heightDip, rightSafeDip,
            widget_card_layout::CalendarRows(FirstWeekdayOfMonth(w.calYear, w.calMonth),
                                             DaysInMonth(w.calYear, w.calMonth)));
        const int navHit = widget_card_layout::CalendarHit(cal, localX, localY);
        if (navHit < 0) {
            if (w.calYear > 1900 || w.calMonth > 1) {
                if (--w.calMonth < 1) {
                    w.calMonth = 12;
                    w.calYear = std::max(1900, w.calYear - 1);
                }
                RedrawWidget(w);
            }
            return;
        }
        if (navHit > 0) {
            if (w.calYear < 2100 || w.calMonth < 12) {
                if (++w.calMonth > 12) {
                    w.calMonth = 1;
                    w.calYear = std::min(2100, w.calYear + 1);
                }
                RedrawWidget(w);
            }
            return;
        }
    }

    if (w.cfg.type == L"pomodoro" && localY >= 56.0f && localY <= 94.0f) {
        const float pomoR = w.widthDip - rightSafeDip;
        if (localX >= 102.0f && localX <= pomoR - 58.0f) {
            if (w.pomoRunning) {
                SyncPomodoroFromClock(w);
                w.pomoRunning = false;
                w.pomoEndTickMs = 0;
            } else {
                if (w.pomoRemainSec <= 0) w.pomoRemainSec = 25 * 60;
                w.pomoRunning = true;
                w.pomoEndTickMs = GetTickCount64() + static_cast<ULONGLONG>(w.pomoRemainSec) * 1000ULL;
            }
            SavePomodoroState(w);
            RedrawWidget(w);
            return;
        }
        if (localX >= pomoR - 56.0f && localX <= pomoR + 2.0f) {
            w.pomoRunning = false;
            w.pomoRemainSec = 25 * 60;
            w.pomoEndTickMs = 0;
            SavePomodoroState(w);
            RedrawWidget(w);
            return;
        }
    }

    if (w.cfg.type == L"music" && m_media) {
        const widget_card_layout::MusicLayout ml =
            widget_card_layout::Music(w.widthDip, w.heightDip, rightSafeDip);
        const widget_card_layout::MusicAction act = widget_card_layout::MusicHit(ml, localX, localY);
        const bool inBar = ml.hasControls && localY >= ml.bar.t - 2.0f && localY <= ml.bar.b + 4.0f;
        if (inBar) {
            if (act == widget_card_layout::MusicPrev) m_media->PrevTrack();
            else if (act == widget_card_layout::MusicToggle) m_media->TogglePlayPause();
            else if (act == widget_card_layout::MusicNext) m_media->NextTrack();
            m_media->RequestRefresh();
            m_mediaSnap = m_media->Snapshot();
            RedrawWidget(w);
            return;
        }
    }

    if (w.cfg.type == L"ai" && localY >= 8.0f && localY <= 35.0f) {
        const int pages = std::max(1, static_cast<int>((BuildEffectiveAiList().size() + 2) / 3));
        w.aiPage = (w.aiPage + 1) % pages;
        RedrawWidget(w);
        return;
    }
    if (w.cfg.type == L"aviation") {
        w.aviationPage = (w.aviationPage + 1) % 4;
        RedrawWidget(w);
        return;
    }
}

void DesktopWidgetsWindow::CreateInstance(const std::vector<WidgetConfig>& groupMembers) {
    if (!m_hInst || !m_host || !m_gfx || groupMembers.empty()) return;
    auto inst = std::make_unique<WidgetInstance>();
    inst->owner = this;
    inst->members = groupMembers;
    inst->activeMember = 0;
    inst->cfg = groupMembers.front();
    WidgetDimensions(inst->cfg.type, inst->cfg.size, inst->widthDip, inst->heightDip);
    if (inst->cfg.type == L"pomodoro") {
        LoadPomodoroState(*inst);
    } else if (inst->cfg.type == L"aviation" && m_aviation.sampleCount == 0) {
        SampleAndPushAviation();
    }

    SYSTEMTIME now{};
    GetLocalTime(&now);
    inst->calYear = now.wYear;
    inst->calMonth = now.wMonth;

    inst->hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_ACCEPTFILES, kWidgetsClass,
        (L"MacDockWidget_" + inst->cfg.id).c_str(), WS_POPUP, 40, 56, 280, 180, nullptr, nullptr, m_hInst,
        inst.get());
    if (!inst->hwnd) return;
    DragAcceptFiles(inst->hwnd, TRUE);

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(inst->hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    inst->glass.Attach(inst->hwnd, *m_host, *m_gfx, true);
    float initBlur = 26.0f;
    float initAlpha = 0.24f;
    ComputeCardBlurAndAlpha(*inst, initBlur, initAlpha);
    inst->glass.ConfigureCard(inst->widthDip, inst->heightDip, kShadowPad, 24.0f, m_dpiScale, m_theme, initBlur,
                              initAlpha, true);
    CreateInstanceFormats(*inst);
    LoadProviderInstance(*inst);

    if (inst->cfg.type == L"docs") {
        RefreshDocsWidgetEntries(*inst, true);
    }
    RedrawWidget(*inst);

    const int padPx = static_cast<int>(inst->glass.ShadowPadPx());
    const float maxXDip = std::max(8.0f, static_cast<float>(m_workRightPx - m_monLeftPx) / m_dpiScale - inst->widthDip - 8.0f);
    const float maxYDip = std::max(28.0f, static_cast<float>(m_workBottomPx - m_monTopPx) / m_dpiScale - inst->heightDip - 8.0f);
    inst->cfg.x = std::clamp(inst->cfg.x, 8.0f, maxXDip);
    inst->cfg.y = std::clamp(inst->cfg.y, 28.0f, maxYDip);
    const int x = m_monLeftPx + static_cast<int>(std::lround(inst->cfg.x * m_dpiScale)) - padPx;
    const int y = m_monTopPx + static_cast<int>(std::lround(inst->cfg.y * m_dpiScale)) - padPx;
    SetWindowPos(inst->hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(inst->hwnd), x, y,
                 inst->glass.WindowWidthPx(), inst->glass.WindowHeightPx(),
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);

    UINT tickMs = 2400;
    if (inst->cfg.type == L"clock" || inst->cfg.type == L"pomodoro" || inst->cfg.type == L"music") tickMs = 1000;
    else if (inst->cfg.type == L"aviation") tickMs = 2000;
    SetTimer(inst->hwnd, kTimerWidgetTick, tickMs, nullptr);
    m_instances.push_back(std::move(inst));
}

void DesktopWidgetsWindow::Configure(bool enabled, const std::vector<WidgetConfig>& widgets,
                                     const std::wstring& weatherCity, const std::wstring& quickNote,
                                     HMONITOR monitor, float dpiScale, const Theme& theme,
                                     const std::wstring& docFolderPath, bool globalTransparent,
                                     float widgetOpacity, bool pureLiquidStyle) {
    // 增删/重建任意小组件前先提交正在编辑中的便签草稿，防止未失焦的便签内容随重建丢失！
    bool flushedEditingNote = false;
    std::wstring flushedNoteCopy;
    for (auto& inst : m_instances) {
        if (inst && inst->editingNote) {
            EndEditNote(*inst);
            flushedEditingNote = true;
            flushedNoteCopy = m_quickNote;
        }
    }

    m_enabled = enabled;
    m_monitor = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    m_dpiScale = std::max(1.0f, dpiScale);
    m_theme = theme;
    m_globalTransparent = globalTransparent;
    m_widgetOpacity = std::clamp(widgetOpacity, 0.0f, 0.85f);
    m_pureLiquidStyle = pureLiquidStyle;
    m_weatherCity = weatherCity;
    m_quickNote = flushedEditingNote ? flushedNoteCopy : quickNote;
    // BUG-P2-25：无条件赋值允许清空自定义路径以恢复默认“文档”目录
    m_docFolderPath = docFolderPath;

    DestroyAllInstances();
    if (!m_enabled) return;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(m_monitor, &mi);
    m_monLeftPx = mi.rcMonitor.left;
    m_monTopPx = mi.rcMonitor.top;
    m_workLeftPx = mi.rcWork.left;
    m_workTopPx = mi.rcWork.top;
    m_workRightPx = mi.rcWork.right;
    m_workBottomPx = mi.rcWork.bottom;

    m_metrics = m_sampler.SampleMetrics();
    m_battery = SystemAudio::QueryBattery();
    if (m_media) m_mediaSnap = m_media->Snapshot();

    // 按 stackId 聚合堆叠组（相同非空 stackId 的启用小组件合并为单个可滚轮翻页的桌面堆叠实例）
    bool hasWeather = false;
    std::unordered_set<std::wstring> createdStacks;
    for (size_t i = 0; i < widgets.size(); ++i) {
        const auto& wc = widgets[i];
        if (!wc.enabled) continue;
        if (wc.type == L"weather") hasWeather = true;

        if (wc.stackId.empty()) {
            CreateInstance({wc});
        } else if (createdStacks.insert(wc.stackId).second) {
            std::vector<WidgetConfig> stackGroup;
            for (const auto& cand : widgets) {
                if (cand.enabled && cand.stackId == wc.stackId) {
                    stackGroup.push_back(cand);
                }
            }
            std::sort(stackGroup.begin(), stackGroup.end(),
                      [](const WidgetConfig& a, const WidgetConfig& b) { return a.stackOrder < b.stackOrder; });
            CreateInstance(stackGroup);
        }
    }
    if (hasWeather && m_weather) {
        m_weather->RequestRefresh(m_weatherCity, false);
    }
}

void DesktopWidgetsWindow::ApplyTheme(const Theme& theme, bool globalTransparent, float widgetOpacity,
                                      bool pureLiquidStyle) {
    m_theme = theme;
    m_globalTransparent = globalTransparent;
    m_widgetOpacity = std::clamp(widgetOpacity, 0.0f, 0.85f);
    m_pureLiquidStyle = pureLiquidStyle;
    for (auto& inst : m_instances) {
        if (!inst || !inst->hwnd) continue;
        float blurDip = 26.0f;
        float cardAlpha = 0.24f;
        ComputeCardBlurAndAlpha(*inst, blurDip, cardAlpha);
        inst->glass.ConfigureCard(inst->widthDip, inst->heightDip, kShadowPad, 24.0f, m_dpiScale, m_theme,
                                  blurDip, cardAlpha, true);
        RedrawWidget(*inst);
    }
}

void DesktopWidgetsWindow::SyncQuickNote(const std::wstring& quickNote) {
    m_quickNote = quickNote;
    for (auto& inst : m_instances) {
        if (inst && inst->cfg.type == L"note") RedrawWidget(*inst);
    }
}

void DesktopWidgetsWindow::UpdateAiSnapshot(const IslandHubSnapshot& snap) {
    m_aiSnap = snap;
    for (auto& inst : m_instances) {
        if (inst && inst->cfg.type == L"ai") RedrawWidget(*inst);
    }
}

std::vector<widget_gallery::WidgetSize> DesktopWidgetsWindow::PanelWidgetSizes(const WidgetConfig& cfg) const {
    if (cfg.provider.empty()) {
        const auto* desc = widget_gallery::FindBuiltin(cfg.type);
        return desc ? desc->sizes : std::vector<widget_gallery::WidgetSize>{};
    }
    if (!m_providerStore) return {};
    widget_providers::ProviderManifest manifest;
    if (!m_providerStore->LoadManifest(cfg.provider, &manifest)) return {};
    for (const auto& pw : manifest.widgets) {
        if (pw.id == cfg.type) return pw.sizes;
    }
    return {};
}

void DesktopWidgetsWindow::LoadProviderInstance(WidgetInstance& w) {
    w.providerMissing = true;
    w.providerHasData = false;
    if (w.cfg.provider.empty() || !m_providerStore) return;
    widget_providers::ProviderManifest manifest;
    if (!m_providerStore->LoadManifest(w.cfg.provider, &manifest)) return;
    w.providerAppName = manifest.appName;
    for (const auto& pw : manifest.widgets) {
        if (pw.id == w.cfg.type) {
            w.providerMissing = false;
            w.providerWidgetName = pw.name;
            w.providerTemplate = pw.templateKind;
            break;
        }
    }
    if (!w.providerMissing) RefreshProviderCard(w, true);
}

bool DesktopWidgetsWindow::RefreshProviderCard(WidgetInstance& w, bool force) {
    if (w.cfg.provider.empty() || w.providerMissing || !m_providerStore) return false;
    const ULONGLONG now = GetTickCount64();
    if (!force && now < w.providerNextPollMs) return false;
    w.providerNextPollMs = now + 5000;  // 低频合并刷新，避免反复读盘拖慢 UI
    widget_providers::CardData next;
    bool stale = false;
    if (!m_providerStore->ReadCard(w.cfg.provider, w.cfg.type, &next, &stale)) {
        if (!w.providerHasData && !w.providerStale) {
            w.providerStale = true;
            return true;
        }
        return false;
    }
    bool changed = !w.providerHasData || stale != w.providerStale || next.title != w.providerData.title ||
                   next.subtitle != w.providerData.subtitle || next.value != w.providerData.value ||
                   next.caption != w.providerData.caption || next.imagePath != w.providerData.imagePath ||
                   next.items.size() != w.providerData.items.size();
    if (!changed) {
        for (size_t i = 0; i < next.items.size(); ++i) {
            if (next.items[i].label != w.providerData.items[i].label ||
                next.items[i].value != w.providerData.items[i].value) {
                changed = true;
                break;
            }
        }
    }
    if (next.imagePath != w.providerData.imagePath) {
        w.providerImageKey.clear();
        w.providerImageBmp = nullptr;
    }
    w.providerData = std::move(next);
    w.providerHasData = true;
    w.providerStale = stale;
    return changed;
}

void DesktopWidgetsWindow::DrawProviderCard(ID2D1DeviceContext* ctx, WidgetInstance& w, float s, float wPx, float hPx,
                                            ID2D1SolidColorBrush* textB, ID2D1SolidColorBrush* subB,
                                            ID2D1SolidColorBrush* accentB) {
    if (!ctx) return;
    const float wDip = wPx / std::max(1.0f, s);
    const float hDip = hPx / std::max(1.0f, s);
    const float pad = 16.0f;
    const std::wstring app = w.providerAppName.empty() ? w.cfg.provider : w.providerAppName;

    if (w.smallFmt) {
        ctx->DrawTextW(app.c_str(), static_cast<UINT32>(app.size()), w.smallFmt.get(),
                       D2D1::RectF(pad * s, 9.0f * s, (wDip - pad) * s, 27.0f * s), subB,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    if (w.providerMissing) {
        if (w.titleFmt) {
            const wchar_t* unavailable = L"组件不可用";
            ctx->DrawTextW(unavailable, static_cast<UINT32>(wcslen(unavailable)), w.titleFmt.get(),
                           D2D1::RectF(pad * s, (hDip * 0.36f) * s, (wDip - pad) * s, (hDip * 0.36f + 26.0f) * s),
                           textB, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (w.bodyFmt) {
            const std::wstring hint = app + L" 可能已卸载，或清单/数据无效。已放置位置会保留，可移除。";
            ctx->DrawTextW(hint.c_str(), static_cast<UINT32>(hint.size()), w.bodyFmt.get(),
                           D2D1::RectF(pad * s, (hDip * 0.36f + 30.0f) * s, (wDip - pad) * s, (hDip - 14.0f) * s),
                           subB, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        return;
    }

    const std::wstring heading =
        !w.providerHasData ? w.providerWidgetName
                           : (w.providerData.title.empty() ? w.providerWidgetName : w.providerData.title);
    const bool hasImage = w.providerHasData && !w.providerData.imagePath.empty() && hDip >= 118.0f;
    if (hasImage) {
        if (w.providerImageKey != w.providerData.imagePath) {
            w.providerImageKey = w.providerData.imagePath;
            w.providerImageBmp = nullptr;
            if (IconBitmap bmp = IconExtractor::ExtractFileImage(w.providerData.imagePath, 192); !bmp.Empty()) {
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(bmp.width), static_cast<UINT32>(bmp.height)),
                                  bmp.bgra.data(), static_cast<UINT32>(bmp.width) * 4, props,
                                  w.providerImageBmp.put());
            }
        }
        const D2D1_RECT_F imgRc = D2D1::RectF((wDip - 60.0f) * s, 30.0f * s, (wDip - 16.0f) * s, 74.0f * s);
        if (w.providerImageBmp) {
            winrt::com_ptr<ID2D1Factory> factory;
            ctx->GetFactory(factory.put());
            winrt::com_ptr<ID2D1RoundedRectangleGeometry> clipGeo;
            bool pushed = false;
            if (factory && SUCCEEDED(factory->CreateRoundedRectangleGeometry(
                               D2D1::RoundedRect(imgRc, 8.0f * s, 8.0f * s), clipGeo.put())) &&
                clipGeo) {
                ctx->PushLayer(D2D1::LayerParameters(imgRc, clipGeo.get()), nullptr);
                pushed = true;
            }
            ctx->DrawBitmap(w.providerImageBmp.get(), &imgRc, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            if (pushed) ctx->PopLayer();
        }
    }
    if (w.titleFmt) {
        const float headingR = hasImage ? (wDip - 64.0f) : (wDip - pad);
        ctx->DrawTextW(heading.c_str(), static_cast<UINT32>(heading.size()), w.titleFmt.get(),
                       D2D1::RectF(pad * s, 30.0f * s, headingR * s, 54.0f * s), textB,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    if (!w.providerHasData) {
        if (w.smallFmt) {
            const wchar_t* wait = L"等待应用写入数据…";
            ctx->DrawTextW(wait, static_cast<UINT32>(wcslen(wait)), w.smallFmt.get(),
                           D2D1::RectF(pad * s, 60.0f * s, (wDip - pad) * s, 80.0f * s), subB,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        return;
    }

    const auto& d = w.providerData;
    if (w.providerTemplate == L"list") {
        float y = 58.0f;
        const float rowH = 20.0f;
        const float bottomLimit = hDip - (d.caption.empty() ? 12.0f : 30.0f);
        for (const auto& item : d.items) {
            if (y + rowH > bottomLimit) break;
            if (w.smallFmt) {
                ctx->DrawTextW(item.label.c_str(), static_cast<UINT32>(item.label.size()), w.smallFmt.get(),
                               D2D1::RectF(pad * s, y * s, (wDip - 64.0f) * s, (y + rowH) * s), textB,
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
                if (!item.value.empty()) {
                    ctx->DrawTextW(item.value.c_str(), static_cast<UINT32>(item.value.size()), w.smallFmt.get(),
                                   D2D1::RectF((wDip - 66.0f) * s, y * s, (wDip - pad) * s, (y + rowH) * s),
                                   subB, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
            y += rowH;
        }
        if (!d.caption.empty() && w.smallFmt) {
            ctx->DrawTextW(d.caption.c_str(), static_cast<UINT32>(d.caption.size()), w.smallFmt.get(),
                           D2D1::RectF(pad * s, (hDip - 24.0f) * s, (wDip - pad) * s, (hDip - 8.0f) * s), subB,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    } else {
        float y = 56.0f;
        if (!d.value.empty() && w.bigFmt) {
            ctx->DrawTextW(d.value.c_str(), static_cast<UINT32>(d.value.size()), w.bigFmt.get(),
                           D2D1::RectF(pad * s, y * s, (wDip - pad) * s, (y + 42.0f) * s), textB,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            y += 42.0f;
        }
        if (!d.subtitle.empty() && w.smallFmt) {
            ctx->DrawTextW(d.subtitle.c_str(), static_cast<UINT32>(d.subtitle.size()), w.smallFmt.get(),
                           D2D1::RectF(pad * s, y * s, (wDip - pad) * s, (y + 22.0f) * s), textB,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (!d.caption.empty() && w.smallFmt) {
            ctx->DrawTextW(d.caption.c_str(), static_cast<UINT32>(d.caption.size()), w.smallFmt.get(),
                           D2D1::RectF(pad * s, (hDip - 24.0f) * s, (wDip - pad) * s, (hDip - 8.0f) * s), subB,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    if (w.providerStale && w.tinyFmt) {
        const wchar_t* staleTag = L"离线快照";
        ctx->DrawTextW(staleTag, static_cast<UINT32>(wcslen(staleTag)), w.tinyFmt.get(),
                       D2D1::RectF((wDip - 70.0f) * s, 9.0f * s, (wDip - pad) * s, 27.0f * s), accentB,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

void DesktopWidgetsWindow::RedrawWidget(WidgetInstance& w) {
    if (!w.hwnd) {  // 通知中心面板内的无窗口实例：交由面板宿主重绘其独立 GPU 卡片
        if (m_onPanelWidgetDirty) m_onPanelWidgetDirty(w);
        return;
    }
    w.glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        DrawWidgetContent(ctx, w, m_dpiScale, w.glass.CardWidthPx(), w.glass.CardHeightPx());
    });
}

// 与承载窗口无关的组件内容绘制：桌面组件窗口与通知中心面板共用同一份绘制。
// s 为 DPI 缩放，wPx/hPx 为卡片像素尺寸（不含阴影边距）。
void DesktopWidgetsWindow::DrawWidgetContent(ID2D1DeviceContext* ctx, WidgetInstance& w, float s, float wPx,
                                             float hPx) {
    const float rPx = std::round(24.0f * s);
    const float rightSafeDip = (w.members.size() > 1) ? 16.0f : 14.0f;

    SYSTEMTIME now{};
    GetLocalTime(&now);
    static const wchar_t* kDays[] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};

    ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    winrt::com_ptr<ID2D1SolidColorBrush> outerB, innerB, textB, subB, trackB, blueB, greenB, sunB,
        amberTextB, cloudB, rainB, redB, pinkB, whiteB, warmTint, pillBg;
    ctx->CreateSolidColorBrush(m_theme.outerBorder.ToD2D(), outerB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, m_theme.dark ? 0.28f : 0.56f), innerB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.65f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.12f), trackB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.95f), blueB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.95f), greenB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.80f, 0.18f, 0.96f), sunB.put());
    // BUG-P2-11：浅色模式下省电/告警高亮文字改用深琥珀 #B26A00 保证可读，深色模式保持亮琥珀 #FFCC2E
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1.0f, 0xCC / 255.0f, 0x2E / 255.0f, 0.98f)
                     : D2D1::ColorF(0xB2 / 255.0f, 0x6A / 255.0f, 0.0f, 1.0f),
        amberTextB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.92f)
                     : D2D1::ColorF(0.24f, 0.30f, 0.42f, 0.86f),
        cloudB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.72f, 1.0f, 0.95f), rainB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.95f), redB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.28f, 0.46f, 0.96f), pinkB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.82f, 0.24f, 0.14f), warmTint.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.09f), pillBg.put());

    const bool isTrans = IsInstanceTransparent(w);
    if (w.cfg.type == L"note" && !isTrans) {
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, wPx, hPx), rPx, rPx),
                                  warmTint.get());
    }

    if (isTrans) {
        if (w.editingNote || w.editingWeatherCity) {
            ctx->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(1.0f * s, 1.0f * s, wPx - 1.0f * s, hPx - 1.0f * s), rPx, rPx),
                blueB.get(), 1.5f * s);
        }
    } else if (m_pureLiquidStyle && m_theme.transparency && !w.editingNote) {
        LiquidGlass::DrawLumeLiquidGlassFrame(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);
    } else {
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s,
                                    w.editingNote);
    }

    if (!w.cfg.provider.empty()) {
        DrawProviderCard(ctx, w, s, wPx, hPx, textB.get(), subB.get(), blueB.get());
        return;
    }

    if (w.cfg.type == L"clock") {
        // 全新 macOS Sonoma / Apple Watch 质感表盘时钟：
        // 按实例尺寸布局（原生/中号：左表盘右数字；小号：仅表盘 + 日期；大号：上表盘下数字）
        const widget_card_layout::ClockLayout cl = widget_card_layout::Clock(w.widthDip, w.heightDip, rightSafeDip);
        const float ks = s * cl.scale;  // 刻度/指针随表盘半径缩放
        const float cx = cl.cx * s;
        const float cy = cl.cy * s;
        const float rad = cl.radius * s;

        // 表盘微光玻璃底座（透明小组件模式下采用高透轻盈表圈）
        winrt::com_ptr<ID2D1SolidColorBrush> dialBgB, dialRimB, tickDimB, handShadowB, datePillB;
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(0.08f, 0.10f, 0.14f, isTrans ? 0.10f : 0.56f)
                         : D2D1::ColorF(1.0f, 1.0f, 1.0f, isTrans ? 0.12f : 0.62f),
            dialBgB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f)
                         : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f),
            dialRimB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f)
                         : D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.28f),
            tickDimB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.20f), handShadowB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f)
                         : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f),
            datePillB.put());

        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), dialBgB.get());
        ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), dialRimB.get(), 1.3f * ks);
        ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad - 3.0f * ks, rad - 3.0f * ks),
                         tickDimB.get(), 0.7f * ks);

        // 60 精细刻度 + 12 立体主刻度
        for (int k = 0; k < 60; ++k) {
            const float a = static_cast<float>(k) * (mathx::kPi / 30.0f) - mathx::kPi * 0.5f;
            const bool isQuarter = (k % 15 == 0);
            const bool isHour = (k % 5 == 0);
            const float rOuter = rad - 4.5f * ks;
            const float rInner = isQuarter ? (rad - 11.5f * ks) : (isHour ? (rad - 9.0f * ks) : (rad - 6.8f * ks));
            const float sw = isQuarter ? (2.3f * ks) : (isHour ? (1.6f * ks) : (0.85f * ks));
            ID2D1SolidColorBrush* tb = isQuarter ? textB.get() : (isHour ? subB.get() : tickDimB.get());
            ctx->DrawLine(D2D1::Point2F(cx + std::cos(a) * rInner, cy + std::sin(a) * rInner),
                          D2D1::Point2F(cx + std::cos(a) * rOuter, cy + std::sin(a) * rOuter), tb, sw);
        }

        const float hrA =
            (static_cast<float>(now.wHour % 12) + now.wMinute / 60.0f) * (mathx::kPi / 6.0f) -
            mathx::kPi * 0.5f;
        const float minA =
            (static_cast<float>(now.wMinute) + now.wSecond / 60.0f) * (mathx::kPi / 30.0f) -
            mathx::kPi * 0.5f;
        const float secA = static_cast<float>(now.wSecond) * (mathx::kPi / 30.0f) - mathx::kPi * 0.5f;

        // 柔影 + 指针（配尾翼）
        const float shOff = 1.4f * ks;
        ctx->DrawLine(D2D1::Point2F(cx, cy + shOff),
                      D2D1::Point2F(cx + std::cos(hrA) * 21.5f * ks, cy + std::sin(hrA) * 21.5f * ks + shOff),
                      handShadowB.get(), 3.6f * ks);
        ctx->DrawLine(D2D1::Point2F(cx, cy + shOff),
                      D2D1::Point2F(cx + std::cos(minA) * 31.0f * ks, cy + std::sin(minA) * 31.0f * ks + shOff),
                      handShadowB.get(), 2.6f * ks);
        ctx->DrawLine(D2D1::Point2F(cx - std::cos(hrA) * 4.5f * ks, cy - std::sin(hrA) * 4.5f * ks),
                      D2D1::Point2F(cx + std::cos(hrA) * 21.5f * ks, cy + std::sin(hrA) * 21.5f * ks),
                      textB.get(), 3.4f * ks);
        ctx->DrawLine(D2D1::Point2F(cx - std::cos(minA) * 5.5f * ks, cy - std::sin(minA) * 5.5f * ks),
                      D2D1::Point2F(cx + std::cos(minA) * 31.0f * ks, cy + std::sin(minA) * 31.0f * ks),
                      textB.get(), 2.3f * ks);
        // 红宝石秒针（带配重尾针 + 镂空轴心）
        ctx->DrawLine(D2D1::Point2F(cx - std::cos(secA) * 9.0f * ks, cy - std::sin(secA) * 9.0f * ks),
                      D2D1::Point2F(cx + std::cos(secA) * 34.5f * ks, cy + std::sin(secA) * 34.5f * ks),
                      redB.get(), 1.35f * ks);
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.4f * ks, 3.4f * ks), redB.get());
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.3f * ks, 1.3f * ks), whiteB.get());

        // 右侧时段标签 + 醒目数字时间 + 日期胶囊
        const wchar_t* periodLabel = (now.wHour < 6) ? L"凌晨" : (now.wHour < 12 ? L"上午" : (now.wHour < 18 ? L"下午" : L"晚上"));
        wchar_t timeBuf[16]{}, secBuf[16]{}, dateBuf[48]{};
        swprintf_s(timeBuf, L"%02u:%02u", now.wHour, now.wMinute);
        swprintf_s(secBuf, L"%s · %02u秒", periodLabel, now.wSecond);
        swprintf_s(dateBuf, L"%u月%u日 %s", now.wMonth, now.wDay,
                   kDays[std::clamp<int>(now.wDayOfWeek, 0, 6)]);

        auto toPx = [&](const widget_card_layout::RectDip& r) {
            return D2D1::RectF(r.l * s, r.t * s, r.r * s, r.b * s);
        };
        // 小号/大号文字居中；原生/中号保持左对齐的右侧数字列
        const bool centeredText =
            !widget_card_layout::IsWide(w.widthDip) || widget_card_layout::IsTall(w.heightDip);
        auto drawText = [&](const wchar_t* text, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc,
                            ID2D1Brush* brush) {
            if (!fmt) return;
            const DWRITE_TEXT_ALIGNMENT prevAlign = fmt->GetTextAlignment();
            if (centeredText) fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx->DrawTextW(text, static_cast<UINT32>(wcslen(text)), fmt, rc, brush);
            if (centeredText) fmt->SetTextAlignment(prevAlign);
        };

        if (cl.showPeriod) drawText(secBuf, w.smallFmt.get(), toPx(cl.period), subB.get());
        if (cl.showDigital) drawText(timeBuf, w.bigFmt.get(), toPx(cl.time), textB.get());
        if (cl.showDatePill) {
            ctx->FillRoundedRectangle(D2D1::RoundedRect(toPx(cl.datePill), 8.0f * s, 8.0f * s),
                                      datePillB.get());
        }
        drawText(dateBuf, w.smallFmt.get(), toPx(cl.date), cl.showDatePill ? textB.get() : subB.get());
    } else if (w.cfg.type == L"weather") {
        // 需求 11 重绘：1:1 macOS Sonoma / Sequoia 原生精致天气卡片（动态三停点天空 + 昼夜 3D 矢量气象 + 逐时预报 + 内联城市搜索）
        const WeatherSnapshot ws = m_weather ? m_weather->Snapshot() : WeatherSnapshot{};
        const bool isNight = ws.loaded ? !ws.isDay : (now.wHour < 6 || now.wHour >= 19);

        D2D1_COLOR_F skyTop{}, skyMid{}, skyBot{};
        if (isNight && ws.iconKind <= 1) {
            skyTop = D2D1::ColorF(0.05f, 0.08f, 0.19f, 0.90f);
            skyMid = D2D1::ColorF(0.09f, 0.15f, 0.31f, 0.86f);
            skyBot = D2D1::ColorF(0.15f, 0.23f, 0.42f, 0.82f);
        } else if (ws.iconKind == 0) {
            skyTop = D2D1::ColorF(0.09f, 0.40f, 0.86f, 0.88f);
            skyMid = D2D1::ColorF(0.18f, 0.54f, 0.93f, 0.84f);
            skyBot = D2D1::ColorF(0.36f, 0.71f, 0.98f, 0.80f);
        } else if (ws.iconKind == 2 || ws.iconKind == 4) {
            skyTop = D2D1::ColorF(0.13f, 0.20f, 0.34f, 0.90f);
            skyMid = D2D1::ColorF(0.19f, 0.28f, 0.44f, 0.86f);
            skyBot = D2D1::ColorF(0.28f, 0.39f, 0.55f, 0.82f);
        } else if (ws.iconKind == 3) {
            skyTop = D2D1::ColorF(0.24f, 0.43f, 0.68f, 0.88f);
            skyMid = D2D1::ColorF(0.37f, 0.56f, 0.78f, 0.84f);
            skyBot = D2D1::ColorF(0.54f, 0.72f, 0.88f, 0.80f);
        } else {
            skyTop = D2D1::ColorF(0.16f, 0.37f, 0.67f, 0.88f);
            skyMid = D2D1::ColorF(0.26f, 0.48f, 0.75f, 0.84f);
            skyBot = D2D1::ColorF(0.39f, 0.61f, 0.83f, 0.80f);
        }

        if (!isTrans) {
            const D2D1_GRADIENT_STOP skyStops[3] = {{0.0f, skyTop}, {0.55f, skyMid}, {1.0f, skyBot}};
            winrt::com_ptr<ID2D1GradientStopCollection> skyCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> skyGrad;
            if (SUCCEEDED(ctx->CreateGradientStopCollection(skyStops, 3, skyCol.put())) &&
                SUCCEEDED(ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(wPx * 0.22f, hPx)),
                    skyCol.get(), skyGrad.put()))) {
                ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, wPx, hPx), rPx, rPx),
                                          skyGrad.get());
            }

            // 氛围光照层：日间晴空右上暖光晕；夜间晴空顶部星尘微光
            if (!isNight && ws.iconKind == 0) {
                const D2D1_GRADIENT_STOP sunHalo[2] = {
                    {0.0f, D2D1::ColorF(1.0f, 0.94f, 0.72f, 0.30f)},
                    {1.0f, D2D1::ColorF(1.0f, 0.94f, 0.72f, 0.0f)},
                };
                winrt::com_ptr<ID2D1GradientStopCollection> hCol;
                winrt::com_ptr<ID2D1RadialGradientBrush> hBr;
                if (SUCCEEDED(ctx->CreateGradientStopCollection(sunHalo, 2, hCol.put())) &&
                    SUCCEEDED(ctx->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(D2D1::Point2F(wPx * 0.86f, hPx * 0.14f),
                                                            D2D1::Point2F(0, 0), wPx * 0.55f, hPx * 0.65f),
                        hCol.get(), hBr.put()))) {
                    ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, wPx, hPx), rPx, rPx), hBr.get());
                }
            } else if (isNight && ws.iconKind <= 1) {
                winrt::com_ptr<ID2D1SolidColorBrush> starDotB;
                ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), starDotB.put());
                if (starDotB) {
                    static constexpr float kStars[][3] = {
                        {0.54f, 0.12f, 1.1f}, {0.66f, 0.19f, 0.9f}, {0.74f, 0.09f, 1.2f},
                        {0.89f, 0.22f, 0.85f}, {0.42f, 0.14f, 0.8f}, {0.60f, 0.30f, 0.75f},
                    };
                    for (const auto& st : kStars) {
                        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(wPx * st[0], hPx * st[1]), st[2] * s, st[2] * s),
                                         starDotB.get());
                    }
                }
            }

            // 精致液态玻璃外高光描边
            if (m_pureLiquidStyle && m_theme.transparency && !w.editingWeatherCity) {
                LiquidGlass::DrawLumeLiquidGlassFrame(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, true, s);
            } else {
                LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, true, s,
                                            w.editingWeatherCity);
            }
        }

        const bool useLightText = !isTrans || m_theme.dark;
        const D2D1_COLOR_F baseFg = useLightText ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f) : m_theme.tooltipText.ToD2D();
        D2D1_COLOR_F subFg = baseFg;
        subFg.a *= 0.82f;
        D2D1_COLOR_F dimFg = baseFg;
        dimFg.a *= 0.64f;
        winrt::com_ptr<ID2D1SolidColorBrush> wTextB, wSubB, wDimB, wPillB, wSepB, wEditBgB;
        ctx->CreateSolidColorBrush(baseFg, wTextB.put());
        ctx->CreateSolidColorBrush(subFg, wSubB.put());
        ctx->CreateSolidColorBrush(dimFg, wDimB.put());
        ctx->CreateSolidColorBrush(useLightText ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f)
                                                : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f),
                                   wPillB.put());
        ctx->CreateSolidColorBrush(useLightText ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f)
                                                : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f),
                                   wSepB.put());
        ctx->CreateSolidColorBrush(useLightText ? D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.48f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f),
                                   wEditBgB.put());

        const float contentR = w.widthDip - rightSafeDip;

        // ---- 顶栏：城市名 + 定位图标（或内联搜索框） ----
        if (w.editingWeatherCity) {
            const D2D1_RECT_F editBox =
                D2D1::RectF(14.0f * s, 10.0f * s, (contentR - 2.0f) * s, 34.0f * s);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(editBox, 9.0f * s, 9.0f * s), wEditBgB.get());
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(editBox, 9.0f * s, 9.0f * s), wSubB.get(), 1.2f * s);
            IDWriteTextFormat* fmt = w.weatherEditFmt ? w.weatherEditFmt.get() : w.smallFmt.get();
            if (fmt && m_gfx && m_gfx->DWriteFactory()) {
                const D2D1_RECT_F tr = D2D1::RectF(editBox.left + 8.0f * s, editBox.top + 1.0f * s,
                                                   editBox.right - 8.0f * s, editBox.bottom - 1.0f * s);
                w.weatherCaretRes = text_edit::DrawEditableText(
                    ctx, m_gfx->DWriteFactory(), fmt, tr, w.weatherCityDraft, L"输入城市回车切换（空=自动定位）",
                    w.weatherEdit, true, w.caretVisible, false, true, s, wTextB.get(), wDimB.get());
            }
        } else {
            // SF Symbols 风格实心斜角定位箭头（自动定位）或精致地点标（手动城市）
            const float lx = 18.0f * s;
            const float ly = 16.0f * s;
            winrt::com_ptr<ID2D1Factory> d2dFac;
            ctx->GetFactory(d2dFac.put());
            if (d2dFac && ws.isAutoLocation) {
                winrt::com_ptr<ID2D1PathGeometry> navGeo;
                if (SUCCEEDED(d2dFac->CreatePathGeometry(navGeo.put())) && navGeo) {
                    winrt::com_ptr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(navGeo->Open(sink.put())) && sink) {
                        sink->BeginFigure(D2D1::Point2F(lx + 9.2f * s, ly + 1.0f * s), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddLine(D2D1::Point2F(lx + 5.2f * s, ly + 10.4f * s));
                        sink->AddLine(D2D1::Point2F(lx + 4.0f * s, ly + 6.2f * s));
                        sink->AddLine(D2D1::Point2F(lx, ly + 4.8f * s));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        ctx->FillGeometry(navGeo.get(), wTextB.get());
                    }
                }
            } else {
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lx + 4.5f * s, ly + 5.5f * s), 3.0f * s, 3.0f * s),
                                 wTextB.get());
                ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(lx + 4.5f * s, ly + 5.5f * s), 5.2f * s, 5.2f * s),
                                 wSubB.get(), 1.1f * s);
            }
            if (w.titleFmt) {
                const std::wstring city = ws.city.empty() ? L"定位中…" : ws.city;
                ctx->DrawTextW(city.c_str(), static_cast<UINT32>(city.size()), w.titleFmt.get(),
                               D2D1::RectF(31.0f * s, 12.0f * s, (contentR - 58.0f) * s, 34.0f * s), wTextB.get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            // 右上角轻盈「搜索切换」胶囊按钮（点击即打开城市搜索输入框）
            const D2D1_RECT_F searchPill =
                D2D1::RectF((contentR - 54.0f) * s, 13.0f * s, contentR * s, 31.0f * s);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(searchPill, 9.0f * s, 9.0f * s), wPillB.get());
            if (w.tinyFmt) {
                const wchar_t* sLbl = L"切换城市";
                w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx->DrawTextW(sLbl, static_cast<UINT32>(wcslen(sLbl)), w.tinyFmt.get(), searchPill, wTextB.get());
                w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        }

        // ---- 中区：左侧大温度数字 + 右侧 3D 气象图标与状态/高低温度 ----
        if (w.bigFmt) {
            const std::wstring temp = ws.tempC + L"°";
            ctx->DrawTextW(temp.c_str(), static_cast<UINT32>(temp.size()), w.bigFmt.get(),
                           D2D1::RectF(17.0f * s, 36.0f * s, 136.0f * s, 86.0f * s), wTextB.get());
        }

        // 右中精致 3D 天气图标
        DrawWeatherVectorIcon(ctx, ws.iconKind, !isNight, (contentR - 22.0f) * s, 51.0f * s, s * 0.92f);

        // 状况与最高/最低温（右对齐紧凑排布在图标左侧，修正此前高低颠倒）
        if (w.smallFmt) {
            w.smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            const std::wstring cond = ws.loading ? L"更新中…" : ws.condition;
            ctx->DrawTextW(cond.c_str(), static_cast<UINT32>(cond.size()), w.smallFmt.get(),
                           D2D1::RectF(112.0f * s, 44.0f * s, (contentR - 50.0f) * s, 63.0f * s), wTextB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            const std::wstring hiLo =
                (!ws.tempHighC.empty() && ws.tempHighC != L"--")
                    ? (L"高 " + ws.tempHighC + L"°  低 " + ws.tempLowC + L"°")
                    : ws.highLow;
            ctx->DrawTextW(hiLo.c_str(), static_cast<UINT32>(hiLo.size()), w.smallFmt.get(),
                           D2D1::RectF(108.0f * s, 63.0f * s, (contentR - 50.0f) * s, 82.0f * s), wSubB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            w.smallFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        // ---- 极细发丝分割线 ----
        ctx->DrawLine(D2D1::Point2F(16.0f * s, 91.5f * s), D2D1::Point2F(contentR * s, 91.5f * s), wSepB.get(),
                      std::max(0.8f, 0.8f * s));

        // ---- 底区：macOS 原生 5 列逐小时预报（无逐时数据时优雅展示体感/湿度/风速） ----
        if (ws.hourly.size() >= 4 && w.tinyFmt) {
            const size_t nCols = std::min<size_t>(5, ws.hourly.size());
            const float stripL = 14.0f;
            const float stripW = std::max(120.0f, contentR - stripL);
            const float colW = stripW / static_cast<float>(nCols);
            w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            for (size_t i = 0; i < nCols; ++i) {
                const auto& hSlot = ws.hourly[i];
                const float x0 = (stripL + i * colW) * s;
                const float x1 = x0 + colW * s;
                const float colCx = (x0 + x1) * 0.5f;
                ctx->DrawTextW(hSlot.hourLabel.c_str(), static_cast<UINT32>(hSlot.hourLabel.size()), w.tinyFmt.get(),
                               D2D1::RectF(x0, 96.0f * s, x1, 110.0f * s), i == 0 ? wTextB.get() : wSubB.get());
                DrawWeatherVectorIcon(ctx, hSlot.iconKind, hSlot.isDay, colCx, 121.0f * s, s * 0.42f);
                const std::wstring tStr = hSlot.tempC + L"°";
                ctx->DrawTextW(tStr.c_str(), static_cast<UINT32>(tStr.size()), w.tinyFmt.get(),
                               D2D1::RectF(x0, 134.0f * s, x1, 149.0f * s), wTextB.get());
            }
            w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        } else if (w.smallFmt) {
            const D2D1_RECT_F infoBar = D2D1::RectF(16.0f * s, 104.0f * s, contentR * s, 138.0f * s);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(infoBar, 10.0f * s, 10.0f * s), wPillB.get());
            const std::wstring meta = L"体感 " + ws.feelsLikeC + L"°   ·   湿度 " + ws.humidity +
                                      (ws.windKmh != L"--" ? (L"   ·   " + ws.windKmh) : L"");
            ctx->DrawTextW(meta.c_str(), static_cast<UINT32>(meta.size()), w.smallFmt.get(),
                           D2D1::RectF(infoBar.left + 10.0f * s, infoBar.top + 8.0f * s, infoBar.right - 8.0f * s,
                                       infoBar.bottom - 6.0f * s),
                           wTextB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    } else if (w.cfg.type == L"calendar") {
        const int firstWd = FirstWeekdayOfMonth(w.calYear, w.calMonth);
        const int days = DaysInMonth(w.calYear, w.calMonth);
        const widget_card_layout::CalendarLayout cal = widget_card_layout::Calendar(
            w.widthDip, w.heightDip, rightSafeDip, widget_card_layout::CalendarRows(firstWd, days));
        auto toPx = [&](const widget_card_layout::RectDip& r) {
            return D2D1::RectF(r.l * s, r.t * s, r.r * s, r.b * s);
        };
        auto drawCentered = [&](const std::wstring& text, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc,
                                ID2D1Brush* brush) {
            if (!fmt || text.empty()) return;
            const DWRITE_TEXT_ALIGNMENT prevAlign = fmt->GetTextAlignment();
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fmt, rc, brush,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            fmt->SetTextAlignment(prevAlign);
        };
        static const wchar_t* kWk[] = {L"日", L"一", L"二", L"三", L"四", L"五", L"六"};
        if (cal.dayMode || cal.todayPanel) {
            // 今日卡（小号）/ 今日面板（中号左侧）：星期、公历日、农历、节日节气
            const lunar_calendar::LunarDateInfo li = lunar_calendar::SolarToLunar(now.wYear, now.wMonth, now.wDay);
            drawCentered(std::wstring(L"星期") + kWk[now.wDayOfWeek % 7], w.smallFmt.get(), toPx(cal.weekday),
                         redB.get());
            drawCentered(std::to_wstring(now.wDay), w.bigFmt.get(), toPx(cal.dayNumber), textB.get());
            drawCentered(li.monthName + li.dayName, w.smallFmt.get(), toPx(cal.lunar), subB.get());
            drawCentered(li.festival, w.tinyFmt.get(), toPx(cal.festival), redB.get());
        }
        if (!cal.dayMode) {
            wchar_t ymBuf[32]{};
            swprintf_s(ymBuf, L"%d年 %d月", w.calYear, w.calMonth);
            if (w.titleFmt) {
                ctx->DrawTextW(ymBuf, static_cast<UINT32>(wcslen(ymBuf)), w.titleFmt.get(), toPx(cal.header),
                               redB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (w.centerFmt) {
                ctx->DrawTextW(L"<", 1, w.centerFmt.get(), toPx(cal.prev), textB.get());
                ctx->DrawTextW(L">", 1, w.centerFmt.get(), toPx(cal.next), textB.get());
            }
            for (int c = 0; c < 7; ++c) {
                if (w.centerFmt) {
                    ctx->DrawTextW(kWk[c], 1, w.centerFmt.get(),
                                   D2D1::RectF((cal.gridLeft + c * cal.colW) * s, cal.weekdayTop * s,
                                               (cal.gridLeft + (c + 1) * cal.colW) * s, cal.weekdayBottom * s),
                                   subB.get());
                }
            }
            // 原生/中号格子数字高 21（不超过行高）；大号上半数字、下半农历
            const float numH = cal.showLunarInCells ? cal.rowH * 0.55f : (std::min)(21.0f, cal.rowH);
            const float dotR = (std::min)(9.5f, numH * 0.5f - 0.5f);
            for (int d = 1; d <= days; ++d) {
                const int cell = firstWd + (d - 1);
                const int r = cell / 7;
                const int c = cell % 7;
                const float x0 = (cal.gridLeft + c * cal.colW) * s;
                const float y0 = (cal.gridTop + r * cal.rowH) * s;
                const bool isToday = (w.calYear == now.wYear && w.calMonth == now.wMonth && d == now.wDay);
                if (isToday) {
                    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + cal.colW * 0.5f * s, y0 + numH * 0.5f * s),
                                                   dotR * s, dotR * s),
                                     redB.get());
                }
                if (w.centerFmt) {
                    const std::wstring ds = std::to_wstring(d);
                    ctx->DrawTextW(ds.c_str(), static_cast<UINT32>(ds.size()), w.centerFmt.get(),
                                   D2D1::RectF(x0, y0, x0 + cal.colW * s, y0 + numH * s),
                                   isToday ? whiteB.get() : textB.get());
                }
                if (cal.showLunarInCells) {
                    const lunar_calendar::LunarDateInfo cli = lunar_calendar::SolarToLunar(w.calYear, w.calMonth, d);
                    const bool special = !cli.festival.empty();
                    drawCentered(cli.cellLabel, w.centerFmt.get(),
                                 D2D1::RectF(x0, y0 + numH * s, x0 + cal.colW * s, y0 + cal.rowH * s),
                                 special ? redB.get() : subB.get());
                }
            }
        }
    } else if (w.cfg.type == L"sysmon") {
        if (w.titleFmt) {
            ctx->DrawTextW(L"系统资源监控", 6, w.titleFmt.get(),
                           D2D1::RectF(18.0f * s, 14.0f * s, (w.widthDip - rightSafeDip) * s, 34.0f * s),
                           textB.get());
        }
        auto drawBar = [&](float yDip, const std::wstring& label, float pct, ID2D1SolidColorBrush* fillB) {
            if (w.smallFmt) {
                ctx->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), w.smallFmt.get(),
                               D2D1::RectF(18.0f * s, yDip * s, (w.widthDip - rightSafeDip) * s,
                                           (yDip + 16.0f) * s),
                               textB.get());
            }
            const float bx0 = 18.0f * s;
            const float bx1 = (w.widthDip - rightSafeDip - 4.0f) * s;
            const float by = (yDip + 19.0f) * s;
            const float bh = 7.0f * s;
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx0, by, bx1, by + bh), bh * 0.5f, bh * 0.5f),
                trackB.get());
            const float fw = std::max(bh, (bx1 - bx0) * mathx::Clamp(pct / 100.0f, 0.0f, 1.0f));
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx0, by, bx0 + fw, by + bh), bh * 0.5f, bh * 0.5f), fillB);
        };
        wchar_t cpuLbl[40]{}, ramLbl[64]{};
        swprintf_s(cpuLbl, L"CPU 处理器   %.0f%%", m_metrics.cpuPercent);
        swprintf_s(ramLbl, L"内存   %.0f%% (%.1f/%.0fGB)", m_metrics.ramPercent, m_metrics.ramUsedGb,
                   m_metrics.ramTotalGb);
        drawBar(44.0f, cpuLbl, m_metrics.cpuPercent, blueB.get());
        drawBar(86.0f, ramLbl, m_metrics.ramPercent, greenB.get());
    } else if (w.cfg.type == L"battery") {
        ID2D1SolidColorBrush* ringFillB =
            m_battery.powerSaver
                ? sunB.get()
                : (m_battery.charging ? greenB.get()
                                      : (m_battery.percent <= 20 ? redB.get() : greenB.get()));
        DrawProgressRing(ctx, 56.0f * s, 69.0f * s, 34.0f * s, 6.5f * s, m_battery.percent / 100.0f,
                         trackB.get(), ringFillB);
        if (w.centerFmt) {
            const std::wstring pct = std::to_wstring(m_battery.percent) + L"%";
            ctx->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), w.centerFmt.get(),
                           D2D1::RectF(22.0f * s, 57.0f * s, 90.0f * s, 81.0f * s), textB.get());
        }

        // 右上角省电模式同步交互胶囊（点击可直接一键切换系统省电模式，并与菜单栏/控制中心实时同步）
        const float psBtnW = 62.0f;
        const float psBtnR = w.widthDip - rightSafeDip - 2.0f;
        const float psBtnL = psBtnR - psBtnW;
        const D2D1_RECT_F psRc = D2D1::RectF(psBtnL * s, 23.0f * s, psBtnR * s, 45.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(psRc, 11.0f * s, 11.0f * s),
                                  m_battery.powerSaver ? sunB.get() : pillBg.get());
        if (w.centerFmt) {
            winrt::com_ptr<ID2D1SolidColorBrush> psDarkTextB;
            ctx->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.98f), psDarkTextB.put());
            const wchar_t* psTxt = m_battery.powerSaver ? L"省电 开" : L"省电模式";
            ctx->DrawTextW(psTxt, static_cast<UINT32>(wcslen(psTxt)), w.centerFmt.get(), psRc,
                           m_battery.powerSaver ? psDarkTextB.get() : textB.get());
        }

        if (w.titleFmt) {
            const std::wstring bhdr = SystemAudio::FormatBatteryStatusHeader(m_battery);
            ctx->DrawTextW(bhdr.c_str(), static_cast<UINT32>(bhdr.size()), w.titleFmt.get(),
                           D2D1::RectF(104.0f * s, 25.0f * s, (psBtnL - 6.0f) * s, 47.0f * s),
                           m_battery.powerSaver ? amberTextB.get() : textB.get());
        }
        if (w.smallFmt) {
            const std::wstring sum = SystemAudio::FormatBatteryTimeSummary(m_battery);
            ctx->DrawTextW(sum.c_str(), static_cast<UINT32>(sum.size()), w.smallFmt.get(),
                           D2D1::RectF(104.0f * s, 54.0f * s, (w.widthDip - rightSafeDip) * s, 76.0f * s),
                           m_battery.powerSaver ? amberTextB.get()
                                                : (m_battery.charging ? greenB.get() : textB.get()));
            wchar_t sub[64]{};
            if (m_battery.powerSaver) {
                if (m_battery.powerWatts > 0.1f) {
                    swprintf_s(sub, L"省电运行中 · 功率 %.1f W", m_battery.powerWatts);
                } else {
                    wcscpy_s(sub, L"已同步省电模式 · 点击右上角关闭");
                }
            } else if (m_battery.powerWatts > 0.1f) {
                swprintf_s(sub, L"功率 %.1f W · %d mWh", m_battery.powerWatts, m_battery.remainingMwh);
            } else {
                wcscpy_s(sub, L"点击右上角可一键开启省电模式");
            }
            ctx->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), w.smallFmt.get(),
                           D2D1::RectF(104.0f * s, 82.0f * s, (w.widthDip - rightSafeDip) * s, 104.0f * s),
                           subB.get());
        }
    } else if (w.cfg.type == L"music") {
        const widget_card_layout::MusicLayout ml = widget_card_layout::Music(w.widthDip, w.heightDip, rightSafeDip);
        auto toPxM = [&](const widget_card_layout::RectDip& r) {
            return D2D1::RectF(r.l * s, r.t * s, r.r * s, r.b * s);
        };
        auto drawTextM = [&](const std::wstring& text, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc,
                             ID2D1Brush* brush) {
            if (!fmt || text.empty()) return;
            const DWRITE_TEXT_ALIGNMENT prevAlign = fmt->GetTextAlignment();
            if (ml.centeredText) fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fmt, rc, brush,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (ml.centeredText) fmt->SetTextAlignment(prevAlign);
        };
        const D2D1_POINT_2F disc = D2D1::Point2F(ml.cx * s, ml.cy * s);
        ctx->FillEllipse(D2D1::Ellipse(disc, ml.radius * s, ml.radius * s), pinkB.get());
        ctx->FillEllipse(D2D1::Ellipse(disc, ml.holeRadius * s, ml.holeRadius * s), whiteB.get());

        const std::wstring title =
            (m_mediaSnap.hasSession && !m_mediaSnap.title.empty()) ? m_mediaSnap.title : L"桌面音乐黑胶";
        if (!ml.hasControls) {
            // 小号：封面中心显示播放状态，曲名一行
            if (m_mediaSnap.playing) {
                MacIcons::DrawMediaPause(ctx, disc.x, disc.y, ml.holeRadius * 1.1f * s, pinkB.get());
            } else {
                MacIcons::DrawMediaPlay(ctx, disc.x, disc.y, ml.holeRadius * 1.1f * s, textB.get());
            }
            drawTextM(title, w.smallFmt.get(), toPxM(ml.title), textB.get());
        } else {
        const std::wstring lyr =
            !m_mediaSnap.currentLyric.empty()
                ? (L"♪ " + m_mediaSnap.currentLyric)
                : (m_mediaSnap.hasSession ? m_mediaSnap.artist : L"点击封面调起网易云或播放器");
        drawTextM(title, w.titleFmt.get(), toPxM(ml.title), textB.get());
        drawTextM(lyr, w.smallFmt.get(), toPxM(ml.lyric), m_mediaSnap.hasSyncedLyrics ? pinkB.get() : subB.get());

        const float barCx = (ml.bar.l + ml.bar.r) * 0.5f;
        ctx->FillRoundedRectangle(D2D1::RoundedRect(toPxM(ml.bar), 11.0f * s, 11.0f * s), pillBg.get());
        MacIcons::DrawMediaPrev(ctx, (barCx - ml.btnStep) * s, ml.btnY * s, 14.5f * s, textB.get());
        if (m_mediaSnap.playing) {
            MacIcons::DrawMediaPause(ctx, barCx * s, ml.btnY * s, 16.0f * s, pinkB.get());
        } else {
            MacIcons::DrawMediaPlay(ctx, barCx * s, ml.btnY * s, 16.0f * s, textB.get());
        }
        MacIcons::DrawMediaNext(ctx, (barCx + ml.btnStep) * s, ml.btnY * s, 14.5f * s, textB.get());
        }
    } else if (w.cfg.type == L"pomodoro") {
        SyncPomodoroFromClock(w);
        const float totalSec = w.pomoBreakMode ? (5.0f * 60.0f) : (25.0f * 60.0f);
        const float ratio = std::clamp(static_cast<float>(w.pomoRemainSec) / totalSec, 0.0f, 1.0f);
        DrawProgressRing(ctx, 56.0f * s, 71.0f * s, 35.0f * s, 6.0f * s, ratio, trackB.get(),
                         w.pomoRunning ? (w.pomoBreakMode ? greenB.get() : pinkB.get()) : blueB.get());
        wchar_t mmss[24]{};
        swprintf_s(mmss, L"%02d:%02d", w.pomoRemainSec / 60, w.pomoRemainSec % 60);
        if (w.centerFmt) {
            ctx->DrawTextW(mmss, static_cast<UINT32>(wcslen(mmss)), w.centerFmt.get(),
                           D2D1::RectF(18.0f * s, 59.0f * s, 94.0f * s, 83.0f * s), textB.get());
        }
        const float pomoR = w.widthDip - rightSafeDip;
        if (w.titleFmt) {
            const wchar_t* ph =
                w.pomoBreakMode
                    ? (w.pomoRunning ? L"休息倒计时中" : L"专注完成 · 休息 5 分")
                    : (w.pomoRunning ? L"专注进行中" : L"macOS 专注番茄钟");
            ctx->DrawTextW(ph, static_cast<UINT32>(wcslen(ph)), w.titleFmt.get(),
                           D2D1::RectF(104.0f * s, 26.0f * s, pomoR * s, 48.0f * s),
                           textB.get());
        }
        const D2D1_RECT_F startBtn = D2D1::RectF(104.0f * s, 60.0f * s, (pomoR - 60.0f) * s, 90.0f * s);
        const D2D1_RECT_F resetBtn = D2D1::RectF((pomoR - 54.0f) * s, 60.0f * s, pomoR * s, 90.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(startBtn, 9.0f * s, 9.0f * s),
                                  w.pomoRunning ? pinkB.get() : (w.pomoBreakMode ? greenB.get() : blueB.get()));
        ctx->FillRoundedRectangle(D2D1::RoundedRect(resetBtn, 9.0f * s, 9.0f * s), pillBg.get());
        if (w.centerFmt) {
            const wchar_t* st = w.pomoRunning ? L"暂停" : (w.pomoBreakMode ? L"开始休息" : L"开始");
            ctx->DrawTextW(st, static_cast<UINT32>(wcslen(st)), w.centerFmt.get(), startBtn, whiteB.get());
            ctx->DrawTextW(L"重置", 2, w.centerFmt.get(), resetBtn, textB.get());
        }
        if (w.smallFmt) {
            const wchar_t* subPh = w.pomoBreakMode ? L"5 分钟舒缓休息周期" : L"25 分钟深度专注周期";
            ctx->DrawTextW(subPh, static_cast<UINT32>(wcslen(subPh)), w.smallFmt.get(),
                           D2D1::RectF(104.0f * s, 98.0f * s, pomoR * s, 118.0f * s),
                           subB.get());
        }
    } else if (w.cfg.type == L"ai") {
        // 组件 9：桌面 AI 用量额度监控（单组件同时展示 3 个 AI 服务额度，支持翻页与设置直达）
        const float aiR = w.widthDip - rightSafeDip - 2.0f;
        if (w.titleFmt) {
            const wchar_t* hdr = L"🤖 AI 额度管家";
            ctx->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), w.titleFmt.get(),
                           D2D1::RectF(16.0f * s, 12.0f * s, (aiR - 86.0f) * s, 34.0f * s), textB.get());
        }

        const std::vector<AiQuotaStatusItem> list = BuildEffectiveAiList();

        const int totalPages = std::max(1, static_cast<int>((list.size() + 2) / 3));
        const int page = std::clamp(w.aiPage, 0, totalPages - 1);

        if (totalPages > 1) {
            const D2D1_RECT_F pgRc = D2D1::RectF((aiR - 82.0f) * s, 12.0f * s, (aiR - 34.0f) * s, 32.0f * s);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(pgRc, 6.5f * s, 6.5f * s), pillBg.get());
            if (w.centerFmt) {
                const std::wstring pgTxt = std::to_wstring(page + 1) + L"/" + std::to_wstring(totalPages) + L" ›";
                ctx->DrawTextW(pgTxt.c_str(), static_cast<UINT32>(pgTxt.size()), w.centerFmt.get(), pgRc,
                               textB.get());
            }
        }
        const D2D1_RECT_F cfgBtn =
            D2D1::RectF((aiR - 30.0f) * s, 12.0f * s, aiR * s, 32.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(cfgBtn, 6.5f * s, 6.5f * s), pillBg.get());
        if (w.centerFmt) {
            ctx->DrawTextW(L"⚙", 1, w.centerFmt.get(), cfgBtn, textB.get());
        }

        const size_t startIdx = static_cast<size_t>(page) * 3;
        for (size_t r = 0; r < 3 && (startIdx + r) < list.size(); ++r) {
            const auto& ai = list[startIdx + r];
            const float ry = (40.0f + r * 43.0f) * s;
            const float rx0 = 15.0f * s;
            const float rx1 = aiR * s;

            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(rx0, ry, rx1, ry + 38.0f * s), 8.5f * s, 8.5f * s),
                pillBg.get());

            std::wstring shortName = ai.name;
            const size_t sp = shortName.find(L' ');
            if (sp != std::wstring::npos && sp >= 2) shortName = shortName.substr(0, sp);

            wchar_t info[128]{};
            swprintf_s(info, L"%s   剩 %s%.1f (%.0f%%)", shortName.c_str(), ai.unit.c_str(), ai.remaining,
                       ai.remainingPct);
            if (w.tinyFmt) {
                ctx->DrawTextW(info, static_cast<UINT32>(wcslen(info)), w.tinyFmt.get(),
                               D2D1::RectF(rx0 + 8.0f * s, ry + 3.0f * s, rx1 - 8.0f * s, ry + 22.0f * s),
                               ai.lowAlert ? amberTextB.get() : textB.get());
            }

            const float bx0 = rx0 + 8.0f * s;
            const float bx1 = rx1 - 8.0f * s;
            const float by = ry + 26.0f * s;
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx0, by, bx1, by + 5.5f * s), 2.7f * s, 2.7f * s),
                trackB.get());
            const float fw = std::max(4.0f * s, (bx1 - bx0) * mathx::Clamp(ai.remainingPct / 100.0f, 0.0f, 1.0f));
            ID2D1SolidColorBrush* fb =
                ai.lowAlert ? redB.get() : (ai.remainingPct > 45.0f ? greenB.get() : blueB.get());
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx0, by, bx0 + fw, by + 5.5f * s), 2.7f * s, 2.7f * s), fb);
        }
    } else if (w.cfg.type == L"docs") {
        // 组件 10：macOS Sonoma 风格文档目录映射小组件
        const float docsR = w.widthDip - rightSafeDip;
        const std::wstring mappedDir = EffectiveDocFolderPath();
        std::wstring dirLeaf = std::filesystem::path(mappedDir).filename().wstring();
        if (dirLeaf.empty()) dirLeaf = L"文档";

        // 顶部 macOS 海湾蓝液态小文件夹徽标 + 映射目录名 + [切换] [打开]
        ctx->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(15.0f * s, 14.0f * s, 26.0f * s, 20.0f * s), 2.2f * s, 2.2f * s),
            blueB.get());
        ctx->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(15.0f * s, 17.5f * s, 32.0f * s, 29.5f * s), 3.2f * s, 3.2f * s),
            blueB.get());

        if (w.titleFmt) {
            const std::wstring hdrTxt = dirLeaf + L" (" + std::to_wstring(w.docEntries.size()) + L")";
            ctx->DrawTextW(hdrTxt.c_str(), static_cast<UINT32>(hdrTxt.size()), w.titleFmt.get(),
                           D2D1::RectF(37.0f * s, 11.0f * s, (docsR - 102.0f) * s, 33.0f * s), textB.get());
        }

        const D2D1_RECT_F chgBtn = D2D1::RectF((docsR - 98.0f) * s, 11.5f * s, (docsR - 56.0f) * s, 31.5f * s);
        const D2D1_RECT_F opnBtn =
            D2D1::RectF((docsR - 52.0f) * s, 11.5f * s, docsR * s, 31.5f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(chgBtn, 7.0f * s, 7.0f * s),
                                  (w.docHoverBtn == 1) ? blueB.get() : pillBg.get());
        ctx->FillRoundedRectangle(D2D1::RoundedRect(opnBtn, 7.0f * s, 7.0f * s),
                                  (w.docHoverBtn == 2) ? blueB.get() : pillBg.get());
        if (w.tinyFmt) {
            w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            w.tinyFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ctx->DrawTextW(L"映射", 2, w.tinyFmt.get(), chgBtn,
                           (w.docHoverBtn == 1) ? whiteB.get() : textB.get());
            ctx->DrawTextW(L"打开↗", 3, w.tinyFmt.get(), opnBtn,
                           (w.docHoverBtn == 2) ? whiteB.get() : textB.get());
            w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        const float listTopDip = 38.0f;
        const float listBotDip = w.heightDip - 10.0f;
        const float viewHDip = std::max(36.0f, listBotDip - listTopDip);
        w.docMaxScrollDip =
            std::max(0.0f, static_cast<float>(w.docEntries.size()) * kDocsRowHeightDip - viewHDip);
        w.docScrollDip = mathx::Clamp(w.docScrollDip, 0.0f, w.docMaxScrollDip);

        const D2D1_RECT_F clipRc =
            D2D1::RectF(10.0f * s, listTopDip * s, (w.widthDip - rightSafeDip + 2.0f) * s, listBotDip * s);
        ctx->PushAxisAlignedClip(clipRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        if (w.docEntries.empty()) {
            if (w.bodyFmt) {
                const wchar_t* emptyHint = L"此映射目录暂无文档\n可直接将桌面文件拖入此处归档，或点击右上「映射」切换目录";
                ctx->DrawTextW(emptyHint, static_cast<UINT32>(wcslen(emptyHint)), w.bodyFmt.get(),
                               D2D1::RectF(18.0f * s, 58.0f * s, (w.widthDip - rightSafeDip - 4.0f) * s,
                                           (w.heightDip - 16.0f) * s),
                               subB.get());
            }
        } else {
            const auto bmpProps = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            for (size_t i = 0; i < w.docEntries.size(); ++i) {
                const float rowYDip = listTopDip + static_cast<float>(i) * kDocsRowHeightDip - w.docScrollDip;
                if (rowYDip + kDocsRowHeightDip < listTopDip - 2.0f || rowYDip > listBotDip + 2.0f) continue;

                auto& de = w.docEntries[i];
                const bool isHov = (static_cast<int>(i) == w.docHoverIdx);
                const D2D1_RECT_F rowRc = D2D1::RectF(
                    12.0f * s, (rowYDip + 1.5f) * s, (w.widthDip - rightSafeDip) * s,
                    (rowYDip + kDocsRowHeightDip - 1.5f) * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(rowRc, 8.5f * s, 8.5f * s),
                                          isHov ? trackB.get() : pillBg.get());

                if (!de.gpuBmp && !de.icon.Empty()) {
                    ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(de.icon.width),
                                                  static_cast<UINT32>(de.icon.height)),
                                      de.icon.bgra.data(), static_cast<UINT32>(de.icon.width) * 4,
                                      bmpProps, de.gpuBmp.put());
                }
                const float icoSz = 22.0f * s;
                const float icoX = 18.0f * s;
                const float icoY = (rowYDip + (kDocsRowHeightDip - 22.0f) * 0.5f) * s;
                if (de.gpuBmp) {
                    ctx->DrawBitmap(de.gpuBmp.get(), D2D1::RectF(icoX, icoY, icoX + icoSz, icoY + icoSz), 1.0f,
                                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else {
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(icoX, icoY + 3.0f * s, icoX + icoSz, icoY + icoSz - 2.0f * s),
                                          4.0f * s, 4.0f * s),
                        blueB.get());
                }

                if (w.smallFmt) {
                    ctx->DrawTextW(de.name.c_str(), static_cast<UINT32>(de.name.size()), w.smallFmt.get(),
                                   D2D1::RectF(46.0f * s, (rowYDip + 3.0f) * s,
                                               (w.widthDip - rightSafeDip - 6.0f) * s,
                                               (rowYDip + 20.0f) * s),
                                   textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
                if (w.tinyFmt) {
                    ctx->DrawTextW(de.metaText.c_str(), static_cast<UINT32>(de.metaText.size()), w.tinyFmt.get(),
                                   D2D1::RectF(46.0f * s, (rowYDip + 19.0f) * s,
                                               (w.widthDip - rightSafeDip - 6.0f) * s,
                                               (rowYDip + 34.0f) * s),
                                   subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }
        ctx->PopAxisAlignedClip();
    } else if (w.cfg.type == L"clipboard") {
        // 组件 11：macOS 全能分类粘贴板小组件（支持文字 / 链接 / 图片 / 文件 / 视频）
        PruneClipboardThumbCache(w);
        const auto filtered = m_clipboard ? m_clipboard->Items(w.clipCategory)
                                          : std::vector<clipboard_logic::ClipboardItem>{};
        const size_t totalCnt = m_clipboard ? m_clipboard->TotalCount() : 0;

        if (w.titleFmt) {
            const std::wstring hdr = L"📋 粘贴板 (" + std::to_wstring(totalCnt) + L")";
            ctx->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), w.titleFmt.get(),
                           D2D1::RectF(14.0f * s, 10.0f * s, (w.widthDip - 74.0f) * s, 32.0f * s),
                           textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        // 右上「清空」按钮
        const D2D1_RECT_F clrBtn =
            D2D1::RectF((w.widthDip - rightSafeDip - 46.0f) * s, 11.0f * s, (w.widthDip - rightSafeDip) * s, 31.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(clrBtn, 7.0f * s, 7.0f * s), pillBg.get());
        if (w.tinyFmt) {
            w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx->DrawTextW(L"清空", 2, w.tinyFmt.get(), clrBtn, subB.get());
            w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        // 6 大分类标签栏（全部 / 文字 / 链接 / 图片 / 文件 / 视频）
        constexpr clipboard_logic::ClipboardCategory kTabs[6] = {
            clipboard_logic::ClipboardCategory::All,
            clipboard_logic::ClipboardCategory::Text,
            clipboard_logic::ClipboardCategory::Link,
            clipboard_logic::ClipboardCategory::Image,
            clipboard_logic::ClipboardCategory::File,
            clipboard_logic::ClipboardCategory::Video,
        };
        const float tabAreaL = 12.0f;
        const float tabAreaR = w.widthDip - rightSafeDip;
        const float tabGap = 3.0f;
        const float tabW = (tabAreaR - tabAreaL - tabGap * 5.0f) / 6.0f;
        const float tabTop = 36.0f;
        const float tabH = 22.0f;
        for (int ti = 0; ti < 6; ++ti) {
            const float tx = tabAreaL + ti * (tabW + tabGap);
            const D2D1_RECT_F tr = D2D1::RectF(tx * s, tabTop * s, (tx + tabW) * s, (tabTop + tabH) * s);
            const bool active = (w.clipCategory == kTabs[ti]);
            const bool hov = (w.clipHoverTab == ti);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(tr, 7.0f * s, 7.0f * s),
                                      active ? blueB.get() : (hov ? trackB.get() : pillBg.get()));
            if (w.tinyFmt) {
                const wchar_t* lbl = clipboard_logic::CategoryLabel(kTabs[ti]);
                w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), w.tinyFmt.get(), tr,
                               active ? whiteB.get() : textB.get());
                w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        }

        const float listTopDip = 64.0f;
        const float listBotDip = w.heightDip - 10.0f;
        const float viewHDip = std::max(44.0f, listBotDip - listTopDip);
        w.clipMaxScrollDip =
            std::max(0.0f, static_cast<float>(filtered.size()) * kClipRowHeightDip - viewHDip);
        w.clipScrollDip = mathx::Clamp(w.clipScrollDip, 0.0f, w.clipMaxScrollDip);

        const D2D1_RECT_F clipRc =
            D2D1::RectF(10.0f * s, listTopDip * s, (w.widthDip - rightSafeDip + 2.0f) * s, listBotDip * s);
        ctx->PushAxisAlignedClip(clipRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        if (filtered.empty()) {
            if (w.bodyFmt) {
                const wchar_t* emptyTxt =
                    L"此分类暂无剪贴板记录\n复制文字、链接、截图、文件或视频，或直接拖入文件即可自动分类收录";
                ctx->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), w.bodyFmt.get(),
                               D2D1::RectF(18.0f * s, 94.0f * s, (w.widthDip - rightSafeDip - 6.0f) * s,
                                           (w.heightDip - 24.0f) * s),
                               subB.get());
            }
        } else {
            const ULONGLONG nowMs = GetTickCount64();
            const auto bmpProps = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            winrt::com_ptr<ID2D1SolidColorBrush> indigoB, roseB, amberB;
            ctx->CreateSolidColorBrush(D2D1::ColorF(94 / 255.0f, 92 / 255.0f, 230 / 255.0f, 0.92f), indigoB.put());
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 55 / 255.0f, 95 / 255.0f, 0.92f), roseB.put());
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 159 / 255.0f, 10 / 255.0f, 0.92f), amberB.put());

            for (size_t i = 0; i < filtered.size(); ++i) {
                const float rowYDip = listTopDip + static_cast<float>(i) * kClipRowHeightDip - w.clipScrollDip;
                if (rowYDip + kClipRowHeightDip < listTopDip - 2.0f || rowYDip > listBotDip + 2.0f) continue;

                const auto& item = filtered[i];
                const bool isHov = (static_cast<int>(i) == w.clipHoverIdx);
                const bool justCopied = (!w.clipJustCopiedId.empty() && w.clipJustCopiedId == item.id &&
                                         nowMs < w.clipJustCopiedUntilMs);
                const D2D1_RECT_F rowRc = D2D1::RectF(
                    12.0f * s, (rowYDip + 2.0f) * s, (w.widthDip - rightSafeDip) * s,
                    (rowYDip + kClipRowHeightDip - 2.0f) * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(rowRc, 9.5f * s, 9.5f * s),
                                          justCopied ? greenB.get() : (isHov ? trackB.get() : pillBg.get()));

                // 左侧图标/图片缩略图 (30x30 DIP)
                const D2D1_RECT_F icoRc = D2D1::RectF(
                    18.0f * s, (rowYDip + 7.0f) * s, 48.0f * s, (rowYDip + 37.0f) * s);
                bool drewThumb = false;
                if (item.category == clipboard_logic::ClipboardCategory::Image && m_clipboard) {
                    auto& gpuSlot = w.clipThumbGpu[item.id];
                    if (!gpuSlot) {
                        IconBitmap th = m_clipboard->GetThumbnailForItem(item);
                        if (!th.Empty()) {
                            ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(th.width),
                                                          static_cast<UINT32>(th.height)),
                                              th.bgra.data(), static_cast<UINT32>(th.width) * 4,
                                              bmpProps, gpuSlot.put());
                        }
                    }
                    if (gpuSlot) {
                        ctx->DrawBitmap(gpuSlot.get(), icoRc, 1.0f,
                                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                        drewThumb = true;
                    }
                }
                if (!drewThumb) {
                    ID2D1SolidColorBrush* badgeB = indigoB.get();
                    const wchar_t* glyph = L"文";
                    if (item.category == clipboard_logic::ClipboardCategory::Link) {
                        badgeB = blueB.get();
                        glyph = L"链";
                    } else if (item.category == clipboard_logic::ClipboardCategory::Image) {
                        badgeB = greenB.get();
                        glyph = L"图";
                    } else if (item.category == clipboard_logic::ClipboardCategory::File) {
                        badgeB = amberB.get();
                        glyph = L"件";
                    } else if (item.category == clipboard_logic::ClipboardCategory::Video) {
                        badgeB = roseB.get();
                        glyph = L"影";
                    }
                    ctx->FillRoundedRectangle(D2D1::RoundedRect(icoRc, 8.0f * s, 8.0f * s), badgeB);
                    if (w.centerFmt) {
                        ctx->DrawTextW(glyph, 1, w.centerFmt.get(), icoRc, whiteB.get());
                    }
                }

                // 右侧快捷操作区（置顶 ★ / 打开 ↗ / 删除 ×）
                const float actionRightDip = w.widthDip - rightSafeDip - 4.0f;
                const float textRightDip = (isHov || item.pinned) ? (actionRightDip - 58.0f) : (actionRightDip - 6.0f);
                if (w.smallFmt) {
                    const std::wstring displayTitle = (item.pinned ? L"★ " : L"") + item.title;
                    ctx->DrawTextW(displayTitle.c_str(), static_cast<UINT32>(displayTitle.size()), w.smallFmt.get(),
                                   D2D1::RectF(54.0f * s, (rowYDip + 4.0f) * s, textRightDip * s,
                                               (rowYDip + 23.0f) * s),
                                   justCopied ? whiteB.get() : textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
                if (w.tinyFmt) {
                    const std::wstring subTxt = justCopied ? L"✓ 已按原格式写入剪贴板，可直接 Ctrl+V 粘贴" : item.subtitle;
                    ctx->DrawTextW(subTxt.c_str(), static_cast<UINT32>(subTxt.size()), w.tinyFmt.get(),
                                   D2D1::RectF(54.0f * s, (rowYDip + 23.0f) * s, textRightDip * s,
                                               (rowYDip + 40.0f) * s),
                                   justCopied ? whiteB.get() : subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }

                if (isHov && w.tinyFmt) {
                    const wchar_t* acts[3] = {item.pinned ? L"★" : L"☆", L"↗", L"×"};
                    w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    for (int ai = 0; ai < 3; ++ai) {
                        const float ax = actionRightDip - 56.0f + ai * 19.0f;
                        const D2D1_RECT_F arc = D2D1::RectF(ax * s, (rowYDip + 12.0f) * s,
                                                            (ax + 17.0f) * s, (rowYDip + 32.0f) * s);
                        const bool aHov = (w.clipHoverAction == ai + 1);
                        ctx->FillRoundedRectangle(D2D1::RoundedRect(arc, 5.0f * s, 5.0f * s),
                                                  aHov ? blueB.get() : pillBg.get());
                        ctx->DrawTextW(acts[ai], 1, w.tinyFmt.get(), arc,
                                       aHov ? whiteB.get() : textB.get());
                    }
                    w.tinyFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }
            }
        }
        ctx->PopAxisAlignedClip();
    } else if (w.cfg.type == L"aviation") {
        // 组件 12：航空仪表盘实时硬件遥测小组件（与系统玻璃透明度 100% 同步）
        const float cardR = w.widthDip - rightSafeDip;
        const auto& av = m_aviation;
        const int page = std::clamp(w.aviationPage, 0, 3);

        winrt::com_ptr<ID2D1SolidColorBrush> limeB, cyanB, orangeB, sepB, gridB, rowSelB, areaFillB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.30f, 0.88f, 0.36f, 0.96f), limeB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.76f, 0.98f, 0.96f), cyanB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.70f, 0.16f, 0.96f), orangeB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.11f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.07f) : D2D1::ColorF(0, 0, 0, 0.06f), gridB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.09f) : D2D1::ColorF(0, 0, 0, 0.06f), rowSelB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.76f, 0.98f, 0.16f), areaFillB.put());

        if (!w.avTitleFmt) {
            w.avTitleFmt = w.glass.CreateTextFormat(14.5f, DWRITE_FONT_WEIGHT_BOLD,
                                                    DWRITE_TEXT_ALIGNMENT_LEADING, true);
            w.avValFmt = w.glass.CreateTextFormat(21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                  DWRITE_TEXT_ALIGNMENT_CENTER, false);
            w.avBotValFmt = w.glass.CreateTextFormat(18.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                     DWRITE_TEXT_ALIGNMENT_LEADING, false);
            w.avRightSmallFmt = w.glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                         DWRITE_TEXT_ALIGNMENT_TRAILING, false);
            w.avRightTinyFmt = w.glass.CreateTextFormat(9.2f, DWRITE_FONT_WEIGHT_NORMAL,
                                                        DWRITE_TEXT_ALIGNMENT_TRAILING, false);
            w.avCenterTinyFmt = w.glass.CreateTextFormat(9.6f, DWRITE_FONT_WEIGHT_MEDIUM,
                                                         DWRITE_TEXT_ALIGNMENT_CENTER, false);
        }
        auto& avTitleFmt = w.avTitleFmt;
        auto& avValFmt = w.avValFmt;
        auto& avBotValFmt = w.avBotValFmt;
        auto& avRightSmallFmt = w.avRightSmallFmt;
        auto& avRightTinyFmt = w.avRightTinyFmt;
        auto& avCenterTinyFmt = w.avCenterTinyFmt;

        // 1. 顶部标题栏 + 状态徽章
        if (avTitleFmt) {
            ctx->DrawTextW(L"航空仪表", 4, avTitleFmt.get(),
                           D2D1::RectF(16.0f * s, 12.0f * s, 96.0f * s, 32.0f * s), textB.get());
        }
        if (w.smallFmt) {
            ctx->DrawTextW(L"温度监控", 4, w.smallFmt.get(),
                           D2D1::RectF(90.0f * s, 15.0f * s, 170.0f * s, 31.0f * s), subB.get());
        }
        const D2D1_RECT_F badgeRc = D2D1::RectF((cardR - 58.0f) * s, 13.0f * s, cardR * s, 30.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 8.5f * s, 8.5f * s), pillBg.get());
        if (avCenterTinyFmt) {
            ctx->DrawTextW(L"硬件遥测", 4, avCenterTinyFmt.get(), badgeRc, subB.get());
        }

        // 2. 处理器 / 集显 / 独显硬件型号摘要行 + 绿点实时监测状态
        std::wstring hwLine = L"处理器 " + (av.cpuShortName.empty() ? L"CPU" : av.cpuShortName);
        if (av.hasIgpu && !av.igpuShortName.empty()) hwLine += L" / 集显 " + av.igpuShortName;
        if (av.hasDgpu && !av.dgpuShortName.empty()) hwLine += L" / 独显 " + av.dgpuShortName;
        if (w.smallFmt) {
            ctx->DrawTextW(hwLine.c_str(), static_cast<UINT32>(hwLine.size()), w.smallFmt.get(),
                           D2D1::RectF(16.0f * s, 36.0f * s, cardR * s, 52.0f * s), textB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(20.0f * s, 60.5f * s), 3.2f * s, 3.2f * s), greenB.get());
        if (w.tinyFmt) {
            ctx->DrawTextW(L"实时监测中", 5, w.tinyFmt.get(),
                           D2D1::RectF(28.0f * s, 53.5f * s, 130.0f * s, 67.5f * s), subB.get());
        }

        // 3. 三枚半圆弧航空表盘（随 page 0..3 动态切换，默认 0=内存完美复刻图2）
        struct GaugeSpec {
            std::wstring title;
            std::wstring valueStr;
            std::wstring unitStr;
            std::wstring maxStr;
            float ratio = 0.0f;
            ID2D1Brush* brush = nullptr;
        };
        const float ramTotal = std::max(1.0f, av.ramTotalGb);
        wchar_t b0[32]{}, b1[32]{}, b2[32]{}, mTot[32]{};
        swprintf_s(mTot, L"%.0f", ramTotal);

        GaugeSpec gauges[3];
        if (page == 0) {
            swprintf_s(b0, L"%.0f", av.ramPercent);
            swprintf_s(b1, L"%.1f", av.ramUsedGb);
            swprintf_s(b2, L"%.1f", av.ramAvailGb);
            gauges[0] = {L"内存使用率", b0, L"%", L"100", av.ramPercent / 100.0f, limeB.get()};
            gauges[1] = {L"已用内存", b1, L"GB", mTot, av.ramUsedGb / ramTotal, cyanB.get()};
            gauges[2] = {L"可用内存", b2, L"GB", mTot, av.ramAvailGb / ramTotal, orangeB.get()};
        } else if (page == 1) {
            swprintf_s(b0, L"%.0f", av.cpuPercent);
            swprintf_s(b1, L"%d", av.cpuFreqMhz);
            swprintf_s(b2, L"%.0f", av.ramPercent);
            gauges[0] = {L"处理器使用率", b0, L"%", L"100", av.cpuPercent / 100.0f, limeB.get()};
            gauges[1] = {L"处理器频率", b1, L"MHz", L"6000",
                         static_cast<float>(av.cpuFreqMhz) / 6000.0f, cyanB.get()};
            gauges[2] = {L"内存使用率", b2, L"%", L"100", av.ramPercent / 100.0f, orangeB.get()};
        } else if (page == 2) {
            swprintf_s(b0, L"%.0f", av.dgpuPercent);
            if (av.dgpuSleeping) {
                wcscpy_s(b1, L"0");
                gauges[1] = {L"独显休眠", b1, L"W", L"250", 0.0f, cyanB.get()};
            } else if (av.dgpuPowerWatts >= 0) {
                swprintf_s(b1, L"%d", av.dgpuPowerWatts);
                gauges[1] = {L"独显功耗", b1, L"W", L"250",
                             static_cast<float>(av.dgpuPowerWatts) / 250.0f, cyanB.get()};
            } else {
                swprintf_s(b1, L"%.1f", av.dgpuVramUsedGb);
                gauges[1] = {L"独显显存", b1, L"GB", L"16", av.dgpuVramUsedGb / 16.0f, cyanB.get()};
            }
            if (av.storageOrGpuTempC >= 0) {
                swprintf_s(b2, L"%d", av.storageOrGpuTempC);
            } else {
                wcscpy_s(b2, L"--");
            }
            gauges[0] = {L"独显使用率", b0, L"%", L"100", av.dgpuPercent / 100.0f, orangeB.get()};
            gauges[2] = {av.tempIsGpu ? L"显卡温度" : L"硬件温度", b2, L"°C", L"100",
                         av.storageOrGpuTempC >= 0 ? static_cast<float>(av.storageOrGpuTempC) / 100.0f : 0.0f,
                         limeB.get()};
        } else {
            swprintf_s(b0, L"%.0f", av.igpuPercent);
            swprintf_s(b1, L"%.0f", av.cpuPercent);
            swprintf_s(b2, L"%.0f", av.ramPercent);
            gauges[0] = {L"集显使用率", b0, L"%", L"100", av.igpuPercent / 100.0f, cyanB.get()};
            gauges[1] = {L"处理器使用率", b1, L"%", L"100", av.cpuPercent / 100.0f, limeB.get()};
            gauges[2] = {L"内存使用率", b2, L"%", L"100", av.ramPercent / 100.0f, orangeB.get()};
        }

        const float gColW = (cardR - 16.0f) / 3.0f;
        const float gCenterY = 123.0f * s;
        const float gRad = 39.0f * s;
        for (int gi = 0; gi < 3; ++gi) {
            const float gx = (16.0f + gColW * (gi + 0.5f)) * s;
            DrawAviationGaugeArc(ctx, gx, gCenterY, gRad, 5.0f * s, gauges[gi].ratio,
                                 trackB.get(), gauges[gi].brush);
            if (avCenterTinyFmt) {
                ctx->DrawTextW(gauges[gi].title.c_str(), static_cast<UINT32>(gauges[gi].title.size()),
                               avCenterTinyFmt.get(),
                               D2D1::RectF(gx - 38.0f * s, 95.0f * s, gx + 38.0f * s, 111.0f * s),
                               textB.get());
            }
            if (avValFmt) {
                ctx->DrawTextW(gauges[gi].valueStr.c_str(), static_cast<UINT32>(gauges[gi].valueStr.size()),
                               avValFmt.get(),
                               D2D1::RectF(gx - 42.0f * s, 110.0f * s, gx + 24.0f * s, 138.0f * s),
                               textB.get());
            }
            if (w.tinyFmt) {
                ctx->DrawTextW(gauges[gi].unitStr.c_str(), static_cast<UINT32>(gauges[gi].unitStr.size()),
                               w.tinyFmt.get(),
                               D2D1::RectF(gx + 21.0f * s, 122.0f * s, gx + 48.0f * s, 137.0f * s),
                               subB.get());
                ctx->DrawTextW(L"0", 1, w.tinyFmt.get(),
                               D2D1::RectF(gx - gRad - 2.0f * s, 139.0f * s, gx - 10.0f * s, 152.0f * s),
                               subB.get());
            }
            if (avRightTinyFmt) {
                ctx->DrawTextW(gauges[gi].maxStr.c_str(), static_cast<UINT32>(gauges[gi].maxStr.size()),
                               avRightTinyFmt.get(),
                               D2D1::RectF(gx + 6.0f * s, 139.0f * s, gx + gRad + 4.0f * s, 152.0f * s),
                               subB.get());
            }
        }

        // 分割线 1
        ctx->DrawLine(D2D1::Point2F(16.0f * s, 160.0f * s), D2D1::Point2F(cardR * s, 160.0f * s),
                      sepB.get(), 1.0f * s);

        // 4. 中下部左侧：10 分钟折线趋势图 + 4 颗分页指示点
        const wchar_t* kPageChartTitles[4] = {L"内存使用率 (%)", L"处理器使用率 (%)",
                                              L"独显使用率 (%)", L"集显使用率 (%)"};
        const wchar_t* kPageLegendNames[4] = {L"内存", L"处理器", L"独显", L"集显"};
        const std::vector<float>* histPtrs[4] = {&m_avHistRam, &m_avHistCpu, &m_avHistDgpu, &m_avHistIgpu};
        const float curVals[4] = {av.ramPercent, av.cpuPercent, av.dgpuPercent, av.igpuPercent};
        ID2D1Brush* chartBrushes[4] = {cyanB.get(), limeB.get(), orangeB.get(), cyanB.get()};

        const float splitX = 202.0f;
        if (w.smallFmt) {
            ctx->DrawTextW(kPageChartTitles[page], static_cast<UINT32>(wcslen(kPageChartTitles[page])),
                           w.smallFmt.get(),
                           D2D1::RectF(16.0f * s, 167.0f * s, 144.0f * s, 183.0f * s), textB.get());
        }
        if (avRightTinyFmt) {
            ctx->DrawTextW(L"10 分钟", 4, avRightTinyFmt.get(),
                           D2D1::RectF(140.0f * s, 169.0f * s, (splitX - 8.0f) * s, 183.0f * s), subB.get());
        }

        const float plotL = 38.0f * s;
        const float plotR = (splitX - 10.0f) * s;
        const float plotT = 189.0f * s;
        const float plotB = 247.0f * s;
        const float plotH = plotB - plotT;
        const wchar_t* kYTicks[5] = {L"100", L"75", L"50", L"25", L"0"};
        for (int ti = 0; ti < 5; ++ti) {
            const float ty = plotT + (plotH * ti) / 4.0f;
            ctx->DrawLine(D2D1::Point2F(plotL, ty), D2D1::Point2F(plotR, ty), gridB.get(), 1.0f * s);
            if (avRightTinyFmt) {
                ctx->DrawTextW(kYTicks[ti], static_cast<UINT32>(wcslen(kYTicks[ti])), avRightTinyFmt.get(),
                               D2D1::RectF(12.0f * s, ty - 6.0f * s, 34.0f * s, ty + 7.0f * s), subB.get());
            }
        }

        const auto& hist = *histPtrs[page];
        if (!hist.empty()) {
            const size_t nPts = hist.size();
            const float dx = (nPts > 1) ? ((plotR - plotL) / static_cast<float>(nPts - 1)) : 0.0f;
            float prevX = plotL;
            float prevY = plotB - (mathx::Clamp(hist[0], 0.0f, 100.0f) / 100.0f) * plotH;
            if (nPts == 1) {
                ctx->DrawLine(D2D1::Point2F(plotL, prevY), D2D1::Point2F(plotR, prevY),
                              chartBrushes[page], 2.0f * s);
                prevX = plotR;
            } else {
                for (size_t hi = 1; hi < nPts; ++hi) {
                    const float nx = plotL + dx * static_cast<float>(hi);
                    const float ny = plotB - (mathx::Clamp(hist[hi], 0.0f, 100.0f) / 100.0f) * plotH;
                    ctx->DrawLine(D2D1::Point2F(prevX, prevY), D2D1::Point2F(nx, ny),
                                  chartBrushes[page], 2.0f * s);
                    prevX = nx;
                    prevY = ny;
                }
            }
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(prevX, prevY), 3.0f * s, 3.0f * s),
                             chartBrushes[page]);
        }

        if (w.tinyFmt) {
            ctx->DrawTextW(L"-10分钟", 5, w.tinyFmt.get(),
                           D2D1::RectF(36.0f * s, 250.0f * s, 96.0f * s, 263.0f * s), subB.get());
        }
        if (avRightTinyFmt) {
            ctx->DrawTextW(L"现在", 2, avRightTinyFmt.get(),
                           D2D1::RectF(146.0f * s, 250.0f * s, (splitX - 8.0f) * s, 263.0f * s), subB.get());
        }

        // 图例
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(41.0f * s, 269.0f * s), 3.0f * s, 3.0f * s),
                         chartBrushes[page]);
        wchar_t legBuf[48]{};
        swprintf_s(legBuf, L"%s %.0f%%", kPageLegendNames[page], curVals[page]);
        if (w.tinyFmt) {
            ctx->DrawTextW(legBuf, static_cast<UINT32>(wcslen(legBuf)), w.tinyFmt.get(),
                           D2D1::RectF(48.0f * s, 262.0f * s, 160.0f * s, 276.0f * s), subB.get());
        }

        // 4 颗分页指示圆点（视觉顺序与右侧 4 项一致：0=处理器,1=集显,2=独显,3=内存 -> 映射到 page 1,3,2,0）
        const int kDotToPage[4] = {1, 3, 2, 0};
        const float dotBaseX = 84.0f * s;
        const float dotY = 285.0f * s;
        for (int di = 0; di < 4; ++di) {
            const bool active = (kDotToPage[di] == page);
            const float dr = active ? (3.8f * s) : (2.7f * s);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotBaseX + di * 15.0f * s, dotY), dr, dr),
                             active ? greenB.get() : subB.get());
        }

        // 中部竖分割线
        ctx->DrawLine(D2D1::Point2F(splitX * s, 166.0f * s), D2D1::Point2F(splitX * s, 291.0f * s),
                      sepB.get(), 1.0f * s);

        // 5. 中下部右侧：4 项实时使用率水平进度条（点击即切换左侧表盘与趋势图）
        struct BarRow {
            const wchar_t* label;
            float pct;
            int targetPage;
            ID2D1Brush* brush;
        };
        const BarRow rows[4] = {
            {L"处理器使用率", av.cpuPercent, 1, limeB.get()},
            {L"集显使用率", av.igpuPercent, 3, cyanB.get()},
            {L"独显使用率", av.dgpuPercent, 2, orangeB.get()},
            {L"内存使用率", av.ramPercent, 0, limeB.get()},
        };
        const float barL = (splitX + 8.0f) * s;
        const float barR = cardR * s;
        const float barW = std::max(24.0f * s, barR - barL - 8.0f * s);
        for (int ri = 0; ri < 4; ++ri) {
            const float ry = (169.0f + ri * 30.0f) * s;
            if (rows[ri].targetPage == page) {
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(barL - 4.0f * s, ry - 2.0f * s, barR + 2.0f * s, ry + 26.0f * s),
                                      6.0f * s, 6.0f * s),
                    rowSelB.get());
            }
            if (w.tinyFmt) {
                ctx->DrawTextW(rows[ri].label, static_cast<UINT32>(wcslen(rows[ri].label)), w.tinyFmt.get(),
                               D2D1::RectF(barL, ry + 1.0f * s, barR - 32.0f * s, ry + 15.0f * s), subB.get());
            }
            wchar_t pctBuf[16]{};
            swprintf_s(pctBuf, L"%.0f%%", rows[ri].pct);
            if (avRightSmallFmt) {
                ctx->DrawTextW(pctBuf, static_cast<UINT32>(wcslen(pctBuf)), avRightSmallFmt.get(),
                               D2D1::RectF(barR - 42.0f * s, ry, barR - 2.0f * s, ry + 15.0f * s), textB.get());
            }
            const float trackY = ry + 17.5f * s;
            const float trackH = 4.6f * s;
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(barL, trackY, barL + barW, trackY + trackH),
                                  trackH * 0.5f, trackH * 0.5f),
                trackB.get());
            const float fillW = std::max(trackH, barW * mathx::Clamp(rows[ri].pct / 100.0f, 0.0f, 1.0f));
            if (rows[ri].pct > 0.4f) {
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(barL, trackY, barL + fillW, trackY + trackH),
                                      trackH * 0.5f, trackH * 0.5f),
                    rows[ri].brush);
            }
        }

        // 分割线 2
        ctx->DrawLine(D2D1::Point2F(16.0f * s, 297.0f * s), D2D1::Point2F(cardR * s, 297.0f * s),
                      sepB.get(), 1.0f * s);

        // 6. 底部 3 列核心遥测大字（频率 / 独显功耗或显存 / 温度）
        struct BottomStat {
            std::wstring label;
            std::wstring val;
            std::wstring unit;
        };
        wchar_t fBuf[32]{}, pBuf[32]{}, tBuf[32]{};
        swprintf_s(fBuf, L"%d", av.cpuFreqMhz);
        BottomStat bStats[3];
        bStats[0] = {L"处理器频率", fBuf, L"MHz"};
        if (av.dgpuSleeping) {
            wcscpy_s(pBuf, L"0");
            bStats[1] = {L"独显休眠", pBuf, L"瓦"};
        } else if (av.dgpuPowerWatts >= 0) {
            swprintf_s(pBuf, L"%d", av.dgpuPowerWatts);
            bStats[1] = {L"独显功耗", pBuf, L"瓦"};
        } else {
            swprintf_s(pBuf, L"%.1f", av.dgpuVramUsedGb);
            bStats[1] = {L"独显显存", pBuf, L"GB"};
        }
        if (av.storageOrGpuTempC >= 0) {
            swprintf_s(tBuf, L"%d", av.storageOrGpuTempC);
            bStats[2] = {av.tempIsGpu ? L"显卡核心温度" : L"硬件最高温度", tBuf, L"°C"};
        } else {
            swprintf_s(tBuf, L"%.1f", av.ramAvailGb);
            bStats[2] = {L"可用内存", tBuf, L"GB"};
        }

        for (int bi = 0; bi < 3; ++bi) {
            const float bx = (16.0f + gColW * bi) * s;
            const float br = bx + (gColW - 4.0f) * s;
            if (w.tinyFmt) {
                ctx->DrawTextW(bStats[bi].label.c_str(), static_cast<UINT32>(bStats[bi].label.size()),
                               w.tinyFmt.get(),
                               D2D1::RectF(bx, 303.0f * s, br, 316.0f * s), subB.get());
            }
            if (avBotValFmt) {
                ctx->DrawTextW(bStats[bi].val.c_str(), static_cast<UINT32>(bStats[bi].val.size()),
                               avBotValFmt.get(),
                               D2D1::RectF(bx, 317.0f * s, br - 24.0f * s, 342.0f * s), textB.get());
            }
            if (avRightTinyFmt) {
                ctx->DrawTextW(bStats[bi].unit.c_str(), static_cast<UINT32>(bStats[bi].unit.size()),
                               avRightTinyFmt.get(),
                               D2D1::RectF(bx + 36.0f * s, 326.0f * s, br - 4.0f * s, 340.0f * s), subB.get());
            }
        }

        // 7. 最底状态栏（采样计数 + 实时时间戳）
        wchar_t footL[64]{}, footR[64]{};
        swprintf_s(footL, L"• 正在实时采样 · %d 次采样", std::max(1, av.sampleCount));
        swprintf_s(footR, L"每2秒 / %02u:%02u:%02u", now.wHour, now.wMinute, now.wSecond);
        if (w.tinyFmt) {
            ctx->DrawTextW(footL, static_cast<UINT32>(wcslen(footL)), w.tinyFmt.get(),
                           D2D1::RectF(16.0f * s, 346.0f * s, 210.0f * s, 360.0f * s), subB.get());
        }
        if (avRightTinyFmt) {
            ctx->DrawTextW(footR, static_cast<UINT32>(wcslen(footR)), avRightTinyFmt.get(),
                           D2D1::RectF(210.0f * s, 346.0f * s, cardR * s, 360.0f * s), subB.get());
        }
    } else {
        // 组件 5：桌面快捷便签
        const widget_card_layout::NoteHeaderLayout nh =
            widget_card_layout::NoteHeader(w.widthDip, rightSafeDip, w.editingNote);
        auto toPxN = [&](const widget_card_layout::RectDip& r) {
            return D2D1::RectF(r.l * s, r.t * s, r.r * s, r.b * s);
        };
        if (w.titleFmt && nh.showTitle) {
            const wchar_t* hdr = nh.compact ? L"便签" : (w.editingNote ? L"正在编辑便签" : L"桌面快捷便签");
            ctx->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), w.titleFmt.get(), toPxN(nh.title),
                           amberTextB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (w.editingNote) {
            const D2D1_RECT_F clrBtn = toPxN(nh.clearBtn);
            const D2D1_RECT_F okBtn = toPxN(nh.doneBtn);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(clrBtn, 7.0f * s, 7.0f * s), pillBg.get());
            ctx->FillRoundedRectangle(D2D1::RoundedRect(okBtn, 7.0f * s, 7.0f * s), blueB.get());
            if (w.centerFmt) {
                ctx->DrawTextW(L"清空", 2, w.centerFmt.get(), clrBtn, textB.get());
                ctx->DrawTextW(L"完成", 2, w.centerFmt.get(), okBtn, whiteB.get());
            }
        } else {
            const D2D1_RECT_F edBtn = toPxN(nh.editBtn);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(edBtn, 7.0f * s, 7.0f * s), pillBg.get());
            if (w.centerFmt) {
                const wchar_t* edTxt = nh.compact ? L"编辑" : L"点击编辑";
                ctx->DrawTextW(edTxt, static_cast<UINT32>(wcslen(edTxt)), w.centerFmt.get(), edBtn, textB.get());
            }
        }

        IDWriteTextFormat* editFmt = w.noteEditFmt ? w.noteEditFmt.get() : w.bodyFmt.get();
        if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
            const D2D1_RECT_F clipRc = D2D1::RectF(14.0f * s, 38.0f * s, (w.widthDip - rightSafeDip + 2.0f) * s,
                                                   (w.heightDip - 10.0f) * s);
            ctx->PushAxisAlignedClip(clipRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const float scrollPx = std::max(0.0f, w.noteScrollDip) * s;
            const D2D1_RECT_F noteRc = D2D1::RectF(16.0f * s, 40.0f * s - scrollPx,
                                                   (w.widthDip - rightSafeDip) * s,
                                                   (w.heightDip - 12.0f) * s + 1600.0f * s);
            w.noteCaretRes = text_edit::DrawEditableText(
                ctx, m_gfx->DWriteFactory(), editFmt, noteRc, m_quickNote,
                L"轻点此处直接输入便签文字（支持中文输入法、方向键光标、滚轮翻页与 Ctrl+V 粘贴）…",
                w.noteEdit, w.editingNote, w.caretVisible, true, m_theme.dark, s, textB.get(), subB.get());
            ctx->PopAxisAlignedClip();
        }
    }

    // macOS Smart Stack 右侧堆叠分页指示胶囊圆点（滚轮或点击可快速翻页切换堆叠组件）
    if (w.members.size() > 1) {
        const int cnt = static_cast<int>(w.members.size());
        const float dotGap = 7.0f * s;
        const float totalH = cnt * 5.0f * s + (cnt - 1) * dotGap + 5.0f * s;
        float dy = (hPx - totalH) * 0.5f;
        const float dx = wPx - 7.5f * s;
        for (int i = 0; i < cnt; ++i) {
            const bool active = (i == w.activeMember);
            const float dh = active ? (11.0f * s) : (4.6f * s);
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(dx - 2.3f * s, dy, dx + 2.3f * s, dy + dh), 2.3f * s, 2.3f * s),
                active ? blueB.get() : subB.get());
            dy += dh + 4.5f * s;
        }
    }
}

LRESULT CALLBACK DesktopWidgetsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WidgetInstance* inst = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        inst = static_cast<WidgetInstance*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(inst));
    } else {
        inst = reinterpret_cast<WidgetInstance*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return (inst && inst->owner) ? inst->owner->HandleMessage(hwnd, *inst, msg, wParam, lParam)
                                 : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DesktopWidgetsWindow::HandleMessage(HWND hwnd, WidgetInstance& w, UINT msg, WPARAM wParam,
                                            LPARAM lParam) {
    auto syncNoteIme = [&]() {
        if (!w.editingNote && !w.editingWeatherCity) return;
        if (HIMC himc = ImmGetContext(hwnd)) {
            const float padPx = w.glass.ShadowPadPx();
            LONG cx = 0;
            LONG cy = 0;
            if (w.editingWeatherCity) {
                cx = static_cast<LONG>(std::lround(padPx + 22.0f * m_dpiScale + w.weatherCaretRes.caretRelX));
                cy = static_cast<LONG>(std::lround(padPx + 34.0f * m_dpiScale));
            } else {
                cx = static_cast<LONG>(std::lround(padPx + 16.0f * m_dpiScale + w.noteCaretRes.caretRelX));
                cy = static_cast<LONG>(
                    std::lround(padPx + 40.0f * m_dpiScale + w.noteCaretRes.caretRelY + w.noteCaretRes.caretH + 4.0f));
            }
            COMPOSITIONFORM cf{};
            cf.dwStyle = CFS_POINT;
            cf.ptCurrentPos = {cx, cy};
            ImmSetCompositionWindow(himc, &cf);
            CANDIDATEFORM cand{};
            cand.dwIndex = 0;
            cand.dwStyle = CFS_CANDIDATEPOS;
            cand.ptCurrentPos = {cx, cy};
            ImmSetCandidateWindow(himc, &cand);
            ImmReleaseContext(hwnd, himc);
        }
    };

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return (w.editingNote || w.editingWeatherCity) ? MA_ACTIVATE : MA_NOACTIVATE;

        case WM_ACTIVATE:
            // AttachThreadInput 跨线程合并/分离输入队列时会投递滞后的伪 WA_INACTIVE：
            // 仅当真正失焦给其他窗口（nextActive != hwnd && GetForegroundWindow() != hwnd）时才退出编辑态！
            if (LOWORD(wParam) == WA_INACTIVE) {
                const HWND nextActive = reinterpret_cast<HWND>(lParam);
                const HWND curFg = GetForegroundWindow();
                if (nextActive != hwnd && curFg != hwnd) {
                    if (w.editingNote && !w.enteringEditNote) EndEditNote(w);
                    if (w.editingWeatherCity && !w.enteringWeatherEdit) EndEditWeatherCity(w, false);
                }
            }
            return 0;

        case WM_WINDOWPOSCHANGING: {
            // UX-02：抗 Win+D 精确锚定在桌面层正上方、所有普通应用窗口下方
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            if (wp && !w.editingNote && !w.editingWeatherCity) {
                wp->hwndInsertAfter = desktop_zorder::ComputeDesktopAnchorInsertAfter(hwnd);
            }
            return 0;
        }

        case WM_IME_STARTCOMPOSITION: {
            syncNoteIme();
            break;
        }

        case WM_IME_COMPOSITION: {
            if (w.editingNote || w.editingWeatherCity) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    auto& editRef = w.editingWeatherCity ? w.weatherEdit : w.noteEdit;
                    if (lParam & GCS_COMPSTR) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                        if (bytes > 0) {
                            std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
                            while (!comp.empty() && comp.back() == L'\0') comp.pop_back();
                            editRef.imeComp = std::move(comp);
                        } else {
                            editRef.imeComp.clear();
                        }
                        w.caretVisible = true;
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                    if (lParam & GCS_RESULTSTR) {
                        editRef.imeComp.clear();
                    }
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;
        }

        case WM_IME_ENDCOMPOSITION: {
            if (w.editingNote && !w.noteEdit.imeComp.empty()) {
                w.noteEdit.imeComp.clear();
                RedrawWidget(w);
            }
            if (w.editingWeatherCity && !w.weatherEdit.imeComp.empty()) {
                w.weatherEdit.imeComp.clear();
                RedrawWidget(w);
            }
            break;
        }

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            if (w.cfg.type == L"clipboard" && m_clipboard) {
                const UINT cnt = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                std::vector<std::wstring> dropped;
                for (UINT i = 0; i < cnt && i < 32; ++i) {
                    wchar_t fBuf[MAX_PATH * 2]{};
                    if (DragQueryFileW(hDrop, i, fBuf, ARRAYSIZE(fBuf)) > 0) {
                        dropped.emplace_back(fBuf);
                    }
                }
                if (!dropped.empty()) {
                    m_clipboard->AddDroppedFiles(dropped);
                    RedrawWidget(w);
                }
            } else if (w.cfg.type == L"docs") {
                const std::wstring dstDir = EffectiveDocFolderPath();
                SHCreateDirectoryExW(nullptr, dstDir.c_str(), nullptr);
                const std::wstring dstNorm = NormalizeDocPathForCompare(dstDir);
                const UINT cnt = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                size_t moved = 0;
                for (UINT i = 0; i < cnt; ++i) {
                    wchar_t fBuf[MAX_PATH * 2]{};
                    if (DragQueryFileW(hDrop, i, fBuf, ARRAYSIZE(fBuf)) > 0) {
                        const std::wstring src(fBuf);
                        if (IsSameOrSubDocPath(src, dstDir)) continue;
                        if (NormalizeDocPathForCompare(Str::ParentDirectory(src)) == dstNorm) continue;
                        const std::wstring leaf = std::filesystem::path(src).filename().wstring();
                        if (leaf.empty()) continue;
                        const std::wstring dst = desktop_box_logic::ResolveUniqueDestPath(
                            dstDir, leaf, PathExistsDocAny);
                        if (MovePathSafeForDocs(src, dst)) {
                            ++moved;
                        }
                    }
                }
                if (moved > 0) {
                    RefreshDocsWidgetEntries(w, true);
                    RedrawWidget(w);
                }
            }
            DragFinish(hDrop);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (w.cfg.type == L"clipboard" && w.clipMaxScrollDip > 0.5f) {
                w.clipScrollDip =
                    mathx::Clamp(w.clipScrollDip - static_cast<float>(delta) * 0.35f, 0.0f, w.clipMaxScrollDip);
                RedrawWidget(w);
                return 0;
            }
            if (w.cfg.type == L"docs" && w.docMaxScrollDip > 0.5f) {
                w.docScrollDip =
                    mathx::Clamp(w.docScrollDip - static_cast<float>(delta) * 0.30f, 0.0f, w.docMaxScrollDip);
                RedrawWidget(w);
                return 0;
            }
            if (w.cfg.type == L"note" && m_quickNote.size() > 30) {
                w.noteScrollDip = mathx::Clamp(w.noteScrollDip - static_cast<float>(delta) * 0.28f, 0.0f, 960.0f);
                RedrawWidget(w);
                return 0;
            }
            if (w.members.size() > 1) {
                SwitchStackMember(w, w.activeMember + (delta > 0 ? -1 : 1));
                return 0;
            }
            if (w.cfg.type == L"ai") {
                const std::vector<AiQuotaStatusItem> list = BuildEffectiveAiList();
                const int totalPages = std::max(1, static_cast<int>((list.size() + 2) / 3));
                w.aiPage = ((w.aiPage + (delta > 0 ? -1 : 1)) % totalPages + totalPages) % totalPages;
                RedrawWidget(w);
                return 0;
            }
            if (w.cfg.type == L"aviation") {
                w.aviationPage = ((w.aviationPage + (delta > 0 ? -1 : 1)) % 4 + 4) % 4;
                RedrawWidget(w);
                return 0;
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerNoteCaret && (w.editingNote || w.editingWeatherCity)) {
                w.caretVisible = !w.caretVisible;
                RedrawWidget(w);
                return 0;
            }
            if (wParam == kTimerWidgetTick && m_enabled) {
                if (!perf_state::IsSessionLocked()) {
                    CheckBackgroundPomodoroAlarms();
                }
                if (perf_state::ShouldSkipBackgroundTick()) return 0;
                // UX-18：静止态组件（note / ai / calendar / 暂停态番茄钟 / 无变化文档/天气）不再每 2.4s 无条件全量重绘 GPU！
                bool needRedraw = false;
                if (w.cfg.type == L"clock") {
                    needRedraw = true;
                } else if (w.cfg.type == L"sysmon") {
                    m_metrics = m_sampler.SampleMetrics();
                    needRedraw = true;
                } else if (w.cfg.type == L"aviation") {
                    SampleAndPushAviation();
                    needRedraw = true;
                } else if (w.cfg.type == L"battery") {
                    const BatteryInfo freshBat = SystemAudio::QueryBattery();
                    if (freshBat.percent != m_battery.percent || freshBat.charging != m_battery.charging ||
                        freshBat.powerSaver != m_battery.powerSaver || freshBat.hasBattery != m_battery.hasBattery) {
                        m_battery = freshBat;
                        needRedraw = true;
                    }
                } else if (w.cfg.type == L"music" && m_media) {
                    const MediaSnapshot nextM = m_media->Snapshot();
                    if (nextM.title != m_mediaSnap.title || nextM.currentLyric != m_mediaSnap.currentLyric ||
                        nextM.playing != m_mediaSnap.playing || nextM.hasSession != m_mediaSnap.hasSession) {
                        m_mediaSnap = nextM;
                        needRedraw = true;
                    }
                } else if (w.cfg.type == L"weather" && m_weather) {
                    m_weather->RequestRefresh(m_weatherCity, false);
                    const WeatherSnapshot ws = m_weather->Snapshot();
                    const std::wstring wSig = std::to_wstring(ws.loaded ? 1 : 0) + L"|" +
                                              std::to_wstring(ws.loading ? 1 : 0) + L"|" +
                                              std::to_wstring(ws.isDay ? 1 : 0) + L"|" + ws.city + L"|" +
                                              ws.condition + L"|" + ws.tempC + L"|" + ws.tempHighC + L"|" +
                                              ws.tempLowC + L"|" + ws.humidity + L"|" +
                                              std::to_wstring(ws.iconKind) + L"|" +
                                              std::to_wstring(ws.hourly.size());
                    if (wSig != w.lastWeatherSig) {
                        w.lastWeatherSig = wSig;
                        needRedraw = true;
                    }
                } else if (w.cfg.type == L"docs") {
                    const uint64_t prevSig = w.docDirSig;
                    RefreshDocsWidgetEntries(w, false);
                    if (w.docDirSig != prevSig) needRedraw = true;
                } else if (w.cfg.type == L"pomodoro" && w.pomoRunning) {
                    SyncPomodoroFromClock(w);
                    SavePomodoroState(w);
                    needRedraw = true;
                } else if (!w.cfg.provider.empty()) {
                    if (RefreshProviderCard(w, false)) needRedraw = true;
                }
                if (needRedraw) RedrawWidget(w);
            }
            return 0;

        case WM_KEYDOWN:
            if (w.editingWeatherCity) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (wParam == VK_ESCAPE) {
                    EndEditWeatherCity(w, false);
                    return 0;
                }
                if (wParam == VK_RETURN) {
                    EndEditWeatherCity(w, true);
                    return 0;
                }
                if (ctrl && wParam == 'A') {
                    text_edit::SelectAll(w.weatherCityDraft, w.weatherEdit);
                    RedrawWidget(w);
                    return 0;
                }
                if (wParam == VK_LEFT) {
                    text_edit::MoveLeft(w.weatherCityDraft, w.weatherEdit, shift);
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_RIGHT) {
                    text_edit::MoveRight(w.weatherCityDraft, w.weatherEdit, shift);
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_BACK) {
                    if (text_edit::Backspace(w.weatherCityDraft, w.weatherEdit)) {
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                    return 0;
                }
                if (wParam == VK_DELETE) {
                    if (text_edit::DeleteForward(w.weatherCityDraft, w.weatherEdit)) {
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                    return 0;
                }
                if (ctrl && wParam == 'V') {
                    if (OpenClipboard(hwnd)) {
                        std::wstring piece;
                        if (HANDLE hData = GetClipboardData(CF_UNICODETEXT)) {
                            if (const auto* wtxt = static_cast<const wchar_t*>(GlobalLock(hData))) {
                                for (size_t i = 0; wtxt[i] && piece.size() < 40; ++i) {
                                    if (wtxt[i] >= 32) piece.push_back(wtxt[i]);
                                }
                                GlobalUnlock(hData);
                            }
                        }
                        CloseClipboard();
                        if (!piece.empty() && text_edit::InsertText(w.weatherCityDraft, w.weatherEdit, piece, 40)) {
                            RedrawWidget(w);
                            syncNoteIme();
                        }
                    }
                    return 0;
                }
                return 0;
            }
            if (w.editingNote) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 12.0f;
                const float layoutW = std::max(24.0f, (w.widthDip - rightSafeDip - 16.0f) * m_dpiScale);
                IDWriteTextFormat* editFmt = w.noteEditFmt ? w.noteEditFmt.get() : w.bodyFmt.get();
                auto resetNoteCaret = [&]() {
                    w.caretVisible = true;
                    SetTimer(w.hwnd, kTimerNoteCaret, 500, nullptr);
                };
                if (wParam == VK_ESCAPE) {
                    EndEditNote(w);
                    return 0;
                }
                if (ctrl && wParam == 'A') {
                    text_edit::SelectAll(m_quickNote, w.noteEdit);
                    resetNoteCaret();
                    RedrawWidget(w);
                    return 0;
                }
                if (ctrl && (wParam == 'C' || wParam == 'X') && w.noteEdit.HasSelection()) {
                    const std::wstring sel = text_edit::GetSelectedText(m_quickNote, w.noteEdit);
                    if (!sel.empty() && OpenClipboard(hwnd)) {
                        EmptyClipboard();
                        const size_t bytes = (sel.size() + 1) * sizeof(wchar_t);
                        if (HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                            if (void* ptr = GlobalLock(hMem)) {
                                std::memcpy(ptr, sel.c_str(), bytes);
                                GlobalUnlock(hMem);
                                if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
                                    GlobalFree(hMem);
                                }
                            } else {
                                GlobalFree(hMem);
                            }
                        }
                        CloseClipboard();
                    }
                    if (wParam == 'X' && text_edit::DeleteSelection(m_quickNote, w.noteEdit)) {
                        resetNoteCaret();
                        if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                        RedrawWidget(w);
                    }
                    return 0;
                }
                if (wParam == VK_LEFT) {
                    text_edit::MoveLeft(m_quickNote, w.noteEdit, shift);
                    resetNoteCaret();
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_RIGHT) {
                    text_edit::MoveRight(m_quickNote, w.noteEdit, shift);
                    resetNoteCaret();
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_UP || wParam == VK_DOWN) {
                    if (m_gfx && m_gfx->DWriteFactory() && editFmt) {
                        text_edit::MoveVertical(m_gfx->DWriteFactory(), editFmt, m_quickNote, w.noteEdit,
                                                layoutW, wParam == VK_UP ? -1 : 1, shift);
                    }
                    resetNoteCaret();
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_HOME) {
                    text_edit::MoveHome(m_quickNote, w.noteEdit, shift, true);
                    resetNoteCaret();
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_END) {
                    text_edit::MoveEnd(m_quickNote, w.noteEdit, shift, true);
                    resetNoteCaret();
                    RedrawWidget(w);
                    syncNoteIme();
                    return 0;
                }
                if (wParam == VK_DELETE) {
                    if (text_edit::DeleteForward(m_quickNote, w.noteEdit)) {
                        resetNoteCaret();
                        if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                    return 0;
                }
                if (wParam == VK_BACK) {
                    if (text_edit::Backspace(m_quickNote, w.noteEdit)) {
                        resetNoteCaret();
                        if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                    return 0;
                }
                if (wParam == VK_RETURN) {
                    if (text_edit::InsertText(m_quickNote, w.noteEdit, L"\n", 500)) {
                        resetNoteCaret();
                        if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                    return 0;
                }
                if (wParam == 'V' && ctrl) {
                    if (OpenClipboard(hwnd)) {
                        std::wstring piece;
                        if (HANDLE hData = GetClipboardData(CF_UNICODETEXT)) {
                            if (const auto* wtxt = static_cast<const wchar_t*>(GlobalLock(hData))) {
                                for (size_t i = 0; wtxt[i] && piece.size() < 500; ++i) {
                                    if (wtxt[i] != L'\r' && (wtxt[i] >= 32 || wtxt[i] == L'\n')) {
                                        piece.push_back(wtxt[i]);
                                    }
                                }
                                GlobalUnlock(hData);
                            }
                        }
                        CloseClipboard();
                        if (!piece.empty() && text_edit::InsertText(m_quickNote, w.noteEdit, piece, 500)) {
                            resetNoteCaret();
                            if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                            RedrawWidget(w);
                            syncNoteIme();
                        }
                    }
                    return 0;
                }
            }
            break;

        case WM_CHAR:
            if (w.editingWeatherCity) {
                const wchar_t ch = static_cast<wchar_t>(wParam);
                if (ch >= 32 && ch != 127) {
                    w.weatherEdit.imeComp.clear();
                    if (text_edit::InsertText(w.weatherCityDraft, w.weatherEdit, std::wstring(1, ch), 40)) {
                        w.caretVisible = true;
                        SetTimer(w.hwnd, kTimerNoteCaret, 500, nullptr);
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                }
                return 0;
            }
            if (w.editingNote) {
                const wchar_t ch = static_cast<wchar_t>(wParam);
                if (ch >= 32 && ch != 127) {
                    w.noteEdit.imeComp.clear();
                    if (text_edit::InsertText(m_quickNote, w.noteEdit, std::wstring(1, ch), 500)) {
                        w.caretVisible = true;
                        SetTimer(w.hwnd, kTimerNoteCaret, 500, nullptr);
                        if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                        RedrawWidget(w);
                        syncNoteIme();
                    }
                }
                return 0;
            }
            break;

        case WM_RBUTTONUP: {
            if (m_contextMenu) {
                POINT pt{};
                GetCursorPos(&pt);
                const std::wstring wid = w.cfg.id;
                const std::wstring sid = w.cfg.stackId;
                const bool isWeather = (w.cfg.type == L"weather");
                const bool isNote = (w.cfg.type == L"note");
                const bool isAi = (w.cfg.type == L"ai");
                const bool isDocs = (w.cfg.type == L"docs");
                const bool isClip = (w.cfg.type == L"clipboard");
                const bool stacked = (w.members.size() > 1);

                std::vector<ContextMenuItem> menu;
                if (stacked) {
                    menu.push_back({10,
                                    L"切换下一个堆叠组件 (" + std::to_wstring(w.activeMember + 1) + L"/" +
                                        std::to_wstring(w.members.size()) + L")",
                                    true, false, false, false});
                    menu.push_back({11, L"从堆叠中拆出当前组件", true, false, false, false});
                    menu.push_back({12, L"解散整个组件堆叠", true, false, false, false});
                    menu.push_back(ContextMenuItem::Separator());
                }
                if (isNote) menu.push_back({4, L"编辑便签内容", true, false, false, false});
                if (isWeather) {
                    menu.push_back({14, L"🔍 搜索并切换城市…", true, false, false, false});
                    if (!m_weatherCity.empty()) {
                        menu.push_back({15, L"📍 恢复自动定位当前城市", true, false, false, false});
                    }
                    menu.push_back({1, L"↻ 立即刷新实时天气", true, false, false, false});
                }
                if (isAi) menu.push_back({5, L"配置 AI 额度服务商…", true, false, false, false});
                if (isDocs) {
                    menu.push_back({6, L"📂 切换文档映射文件夹…", true, false, false, false});
                    menu.push_back({7, L"↗ 在资源管理器中打开映射目录", true, false, false, false});
                }
                if (isClip) {
                    menu.push_back({8, L"🧹 清空当前分类未置顶记录", true, false, false, false});
                    menu.push_back({9, L"🗑 清空全部未置顶剪贴板历史", true, false, false, false});
                }
                menu.push_back({16, L"当前小组件透明显示（无底色悬浮）", true, w.cfg.transparent, false, false});
                menu.push_back({17, L"全部小组件透明显示", true, m_globalTransparent, false, false});
                menu.push_back(ContextMenuItem::Separator());
                menu.push_back({13, L"✦ 一键自动整理对齐全部小组件", true, false, false, false});
                menu.push_back({2, L"添加与管理桌面小组件（拖拽自动磁吸对齐 / 重叠堆叠）…", true, false, false, false});
                menu.push_back(ContextMenuItem::Separator());
                menu.push_back({3, L"移除此小组件", true, false, true, false});
                m_contextMenu->Show(pt.x, pt.y, menu, m_theme, m_dpiScale,
                                    [this, wid, sid](int id) {
                                        // BUG-P0-13：严格按 wid 查找有效小组件实例，严禁捕获裸指针防止 UAF
                                        WidgetInstance* wPtr = FindInstanceByWidgetId(wid);
                                        if (id == 13 && m_callbacks.onAutoArrangeWidgets) {
                                            m_callbacks.onAutoArrangeWidgets();
                                        } else if ((id == 16 || id == 17) && m_callbacks.onToggleTransparent) {
                                            m_callbacks.onToggleTransparent(wid, id == 17);
                                        } else if (id == 10 && wPtr) {
                                            SwitchStackMember(*wPtr, wPtr->activeMember + 1);
                                        } else if (id == 11 && m_callbacks.onUnstackWidget) {
                                            m_callbacks.onUnstackWidget(wid);
                                        } else if (id == 12 && !sid.empty() && m_callbacks.onDissolveStack) {
                                            m_callbacks.onDissolveStack(sid);
                                        } else if (id == 4 && wPtr) {
                                            BeginEditNote(*wPtr);
                                        } else if (id == 14 && wPtr) {
                                            BeginEditWeatherCity(*wPtr);
                                        } else if (id == 15 && wPtr) {
                                            m_weatherCity.clear();
                                            wPtr->lastWeatherSig.clear();
                                            if (m_weather) m_weather->RequestRefresh(L"", true);
                                            if (m_callbacks.onWeatherCityChanged) m_callbacks.onWeatherCityChanged(L"");
                                            RedrawWidget(*wPtr);
                                        } else if (id == 1 && m_weather) {
                                            m_weather->RequestRefresh(m_weatherCity, true);
                                        } else if (id == 5 && m_callbacks.onOpenAiSettings) {
                                            m_callbacks.onOpenAiSettings();
                                        } else if (id == 6 && wPtr) {
                                            ChooseDocsMappedFolder(wPtr->hwnd);
                                        } else if (id == 7) {
                                            Launcher::Launch(EffectiveDocFolderPath());
                                        } else if (id == 8 && m_clipboard && wPtr) {
                                            m_clipboard->ClearCategory(wPtr->clipCategory);
                                            wPtr->clipThumbGpu.clear();
                                            RefreshClipboardWidgets();
                                        } else if (id == 9 && m_clipboard && wPtr) {
                                            m_clipboard->ClearCategory(clipboard_logic::ClipboardCategory::All);
                                            wPtr->clipThumbGpu.clear();
                                            RefreshClipboardWidgets();
                                        } else if (id == 2 && m_callbacks.onOpenWidgetManager) {
                                            m_callbacks.onOpenWidgetManager();
                                        } else if (id == 3 && m_callbacks.onRemoveWidget) {
                                            m_callbacks.onRemoveWidget(wid);
                                        }
                                    }, ContextMenuSource::DesktopWidget);
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;

            // 0. 右侧堆叠指示点点击翻页
            if (w.members.size() > 1 && lx >= w.widthDip - 15.0f && lx <= w.widthDip) {
                SwitchStackMember(w, w.activeMember + 1);
                return 0;
            }

            // 0c. 粘贴板小组件：右上「清空」按钮 & 6 大分类标签点击
            if (w.cfg.type == L"clipboard" && m_clipboard) {
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 12.0f;
                if (ly >= 9.0f && ly <= 33.0f && lx >= w.widthDip - rightSafeDip - 48.0f &&
                    lx <= w.widthDip - rightSafeDip + 2.0f) {
                    m_clipboard->ClearCategory(w.clipCategory);
                    w.clipThumbGpu.clear();
                    w.clipScrollDip = 0.0f;
                    RefreshClipboardWidgets();
                    return 0;
                }
                if (ly >= 34.0f && ly <= 60.0f && lx >= 12.0f && lx <= w.widthDip - rightSafeDip) {
                    const float tabW = (w.widthDip - rightSafeDip - 12.0f - 15.0f) / 6.0f;
                    const int ti = std::clamp(static_cast<int>((lx - 12.0f) / (tabW + 3.0f)), 0, 5);
                    w.clipCategory = static_cast<clipboard_logic::ClipboardCategory>(ti);
                    w.clipScrollDip = 0.0f;
                    w.clipHoverIdx = -1;
                    RedrawWidget(w);
                    return 0;
                }
            }

            // 0b. 文档映射小组件顶部按钮点击
            if (w.cfg.type == L"docs" && ly >= 9.0f && ly <= 34.0f) {
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 14.0f;
                const float docsR = w.widthDip - rightSafeDip;
                if (lx >= docsR - 100.0f && lx <= docsR - 54.0f) {
                    ChooseDocsMappedFolder(w.hwnd);
                    return 0;
                }
                if (lx >= docsR - 53.0f && lx <= docsR + 2.0f) {
                    Launcher::Launch(EffectiveDocFolderPath());
                    return 0;
                }
            }

            // 1. 日历翻月按钮（年份夹紧在 [1900, 2100]）
            if (w.cfg.type == L"calendar") {
                // 与 RedrawWidget 同一右侧留白，命中区与绘制同源
                const float rightSafeDip = (w.members.size() > 1) ? 16.0f : 14.0f;
                const widget_card_layout::CalendarLayout cal = widget_card_layout::Calendar(
                    w.widthDip, w.heightDip, rightSafeDip,
                    widget_card_layout::CalendarRows(FirstWeekdayOfMonth(w.calYear, w.calMonth),
                                                     DaysInMonth(w.calYear, w.calMonth)));
                const int navHit = widget_card_layout::CalendarHit(cal, lx, ly);
                if (navHit < 0) {
                    if (w.calYear > 1900 || w.calMonth > 1) {
                        if (--w.calMonth < 1) {
                            w.calMonth = 12;
                            w.calYear = std::max(1900, w.calYear - 1);
                        }
                        RedrawWidget(w);
                    }
                    return 0;
                }
                if (navHit > 0) {
                    if (w.calYear < 2100 || w.calMonth < 12) {
                        if (++w.calMonth > 12) {
                            w.calMonth = 1;
                            w.calYear = std::min(2100, w.calYear + 1);
                        }
                        RedrawWidget(w);
                    }
                    return 0;
                }
            }

            // 2. 番茄钟开始/暂停与重置按钮（时间戳 endTickMs 驱动）
            if (w.cfg.type == L"pomodoro" && ly >= 56.0f && ly <= 94.0f) {
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 14.0f;
                const float pomoR = w.widthDip - rightSafeDip;
                if (lx >= 102.0f && lx <= pomoR - 58.0f) {
                    if (w.pomoRunning) {
                        SyncPomodoroFromClock(w);
                        w.pomoRunning = false;
                        w.pomoEndTickMs = 0;
                    } else {
                        if (w.pomoRemainSec <= 0) w.pomoRemainSec = 25 * 60;
                        w.pomoRunning = true;
                        w.pomoEndTickMs = GetTickCount64() + static_cast<ULONGLONG>(w.pomoRemainSec) * 1000ULL;
                    }
                    SavePomodoroState(w);
                    RedrawWidget(w);
                    return 0;
                }
                if (lx >= pomoR - 56.0f && lx <= pomoR + 2.0f) {
                    w.pomoRunning = false;
                    w.pomoRemainSec = 25 * 60;
                    w.pomoEndTickMs = 0;
                    SavePomodoroState(w);
                    RedrawWidget(w);
                    return 0;
                }
            }

            // 3. 音乐小组件切歌/播放
            if (w.cfg.type == L"music") {
                // 与 RedrawWidget 同一右侧留白，命中区与绘制同源
                const float rightSafeDip = (w.members.size() > 1) ? 16.0f : 14.0f;
                const widget_card_layout::MusicLayout ml =
                    widget_card_layout::Music(w.widthDip, w.heightDip, rightSafeDip);
                const widget_card_layout::MusicAction act = widget_card_layout::MusicHit(ml, lx, ly);
                const bool inBar = ml.hasControls && ly >= ml.bar.t - 2.0f && ly <= ml.bar.b + 4.0f;
                if (inBar && m_media) {
                    if (act == widget_card_layout::MusicPrev) m_media->PrevTrack();
                    else if (act == widget_card_layout::MusicToggle) {
                        m_media->TogglePlayPause();
                        m_mediaSnap.playing = !m_mediaSnap.playing;
                    } else if (act == widget_card_layout::MusicNext) m_media->NextTrack();
                    m_media->RequestRefresh();
                    RedrawWidget(w);
                    return 0;
                }
            }

            // 4. AI 小组件翻页与 ⚙ 配置按钮（复用 BuildEffectiveAiList 含默认回退）
            if (w.cfg.type == L"ai" && ly >= 8.0f && ly <= 35.0f) {
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 14.0f;
                const float aiR = w.widthDip - rightSafeDip - 2.0f;
                if (lx >= aiR - 32.0f && lx <= aiR + 2.0f) {
                    if (m_callbacks.onOpenAiSettings) m_callbacks.onOpenAiSettings();
                    return 0;
                }
                if (lx >= aiR - 84.0f && lx <= aiR - 33.0f) {
                    const std::vector<AiQuotaStatusItem> list = BuildEffectiveAiList();
                    const int totalPages = std::max(1, static_cast<int>((list.size() + 2) / 3));
                    w.aiPage = (w.aiPage + 1) % totalPages;
                    RedrawWidget(w);
                    return 0;
                }
            }

            // 5. 快捷便签编辑态下「清空」与「完成」按钮，以及正文区点击直接定位文字光标
            if (w.cfg.type == L"note" && w.editingNote) {
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 14.0f;
                const float noteR = w.widthDip - rightSafeDip;
                if (ly >= 8.0f && ly <= 36.0f) {
                    if (lx >= noteR - 98.0f && lx <= noteR - 50.0f) {
                        m_quickNote.clear();
                        w.noteEdit.ResetToEnd(0);
                        w.caretVisible = true;
                        if (m_callbacks.onNoteChanged) m_callbacks.onNoteChanged(m_quickNote);
                        RedrawWidget(w);
                        return 0;
                    }
                    if (lx >= noteR - 49.0f && lx <= noteR + 2.0f) {
                        EndEditNote(w);
                        return 0;
                    }
                }
                if (ly >= 38.0f && ly <= w.heightDip - 8.0f) {
                    const float bodyRightSafeDip = (w.members.size() > 1) ? 16.0f : 14.0f;
                    IDWriteTextFormat* editFmt = w.noteEditFmt ? w.noteEditFmt.get() : w.bodyFmt.get();
                    if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                        const float layoutW = std::max(24.0f, (w.widthDip - bodyRightSafeDip - 16.0f) * m_dpiScale);
                        const float layoutH = std::max(24.0f, (w.heightDip - 52.0f) * m_dpiScale);
                        const float relX = std::max(0.0f, (lx - 16.0f) * m_dpiScale);
                        const float relY = std::max(0.0f, (ly - 40.0f) * m_dpiScale + w.noteEdit.scrollY);
                        const size_t idx = text_edit::HitTestCaretIndex(
                            m_gfx->DWriteFactory(), editFmt, m_quickNote, layoutW, layoutH, relX, relY, true);
                        w.noteEdit.caret = idx;
                        if ((GetKeyState(VK_SHIFT) & 0x8000) == 0) w.noteEdit.anchor = idx;
                        w.selectingNote = true;
                        SetCapture(w.hwnd);
                        w.caretVisible = true;
                        SetTimer(w.hwnd, kTimerNoteCaret, 500, nullptr);
                        RedrawWidget(w);
                    }
                    return 0;
                }
            }

            w.mouseDown = true;
            w.dragging = false;
            SetCapture(w.hwnd);
            GetCursorPos(&w.pressScreenPt);
            RECT wr{};
            GetWindowRect(w.hwnd, &wr);
            w.dragOffset = {w.pressScreenPt.x - wr.left, w.pressScreenPt.y - wr.top};
            return 0;
        }

        case WM_MOUSEMOVE:
            if (w.selectingNote && w.editingNote) {
                const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                const float bodyRightSafeDip = (w.members.size() > 1) ? 16.0f : 14.0f;
                IDWriteTextFormat* editFmt = w.noteEditFmt ? w.noteEditFmt.get() : w.bodyFmt.get();
                if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                    const float layoutW = std::max(24.0f, (w.widthDip - bodyRightSafeDip - 16.0f) * m_dpiScale);
                    const float layoutH = std::max(24.0f, (w.heightDip - 52.0f) * m_dpiScale);
                    const float relX = std::max(0.0f, (lx - 16.0f) * m_dpiScale);
                    const float relY = std::max(0.0f, (ly - 40.0f) * m_dpiScale + w.noteEdit.scrollY);
                    const size_t idx = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), editFmt, m_quickNote, layoutW, layoutH, relX, relY, true);
                    if (idx != w.noteEdit.caret) {
                        w.noteEdit.caret = idx;
                        w.caretVisible = true;
                        RedrawWidget(w);
                    }
                }
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return 0;
            }
            if (!w.mouseDown && w.cfg.type == L"note" && w.editingNote) {
                const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                SetCursor(LoadCursorW(nullptr, (ly >= 38.0f && ly <= w.heightDip - 8.0f) ? IDC_IBEAM : IDC_ARROW));
                return 0;
            }
            if (w.mouseDown) {
                POINT pt{};
                GetCursorPos(&pt);
                const int dx = pt.x - w.pressScreenPt.x;
                const int dy = pt.y - w.pressScreenPt.y;
                if (!w.dragging && (dx * dx + dy * dy >= 36)) {
                    w.dragging = true;
                    if (w.editingNote) EndEditNote(w);
                }
                if (w.dragging) {
                    const float padPx = w.glass.ShadowPadPx();
                    const float rawX = static_cast<float>(pt.x - w.dragOffset.x - m_monLeftPx + padPx) / m_dpiScale;
                    const float rawY = static_cast<float>(pt.y - w.dragOffset.y - m_monTopPx + padPx) / m_dpiScale;
                    const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;

                    // 若中心已落入另一小组件堆叠核心区则允许自由叠放合并，否则自动磁吸对齐兄弟边/网格并夹紧工作区！
                    const float cxDip = rawX + w.widthDip * 0.5f;
                    const float cyDip = rawY + w.heightDip * 0.5f;
                    bool overStackCore = false;
                    std::vector<widget_layout::WidgetRectDip> siblings;
                    siblings.reserve(m_instances.size());
                    for (const auto& other : m_instances) {
                        if (!other || other.get() == &w || !other->hwnd) continue;
                        siblings.push_back({other->cfg.id, other->cfg.x, other->cfg.y, other->widthDip, other->heightDip});
                        if (cxDip >= other->cfg.x + 18.0f && cxDip <= other->cfg.x + other->widthDip - 18.0f &&
                            cyDip >= other->cfg.y + 18.0f && cyDip <= other->cfg.y + other->heightDip - 18.0f) {
                            overStackCore = true;
                        }
                    }

                    const float wkL = static_cast<float>(m_workLeftPx - m_monLeftPx) / m_dpiScale;
                    const float wkT = static_cast<float>(m_workTopPx - m_monTopPx) / m_dpiScale;
                    const float wkR = static_cast<float>(m_workRightPx - m_monLeftPx) / m_dpiScale;
                    const float wkB = static_cast<float>(m_workBottomPx - m_monTopPx) / m_dpiScale;
                    const auto snapped = widget_layout::SnapWidgetDragPosition(
                        rawX, rawY, w.widthDip, w.heightDip, siblings, wkL, wkT, wkR, wkB, 16.0f, 11.0f, 16.0f,
                        altHeld || overStackCore);
                    const int dstLeft = m_monLeftPx + static_cast<int>(std::lround(snapped.x * m_dpiScale - padPx));
                    const int dstTop = m_monTopPx + static_cast<int>(std::lround(snapped.y * m_dpiScale - padPx));
                    SetWindowPos(w.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(w.hwnd), dstLeft, dstTop, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
                }
            } else if (w.cfg.type == L"clipboard" && m_clipboard) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 12.0f;
                int nextTab = -1;
                int nextIdx = -1;
                int nextAct = 0;
                if (ly >= 34.0f && ly <= 60.0f && lx >= 12.0f && lx <= w.widthDip - rightSafeDip) {
                    const float tabW = (w.widthDip - rightSafeDip - 12.0f - 15.0f) / 6.0f;
                    nextTab = std::clamp(static_cast<int>((lx - 12.0f) / (tabW + 3.0f)), 0, 5);
                } else if (ly >= 64.0f && ly <= w.heightDip - 10.0f && lx >= 12.0f &&
                           lx <= w.widthDip - rightSafeDip) {
                    const auto items = m_clipboard->Items(w.clipCategory);
                    const int row =
                        static_cast<int>(std::floor((ly - 64.0f + w.clipScrollDip) / kClipRowHeightDip));
                    if (row >= 0 && static_cast<size_t>(row) < items.size()) {
                        nextIdx = row;
                        const float actRight = w.widthDip - rightSafeDip - 4.0f;
                        if (lx >= actRight - 56.0f && lx <= actRight) {
                            const int ai = static_cast<int>((lx - (actRight - 56.0f)) / 19.0f);
                            nextAct = std::clamp(ai + 1, 1, 3);
                        }
                    }
                }
                SetCursor(LoadCursorW(nullptr, (nextTab >= 0 || nextIdx >= 0) ? IDC_HAND : IDC_ARROW));
                if (nextTab != w.clipHoverTab || nextIdx != w.clipHoverIdx || nextAct != w.clipHoverAction) {
                    w.clipHoverTab = nextTab;
                    w.clipHoverIdx = nextIdx;
                    w.clipHoverAction = nextAct;
                    RedrawWidget(w);
                }
            } else if (w.cfg.type == L"docs") {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 14.0f;
                const float docsR = w.widthDip - rightSafeDip;
                int nextBtn = 0;
                int nextIdx = -1;
                if (ly >= 9.0f && ly <= 34.0f) {
                    if (lx >= docsR - 100.0f && lx <= docsR - 54.0f) nextBtn = 1;
                    else if (lx >= docsR - 53.0f && lx <= docsR + 2.0f) nextBtn = 2;
                } else if (ly >= 38.0f && ly <= w.heightDip - 10.0f && lx >= 12.0f &&
                           lx <= w.widthDip - rightSafeDip) {
                    const int row =
                        static_cast<int>(std::floor((ly - 38.0f + w.docScrollDip) / kDocsRowHeightDip));
                    if (row >= 0 && static_cast<size_t>(row) < w.docEntries.size()) {
                        nextIdx = row;
                    }
                }
                SetCursor(LoadCursorW(nullptr, (nextBtn > 0 || nextIdx >= 0) ? IDC_HAND : IDC_ARROW));
                if (nextBtn != w.docHoverBtn || nextIdx != w.docHoverIdx) {
                    w.docHoverBtn = nextBtn;
                    w.docHoverIdx = nextIdx;
                    RedrawWidget(w);
                }
            }
            return 0;

        case WM_MOUSELEAVE:
            if (w.docHoverBtn != 0 || w.docHoverIdx != -1 || w.clipHoverTab != -1 ||
                w.clipHoverIdx != -1 || w.clipHoverAction != 0) {
                w.docHoverBtn = 0;
                w.docHoverIdx = -1;
                w.clipHoverTab = -1;
                w.clipHoverIdx = -1;
                w.clipHoverAction = 0;
                RedrawWidget(w);
            }
            return 0;

        case WM_CAPTURECHANGED: {
            if (w.selectingNote) {
                w.selectingNote = false;
            }
            const bool wasDragging = w.dragging;
            w.mouseDown = false;
            w.dragging = false;
            // 若拖拽小组件中途被其他窗口（如通知/设置窗）抢走捕获，同样提交当前新位置，杜绝后续增删小组件时位置回弹重置！
            if (wasDragging && w.hwnd && IsWindow(w.hwnd)) {
                RECT wr{};
                if (GetWindowRect(w.hwnd, &wr)) {
                    const float padPx = w.glass.ShadowPadPx();
                    const float rawX = static_cast<float>(wr.left - m_monLeftPx + padPx) / m_dpiScale;
                    const float rawY = static_cast<float>(wr.top - m_monTopPx + padPx) / m_dpiScale;
                    const float wkL = static_cast<float>(m_workLeftPx - m_monLeftPx) / m_dpiScale;
                    const float wkT = static_cast<float>(m_workTopPx - m_monTopPx) / m_dpiScale;
                    const float wkR = static_cast<float>(m_workRightPx - m_monLeftPx) / m_dpiScale;
                    const float wkB = static_cast<float>(m_workBottomPx - m_monTopPx) / m_dpiScale;
                    const auto snapped = widget_layout::SnapWidgetDragPosition(
                        rawX, rawY, w.widthDip, w.heightDip, {}, wkL, wkT, wkR, wkB, 16.0f, 11.0f, 16.0f, true);
                    w.cfg.x = snapped.x;
                    w.cfg.y = snapped.y;
                    for (auto& m : w.members) {
                        m.x = snapped.x;
                        m.y = snapped.y;
                        if (m_callbacks.onWidgetMoved) m_callbacks.onWidgetMoved(m.id, snapped.x, snapped.y);
                    }
                }
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (w.selectingNote) {
                w.selectingNote = false;
                if (GetCapture() == w.hwnd) ReleaseCapture();
                return 0;
            }
            if (w.mouseDown) {
                const bool wasDragging = w.dragging;
                w.mouseDown = false;
                w.dragging = false;
                if (GetCapture() == w.hwnd) ReleaseCapture();

                if (wasDragging) {
                    RECT wr{};
                    GetWindowRect(w.hwnd, &wr);
                    const POINT dropCenter{(wr.left + wr.right) / 2, (wr.top + wr.bottom) / 2};

                    // 检测是否拖拽释放到了另一个桌面小组件卡片上方 -> 自动合并为智能堆叠！
                    for (const auto& other : m_instances) {
                        if (!other || other.get() == &w || !other->hwnd) continue;
                        RECT orc{};
                        if (!GetWindowRect(other->hwnd, &orc)) continue;
                        const LONG inset = static_cast<LONG>(other->glass.ShadowPadPx()) + 16;
                        if (dropCenter.x >= orc.left + inset && dropCenter.x <= orc.right - inset &&
                            dropCenter.y >= orc.top + inset && dropCenter.y <= orc.bottom - inset) {
                            if (m_callbacks.onWidgetsStacked) {
                                const std::wstring srcId = w.cfg.id;
                                const std::wstring dstId = other->cfg.id;
                                m_callbacks.onWidgetsStacked(srcId, dstId);
                            }
                            return 0;
                        }
                    }

                    const float padPx = w.glass.ShadowPadPx();
                    const float rawX =
                        static_cast<float>(wr.left - m_monLeftPx + padPx) / m_dpiScale;
                    const float rawY =
                        static_cast<float>(wr.top - m_monTopPx + padPx) / m_dpiScale;
                    std::vector<widget_layout::WidgetRectDip> siblings;
                    for (const auto& other : m_instances) {
                        if (!other || other.get() == &w || !other->hwnd) continue;
                        siblings.push_back({other->cfg.id, other->cfg.x, other->cfg.y, other->widthDip, other->heightDip});
                    }
                    const float wkL = static_cast<float>(m_workLeftPx - m_monLeftPx) / m_dpiScale;
                    const float wkT = static_cast<float>(m_workTopPx - m_monTopPx) / m_dpiScale;
                    const float wkR = static_cast<float>(m_workRightPx - m_monLeftPx) / m_dpiScale;
                    const float wkB = static_cast<float>(m_workBottomPx - m_monTopPx) / m_dpiScale;
                    const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
                    const auto snapped = widget_layout::SnapWidgetDragPosition(
                        rawX, rawY, w.widthDip, w.heightDip, siblings, wkL, wkT, wkR, wkB, 16.0f, 11.0f, 16.0f,
                        altHeld);
                    const float xDip = snapped.x;
                    const float yDip = snapped.y;
                    SetWindowPos(w.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(w.hwnd),
                                 m_monLeftPx + static_cast<int>(std::lround(xDip * m_dpiScale - padPx)),
                                 m_monTopPx + static_cast<int>(std::lround(yDip * m_dpiScale - padPx)), 0, 0,
                                 SWP_NOSIZE | SWP_NOACTIVATE);
                    w.cfg.x = xDip;
                    w.cfg.y = yDip;
                    for (auto& m : w.members) {
                        m.x = xDip;
                        m.y = yDip;
                        if (m_callbacks.onWidgetMoved) m_callbacks.onWidgetMoved(m.id, xDip, yDip);
                    }
                } else if (w.cfg.type == L"weather" && m_weather) {
                    const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                    const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                    // 单击顶栏城市/切换城市区域弹出内联搜索框，单击主体区域立即刷新天气
                    if (ly >= 6.0f && ly <= 36.0f) {
                        BeginEditWeatherCity(w);
                    } else if (w.editingWeatherCity) {
                        EndEditWeatherCity(w, true);
                    } else {
                        m_weather->RequestRefresh(m_weatherCity, true);
                        RedrawWidget(w);
                    }
                } else if (w.cfg.type == L"battery") {
                    const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                    const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 12.0f;
                    const float psBtnR = w.widthDip - rightSafeDip - 2.0f;
                    const float psBtnL = psBtnR - 66.0f;
                    if (lx >= psBtnL && lx <= psBtnR + 4.0f && ly >= 16.0f && ly <= 52.0f) {
                        SystemAudio::SetPowerSaverEnabled(!m_battery.powerSaver);
                        // BUG-P1-12：刷新全部电池小组件实例并保持与菜单栏/控制中心三端同步
                        RefreshBatteryWidgets();
                        if (m_callbacks.onBatteryPowerSaverToggled) m_callbacks.onBatteryPowerSaverToggled();
                    }
                } else if (w.cfg.type == L"clipboard" && m_clipboard) {
                    const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                    const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 12.0f;
                    if (ly >= 64.0f && ly <= w.heightDip - 10.0f && lx >= 12.0f &&
                        lx <= w.widthDip - rightSafeDip) {
                        const auto items = m_clipboard->Items(w.clipCategory);
                        const int row =
                            static_cast<int>(std::floor((ly - 64.0f + w.clipScrollDip) / kClipRowHeightDip));
                        if (row >= 0 && static_cast<size_t>(row) < items.size()) {
                            const auto& it = items[row];
                            const float actRight = w.widthDip - rightSafeDip - 4.0f;
                            if (lx >= actRight - 56.0f && lx <= actRight) {
                                const int ai = std::clamp(static_cast<int>((lx - (actRight - 56.0f)) / 19.0f), 0, 2);
                                if (ai == 0) {
                                    m_clipboard->TogglePin(it.id);
                                } else if (ai == 1) {
                                    m_clipboard->OpenItem(it.id);
                                } else {
                                    w.clipThumbGpu.erase(it.id);
                                    m_clipboard->RemoveItem(it.id);
                                    RefreshClipboardWidgets();
                                    return 0;
                                }
                            } else {
                                if (m_clipboard->CopyItemToClipboard(it.id)) {
                                    w.clipJustCopiedId = it.id;
                                    w.clipJustCopiedUntilMs = GetTickCount64() + 1600;
                                }
                            }
                            RedrawWidget(w);
                        }
                    }
                } else if (w.cfg.type == L"docs") {
                    const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                    const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float rightSafeDip = (w.members.size() > 1) ? 18.0f : 12.0f;
                    if (ly >= 38.0f && ly <= w.heightDip - 10.0f && lx >= 12.0f &&
                        lx <= w.widthDip - rightSafeDip) {
                        const int row =
                            static_cast<int>(std::floor((ly - 38.0f + w.docScrollDip) / kDocsRowHeightDip));
                        if (row >= 0 && static_cast<size_t>(row) < w.docEntries.size()) {
                            Launcher::Launch(w.docEntries[row].fullPath);
                        }
                    }
                } else if (w.cfg.type == L"note") {
                    const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                    const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                    BeginEditNote(w);
                    if (ly >= 38.0f && ly <= w.heightDip - 8.0f && w.noteEditFmt && m_gfx && m_gfx->DWriteFactory()) {
                        const float bodyRightSafeDip = (w.members.size() > 1) ? 16.0f : 14.0f;
                        const float layoutW = std::max(24.0f, (w.widthDip - bodyRightSafeDip - 16.0f) * m_dpiScale);
                        const float layoutH = std::max(24.0f, (w.heightDip - 52.0f) * m_dpiScale);
                        const float relX = std::max(0.0f, (lx - 16.0f) * m_dpiScale);
                        const float relY = std::max(0.0f, (ly - 40.0f) * m_dpiScale + w.noteEdit.scrollY);
                        const size_t idx = text_edit::HitTestCaretIndex(
                            m_gfx->DWriteFactory(), w.noteEditFmt.get(), m_quickNote, layoutW, layoutH, relX, relY, true);
                        w.noteEdit.caret = idx;
                        w.noteEdit.anchor = idx;
                        RedrawWidget(w);
                    }
                } else if (w.cfg.type == L"aviation") {
                    const float padDip = w.glass.ShadowPadPx() / m_dpiScale;
                    const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                    const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                    const int kDotToPage[4] = {1, 3, 2, 0};
                    // 1. 点击左下 4 颗分页圆点
                    if (ly >= 274.0f && ly <= 296.0f && lx >= 72.0f && lx <= 146.0f) {
                        const int di = std::clamp(static_cast<int>(std::lround((lx - 84.0f) / 15.0f)), 0, 3);
                        w.aviationPage = kDotToPage[di];
                        RedrawWidget(w);
                    } else if (lx >= 204.0f && ly >= 166.0f && ly <= 292.0f) {
                        // 2. 点击右侧 4 条指标进度行立即切换对应主仪表盘视图
                        const int ri = std::clamp(static_cast<int>((ly - 169.0f) / 30.0f), 0, 3);
                        w.aviationPage = kDotToPage[ri];
                        RedrawWidget(w);
                    }
                } else if (w.cfg.type == L"music" && m_callbacks.onOpenMusicPlayer) {
                    m_callbacks.onOpenMusicPlayer();
                }
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
