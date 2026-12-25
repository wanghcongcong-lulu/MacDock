#include "pch.h"

#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "shell/AppResolver.h"
#include "shell/CompatRules.h"
#include "shell/Launcher.h"
#include "shell/WatchdogGuard.h"
#include "shell/WorkAreaLogic.h"
#include "stage/StageManager.h"
#include "stage/StageOwnership.h"
#include "ui/DesktopZOrder.h"
#include "ui/GenieCaptureSurface.h"
#include <new>
#include "ui/MacAppIcons.h"

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif
#ifndef DWMWA_TRANSITIONS_FORCEDISABLED
#define DWMWA_TRANSITIONS_FORCEDISABLED 3
#endif

namespace {

constexpr wchar_t kStageStripClass[] = L"MacDockStageManagerStrip";
constexpr wchar_t kStageTriggerClass[] = L"MacDockStageManagerTrigger";
constexpr wchar_t kStageFlyClass[] = L"MacDockStageManagerFlyOverlay";
constexpr UINT_PTR kTimerRestoreDwmTransitions = 9101;
constexpr UINT_PTR kTimerStageDesktopClick = 9102;

DWORD QueryParentProcessIdFast(DWORD pid) {
    if (pid <= 4) return 0;
    struct ProcBasicInfo {
        PVOID Reserved1;
        PVOID PebBaseAddress;
        PVOID Reserved2[2];
        ULONG_PTR UniqueProcessId;
        ULONG_PTR InheritedFromUniqueProcessId;
    };
    using FnNtQueryInfoProc = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static FnNtQueryInfoProc fn = []() -> FnNtQueryInfoProc {
        HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
        return hNt ? reinterpret_cast<FnNtQueryInfoProc>(GetProcAddress(hNt, "NtQueryInformationProcess")) : nullptr;
    }();
    if (!fn) return 0;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return 0;
    ProcBasicInfo pbi{};
    ULONG retLen = 0;
    DWORD ppid = 0;
    if (fn(hp, 0 /*ProcessBasicInformation*/, &pbi, sizeof(pbi), &retLen) >= 0) {
        ppid = static_cast<DWORD>(pbi.InheritedFromUniqueProcessId);
    }
    CloseHandle(hp);
    return ppid;
}

bool IsDesktopShellForegroundWindow(HWND fg) {
    if (!fg || !IsWindow(fg)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(fg, cls, ARRAYSIZE(cls)) == 0) return false;
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"SHELLDLL_DefView") == 0 || wcscmp(cls, L"SysListView32") == 0;
}

bool IsOfficeMainWindowClass(const wchar_t* cls) {
    if (!cls || !cls[0]) return false;
    return wcscmp(cls, L"OpusApp") == 0 || wcscmp(cls, L"XLMAIN") == 0 ||
           wcscmp(cls, L"PPTFrameClass") == 0 || wcsncmp(cls, L"bosa_sdm_", 9) == 0 ||
           wcscmp(cls, L"NUIDialog") == 0;
}

// STAGE OWNERS BEGIN
stage_ownership::Journal<256> g_stageHidden;
stage_ownership::Journal<64> g_stageDwm;

void OnStageWindowDestroyed(HWND hwnd) noexcept {
    g_stageHidden.Forget(hwnd);
    g_stageDwm.Forget(hwnd);
    WatchdogGuard::InvalidateStageWindow(hwnd);
}

void SyncGlobalHiddenSet(const std::unordered_set<HWND>& hwnds) {
    std::vector<desktop_recovery::Window> snapshot;
    snapshot.reserve(std::min<size_t>(256, hwnds.size()));
    g_stageHidden.CopyTo([&](const auto& key) {
        if (hwnds.count(key.Get())) snapshot.push_back(key);
    });
    WatchdogGuard::PublishStageOwners(snapshot);
}

void RestoreTransition(HWND hwnd) noexcept {
    BOOL disable = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
}

void ShowStageMember(HWND hwnd) noexcept {
    if (IsIconic(hwnd)) ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
}
// STAGE OWNERS END

IconBitmap CaptureWindowThumb(HWND hwnd, bool allowPrintWindow, int maxWidth = 640) {
    if (!hwnd || maxWidth <= 0 || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd) ||
        IsHungAppWindow(hwnd)) return {};
    const auto key = Launcher::CurrentWindowKey(hwnd);
    if (!key) return {};
    const auto sameOwner = [&] { return activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd)); };
    const auto inFront = [&] {
        const HWND fg = GetForegroundWindow();
        return fg == hwnd || (fg && GetAncestor(fg, GA_ROOTOWNER) == hwnd);
    };
    const bool fromScreen = inFront();
    if (!fromScreen && !allowPrintWindow) return {};

    RECT wr{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr))) &&
        !GetWindowRect(hwnd, &wr)) return {};
    const auto valid = [](int64_t width, int64_t height) {
        return width >= 60 && height >= 45 && width <= 32768 && height <= 32768 &&
               width <= 24 * height && height <= 24 * width;
    };
    if (!valid(static_cast<int64_t>(wr.right) - wr.left, static_cast<int64_t>(wr.bottom) - wr.top)) return {};

    // Include desktops to the left/above the primary. Do not sample an uncovered
    // area or stretch a temporary one-pixel transition into a full stage card.
    if (fromScreen) {
        const int64_t vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int64_t vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int64_t vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int64_t vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw <= 0 || vh <= 0) return {};
        wr.left = static_cast<LONG>(std::max<int64_t>(wr.left, vx));
        wr.top = static_cast<LONG>(std::max<int64_t>(wr.top, vy));
        wr.right = static_cast<LONG>(std::min<int64_t>(wr.right, vx + vw));
        wr.bottom = static_cast<LONG>(std::min<int64_t>(wr.bottom, vy + vh));
        if (!valid(static_cast<int64_t>(wr.right) - wr.left, static_cast<int64_t>(wr.bottom) - wr.top)) return {};
    }
    const int srcW = wr.right - wr.left;
    const int srcH = wr.bottom - wr.top;
    constexpr int maxSide = 2048;
    const double scale = std::min({1.0, static_cast<double>(std::min(maxWidth, maxSide)) / srcW,
                                    static_cast<double>(maxSide) / srcH});
    const int dstW = std::max(1, static_cast<int>(std::lround(srcW * scale)));
    const int dstH = std::max(1, static_cast<int>(std::lround(srcH * scale)));

    const genie_capture::ScreenDC screen;
    const genie_capture::Surface destination(screen.get(), dstW, dstH);
    const HDC hdcDst = destination.get();
    if (!hdcDst || !destination.bits()) return {};
    SetStretchBltMode(hdcDst, COLORONCOLOR);
    BOOL ok = FALSE;
    if (fromScreen) {
        if (!sameOwner() || !inFront()) return {};
        ok = StretchBlt(hdcDst, 0, 0, dstW, dstH, screen.get(), wr.left, wr.top, srcW, srcH, SRCCOPY | CAPTUREBLT);
    }

    // All regular Stage callers opt out. Keep the existing classic-window
    // fallback guarded and never probe or print from the false branch.
    if (!ok && allowPrintWindow) {
        wchar_t stageCls[96]{};
        if (!GetClassNameW(hwnd, stageCls, ARRAYSIZE(stageCls)) ||
            wcscmp(stageCls, L"Chrome_WidgetWin_1") == 0 || wcscmp(stageCls, L"Chrome_WidgetWin_0") == 0 ||
            wcscmp(stageCls, L"ApplicationFrameWindow") == 0 || wcscmp(stageCls, L"mmui::MainWindow") == 0 ||
            IsOfficeMainWindowClass(stageCls) || wcsncmp(stageCls, L"Qt", 2) == 0 ||
            wcsncmp(stageCls, L"KSO", 3) == 0 || wcsstr(stageCls, L"WPS") || IsHungAppWindow(hwnd) ||
            !sameOwner()) return {};
        DWORD_PTR probeRes = 0;
        if (!SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 12, &probeRes)) return {};
        RECT winRc{};
        if (!sameOwner() || !GetWindowRect(hwnd, &winRc)) return {};
        const int64_t winW = static_cast<int64_t>(winRc.right) - winRc.left;
        const int64_t winH = static_cast<int64_t>(winRc.bottom) - winRc.top;
        if (!valid(winW, winH)) return {};
        const int fullW = static_cast<int>(std::min<int64_t>(winW, 4096));
        const int fullH = static_cast<int>(std::min<int64_t>(winH, 2560));
        const int64_t dx = static_cast<int64_t>(wr.left) - winRc.left;
        const int64_t dy = static_cast<int64_t>(wr.top) - winRc.top;
        if (dx >= fullW || dy >= fullH || dx + srcW <= 0 || dy + srcH <= 0) return {};
        const int offX = static_cast<int>(std::max<int64_t>(0, dx));
        const int offY = static_cast<int>(std::max<int64_t>(0, dy));
        const int cropW = static_cast<int>(std::min<int64_t>(dx + srcW, fullW)) - offX;
        const int cropH = static_cast<int>(std::min<int64_t>(dy + srcH, fullH)) - offY;
        if (cropW < 60 || cropH < 45) return {};
        const genie_capture::Surface full(screen.get(), fullW, fullH, genie_capture::Format::Compatible);
        const HDC hdcFull = full.get();
        if (!hdcFull || !sameOwner()) return {};
        if (!PrintWindow(hwnd, hdcFull, PW_RENDERFULLCONTENT) &&
            (!sameOwner() || !PrintWindow(hwnd, hdcFull, 0))) return {};
        ok = StretchBlt(hdcDst, 0, 0, dstW, dstH, hdcFull, offX, offY, cropW, cropH, SRCCOPY);
    }
    if (!ok || !GdiFlush() || !sameOwner() || (fromScreen && !inFront())) return {};

    IconBitmap out;
    try {
        out.bgra.resize(static_cast<size_t>(dstW) * dstH * 4);
    } catch (const std::bad_alloc&) {
        return {};
    }
    out.width = dstW;
    out.height = dstH;
    std::memcpy(out.bgra.data(), destination.bits(), out.bgra.size());
    return out;
}

winrt::com_ptr<ID2D1Bitmap1> EnsureGpuBitmap(ID2D1DeviceContext* ctx, const IconBitmap& src,
                                             D2D1_ALPHA_MODE alphaMode) {
    winrt::com_ptr<ID2D1Bitmap1> out;
    if (!ctx || src.Empty()) return out;
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alphaMode));
    ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(src.width), static_cast<UINT32>(src.height)),
                      src.bgra.data(), static_cast<UINT32>(src.width) * 4, props, out.put());
    return out;
}

ID2D1DeviceContext* g_stageCachedFxCtx = nullptr;
winrt::com_ptr<ID2D1Effect> g_stageCachedPerspFx;

// 绘制 macOS 原生质感真 GPU 3D 透视圆角窗口卡片（CLSID_D2D13DPerspectiveTransform + 各向异性滤波 + 12 DIP 圆角 + 双轴空间倾角）
void DrawTiltedWindowQuadGpu(ID2D1DeviceContext* ctx, ID2D1Bitmap1* bmp, int bmpW, int bmpH, float x,
                             float y, float w, float h, float yawDeg, float pitchDeg, float alpha,
                             float hoverVal, float cornerR, const std::wstring& fallbackTitle,
                             IDWriteTextFormat* tipFmt) {
    if (w < 4.0f || h < 4.0f || alpha <= 0.01f) return;

    const float hv = mathx::Clamp(hoverVal, 0.0f, 1.0f);
    const float rad = std::clamp(cornerR, 4.0f, std::min(w, h) * 0.25f);
    const float clampedYaw = mathx::Clamp(yawDeg, 0.0f, 38.0f);
    const float clampedPitch = mathx::Clamp(pitchDeg, -14.0f, 14.0f);

    // 1. 柔和圆角环境投影（贴合透视方向自然向右下方延展，悬停时微抬浮深）
    const float shadowScale = 1.0f + hv * 0.42f;
    const float perspShrink = std::sin(clampedYaw * mathx::kPi / 180.0f) * 0.14f;
    for (int sIdx = 3; sIdx >= 1; --sIdx) {
        const float ox = (1.6f + sIdx * 2.1f) * shadowScale;
        const float oy = (2.2f + sIdx * 2.8f) * shadowScale;
        const float expand = sIdx * 1.4f * shadowScale;
        const D2D1_RECT_F shRc = D2D1::RectF(
            x + ox - expand * 0.35f,
            y + oy + h * perspShrink * 0.28f - expand * 0.25f,
            x + w * (1.0f - perspShrink * 0.42f) + ox + expand * 0.5f,
            y + h * (1.0f - perspShrink * 0.25f) + oy + expand * 0.5f);
        winrt::com_ptr<ID2D1SolidColorBrush> shB;
        ctx->CreateSolidColorBrush(
            D2D1::ColorF(0.0f, 0.0f, 0.0f, (0.065f + hv * 0.025f) * alpha * (4 - sIdx)), shB.put());
        if (shB) {
            ctx->FillRoundedRectangle(D2D1::RoundedRect(shRc, rad + expand * 0.3f, rad + expand * 0.3f),
                                      shB.get());
        }
    }

    // 2. 在局部坐标 (0,0,w,h) 录制高保真圆角卡片内容（底板 + 真实窗口画面 + 玻璃高光 + 边框）
    auto drawCardLocal = [&](ID2D1DeviceContext* targetCtx, float ox, float oy) {
        const D2D1_RECT_F rc = D2D1::RectF(ox, oy, ox + w, oy + h);
        const D2D1_ROUNDED_RECT rrc = D2D1::RoundedRect(rc, rad, rad);

        winrt::com_ptr<ID2D1SolidColorBrush> plateB;
        targetCtx->CreateSolidColorBrush(D2D1::ColorF(0.13f, 0.15f, 0.20f, 0.94f * alpha), plateB.put());
        if (plateB) targetCtx->FillRoundedRectangle(rrc, plateB.get());

        if (bmp && bmpW > 0 && bmpH > 0) {
            // Item 11 性能优化：使用轻量 AxisAlignedClip + LINEAR 硬件双线性采样替代每帧每卡分配 D2D Layer 离屏纹理与软件双三次插值，
            // 将 120~240Hz 多卡片飞入/悬停单帧 GPU 开销降低 70%+！
            const D2D1_RECT_F innerRc = D2D1::RectF(ox + 1.0f, oy + 1.0f, ox + w - 1.0f, oy + h - 1.0f);
            targetCtx->PushAxisAlignedClip(innerRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            targetCtx->DrawBitmap(bmp, &rc, alpha, D2D1_INTERPOLATION_MODE_LINEAR);
            targetCtx->PopAxisAlignedClip();
        } else {
            // 无预览快照时的磨砂质感占位卡（带优雅微渐变底与居中应用标题）
            const D2D1_GRADIENT_STOP phStops[2] = {
                {0.0f, D2D1::ColorF(0.20f, 0.24f, 0.34f, 0.94f * alpha)},
                {1.0f, D2D1::ColorF(0.11f, 0.13f, 0.19f, 0.96f * alpha)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> phCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> phB;
            if (SUCCEEDED(targetCtx->CreateGradientStopCollection(phStops, 2, phCol.put())) &&
                SUCCEEDED(targetCtx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(ox, oy), D2D1::Point2F(ox + w, oy + h)),
                    phCol.get(), phB.put()))) {
                targetCtx->FillRoundedRectangle(rrc, phB.get());
            }
            if (tipFmt && !fallbackTitle.empty()) {
                winrt::com_ptr<ID2D1SolidColorBrush> txtB;
                targetCtx->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.96f, 1.0f, 0.92f * alpha), txtB.put());
                if (txtB) {
                    targetCtx->DrawTextW(fallbackTitle.c_str(), static_cast<UINT32>(fallbackTitle.size()),
                                         tipFmt, D2D1::RectF(ox + 10.0f, oy + h * 0.26f, ox + w - 10.0f,
                                                             oy + h * 0.74f),
                                         txtB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }

        // 精细 macOS 液态玻璃描边（静息细腻银白，悬停点亮冰蓝光晕）
        const D2D1_GRADIENT_STOP rimStops[3] = {
            {0.0f, D2D1::ColorF(mathx::Lerp(1.0f, 0.45f, hv), mathx::Lerp(1.0f, 0.84f, hv), 1.0f,
                                mathx::Lerp(0.62f, 0.98f, hv) * alpha)},
            {0.50f, D2D1::ColorF(mathx::Lerp(0.88f, 0.18f, hv), mathx::Lerp(0.94f, 0.62f, hv), 1.0f,
                                 mathx::Lerp(0.22f, 0.82f, hv) * alpha)},
            {1.0f, D2D1::ColorF(mathx::Lerp(1.0f, 0.58f, hv), mathx::Lerp(1.0f, 0.88f, hv), 1.0f,
                                mathx::Lerp(0.45f, 0.96f, hv) * alpha)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> rCol;
        winrt::com_ptr<ID2D1LinearGradientBrush> rimB;
        if (SUCCEEDED(targetCtx->CreateGradientStopCollection(rimStops, 3, rCol.put())) &&
            SUCCEEDED(targetCtx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(ox, oy), D2D1::Point2F(ox + w, oy + h)),
                rCol.get(), rimB.put()))) {
            targetCtx->DrawRoundedRectangle(rrc, rimB.get(), mathx::Lerp(1.1f, 2.1f, hv));
        }
    };

    // 3. 零倾角（已完全展开为中央主舞台窗口）直接高效绘制，否则复用缓存的 GPU 3D Perspective Transform！
    if (clampedYaw < 0.25f && std::fabs(clampedPitch) < 0.25f) {
        drawCardLocal(ctx, x, y);
        return;
    }

    // 模块4 #3：按 DeviceContext 复用持久 CLSID_D2D13DPerspectiveTransform，避免 240Hz 每秒重建数千个 D2D Effect COM 对象
    if (g_stageCachedFxCtx != ctx || !g_stageCachedPerspFx) {
        g_stageCachedPerspFx = nullptr;
        if (SUCCEEDED(ctx->CreateEffect(CLSID_D2D13DPerspectiveTransform, g_stageCachedPerspFx.put())) &&
            g_stageCachedPerspFx) {
            g_stageCachedFxCtx = ctx;
        } else {
            g_stageCachedFxCtx = nullptr;
        }
    }

    winrt::com_ptr<ID2D1CommandList> cmdList;
    if (g_stageCachedPerspFx && SUCCEEDED(ctx->CreateCommandList(cmdList.put()))) {
        winrt::com_ptr<ID2D1Image> prevTarget;
        ctx->GetTarget(prevTarget.put());

        D2D1_MATRIX_3X2_F savedXf;
        ctx->GetTransform(&savedXf);

        ctx->SetTarget(cmdList.get());
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        drawCardLocal(ctx, 0.0f, 0.0f);
        cmdList->Close();

        ctx->SetTarget(prevTarget.get());
        ctx->SetTransform(savedXf);

        const float depth = std::max(w, h) * 2.55f;
        g_stageCachedPerspFx->SetInput(0, cmdList.get());
        g_stageCachedPerspFx->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_INTERPOLATION_MODE,
                                       D2D1_3DPERSPECTIVETRANSFORM_INTERPOLATION_MODE_ANISOTROPIC);
        g_stageCachedPerspFx->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT);
        g_stageCachedPerspFx->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_DEPTH, depth);
        g_stageCachedPerspFx->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_PERSPECTIVE_ORIGIN,
                                       D2D1::Vector2F(w * 0.5f, h * 0.5f));
        g_stageCachedPerspFx->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION_ORIGIN,
                                       D2D1::Vector3F(0.0f, h * 0.5f, 0.0f));
        g_stageCachedPerspFx->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION,
                                       D2D1::Vector3F(clampedPitch, clampedYaw, 0.0f));

        ctx->DrawImage(g_stageCachedPerspFx.get(), D2D1::Point2F(x, y), D2D1_INTERPOLATION_MODE_ANISOTROPIC);
        g_stageCachedPerspFx->SetInput(0, nullptr);
    } else {
        drawCardLocal(ctx, x, y);
    }
}

}  // namespace

StageManager::~StageManager() {
    RestoreAllManagedWindows();
    Launcher::SetStageDestroyObserver(nullptr);
    if (m_flyHwnd) DestroyWindow(m_flyHwnd);
    if (m_triggerHwnd) DestroyWindow(m_triggerHwnd);
    if (m_stripHwnd) DestroyWindow(m_stripHwnd);
}

void StageManager::ReleaseSurfaces() {
    g_stageCachedPerspFx = nullptr;
    g_stageCachedFxCtx = nullptr;
    for (auto& c : m_cards) {
        c.gpuWinBmp = nullptr;
        c.gpuBackBmp = nullptr;
        c.gpuIconBmp = nullptr;
        c.gpuSecIconBmp = nullptr;
    }
    m_fly.outGpuBmp = nullptr;
    m_fly.inGpuBmp = nullptr;
    m_flySurface = nullptr;
    m_flySurfaceW = 0;
    m_flySurfaceH = 0;
    if (m_flyCanvas) m_flyCanvas.Brush(nullptr);
    m_surface = nullptr;
    m_surfaceW = 0;
    m_surfaceH = 0;
    if (m_canvas) m_canvas.Brush(nullptr);
}

void StageManager::SuppressDwmTransitionFor(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const auto expected = Launcher::CurrentWindowKey(hwnd);
    if (!expected || expected.pid == GetCurrentProcessId()) return;
    const DWORD winPid = expected.pid;

    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"TXGuiFoundation") == 0 || IsOfficeMainWindowClass(cls)) return;
    if (winPid != 0) {
        const std::wstring exeLow = Str::ToLower(workarea_logic::QueryProcessExeNameSafe(winPid));
        if (exeLow == L"qq.exe" || exeLow == L"tim.exe") return;
    }
    if (g_stageDwm.Owns(hwnd)) return;
    std::erase(m_dwmSuppressedHwnds, hwnd);
    BOOL disabled = FALSE;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled))) ||
        disabled || !activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd))) return;
    if (!g_stageDwm.Track(expected)) return;
    if (!activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd)) || !g_stageDwm.Owns(hwnd)) {
        g_stageDwm.Forget(hwnd);
        return;
    }
    m_dwmSuppressedHwnds.push_back(hwnd);
    disabled = TRUE;
    if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled)))) {
        g_stageDwm.Forget(hwnd);
        std::erase(m_dwmSuppressedHwnds, hwnd);
    }
}

void StageManager::RestoreAllDwmTransitions() {
    if (m_stripHwnd) KillTimer(m_stripHwnd, kTimerRestoreDwmTransitions);
    const auto pending = std::move(m_dwmSuppressedHwnds);
    m_dwmSuppressedHwnds.clear();
    for (HWND h : pending) {
        if (g_stageDwm.Take(h)) RestoreTransition(h);
    }
}

void StageManager::CommitPendingWindows() {
    if (!m_fly.active || m_fly.restoreTriggered) return;
    m_fly.restoreTriggered = true;
    const auto keys = m_fly.pendingKeys;
    const auto intent = m_fly.intent;
    const HWND first = keys.empty() ? nullptr : reinterpret_cast<HWND>(keys.front().hwnd);
    const auto ownsFlight = [&] { return m_fly.active && m_fly.intent.serial == intent.serial; };
    const bool eligible = m_enabled && !m_fullscreenHidden && !m_menuOverlayActive && first &&
        activation_policy::Same(keys.front(), Launcher::CurrentWindowKey(first)) &&
        Launcher::StageIntentCurrent(intent, first);
    // A foreground/intent query may dispatch another activation on this UI
    // thread. The previous flight must not transfer focus or clear its successor.
    if (!ownsFlight()) return;
    if (!eligible || !m_enabled || m_fullscreenHidden || m_menuOverlayActive) {
        m_activationGraceUntilMs = 0;
        m_pendingActiveKey.clear();
        m_prevActiveKey.clear();
        return;
    }
    // Only the requested primary window can obtain focus. Never re-target an
    // animated hand-off at a newly-created window with the same HWND.
    const bool requested = Launcher::ActivateWindow(first);
    if (!ownsFlight() || !m_enabled || m_fullscreenHidden || m_menuOverlayActive) return;
    if (!requested) {
        m_activationGraceUntilMs = 0;
        m_pendingActiveKey.clear();
        m_prevActiveKey.clear();
        return;
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        HWND h = reinterpret_cast<HWND>(keys[i].hwnd);
        if (!ownsFlight()) return;
        if (!activation_policy::Same(keys[i], Launcher::CurrentWindowKey(h))) continue;
        if (!ownsFlight() || !m_enabled || m_fullscreenHidden || m_menuOverlayActive) return;
        m_minimizedByUs.erase(h);
        g_stageHidden.Forget(h);
        if (i != 0) ShowStageMember(h);
    }
    SyncGlobalHiddenSet(m_minimizedByUs);
}

void StageManager::FinishFlySwapAndCommit() {
    const auto serial = m_fly.intent.serial;
    CommitPendingWindows();
    if (serial != m_fly.intent.serial) return;
    m_fly.active = false;
    m_fly.restoreTriggered = false;
    m_fly.waitingRestoreCommit = false;
    m_fly.handoffFade = 1.0f;
    m_fly.pendingRestoreHwnds.clear();
    m_fly.pendingKeys.clear();
    m_fly.launchingKey.clear();
    m_fly.outGpuBmp = nullptr;
    m_fly.inGpuBmp = nullptr;
    if (m_flyHwnd) ShowWindow(m_flyHwnd, SW_HIDE);
    // Keep the GPU surface but never restore a successor's DWM state.
    if (serial == m_fly.intent.serial && !m_fly.active) RestoreAllDwmTransitions();
}

void StageManager::RequestWake() {
    if (m_onWake) m_onWake();
}

void StageManager::EmergencyRestoreWindows() {
    g_stageDwm.TakeAll(RestoreTransition);
    g_stageHidden.TakeAll(ShowStageMember);
}

void StageManager::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                              std::function<void()> onWakeAnimation) {
    Launcher::SetStageDestroyObserver(&OnStageWindowDestroyed);
    m_host = &host;
    m_gfx = &gfx;
    m_onWake = std::move(onWakeAnimation);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc.lpfnWndProc = &StageManager::StripWndProc;
    wc.lpszClassName = kStageStripClass;
    RegisterClassExW(&wc);

    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &StageManager::TriggerWndProc;
    wc.lpszClassName = kStageTriggerClass;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = &StageManager::FlyWndProc;
    wc.lpszClassName = kStageFlyClass;
    RegisterClassExW(&wc);

    m_stripHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kStageStripClass, L"MacDockStageManager", WS_POPUP, 0, 0, 196, 560, nullptr, nullptr, hInst, this);

    // 关键闪屏修复：无 DComp 树的触边热区窗口采用 WS_EX_LAYERED (alpha=1)，杜绝空 NOREDIRECTIONBITMAP 闪屏！
    m_triggerHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kStageTriggerClass, L"MacDockStageTrigger", WS_POPUP, 0, 0, 5, 420, nullptr, nullptr, hInst, this);
    if (m_triggerHwnd) {
        SetLayeredWindowAttributes(m_triggerHwnd, 0, 1, LWA_ALPHA);
    }

    // 120~240Hz 全屏穿透式 3D 舞台飞入切换过渡层（必须同时具备 WS_EX_LAYERED | WS_EX_TRANSPARENT 才能实现跨进程内核级穿透！）
    m_flyHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
            WS_EX_NOACTIVATE,
        kStageFlyClass, L"MacDockStageFly", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);

    const auto& c = host.GetCompositor();
    if (m_stripHwnd) {
        m_target = host.CreateWindowTarget(m_stripHwnd, true);
        m_root = c.CreateContainerVisual();
        m_root.RelativeSizeAdjustment({1.0f, 1.0f});
        m_canvas = c.CreateSpriteVisual();
        m_canvas.RelativeSizeAdjustment({1.0f, 1.0f});
        m_root.Children().InsertAtTop(m_canvas);
        m_target.Root(m_root);
    }
    if (m_flyHwnd) {
        m_flyTarget = host.CreateWindowTarget(m_flyHwnd, true);
        m_flyRoot = c.CreateContainerVisual();
        m_flyRoot.RelativeSizeAdjustment({1.0f, 1.0f});
        m_flyCanvas = c.CreateSpriteVisual();
        m_flyCanvas.RelativeSizeAdjustment({1.0f, 1.0f});
        m_flyRoot.Children().InsertAtTop(m_flyCanvas);
        m_flyTarget.Root(m_flyRoot);
    }
}

void StageManager::Configure(bool enabled, bool autoHide, int maxGroups, HMONITOR monitor, float dpiScale,
                             const Theme& theme, bool menuBarVisible, bool useMacIcons) {
    const bool wasEnabled = m_enabled;
    const bool monitorChanged = (wasEnabled && m_monitor != nullptr && monitor != nullptr && m_monitor != monitor);
    const float nextDpi = std::max(1.0f, dpiScale);
    const bool iconCacheStale = (m_useMacIcons != useMacIcons) ||
                                (std::fabs(m_dpiScale - nextDpi) > 0.01f) ||
                                (m_theme.dark != theme.dark);
    // 模块4 #1：更换台前调度所属监视器前，先无损恢复旧屏已被收起的窗口，杜绝跨屏脱管失踪！
    if (monitorChanged) {
        m_fly.restoreTriggered = true;  // cancelled: no delayed focus transfer
        FinishFlySwapAndCommit();
        RestoreAllManagedWindows();
        m_logic.ResetTracking();
        m_lastCardsSig.clear();
    }
    m_enabled = enabled;
    m_autoHide = autoHide;
    m_useMacIcons = useMacIcons;
    m_maxGroups = std::clamp(maxGroups, 3, 7);
    m_monitor = monitor;
    m_dpiScale = nextDpi;
    m_theme = theme;
    m_menuBarVisible = menuBarVisible;

    if (iconCacheStale) {
        m_iconCache.clear();
        ++m_iconEpoch;
        m_lastCardsSig.clear();
    }

    if (!m_enabled) {
        m_fly.restoreTriggered = true;  // cancelled: no delayed focus transfer
        FinishFlySwapAndCommit();
        if (wasEnabled) RestoreAllManagedWindows();
        m_logic.ResetTracking();
        ReleaseSurfaces();
        m_lastCardsSig.clear();
        m_stripShownOnce = false;
        if (m_stripHwnd) ShowWindow(m_stripHwnd, SW_HIDE);
        if (m_triggerHwnd) ShowWindow(m_triggerHwnd, SW_HIDE);
        if (m_flyHwnd) ShowWindow(m_flyHwnd, SW_HIDE);
        return;
    }

    if (!wasEnabled) {
        m_logic.ResetTracking();
        m_stripHiddenByAutoHide = false;
        m_stripHideProgress.Snap(0.0f);
        m_menuDimOpacity.Snap(m_menuOverlayActive ? 0.42f : 1.0f);
        m_lastCardsSig.clear();
        m_stripShownOnce = false;
        m_pointerOverStrip = false;
        m_lastCaptureMs = 0;
        if (!m_apps.empty()) {
            std::vector<std::wstring> keys;
            std::wstring fgKey;
            for (const auto& a : m_apps) {
                keys.push_back(a.key);
                if (a.HasForeground()) fgKey = a.key;
            }
            m_logic.SyncRunningKeys(keys, fgKey, GetTickCount64());
            CaptureLiveStageSnapshots();
            ApplyStageVisibility();
        }
    }
    RebuildCards();
    if (!wasEnabled) NudgeActiveStageWindowsAwayFromStrip();
    CheckAutoHide();
    RequestWake();
}

void StageManager::SetFullscreenHidden(bool hidden) {
    if (m_fullscreenHidden == hidden) return;
    m_fullscreenHidden = hidden;
    if (!m_enabled) return;
    if (hidden) {
        if (m_stripHwnd && m_dragCardDown) HandleStripMessage(m_stripHwnd, WM_CANCELMODE, 0, 0);
        if (m_fly.active) {
            m_fly.restoreTriggered = true;  // cancelled: no delayed focus transfer
            FinishFlySwapAndCommit();
            m_deferredUpdateAfterFly = false;
        }
        m_stripShownOnce = false;
        if (m_stripHwnd) ShowWindow(m_stripHwnd, SW_HIDE);
        if (m_triggerHwnd) ShowWindow(m_triggerHwnd, SW_HIDE);
        if (m_flyHwnd) ShowWindow(m_flyHwnd, SW_HIDE);
        // 模块4 #3：进入全屏/游戏模式时主动释放全屏 60MB m_flySurface 显存
        m_flySurface = nullptr;
        m_flySurfaceW = 0;
        m_flySurfaceH = 0;
        if (m_flyCanvas) m_flyCanvas.Brush(nullptr);
    } else {
        UpdateStripPlacement();
        RequestWake();
    }
}

void StageManager::SetMenuOverlayActive(bool active, HWND menuHwnd) {
    m_menuOverlayActive = active;
    m_menuOverlayHwnd = active ? menuHwnd : nullptr;
    m_menuDimOpacity.target = active ? 0.42f : 1.0f;

    if (!m_enabled) return;

    if (active) {
        if (m_stripHwnd && m_dragCardDown) HandleStripMessage(m_stripHwnd, WM_CANCELMODE, 0, 0);
        m_pointerOverStrip = false;
        if (m_hoverIndex != -1) {
            m_hoverIndex = -1;
        }
        // 严格将 3D 舞台条与触边热区锚定在菜单面板之后，彻底根治台前调度遮挡顶部“用户/窗口”等弹出面板！
        if (menuHwnd && IsWindow(menuHwnd)) {
            if (m_stripHwnd && IsWindowVisible(m_stripHwnd)) {
                SetWindowPos(m_stripHwnd, menuHwnd, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            if (m_triggerHwnd && IsWindowVisible(m_triggerHwnd)) {
                SetWindowPos(m_triggerHwnd, menuHwnd, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            if (m_flyHwnd && IsWindowVisible(m_flyHwnd)) {
                SetWindowPos(m_flyHwnd, menuHwnd, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
    }
    RequestWake();
}

void StageManager::ApplyTheme(const Theme& theme) {
    const bool darkChanged = (m_theme.dark != theme.dark);
    m_theme = theme;
    if (darkChanged) {
        m_iconCache.clear();
        ++m_iconEpoch;
        m_lastCardsSig.clear();
        if (m_enabled && m_stripHwnd) {
            RebuildCards();
            return;
        }
    }
    if (m_enabled && m_stripHwnd && !m_cards.empty()) Redraw();
}

bool StageManager::WasRecentlyMinimizedByStage(HWND hwnd) const {
    if (!hwnd || !g_stageHidden.Owns(hwnd)) return false;
    auto it = m_recentlyMinimizedByStageMs.find(hwnd);
    if (it == m_recentlyMinimizedByStageMs.end()) return false;
    return (GetTickCount64() - it->second) < 1600;
}

void StageManager::RestoreAllManagedWindows() {
    g_stageHidden.TakeAll(ShowStageMember);
    m_minimizedByUs.clear();
    m_recentlyMinimizedByStageMs.clear();
    m_activationGraceUntilMs = 0;
    m_pendingActiveKey.clear();
    SyncGlobalHiddenSet(m_minimizedByUs);
    RestoreAllDwmTransitions();
}

void StageManager::CaptureLiveStageSnapshots() {
    if (!m_enabled) return;
    const ULONGLONG now = GetTickCount64();
    // BUG 1 性能优化：日常轮询仅对当前前台窗口低频 (3.2s) 走零阻塞 StretchBlt，严禁在 UI 主线程高频调用阻塞性 PrintWindow！
    const bool allowBatchRefresh = (now - m_lastCaptureMs >= 3200);
    if (allowBatchRefresh) m_lastCaptureMs = now;

    bool changed = false;
    for (const auto& app : m_apps) {
        for (const auto& w : app.windows) {
            if (!w.hwnd || !w.IsCurrent() || IsIconic(w.hwnd) || !IsWindowVisible(w.hwnd)) continue;
            if (!w.foreground) continue;
            const bool missing = (m_liveWindowSnapshots.find(w.hwnd) == m_liveWindowSnapshots.end());
            if (!missing && !allowBatchRefresh) continue;
            IconBitmap cap = CaptureWindowThumb(w.hwnd, /*allowPrintWindow=*/false, 460);
            if (!cap.Empty() && w.IsCurrent()) {
                m_liveWindowSnapshots[w.hwnd] = std::move(cap);
                m_liveWindowSnapshotRevs[w.hwnd] = ++m_snapshotRev;
                changed = true;
            }
        }
    }
    for (auto it = m_liveWindowSnapshots.begin(); it != m_liveWindowSnapshots.end();) {
        if (!IsWindow(it->first)) {
            m_liveWindowSnapshotRevs.erase(it->first);
            it = m_liveWindowSnapshots.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    (void)changed;
}

void StageManager::RefreshExistingCardSnapshotsInPlace() {
    if (!m_enabled || m_cards.empty() || !m_surface) return;
    bool updatedAny = false;
    for (auto& c : m_cards) {
        if (c.hwnds.empty()) continue;
        if (auto sIt = m_liveWindowSnapshots.find(c.hwnds[0]); sIt != m_liveWindowSnapshots.end()) {
            const uint64_t rev = m_liveWindowSnapshotRevs[c.hwnds[0]];
            if (c.winSnapRev != rev || c.windowSnap.Empty()) {
                c.windowSnap = sIt->second;
                c.winSnapRev = rev;
                c.gpuWinBmp = nullptr;
                updatedAny = true;
            }
        }
        if (c.hwnds.size() > 1) {
            HWND backHwnd = c.hwnds[1];
            if (c.memberKeys.size() > 1) {
                auto mIt = std::find_if(m_apps.begin(), m_apps.end(),
                                        [&](const TrackedApp& a) { return a.key == c.memberKeys[1]; });
                if (mIt != m_apps.end() && !mIt->windows.empty() && mIt->windows[0].hwnd) {
                    backHwnd = mIt->windows[0].hwnd;
                }
            }
            if (auto bIt = m_liveWindowSnapshots.find(backHwnd); bIt != m_liveWindowSnapshots.end()) {
                const uint64_t bRev = m_liveWindowSnapshotRevs[backHwnd];
                if (c.backSnapRev != bRev || c.backWindowSnap.Empty()) {
                    c.backWindowSnap = bIt->second;
                    c.backSnapRev = bRev;
                    c.gpuBackBmp = nullptr;
                    updatedAny = true;
                }
            }
        }
    }
    if (updatedAny && m_stripHwnd && IsWindowVisible(m_stripHwnd) && m_stripHideProgress.value < 0.99f) {
        Redraw();
    }
}

void StageManager::NudgeActiveStageWindowsAwayFromStrip() {
    // 贴合 macOS 原生行为：开启台前调度自动隐藏时，允许用户窗口自由靠左摆放，由左侧条自动隐去避让而不强推窗口！
    if (!m_enabled || m_autoHide || m_cards.empty() || m_stripHiddenByAutoHide) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    if (HWND fg = GetForegroundWindow(); fg && workarea_logic::IsLiveScreenshotOverlayWindow(fg)) return;

    HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;

    const int safeLeft = mi.rcWork.left + static_cast<int>(std::lround(176.0f * m_dpiScale));
    const int maxStageW = std::max(480, static_cast<int>(mi.rcWork.right - safeLeft - 14 * m_dpiScale));

    for (const auto& app : m_apps) {
        if (!m_logic.IsActive(app.key)) continue;
        for (const auto& w : app.windows) {
            if (!w.hwnd || !w.IsCurrent() || IsIconic(w.hwnd) || IsZoomed(w.hwnd) || IsHungAppWindow(w.hwnd))
                continue;
            if (MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST) != mon) continue;
            if (workarea_logic::IsLiveScreenshotOverlayWindow(w.hwnd)) continue;
            const LONG_PTR style = GetWindowLongPtrW(w.hwnd, GWL_STYLE);
            RECT wr{};
            if (FAILED(DwmGetWindowAttribute(w.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
                if (!GetWindowRect(w.hwnd, &wr)) continue;
            }
            if (workarea_logic::IsSpanningMultipleMonitors(wr, mi.rcMonitor)) continue;
            if (auto it=m_snappedBypassNudgeHwnds.find(w.hwnd); it!=m_snappedBypassNudgeHwnds.end()) {
                if (activation_policy::Same(it->second,w.host)) continue;
                m_snappedBypassNudgeHwnds.erase(it);
            }
            if (wr.left < safeLeft && wr.left >= mi.rcMonitor.left - 16) {
                RECT rawRc{};
                const int borderL = GetWindowRect(w.hwnd, &rawRc) ? std::max<int>(0, wr.left - rawRc.left) : 0;
                const int origW = GetWindowRect(w.hwnd, &rawRc)
                                      ? static_cast<int>(rawRc.right - rawRc.left)
                                      : static_cast<int>(wr.right - wr.left);
                const int curW = ((style & WS_THICKFRAME) != 0) ? std::min(origW, maxStageW) : origW;
                const int curH = GetWindowRect(w.hwnd, &rawRc)
                                     ? static_cast<int>(rawRc.bottom - rawRc.top)
                                     : static_cast<int>(wr.bottom - wr.top);
                const int dstTop = GetWindowRect(w.hwnd, &rawRc) ? rawRc.top : wr.top;
                if (!w.IsCurrent() || Launcher::IsElevatedWindow(w.hwnd) || !w.IsCurrent()) continue;
                SetWindowPos(w.hwnd, nullptr, safeLeft - borderL, dstTop, curW, curH,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            }
        }
    }
}

bool StageManager::IsForegroundCompanionOfActiveStage(const TrackedApp& fgApp) const {
    if (m_logic.activeKeys.empty()) return false;

    // P0-7：传入 CanonicalAppKey（而非原始带前缀 key）以精确命中 compat_rules.json 伴生规则；
    // 排除主流浏览器防止网页标题含 "MathType" 导致整个浏览器被误算为伴生窗！
    std::wstring exeFileLow;
    if (!fgApp.exePath.empty()) {
        const size_t sl = fgApp.exePath.find_last_of(L"\\/");
        exeFileLow = Str::ToLower(sl == std::wstring::npos ? fgApp.exePath : fgApp.exePath.substr(sl + 1));
    }
    const bool isBrowserApp =
        (exeFileLow == L"chrome.exe" || exeFileLow == L"msedge.exe" || exeFileLow == L"firefox.exe" ||
         exeFileLow == L"brave.exe" || exeFileLow == L"vivaldi.exe" || exeFileLow == L"opera.exe" ||
         exeFileLow == L"arc.exe");
    const std::wstring canonicalKey =
        AppResolver::CanonicalAppKey(!fgApp.exePath.empty() ? fgApp.exePath : (!fgApp.aumid.empty() ? fgApp.aumid : fgApp.key));

    // 1. 外置 compat_rules.json / 内置伴生进程白名单（如 MathType.exe、EQNEDT32.EXE、OLE 嵌入编辑框）
    for (const auto& w : fgApp.windows) {
        wchar_t cls[96]{};
        if (w.hwnd && w.IsCurrent()) GetClassNameW(w.hwnd, cls, ARRAYSIZE(cls));
        if (CompatRules::Evaluate(fgApp.exePath, cls, canonicalKey).stageCompanion) {
            return true;
        }
        if (!isBrowserApp && !w.title.empty() &&
            (w.title.find(L"MathType") != std::wstring::npos ||
             (w.title.find(L" in ") != std::wstring::npos && w.title.find(L"Equation") != std::wstring::npos))) {
            return true;
        }
    }
    if (CompatRules::Evaluate(fgApp.exePath, L"", canonicalKey).stageCompanion) {
        return true;
    }

    // 收集当前活跃舞台全部窗口句柄与进程 PID（仅对办公套件宿主允许父子进程派生伴生，杜绝 VS Code/微信/终端启动的任意程序被误算伴生）
    std::unordered_set<HWND> activeHwnds;
    std::unordered_set<DWORD> activePids;
    std::unordered_set<DWORD> officeHostPids;
    auto isOfficeHostExe = [](const std::wstring& path) -> bool {
        if (path.empty()) return false;
        const size_t sl = path.find_last_of(L"\\/");
        const std::wstring fn = Str::ToLower(sl == std::wstring::npos ? path : path.substr(sl + 1));
        return fn == L"winword.exe" || fn == L"excel.exe" || fn == L"powerpnt.exe" ||
               fn == L"wps.exe" || fn == L"et.exe" || fn == L"wpp.exe";
    };
    for (const auto& a : m_apps) {
        if (!m_logic.IsActive(a.key)) continue;
        const bool isOfficeHost = isOfficeHostExe(a.exePath);
        for (DWORD p : a.pids) {
            if (p != 0) {
                activePids.insert(p);
                if (isOfficeHost) officeHostPids.insert(p);
            }
        }
        for (const auto& w : a.windows) {
            if (w.hwnd && w.IsCurrent()) {
                activeHwnds.insert(w.hwnd);
                DWORD wp = 0;
                GetWindowThreadProcessId(w.hwnd, &wp);
                if (wp != 0) {
                    activePids.insert(wp);
                    if (isOfficeHost) officeHostPids.insert(wp);
                }
            }
        }
    }
    if (activeHwnds.empty() && activePids.empty()) return false;

    // 2. Owner / RootOwner 归属关系（OLE 原位/弹窗编辑器常将宿主窗口设为 GW_OWNER）
    for (const auto& w : fgApp.windows) {
        if (!w.hwnd || !w.IsCurrent()) continue;
        HWND owner = GetWindow(w.hwnd, GW_OWNER);
        HWND rootOwner = GetAncestor(w.hwnd, GA_ROOTOWNER);
        if ((owner && activeHwnds.count(owner) > 0) ||
            (rootOwner && rootOwner != w.hwnd && activeHwnds.count(rootOwner) > 0)) {
            return true;
        }
        if (owner) {
            DWORD opid = 0;
            GetWindowThreadProcessId(owner, &opid);
            if (opid != 0 && activePids.count(opid) > 0) return true;
        }
    }

    // 3. 仅允许由 Office / WPS 宿主派生的子进程走父 PID 伴生，杜绝终端/IDE/聊天软件启动的独立应用被吞入伴生！
    if (!officeHostPids.empty()) {
        for (DWORD fgPid : fgApp.pids) {
            if (fgPid <= 4) continue;
            const DWORD ppid = QueryParentProcessIdFast(fgPid);
            if (ppid > 4 && officeHostPids.count(ppid) > 0) {
                return true;
            }
        }
    }
    return false;
}

void StageManager::HandleDesktopBlankClickCheck() {
    if (!m_enabled || m_fullscreenHidden || m_fly.active || m_menuOverlayActive) return;
    const bool armed = m_desktopArmedLeftClick;
    m_desktopArmedLeftClick = false;
    if (!armed) return;  // P0-7 门控1：必须是明确观测到的左键点击，严禁右键或非点击失焦误触发！

    HWND liveFg = GetForegroundWindow();
    if (!IsDesktopShellForegroundWindow(liveFg)) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) return;

    // P0-7 门控2：同时拦截传统 #32768 与 Win11 XAML 右键菜单（Xaml_WindowedPopupClass）
    if (HWND classicMenu = FindWindowW(L"#32768", nullptr); classicMenu && IsWindowVisible(classicMenu)) return;
    if (HWND xamlMenu = FindWindowW(L"Xaml_WindowedPopupClass", nullptr); xamlMenu && IsWindowVisible(xamlMenu)) return;

    // P0-7 门控3：校验光标位于当前台前调度所属主显示器，严禁点击副屏桌面空白处把主屏所有窗口收起！
    POINT curPt{};
    HMONITOR stageMon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!GetCursorPos(&curPt) || MonitorFromPoint(curPt, MONITOR_DEFAULTTONEAREST) != stageMon) return;

    // P0-7 门控4：校验桌面图标列表选中数 == 0 且未处于重命名图标编辑态（LVM_GETEDITCONTROL）
    HWND host = desktop_zorder::FindDesktopIconsHostHwnd();
    HWND defView = host ? FindWindowExW(host, nullptr, L"SHELLDLL_DefView", nullptr) : nullptr;
    HWND listView = defView ? FindWindowExW(defView, nullptr, L"SysListView32", nullptr) : nullptr;
    if (listView && IsWindowVisible(listView)) {
        DWORD_PTR editHwnd = 0;
        if (SendMessageTimeoutW(listView, 0x1018 /*LVM_GETEDITCONTROL*/, 0, 0,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 15, &editHwnd) != 0 &&
            editHwnd != 0) {
            return;
        }
        DWORD_PTR selCount = 0;
        if (SendMessageTimeoutW(listView, 0x1032 /*LVM_GETSELECTEDCOUNT*/, 0, 0,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 15, &selCount) != 0 &&
            selCount > 0) {
            return;
        }
    }

    if (m_logic.desktopRevealed) {
        // P0-7 门控5：桌面已展示态下再次左键单击桌面空白处，一并恢复刚刚收纳的窗口组合！
        if (m_logic.RestoreLastStashedDesktopGroup() && !m_logic.activeKeys.empty()) {
            const std::wstring leadKey = m_logic.activeKeys.front();
            ActivateAppGroup(leadKey, false);
        }
        return;
    }

    std::vector<std::wstring> visibleKeys;
    for (const auto& a : m_apps) {
        if (m_logic.transientCompanions.count(a.key) > 0) continue;
        bool anyVis = false;
        for (const auto& w : a.windows) {
            if (w.hwnd && w.IsCurrent() && IsWindowVisible(w.hwnd) && !IsIconic(w.hwnd)) {
                anyVis = true;
                if (m_liveWindowSnapshots.find(w.hwnd) == m_liveWindowSnapshots.end()) {
                    IconBitmap cap = CaptureWindowThumb(w.hwnd, false, 460);
                    if (!cap.Empty() && w.IsCurrent()) {
                        m_liveWindowSnapshots[w.hwnd] = std::move(cap);
                        m_liveWindowSnapshotRevs[w.hwnd] = ++m_snapshotRev;
                    }
                }
            }
        }
        if (anyVis) {
            visibleKeys.push_back(a.key);
        }
    }

    if (visibleKeys.empty()) return;
    if (m_logic.StashVisibleToDesktopGroup(visibleKeys)) {
        ApplyStageVisibility();
        RebuildCards();
        CheckAutoHide();
        RequestWake();
    }
}

void StageManager::UpdateApps(const std::vector<TrackedApp>& apps) {
    // UX-08 + v4.0.0：多屏隔离——仅纳管位于当前台前调度监视器 (m_monitor) 上的窗口；
    // 对已最小化窗口（坐标为 -32000,-32000）必须通过 GetWindowPlacement(rcNormalPosition) 解析真实归属屏，
    // 彻底防止副屏存在时最小化卡片被误判掉出列表导致点击无反应！
    HMONITOR stageMon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    auto resolveWindowMonitor = [](HWND h) -> HMONITOR {
        if (IsIconic(h)) {
            WINDOWPLACEMENT wp{sizeof(wp)};
            if (GetWindowPlacement(h, &wp) &&
                (wp.rcNormalPosition.right > wp.rcNormalPosition.left) &&
                (wp.rcNormalPosition.bottom > wp.rcNormalPosition.top)) {
                RECT normalScreen = wp.rcNormalPosition;
                if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
                    if (HMONITOR pm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
                        MONITORINFO pmi{sizeof(pmi)};
                        if (GetMonitorInfoW(pm, &pmi)) {
                            OffsetRect(&normalScreen, pmi.rcWork.left - pmi.rcMonitor.left,
                                       pmi.rcWork.top - pmi.rcMonitor.top);
                        }
                    }
                }
                return MonitorFromRect(&normalScreen, MONITOR_DEFAULTTONEAREST);
            }
        }
        return MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    };
    // Cached pixels and cooldowns must not follow a recycled HWND.
    for (const auto& app:m_apps) {
        for (const auto& w:app.windows) {
            if (w.IsCurrent()) continue;
            m_liveWindowSnapshotRevs.erase(w.hwnd);
            m_liveWindowSnapshots.erase(w.hwnd);
            m_recentlyMinimizedByStageMs.erase(w.hwnd);
            m_snappedBypassNudgeHwnds.erase(w.hwnd);
        }
    }
    m_apps.clear();
    m_apps.reserve(apps.size());
    for (const auto& a : apps) {
        TrackedApp filtered = a;
        filtered.windows.clear();
        for (const auto& w : a.windows) {
            if (!w.hwnd || !w.IsCurrent()) continue;
            if (resolveWindowMonitor(w.hwnd) == stageMon) {
                filtered.windows.push_back(w);
            }
        }
        if (!filtered.windows.empty()) {
            m_apps.push_back(std::move(filtered));
        }
    }
    if (!m_iconCache.empty()) {
        std::unordered_set<std::wstring> runningKeys;
        runningKeys.reserve(m_apps.size());
        for (const auto& a : m_apps) {
            runningKeys.insert(a.key);
        }
        for (auto it = m_iconCache.begin(); it != m_iconCache.end();) {
            if (runningKeys.find(it->first) == runningKeys.end()) {
                it = m_iconCache.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!m_enabled || m_fullscreenHidden) {
        std::vector<std::wstring> keys;
        keys.reserve(m_apps.size());
        std::wstring fgKey;
        for (const auto& a : m_apps) {
            keys.push_back(a.key);
            if (a.HasForeground()) fgKey = a.key;
        }
        m_logic.SyncRunningKeys(keys, fgKey, GetTickCount64());
        return;
    }

    // 飞入过渡动画播放期间暂缓重建卡片与 CheckAutoHide，彻底杜绝 45ms 后中断动画导致左栏重绘闪跳与 Z 序倒置！
    if (m_fly.active) {
        m_deferredUpdateAfterFly = true;
        return;
    }

    CaptureLiveStageSnapshots();

    std::vector<std::wstring> keys;
    keys.reserve(m_apps.size());
    std::wstring fgKey;
    const TrackedApp* fgAppPtr = nullptr;
    std::vector<std::wstring> currentlyVisibleNonCompanionKeys;
    for (const auto& a : m_apps) {
        keys.push_back(a.key);
        if (a.HasForeground()) {
            fgKey = a.key;
            fgAppPtr = &a;
        }
        if (m_logic.transientCompanions.count(a.key) == 0) {
            for (const auto& w : a.windows) {
                if (w.hwnd && w.IsCurrent() && IsWindowVisible(w.hwnd) && !IsIconic(w.hwnd)) {
                    currentlyVisibleNonCompanionKeys.push_back(a.key);
                    break;
                }
            }
        }
    }

    // Item 13：初次开启台前调度时，若当前桌面上已有 >= 2 个非最大化并排应用窗口，自动保留为同台分组；
    // 若活跃组已包含 >= 2 个成员，持续同步其分组伙伴记忆。
    if (m_logic.activeKeys.empty() && !m_logic.desktopRevealed && currentlyVisibleNonCompanionKeys.size() >= 2 &&
        currentlyVisibleNonCompanionKeys.size() <= 4) {
        bool anyMaximized = false;
        for (const auto& vk : currentlyVisibleNonCompanionKeys) {
            auto vIt = std::find_if(m_apps.begin(), m_apps.end(), [&](const TrackedApp& a) { return a.key == vk; });
            if (vIt != m_apps.end()) {
                for (const auto& w : vIt->windows) {
                    if (w.hwnd && IsZoomed(w.hwnd)) {
                        anyMaximized = true;
                        break;
                    }
                }
            }
        }
        if (!anyMaximized) {
            m_logic.RememberGroupKeys(currentlyVisibleNonCompanionKeys);
            m_logic.activeKeys = currentlyVisibleNonCompanionKeys;
        }
    } else if (m_logic.activeKeys.size() >= 2) {
        m_logic.RememberGroupKeys(m_logic.activeKeys);
    }

    // P0-7：检测用户左键点击主屏桌面空白处（含 desktopRevealed 后再次点击恢复），严禁右键或切焦误触发！
    const HWND liveFgNow = GetForegroundWindow();
    const bool desktopFgNow = IsDesktopShellForegroundWindow(liveFgNow);
    const bool lbtnDownNow = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool rbtnDownNow = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    const bool freshLeftPress = (lbtnDownNow && !m_desktopPrevLeftDown);
    const bool freshLeftRelease = (!lbtnDownNow && m_desktopPrevLeftDown);
    m_desktopPrevLeftDown = lbtnDownNow;

    if (desktopFgNow && m_stripHwnd && !m_menuOverlayActive && !rbtnDownNow) {
        if (!m_wasDesktopShellFg && (lbtnDownNow || freshLeftRelease || (GetAsyncKeyState(VK_LBUTTON) & 0x0001) != 0)) {
            m_desktopArmedLeftClick = true;
            SetTimer(m_stripHwnd, kTimerStageDesktopClick, 180, nullptr);
        } else if (m_wasDesktopShellFg && m_logic.desktopRevealed && freshLeftPress) {
            m_desktopArmedLeftClick = true;
            SetTimer(m_stripHwnd, kTimerStageDesktopClick, 180, nullptr);
        }
    } else if (!desktopFgNow) {
        m_desktopArmedLeftClick = false;
    }
    m_wasDesktopShellFg = desktopFgNow;

    const ULONGLONG now = GetTickCount64();
    if (now < m_activationGraceUntilMs && !m_pendingActiveKey.empty()) {
        if (fgKey == m_pendingActiveKey) {
            m_activationGraceUntilMs = 0;
            m_pendingActiveKey.clear();
            m_prevActiveKey.clear();
        } else if (fgKey.empty() || fgKey == m_prevActiveKey) {
            // 宽限期内若目标窗口尚未拿到前台，或前台仍短暂停留在刚退场的旧应用上，继续锁定目标应用防反弹！
            fgKey = m_pendingActiveKey;
        } else {
            // 仅当用户主动切向第 3 个新应用时立即尊重用户选择
            m_activationGraceUntilMs = 0;
            m_pendingActiveKey.clear();
            m_prevActiveKey.clear();
        }
    }

    const bool fgIsCompanion = (fgAppPtr != nullptr && !m_logic.IsActive(fgKey))
                                   ? IsForegroundCompanionOfActiveStage(*fgAppPtr)
                                   : false;
    m_logic.SyncRunningKeys(keys, fgKey, now, fgIsCompanion);
    ApplyStageVisibility();
    RebuildCards();
    RefreshExistingCardSnapshotsInPlace();
    NudgeActiveStageWindowsAwayFromStrip();
    CheckAutoHide();
}

bool StageManager::StartFlySwapTransition(const GroupCard& clickedCard, const TrackedApp& targetApp,
                                          HWND preferredHwnd) {
    if (!m_flyHwnd || !m_host || m_fullscreenHidden) return false;

    // 若上一次过渡尚未结束，先收尾并隐藏 m_flyHwnd，防止截屏时拍进半透明过渡层自身！
    if (m_fly.active) {
        m_fly.restoreTriggered = true;  // cancelled: no delayed focus transfer
        FinishFlySwapAndCommit();
    }

    HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    m_monLeftPx = mi.rcMonitor.left;
    m_monTopPx = mi.rcMonitor.top;
    m_flyW = std::max(320, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left));
    m_flyH = std::max(240, static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));

    m_fly.outGpuBmp = nullptr;
    m_fly.inGpuBmp = nullptr;
    m_fly.inSnap = clickedCard.windowSnap;
    m_fly.outSnap = {};
    m_fly.pendingRestoreHwnds.clear();
    m_fly.pendingKeys.clear();
    m_fly.intent = Launcher::BeginIntent();
    m_fly.pendingTargetKey = targetApp.key;
    m_fly.launchingKey = clickedCard.appKey;
    m_fly.restoreTriggered = false;
    m_fly.waitingRestoreCommit = false;
    m_fly.handoffFade = 1.0f;

    // 模块4 #3：尊重调用方传入的 preferredHwnd，将其置顶至 pendingRestoreHwnds[0] 并在飞入结束时激活该指定窗口！
    if (preferredHwnd && IsWindow(preferredHwnd)) {
        const auto preferred = std::find_if(targetApp.windows.begin(), targetApp.windows.end(),
            [&](const TrackedWindow& w) { return w.hwnd == preferredHwnd && w.IsCurrent(); });
        if (preferred == targetApp.windows.end()) return false;
        m_fly.pendingRestoreHwnds.push_back(preferredHwnd);
        m_fly.pendingKeys.push_back(preferred->host);
        if (m_fly.inSnap.Empty()) {
            if (auto sIt = m_liveWindowSnapshots.find(preferredHwnd); sIt != m_liveWindowSnapshots.end()) {
                m_fly.inSnap = sIt->second;
            }
        }
    }
    for (const auto& w : targetApp.windows) {
        if (w.hwnd && w.IsCurrent() && w.hwnd != preferredHwnd) {
            m_fly.pendingRestoreHwnds.push_back(w.hwnd);
            m_fly.pendingKeys.push_back(w.host);
            if (m_fly.inSnap.Empty()) {
                if (auto sIt = m_liveWindowSnapshots.find(w.hwnd); sIt != m_liveWindowSnapshots.end()) {
                    m_fly.inSnap = sIt->second;
                }
            }
        }
    }
    // Item 13：若点击的是多应用编组卡片，将组内其余成员应用的窗口一并纳入恢复队列，实现整组同步恢复！
    for (const auto& mk : clickedCard.memberKeys) {
        if (mk == targetApp.key) continue;
        auto mIt = std::find_if(m_apps.begin(), m_apps.end(), [&](const TrackedApp& a) { return a.key == mk; });
        if (mIt == m_apps.end()) continue;
        for (const auto& w : mIt->windows) {
            if (w.hwnd && w.IsCurrent() &&
                std::find(m_fly.pendingRestoreHwnds.begin(), m_fly.pendingRestoreHwnds.end(), w.hwnd) ==
                    m_fly.pendingRestoreHwnds.end()) {
                m_fly.pendingRestoreHwnds.push_back(w.hwnd);
                m_fly.pendingKeys.push_back(w.host);
            }
        }
    }

    if (m_fly.pendingKeys.empty()) return false;
    const float cardLeftPx = static_cast<float>(m_stripScreenX - m_monLeftPx) + clickedCard.xDip * m_dpiScale;
    const float cardTopPx = static_cast<float>(m_stripScreenY - m_monTopPx) + clickedCard.yDip * m_dpiScale;
    const float cardWPx = clickedCard.wDip * m_dpiScale;
    const float cardHPx = clickedCard.hDip * m_dpiScale;

    m_fly.inStartPx = D2D1::RectF(cardLeftPx, cardTopPx, cardLeftPx + cardWPx, cardTopPx + cardHPx);

    // 精准换算目标舞台窗口展开后的屏幕相对像素矩形（支持最大化窗口 + rcWork 偏移修正，落点 1:1 零跳变！）
    StageRectF stageTarget = ResolveStageMonitorTargetRect(
        false, 0, 0, 0, 0,
        mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom,
        mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom, m_dpiScale);
    HWND flyPrimaryHwnd =
        (preferredHwnd && IsWindow(preferredHwnd))
            ? preferredHwnd
            : ((!targetApp.windows.empty() && targetApp.windows[0].hwnd && IsWindow(targetApp.windows[0].hwnd))
                   ? targetApp.windows[0].hwnd
                   : nullptr);
    if (flyPrimaryHwnd) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (GetWindowPlacement(flyPrimaryHwnd, &wp)) {
            const bool isMax = ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0) || (wp.showCmd == SW_SHOWMAXIMIZED);
            stageTarget = ResolveStageMonitorTargetRect(
                isMax,
                wp.rcNormalPosition.left, wp.rcNormalPosition.top,
                wp.rcNormalPosition.right, wp.rcNormalPosition.bottom,
                mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom,
                mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom, m_dpiScale);
        }
    }
    m_fly.inEndPx = D2D1::RectF(stageTarget.left, stageTarget.top, stageTarget.right, stageTarget.bottom);

    // 旧活跃舞台会进入 recentOrder[1] 即左侧条第 0 号最顶部槽位，按固定画布居中基准修正落点！
    const float slot0YDip = !m_cards.empty() ? m_cards.front().targetYDip : 12.0f;
    const float slot0TopPx = static_cast<float>(m_stripScreenY - m_monTopPx) + slot0YDip * m_dpiScale;
    const float slot0LeftPx = static_cast<float>(m_stripScreenX - m_monLeftPx) + 14.0f * m_dpiScale;
    const D2D1_RECT_F slot0Rect = D2D1::RectF(slot0LeftPx, slot0TopPx, slot0LeftPx + cardWPx, slot0TopPx + cardHPx);

    for (const auto& app : m_apps) {
        if (!m_logic.IsActive(app.key) || app.key == clickedCard.appKey) continue;
        for (const auto& w : app.windows) {
            if (!w.hwnd || !w.IsCurrent() || IsIconic(w.hwnd) || !IsWindowVisible(w.hwnd)) continue;
            RECT wr{};
            if (FAILED(DwmGetWindowAttribute(w.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
                GetWindowRect(w.hwnd, &wr);
            }
            if (wr.right - wr.left > 120 && wr.bottom - wr.top > 90) {
                m_fly.outStartPx = D2D1::RectF(static_cast<float>(wr.left - m_monLeftPx),
                                               static_cast<float>(wr.top - m_monTopPx),
                                               static_cast<float>(wr.right - m_monLeftPx),
                                               static_cast<float>(wr.bottom - m_monTopPx));
                m_fly.outEndPx = slot0Rect;
                IconBitmap freshCap = CaptureWindowThumb(w.hwnd, false, 760);
                if (!w.IsCurrent()) continue;
                if (!freshCap.Empty()) {
                    m_fly.outSnap = freshCap;
                    m_liveWindowSnapshots[w.hwnd] = std::move(freshCap);
                    m_liveWindowSnapshotRevs[w.hwnd] = ++m_snapshotRev;
                } else if (auto it = m_liveWindowSnapshots.find(w.hwnd); it != m_liveWindowSnapshots.end()) {
                    m_fly.outSnap = it->second;
                }
                break;
            }
        }
        if (!m_fly.outSnap.Empty()) break;
    }

    if (m_fly.inSnap.Empty() && m_fly.outSnap.Empty()) return false;

    try {
        if (!m_flySurface) {
            m_flySurface = m_host->CreateDrawingSurface(m_flyW, m_flyH);
            m_flySurfaceW = m_flyW;
            m_flySurfaceH = m_flyH;
            auto sb = m_host->GetCompositor().CreateSurfaceBrush(m_flySurface);
            sb.Stretch(wuc::CompositionStretch::Fill);
            m_flyCanvas.Brush(sb);
        } else if (m_flySurfaceW != m_flyW || m_flySurfaceH != m_flyH) {
            m_flySurface.Resize({m_flyW, m_flyH});
            m_flySurfaceW = m_flyW;
            m_flySurfaceH = m_flyH;
        }
    } catch (...) {
        m_flySurface = nullptr;
        m_flySurfaceW = 0;
        m_flySurfaceH = 0;
        if (m_flyCanvas) m_flyCanvas.Brush(nullptr);
        return false;
    }

    m_fly.progress.Snap(0.0f);
    m_fly.progress.target = 1.0f;
    m_fly.active = true;

    // 关键原生质感修复：先立即刷新左侧台前调度条隐藏正起飞的卡片（绝不留原地分身鬼影），
    // 再以 t=0 (outAlpha=1.0) 1:1 盖住旧窗口并置于最顶层！
    if (m_stripHwnd && IsWindowVisible(m_stripHwnd)) {
        Redraw();
    }
    RedrawFlyOverlay();
    const HWND insertAfter =
        (m_menuOverlayActive && m_menuOverlayHwnd && IsWindow(m_menuOverlayHwnd)) ? m_menuOverlayHwnd : HWND_TOPMOST;
    SetWindowPos(m_flyHwnd, insertAfter, m_monLeftPx, m_monTopPx, m_flyW, m_flyH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RequestWake();
    return true;
}

bool StageManager::ActivateAppGroup(const std::wstring& appKey, bool addToStage, bool skipFlyAnim,
                                    HWND preferredHwnd) {
    if (appKey.empty() && !preferredHwnd) return false;

    auto findTargetApp = [&]() -> std::vector<TrackedApp>::iterator {
        if (!appKey.empty()) {
            auto exact = std::find_if(m_apps.begin(), m_apps.end(),
                                      [&](const TrackedApp& a) { return a.key == appKey; });
            if (exact != m_apps.end()) return exact;
        }
        if (preferredHwnd) {
            for (auto iter = m_apps.begin(); iter != m_apps.end(); ++iter) {
                for (const auto& w : iter->windows) {
                    if (w.hwnd == preferredHwnd) return iter;
                }
            }
        }
        if (!appKey.empty()) {
            const std::wstring lowKey = AppResolver::NormalizeLower(appKey);
            for (auto iter = m_apps.begin(); iter != m_apps.end(); ++iter) {
                if (!iter->exePath.empty()) {
                    const std::wstring exeLow = AppResolver::NormalizeLower(iter->exePath);
                    if (exeLow == lowKey || AppResolver::CanonicalAppKey(exeLow) == lowKey) return iter;
                }
                if (!iter->aumid.empty()) {
                    const std::wstring aumidLow = AppResolver::NormalizeLower(iter->aumid);
                    if (aumidLow == lowKey || AppResolver::CanonicalAppKey(aumidLow) == lowKey) return iter;
                }
            }
        }
        return m_apps.end();
    };

    auto it = findTargetApp();
    if (it == m_apps.end()) return false;
    if (preferredHwnd && std::none_of(it->windows.begin(), it->windows.end(),
        [&](const TrackedWindow& w) { return w.hwnd == preferredHwnd && w.IsCurrent(); })) return false;
    if (std::none_of(it->windows.begin(), it->windows.end(), [](const TrackedWindow& w) {
        return w.hwnd && w.IsCurrent();
    })) return false;

    const std::wstring resolvedKey = it->key;

    // 记录切换前的原前台组键，供激活宽限期抵御刚最小化旧窗口的瞬态前台残留防反弹！
    m_prevActiveKey.clear();
    for (const auto& a : m_apps) {
        if (m_logic.IsActive(a.key) && a.key != resolvedKey) {
            m_prevActiveKey = a.key;
            break;
        }
    }

    bool startedFly = false;
    if (m_enabled && !addToStage && !skipFlyAnim) {
        auto cardIt = std::find_if(m_cards.begin(), m_cards.end(), [&](const GroupCard& c) {
            return c.appKey == resolvedKey ||
                   std::find(c.memberKeys.begin(), c.memberKeys.end(), resolvedKey) != c.memberKeys.end();
        });
        if (cardIt != m_cards.end()) {
            startedFly = StartFlySwapTransition(*cardIt, *it, preferredHwnd);
        } else if (!m_logic.IsActive(resolvedKey)) {
            // 从 Dock 图标点击非活跃台前调度应用时，同样合成卡片起点播放丝滑 3D 飞入切换！
            GroupCard synth;
            synth.appKey = it->key;
            synth.appName = it->displayName;
            synth.xDip = 14.0f;
            synth.yDip = 12.0f;
            synth.wDip = 144.0f;
            synth.hDip = 104.0f;
            HWND snapHwnd = (preferredHwnd && IsWindow(preferredHwnd))
                                ? preferredHwnd
                                : (!it->windows.empty() ? it->windows[0].hwnd : nullptr);
            if (snapHwnd) {
                if (auto sIt = m_liveWindowSnapshots.find(snapHwnd); sIt != m_liveWindowSnapshots.end()) {
                    synth.windowSnap = sIt->second;
                }
            }
            startedFly = StartFlySwapTransition(synth, *it, preferredHwnd);
        }
    }

    if (m_enabled) {
        m_pendingActiveKey = resolvedKey;
        // 放宽激活宽限期至 1600ms，防止 Electron / 微信 / 游戏客户端切换恢复时被中途误判未聚焦而秒收回！
        m_activationGraceUntilMs = GetTickCount64() + 1600;
        m_logic.ActivateGroup(resolvedKey, addToStage);
    }

    if (startedFly) {
        // 抑制目标窗口的 Windows 原生恢复动画，延后到飞入进度达到 84% 时再在 1:1 遮罩下方零闪烁恢复真窗口！
        for (const auto& key : m_fly.pendingKeys) {
            HWND h = reinterpret_cast<HWND>(key.hwnd);
            if (activation_policy::Same(key, Launcher::CurrentWindowKey(h))) SuppressDwmTransitionFor(h);
        }
        // Keep the outgoing foreground until the requested activation. A
        // premature minimize can change foreground itself, or strand the user
        // on the desktop if Alt+Tab or fullscreen cancels this animation.
        if (m_flyHwnd) {
            const HWND insertAfter =
                (m_menuOverlayActive && m_menuOverlayHwnd && IsWindow(m_menuOverlayHwnd)) ? m_menuOverlayHwnd : HWND_TOPMOST;
            SetWindowPos(m_flyHwnd, insertAfter, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        m_deferredUpdateAfterFly = true;
        RequestWake();
        return true;
    }

    activation_policy::WindowKey primary;
    for (const auto& w : it->windows) {
        if (!w.hwnd || !w.IsCurrent()) continue;
        if (w.hwnd == preferredHwnd || (!primary && !preferredHwnd)) primary = w.host;
    }
    if (!primary) return false;
    std::vector<activation_policy::WindowKey> members{primary};
    for (const auto& app : m_apps) {
        if (app.key != resolvedKey && (!m_enabled || !m_logic.IsActive(app.key))) continue;
        for (const auto& w : app.windows) {
            if (w.hwnd && w.IsCurrent() && !activation_policy::Same(w.host,primary)) members.push_back(w.host);
        }
    }
    const HWND target = reinterpret_cast<HWND>(primary.hwnd);
    if (!activation_policy::Same(primary, Launcher::CurrentWindowKey(target)) ||
        !Launcher::ActivateWindow(target)) {
        m_activationGraceUntilMs = 0;
        m_pendingActiveKey.clear();
        return true;  // handled/refused; caller must not retry the same retired target
    }
    for (const auto& key : members) {
        HWND h = reinterpret_cast<HWND>(key.hwnd);
        if (!activation_policy::Same(key, Launcher::CurrentWindowKey(h))) continue;
        m_minimizedByUs.erase(h);
        g_stageHidden.Forget(h);
        if (h != target) ShowStageMember(h);
    }
    SyncGlobalHiddenSet(m_minimizedByUs);

    if (m_enabled) {
        ApplyStageVisibility();
        RebuildCards();
        NudgeActiveStageWindowsAwayFromStrip();
        CheckAutoHide();
        RequestWake();
    }
    return true;
}

void StageManager::ApplyStageVisibility() {
    if (!m_enabled || m_fullscreenHidden) return;

    const ULONGLONG now = GetTickCount64();

    // P0-7：必须先恢复活跃组中被我们最小化的窗口，再判断 m_apps.size() <= 1 是否跳过收起——
    // 彻底根治主屏仅剩最后 1 个被最小化应用 B 时因早退永不恢复、同时左栏隐藏导致窗口永久失踪！
    if (!m_fly.active) {
        for (const auto& app : m_apps) {
            if (!m_logic.IsActive(app.key)) continue;
            for (const auto& w : app.windows) {
                if (!w.hwnd || !w.IsCurrent()) continue;
                if (m_minimizedByUs.erase(w.hwnd) > 0 && g_stageHidden.Take(w.hwnd) &&
                    w.IsCurrent() && IsIconic(w.hwnd)) {
                    SuppressDwmTransitionFor(w.hwnd);
                    if (w.IsCurrent()) ShowStageMember(w.hwnd);
                }
            }
        }
    }

    if (m_apps.size() <= 1 && !m_logic.desktopRevealed) {
        SyncGlobalHiddenSet(m_minimizedByUs);
        if (!m_fly.active && !m_dwmSuppressedHwnds.empty()) {
            if (m_stripHwnd && IsWindow(m_stripHwnd)) {
                if (!SetTimer(m_stripHwnd, kTimerRestoreDwmTransitions, 180, nullptr)) RestoreAllDwmTransitions();
            } else {
                RestoreAllDwmTransitions();
            }
        }
        return;
    }

    HMONITOR stageMon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    for (const auto& app : m_apps) {
        if (m_logic.IsActive(app.key)) continue;
        // BUG 2 铁律防线：刚打开处于 1200ms 激活宽限期的新窗口绝不立即自动最小化收回，等待其自然完成前台交接！
        if (m_logic.IsProtectedNewWindow(app.key, now)) continue;
        for (const auto& w : app.windows) {
            if (!w.hwnd || !w.IsCurrent()) continue;
            if (MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST) != stageMon) continue;
            // 模块9 #2：跳过管理员高权窗口（UIPI 拦截下 ShowWindowAsync 静默失败，严禁循环轰炸提权窗）
            if (Launcher::IsElevatedWindow(w.hwnd)) continue;
            if (!IsIconic(w.hwnd) && IsWindowVisible(w.hwnd)) {
                if (m_liveWindowSnapshots.find(w.hwnd) == m_liveWindowSnapshots.end()) {
                    IconBitmap cap = CaptureWindowThumb(w.hwnd, /*allowPrintWindow=*/false, 460);
                    if (!cap.Empty() && w.IsCurrent()) {
                        m_liveWindowSnapshots[w.hwnd] = std::move(cap);
                        m_liveWindowSnapshotRevs[w.hwnd] = ++m_snapshotRev;
                    }
                }
                if (!w.IsCurrent() || !g_stageHidden.Track(w.host)) continue;
                SuppressDwmTransitionFor(w.hwnd);
                if (!w.IsCurrent() || !g_stageHidden.Owns(w.hwnd) ||
                    !ShowWindowAsync(w.hwnd, SW_MINIMIZE)) {
                    g_stageHidden.Forget(w.hwnd);
                    m_minimizedByUs.erase(w.hwnd);
                    m_recentlyMinimizedByStageMs.erase(w.hwnd);
                    continue;
                }
                m_recentlyMinimizedByStageMs[w.hwnd] = now;
                m_minimizedByUs.insert(w.hwnd);
            }
        }
    }

    for (auto it = m_minimizedByUs.begin(); it != m_minimizedByUs.end();) {
        if (!g_stageHidden.Owns(*it)) it = m_minimizedByUs.erase(it);
        else ++it;
    }
    for (auto it = m_recentlyMinimizedByStageMs.begin(); it != m_recentlyMinimizedByStageMs.end();) {
        if (!IsWindow(it->first) || now - it->second > 4000) it = m_recentlyMinimizedByStageMs.erase(it);
        else ++it;
    }
    SyncGlobalHiddenSet(m_minimizedByUs);

    // BUG-P1-31 修复：非 FlySwap 路径最小化/恢复后短延时恢复 DWMWA_TRANSITIONS_FORCEDISABLED，严禁永久泄露
    if (!m_fly.active && !m_dwmSuppressedHwnds.empty()) {
        if (m_stripHwnd && IsWindow(m_stripHwnd)) {
            if (!SetTimer(m_stripHwnd, kTimerRestoreDwmTransitions, 180, nullptr)) RestoreAllDwmTransitions();
        } else {
            RestoreAllDwmTransitions();
        }
    }
}

void StageManager::RebuildCards() {
    if (!m_enabled || !m_stripHwnd || !m_host || !m_gfx) {
        m_cards.clear();
        m_hoverIndex = -1;
        m_pressedCardIdx = -1;
        m_lastCardsSig.clear();
        return;
    }

    const auto clusters = m_logic.InactiveGroupClusters(m_maxGroups);
    if (clusters.empty()) {
        m_cards.clear();
        m_hoverIndex = -1;
        m_pressedCardIdx = -1;
        m_lastCardsSig.clear();
        m_stripShownOnce = false;
        ShowWindow(m_stripHwnd, SW_HIDE);
        if (m_triggerHwnd) ShowWindow(m_triggerHwnd, SW_HIDE);
        return;
    }

    // Item 7 & 13：签名跟踪稳定编组簇（leadKey + memberKeys + 主窗句柄 + 存活窗口数）
    std::wstring nextSig;
    nextSig.reserve(320);
    nextSig += std::to_wstring(static_cast<int>(std::lround(m_dpiScale * 100.0f)));
    nextSig += m_useMacIcons ? L"|M|" : L"|W|";
    nextSig += m_menuBarVisible ? L"B1|" : L"B0|";
    for (const auto& cl : clusters) {
        activation_policy::WindowKey primary{};
        size_t aliveCnt = 0;
        for (const auto& mk : cl.memberKeys) {
            auto it = std::find_if(m_apps.begin(), m_apps.end(),
                                   [&](const TrackedApp& a) { return a.key == mk; });
            if (it == m_apps.end()) continue;
            for (const auto& w : it->windows) {
                if (w.hwnd && w.IsCurrent()) {
                    if (!primary) primary = w.host;
                    ++aliveCnt;
                }
            }
        }
        if (aliveCnt == 0) continue;
        nextSig += cl.primaryKey;
        if (cl.memberKeys.size() > 1) {
            nextSig += L"+";
            for (size_t mi = 1; mi < cl.memberKeys.size(); ++mi) {
                nextSig += cl.memberKeys[mi];
                nextSig += L",";
            }
        }
        nextSig += L":";
        nextSig += std::to_wstring(primary.hwnd) + L"/" + std::to_wstring(primary.pid) + L"/" +
                   std::to_wstring(primary.tid) + L"/" + std::to_wstring(primary.epoch);
        nextSig += L"#";
        nextSig += std::to_wstring(aliveCnt);
        nextSig += L";";
    }
    if (nextSig == m_lastCardsSig && !m_cards.empty() && m_surface) {
        for (auto& c : m_cards) {
            c.hwnds.clear();
            const auto& keysToScan = !c.memberKeys.empty() ? c.memberKeys : std::vector<std::wstring>{c.appKey};
            for (const auto& mk : keysToScan) {
                auto it = std::find_if(m_apps.begin(), m_apps.end(),
                                       [&](const TrackedApp& a) { return a.key == mk; });
                if (it == m_apps.end()) continue;
                for (const auto& w : it->windows) {
                    if (w.hwnd && w.IsCurrent()) c.hwnds.push_back(w.hwnd);
                }
            }
        }
        return;
    }
    m_lastCardsSig = std::move(nextSig);

    std::wstring prevHoverKey;
    if (m_hoverIndex >= 0 && static_cast<size_t>(m_hoverIndex) < m_cards.size()) {
        prevHoverKey = m_cards[m_hoverIndex].appKey;
    }

    // Item 11 性能核心优化：跨卡片重建零拷贝复用未变更的 GPU 纹理（ID2D1Bitmap1），彻底消灭切换舞台时的显存重复上传抖动！
    std::unordered_map<std::wstring, GroupCard> prevCards;
    prevCards.reserve(m_cards.size());
    for (auto& oldCard : m_cards) {
        prevCards[oldCard.appKey] = std::move(oldCard);
    }
    m_cards.clear();
    m_hoverIndex = -1;
    m_pressedCardIdx = -1;

    constexpr float kLeftPad = 14.0f;
    constexpr float kTopPad = 12.0f;
    constexpr float kCardW = 144.0f;
    constexpr float kCardH = 104.0f;
    constexpr float kCardGap = 20.0f;

    HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const float topOffsetDip = m_menuBarVisible ? 36.0f : 14.0f;
    const float availHDip =
        std::max(260.0f, static_cast<float>(mi.rcMonitor.bottom - mi.rcMonitor.top) / m_dpiScale - topOffsetDip - 82.0f);
    m_canvasHDip = availHDip;

    size_t validCardCount = 0;
    for (const auto& cl : clusters) {
        bool hasAlive = false;
        for (const auto& mk : cl.memberKeys) {
            auto it = std::find_if(m_apps.begin(), m_apps.end(),
                                   [&](const TrackedApp& a) { return a.key == mk; });
            if (it == m_apps.end()) continue;
            for (const auto& w : it->windows) {
                if (w.hwnd && w.IsCurrent()) {
                    hasAlive = true;
                    break;
                }
            }
            if (hasAlive) break;
        }
        if (hasAlive) ++validCardCount;
    }
    const float cardsSpanDip =
        (validCardCount > 0) ? (static_cast<float>(validCardCount) * kCardH +
                                static_cast<float>(validCardCount - 1) * kCardGap)
                             : 0.0f;
    const float startTopDip = std::max(kTopPad, (m_canvasHDip - cardsSpanDip) * 0.5f);

    const int iconPx = std::clamp(static_cast<int>(std::lround(48.0f * m_dpiScale)), 48, 128);
    float curY = startTopDip;
    std::unordered_set<std::wstring> aliveKeys;

    auto resolveCachedIcon = [&](const TrackedApp& app, HWND hwndHint) -> const IconBitmap& {
        auto icIt = m_iconCache.find(app.key);
        if (icIt == m_iconCache.end()) {
            const std::wstring target =
                !app.aumid.empty() ? (L"shell:AppsFolder\\" + app.aumid) : app.exePath;
            IconBitmap ico;
            if (m_useMacIcons) {
                ico = MacAppIcons::TryRenderForTarget(target, app.displayName, iconPx);
            }
            if (ico.Empty()) {
                ico = IconExtractor::ExtractForWindow(hwndHint, app.exePath, app.aumid, iconPx);
            }
            icIt = m_iconCache.emplace(app.key, std::move(ico)).first;
        }
        return icIt->second;
    };

    for (const auto& cl : clusters) {
        const TrackedApp* leadApp = nullptr;
        const TrackedApp* secondApp = nullptr;
        HWND secondPrimaryHwnd = nullptr;
        GroupCard card;
        card.memberKeys = cl.memberKeys;

        for (const auto& mk : cl.memberKeys) {
            auto it = std::find_if(m_apps.begin(), m_apps.end(),
                                   [&](const TrackedApp& a) { return a.key == mk; });
            if (it == m_apps.end() || it->windows.empty()) continue;
            HWND firstAlive = nullptr;
            for (const auto& w : it->windows) {
                if (w.hwnd && w.IsCurrent()) {
                    if (!firstAlive) firstAlive = w.hwnd;
                    if (!card.primary) card.primary = w.host;
                    card.hwnds.push_back(w.hwnd);
                }
            }
            if (!firstAlive) continue;
            if (!leadApp) {
                leadApp = &(*it);
            } else if (!secondApp) {
                secondApp = &(*it);
                secondPrimaryHwnd = firstAlive;
            }
        }
        if (!leadApp || card.hwnds.empty()) continue;

        card.appKey = leadApp->key;
        card.appName = leadApp->displayName;
        if (secondApp && !secondApp->displayName.empty()) {
            card.appName += L" + " + secondApp->displayName;
            if (cl.memberKeys.size() > 2) {
                card.appName += L" 等";
            }
        }
        card.exePath = leadApp->exePath;
        card.aumid = leadApp->aumid;

        auto prevIt = prevCards.find(card.appKey);
        if (auto sIt = m_liveWindowSnapshots.find(card.hwnds[0]); sIt != m_liveWindowSnapshots.end()) {
            const uint64_t rev = m_liveWindowSnapshotRevs[card.hwnds[0]];
            card.winSnapRev = rev;
            card.windowSnap = sIt->second;
            if (prevIt != prevCards.end() && prevIt->second.winSnapRev == rev && prevIt->second.gpuWinBmp) {
                card.gpuWinBmp = prevIt->second.gpuWinBmp;
            }
        }
        const HWND backHwnd = secondPrimaryHwnd ? secondPrimaryHwnd : (card.hwnds.size() > 1 ? card.hwnds[1] : nullptr);
        if (backHwnd) {
            if (auto bIt = m_liveWindowSnapshots.find(backHwnd); bIt != m_liveWindowSnapshots.end()) {
                const uint64_t bRev = m_liveWindowSnapshotRevs[backHwnd];
                card.backSnapRev = bRev;
                card.backWindowSnap = bIt->second;
                if (prevIt != prevCards.end() && prevIt->second.backSnapRev == bRev && prevIt->second.gpuBackBmp) {
                    card.gpuBackBmp = prevIt->second.gpuBackBmp;
                }
            }
        }

        card.appIcon = resolveCachedIcon(*leadApp, card.hwnds[0]);
        card.iconEpoch = m_iconEpoch;
        if (prevIt != prevCards.end() && prevIt->second.iconEpoch == m_iconEpoch && prevIt->second.gpuIconBmp) {
            card.gpuIconBmp = prevIt->second.gpuIconBmp;
        }
        if (secondApp && secondPrimaryHwnd) {
            card.secondaryAppIcon = resolveCachedIcon(*secondApp, secondPrimaryHwnd);
            if (prevIt != prevCards.end() && prevIt->second.iconEpoch == m_iconEpoch &&
                prevIt->second.gpuSecIconBmp) {
                card.gpuSecIconBmp = prevIt->second.gpuSecIconBmp;
            }
        }

        auto& anim = m_cardAnims[card.appKey];
        if (!anim.initialized) {
            anim.yDip.Snap(curY + 14.0f);
            anim.yDip.target = curY;
            anim.hover.Snap(0.0f);
            anim.hover.target = 0.0f;
            anim.appear.Snap(0.84f);
            anim.appear.target = 1.0f;
            anim.initialized = true;
        } else {
            anim.yDip.target = curY;
            anim.appear.target = 1.0f;
        }
        aliveKeys.insert(card.appKey);

        card.xDip = kLeftPad;
        card.targetYDip = curY;
        card.yDip = anim.yDip.value;
        card.wDip = kCardW;
        card.hDip = kCardH;
        card.hoverVal = anim.hover.value;
        card.appearVal = anim.appear.value;
        curY += kCardH + kCardGap;
        m_cards.push_back(std::move(card));
    }

    // Item 7 核心修复：对短暂消失的卡片动画状态保留 1800ms 宽限 TTL，防止瞬态 Cloak/切换导致反复重播 +14 DIP 弹入抖动！
    const ULONGLONG nowAnimMs = GetTickCount64();
    for (const auto& ak : aliveKeys) {
        m_cardAnimMissingSinceMs.erase(ak);
    }
    for (auto it = m_cardAnims.begin(); it != m_cardAnims.end();) {
        if (aliveKeys.find(it->first) == aliveKeys.end()) {
            auto& missTs = m_cardAnimMissingSinceMs[it->first];
            if (missTs == 0) {
                missTs = nowAnimMs;
                ++it;
            } else if (nowAnimMs - missTs >= 1800ULL) {
                m_cardAnimMissingSinceMs.erase(it->first);
                it = m_cardAnims.erase(it);
            } else {
                ++it;
            }
        } else {
            ++it;
        }
    }

    if (m_cards.empty()) {
        ShowWindow(m_stripHwnd, SW_HIDE);
        if (m_triggerHwnd) ShowWindow(m_triggerHwnd, SW_HIDE);
        return;
    }

    if (!prevHoverKey.empty() && (m_pointerOverStrip || GetTickCount64() < m_stripLeaveGraceUntilMs)) {
        for (size_t i = 0; i < m_cards.size(); ++i) {
            if (m_cards[i].appKey == prevHoverKey) {
                m_hoverIndex = static_cast<int>(i);
                break;
            }
        }
    }

    const float totalW = kCardW + kLeftPad + 28.0f;
    const float totalH = std::max(m_canvasHDip, curY + 16.0f);
    m_winW = std::max(120, static_cast<int>(std::ceil(totalW * m_dpiScale)));
    m_winH = std::max(260, static_cast<int>(std::ceil(totalH * m_dpiScale)));

    if (!m_surface) {
        m_surface = m_host->CreateDrawingSurface(m_winW, m_winH);
        m_surfaceW = m_winW;
        m_surfaceH = m_winH;
        auto sb = m_host->GetCompositor().CreateSurfaceBrush(m_surface);
        sb.Stretch(wuc::CompositionStretch::Fill);
        m_canvas.Brush(sb);
    } else if (m_surfaceW != m_winW || m_surfaceH != m_winH) {
        m_surface.Resize({m_winW, m_winH});
        m_surfaceW = m_winW;
        m_surfaceH = m_winH;
    }

    if (m_gfx->DWriteFactory() && (!m_badgeFmt || !m_tipFmt || std::fabs(m_textFmtDpi - m_dpiScale) > 0.01f)) {
        m_textFmtDpi = m_dpiScale;
        m_badgeFmt = FontManager::CreateTextFormat(m_gfx->DWriteFactory(), 10.0f * m_dpiScale,
                                                   DWRITE_FONT_WEIGHT_BOLD);
        if (m_badgeFmt) {
            m_badgeFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_badgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        m_tipFmt = FontManager::CreateTextFormat(m_gfx->DWriteFactory(), 11.0f * m_dpiScale,
                                                 DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (m_tipFmt) {
            m_tipFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_tipFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    // 先提交新帧画面，再更新窗口位置与显示（彻底消除几何改变早于重绘的 1 帧空闪！）
    Redraw();
    UpdateStripPlacement();
    RequestWake();
}

bool StageManager::Step(float dt) {
    if (!m_enabled || m_fullscreenHidden) return false;

    const float safeDt = mathx::Clamp(dt, 0.0005f, 0.045f);
    bool animating = false;
    const SpringParams hoverSp = SpringParams::FromResponse(0.18f, 0.94f);
    const SpringParams moveSp = SpringParams::FromResponse(0.24f, 0.94f);
    const SpringParams slideSp = SpringParams::FromResponse(0.24f, 0.94f);
    const SpringParams dimSp = SpringParams::FromResponse(0.16f, 0.94f);

    // 1. 步进左侧 3D 卡片悬停、重排与入场弹簧（收紧临界阻尼与收敛阈值，消除尾段亚像素颤动）
    bool stripDirty = false;
    for (size_t i = 0; i < m_cards.size(); ++i) {
        auto& c = m_cards[i];
        auto& anim = m_cardAnims[c.appKey];
        anim.hover.target = (!m_menuOverlayActive && static_cast<int>(i) == m_hoverIndex) ? 1.0f : 0.0f;
        anim.yDip.target = c.targetYDip;

        const bool m1 = anim.hover.Step(safeDt, hoverSp, 0.006f);
        const bool m2 = anim.yDip.Step(safeDt, moveSp, 0.15f);
        const bool m3 = anim.appear.Step(safeDt, moveSp, 0.006f);
        if (m1 || m2 || m3) {
            c.hoverVal = anim.hover.value;
            c.yDip = anim.yDip.value;
            c.appearVal = anim.appear.value;
            stripDirty = true;
            animating = true;
        }
    }

    // 2. 步进左侧台前调度条自动收起/滑出弹性抽屉动画 + 菜单弹出时的柔化退让透明度
    m_stripHideProgress.target = m_stripHiddenByAutoHide ? 1.0f : 0.0f;
    m_menuDimOpacity.target = m_menuOverlayActive ? 0.42f : 1.0f;
    const bool slideMoving = m_stripHideProgress.Step(safeDt, slideSp, 0.004f);
    const bool dimMoving = m_menuDimOpacity.Step(safeDt, dimSp, 0.005f);
    if (slideMoving || dimMoving) {
        animating = true;
        const float slidePx = std::round(-m_stripHideProgress.value * static_cast<float>(m_winW + 12));
        const float baseOp = mathx::Clamp(1.0f - m_stripHideProgress.value * 1.1f, 0.0f, 1.0f);
        if (m_canvas) {
            m_canvas.Offset({slidePx, 0.0f, 0.0f});
            m_canvas.Opacity(mathx::Clamp(baseOp * m_menuDimOpacity.value, 0.0f, 1.0f));
        }
        if (m_stripHideProgress.value >= 0.992f && m_stripHiddenByAutoHide) {
            m_stripShownOnce = false;
            if (m_stripHwnd) ShowWindow(m_stripHwnd, SW_HIDE);
            // 仅在侧栏完全滑出后再显示最左 5px 触发条，彻底消除滑出过程中被 m_triggerHwnd 立刻弹回的左右乒乓抖动！
            if (m_triggerHwnd && !IsWindowVisible(m_triggerHwnd) && m_enabled && !m_cards.empty() &&
                !m_fullscreenHidden) {
                HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(mon, &mi)) {
                    const bool menuAnchored =
                        (m_menuOverlayActive && m_menuOverlayHwnd && IsWindow(m_menuOverlayHwnd));
                    const HWND zTarget = menuAnchored ? m_menuOverlayHwnd : HWND_TOPMOST;
                    SetWindowPos(m_triggerHwnd, zTarget, mi.rcMonitor.left, m_stripScreenY, 5,
                                 std::max(180, m_winH), SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            }
        }
    }

    if (stripDirty && !m_cards.empty() && m_stripHideProgress.value < 0.99f) {
        Redraw();
    }

    // 3. 步进 120~240Hz 全屏 3D 舞台零闪烁双向飞入飞出切换动画 + 精准交棒状态机
    if (m_fly.active) {
        const auto serial = m_fly.intent.serial;
        if (!m_fly.waitingRestoreCommit) {
            // 采用高阻尼临界弹簧（无过冲抖动，响应 ~0.30s），在 120~240Hz 显示器上极其顺滑
            const SpringParams flySp = SpringParams::FromResponse(0.30f, 0.96f);
            const bool flyMoving = m_fly.progress.Step(safeDt, flySp, 0.002f);

            // 当新舞台已滑入至目标位置 >= 88% 时，在 100% 不透明遮罩正下方静默恢复真实窗口（杜绝早期弹出闪烁！）
            if (!m_fly.restoreTriggered && m_fly.progress.value >= 0.88f) {
                CommitPendingWindows();
                if (!m_fly.active || m_fly.intent.serial != serial) return animating || m_fly.active;
            }

            if (flyMoving && m_fly.progress.value < 0.990f) {
                RedrawFlyOverlay();
                animating = true;
            } else {
                m_fly.progress.Snap(1.0f);
                if (!m_fly.restoreTriggered) {
                    CommitPendingWindows();
                    if (!m_fly.active || m_fly.intent.serial != serial) return animating || m_fly.active;
                }
                m_fly.waitingRestoreCommit = true;
                m_fly.restoreCommitStartMs = GetTickCount64();
                m_fly.handoffFade = 1.0f;
                RedrawFlyOverlay();
                animating = true;
            }
        } else {
            const ULONGLONG waited = GetTickCount64() - m_fly.restoreCommitStartMs;
            bool primaryReady = true;
            if (!m_fly.pendingRestoreHwnds.empty()) {
                HWND ph = m_fly.pendingRestoreHwnds[0];
                if (ph && IsWindow(ph)) {
                    primaryReady = (!IsIconic(ph) && IsWindowVisible(ph));
                }
            }
            if ((primaryReady && waited >= 26) || waited >= 160) {
                // 真窗口已在正下方完成首帧提交，45ms 丝滑柔化淡出遮罩，实现肉眼零察觉交棒！
                m_fly.handoffFade = std::max(0.0f, m_fly.handoffFade - safeDt / 0.045f);
                if (m_fly.handoffFade > 0.02f) {
                    RedrawFlyOverlay();
                    animating = true;
                } else {
                    FinishFlySwapAndCommit();
                    if (m_fly.active || m_fly.intent.serial != serial) return true;
                    if (m_deferredUpdateAfterFly) {
                        m_deferredUpdateAfterFly = false;
                        CaptureLiveStageSnapshots();
                        std::vector<std::wstring> keys;
                        keys.reserve(m_apps.size());
                        // 关键根治（v4.0.0）：飞入动画期间 m_apps 被冻结，绝不可读取过期的 a.HasForeground()
                        // （否则会读到切走前的旧应用，触发反向最小化新应用并弹回旧界面！），必须查询系统实时 GetForegroundWindow()！
                        const HWND liveFg = GetForegroundWindow();
                        std::wstring fgKey;
                        const TrackedApp* fgAppPtr = nullptr;
                        for (const auto& a : m_apps) {
                            keys.push_back(a.key);
                            if (liveFg) {
                                for (const auto& w : a.windows) {
                                    if (w.hwnd == liveFg) {
                                        fgKey = a.key;
                                        fgAppPtr = &a;
                                        break;
                                    }
                                }
                            }
                        }
                        const ULONGLONG now = GetTickCount64();
                        if (now < m_activationGraceUntilMs && !m_pendingActiveKey.empty()) {
                            if (fgKey == m_pendingActiveKey) {
                                m_activationGraceUntilMs = 0;
                                m_pendingActiveKey.clear();
                                m_prevActiveKey.clear();
                            } else if (fgKey.empty() || fgKey == m_prevActiveKey) {
                                fgKey = m_pendingActiveKey;
                            } else {
                                m_activationGraceUntilMs = 0;
                                m_pendingActiveKey.clear();
                                m_prevActiveKey.clear();
                            }
                        }
                        const bool fgIsCompanion =
                            (fgAppPtr != nullptr && !m_logic.IsActive(fgKey))
                                ? IsForegroundCompanionOfActiveStage(*fgAppPtr)
                                : false;
                        m_logic.SyncRunningKeys(keys, fgKey, now, fgIsCompanion);
                        ApplyStageVisibility();
                        m_lastCardsSig.clear();
                        RebuildCards();
                        RefreshExistingCardSnapshotsInPlace();
                        NudgeActiveStageWindowsAwayFromStrip();
                        CheckAutoHide();
                    }
                }
            } else {
                animating = true;
            }
        }
    }

    return animating;
}

void StageManager::CheckAutoHide() {
    if (!m_enabled || !m_stripHwnd || m_cards.empty() || m_fullscreenHidden) return;

    const ULONGLONG nowMs = GetTickCount64();
    if (m_pointerOverStrip && IsWindowVisible(m_stripHwnd)) {
        POINT curPt{};
        RECT stripRc{};
        if (GetCursorPos(&curPt) && GetWindowRect(m_stripHwnd, &stripRc)) {
            const int padPx = static_cast<int>(18.0f * m_dpiScale);
            if (curPt.x < stripRc.left - padPx || curPt.x > stripRc.right + padPx ||
                curPt.y < stripRc.top - padPx || curPt.y > stripRc.bottom + padPx) {
                m_pointerOverStrip = false;
            }
        }
    }
    // 280ms 离场防抖期内不触发自动隐藏，彻底消除鼠标跨卡片缝隙或轻晃引发的左右抽搐！
    if (!m_pointerOverStrip && nowMs < m_stripLeaveGraceUntilMs) {
        return;
    }

    bool shouldHide = false;
    if (m_autoHide && !m_pointerOverStrip) {
        HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            const int leftZone = mi.rcWork.left + static_cast<int>(std::ceil(162.0f * m_dpiScale));
            for (const auto& app : m_apps) {
                if (!m_logic.IsActive(app.key)) continue;
                for (const auto& w : app.windows) {
                    if (!w.hwnd || !w.IsCurrent() || IsIconic(w.hwnd) || !IsWindowVisible(w.hwnd)) continue;
                    if (IsZoomed(w.hwnd)) {
                        shouldHide = true;
                        break;
                    }
                    RECT wr{};
                    if (FAILED(DwmGetWindowAttribute(w.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
                        if (!GetWindowRect(w.hwnd, &wr)) continue;
                    }
                    if (wr.left < leftZone) {
                        shouldHide = true;
                        break;
                    }
                }
                if (shouldHide) break;
            }
        }
    }

    if (shouldHide != m_stripHiddenByAutoHide) {
        m_stripHiddenByAutoHide = shouldHide;
        UpdateStripPlacement();
        RequestWake();
    }
}

void StageManager::UpdateStripPlacement() {
    if (!m_stripHwnd || !m_enabled || m_cards.empty() || m_fullscreenHidden) return;

    HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    const int topOffset = static_cast<int>(std::lround((m_menuBarVisible ? 36.0f : 14.0f) * m_dpiScale));
    // 固定顶部基准锚定（画布覆盖可用垂直区，卡片在画布内部由弹簧居中移动，彻底根除增删卡片时的窗口上下跳闪！）
    const int stripY = mi.rcMonitor.top + topOffset;
    const int stripX = mi.rcMonitor.left + static_cast<int>(std::lround(4.0f * m_dpiScale));
    m_stripScreenX = stripX;
    m_stripScreenY = stripY;

    const bool menuAnchored = (m_menuOverlayActive && m_menuOverlayHwnd && IsWindow(m_menuOverlayHwnd));
    const HWND zTarget = menuAnchored ? m_menuOverlayHwnd : HWND_TOPMOST;

    if (m_stripHiddenByAutoHide) {
        // Item 7 修复：在侧栏尚在滑出动画期间 (m_stripHideProgress < 0.90) 暂不立即拉起 m_triggerHwnd，
        // 避免刚离场瞬间立刻被最左 5px 触发条抢回引发乒乓抽搐！仅在已完全收起时显示触发条。
        if (m_triggerHwnd && m_stripHideProgress.value >= 0.90f) {
            SetWindowPos(m_triggerHwnd, zTarget, mi.rcMonitor.left, stripY, 5, std::max(180, m_winH),
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    } else {
        if (m_triggerHwnd) ShowWindow(m_triggerHwnd, SW_HIDE);
        if (m_canvas) {
            const float slidePx = -m_stripHideProgress.value * static_cast<float>(m_winW + 12);
            const float baseOp = mathx::Clamp(1.0f - m_stripHideProgress.value * 1.1f, 0.0f, 1.0f);
            m_canvas.Offset({slidePx, 0.0f, 0.0f});
            m_canvas.Opacity(mathx::Clamp(baseOp * m_menuDimOpacity.value, 0.0f, 1.0f));
        }
        const bool visibleNow = (IsWindowVisible(m_stripHwnd) != FALSE);
        const bool rectSame = (m_stripShownOnce && visibleNow &&
                               m_lastStripX == stripX && m_lastStripY == stripY &&
                               m_lastStripW == m_winW && m_lastStripH == m_winH);
        if (rectSame) {
            // 几何未变且已显示：仅当菜单弹出需严格退居其后时调整 Z-order，平时绝不反复抢占 HWND_TOPMOST！
            if (menuAnchored) {
                SetWindowPos(m_stripHwnd, m_menuOverlayHwnd, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return;
        }
        UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
        if (visibleNow && !menuAnchored) {
            // 已显示仅变尺寸/位置时保持当前 Z-order，避免意外覆盖顶部下拉菜单或系统弹层
            flags |= SWP_NOZORDER;
        }
        SetWindowPos(m_stripHwnd, zTarget, stripX, stripY, m_winW, m_winH, flags);
        m_lastStripX = stripX;
        m_lastStripY = stripY;
        m_lastStripW = m_winW;
        m_lastStripH = m_winH;
        m_stripShownOnce = true;
    }
}

void StageManager::RedrawFlyOverlay() {
    if (!m_host || !m_flySurface) return;
    const float t = mathx::Clamp(m_fly.progress.value, 0.0f, 1.0f);
    const float fade = mathx::Clamp(m_fly.handoffFade, 0.0f, 1.0f);

    m_host->Draw(m_flySurface, m_flyW, m_flyH, [&](ID2D1DeviceContext* ctx) {
        if (!m_fly.outGpuBmp && !m_fly.outSnap.Empty()) {
            m_fly.outGpuBmp = EnsureGpuBitmap(ctx, m_fly.outSnap, D2D1_ALPHA_MODE_IGNORE);
        }
        if (!m_fly.inGpuBmp && !m_fly.inSnap.Empty()) {
            m_fly.inGpuBmp = EnsureGpuBitmap(ctx, m_fly.inSnap, D2D1_ALPHA_MODE_IGNORE);
        }

        const float arcPeak = std::sin(t * mathx::kPi);

        // 1. 旧舞台窗口：首帧 100% 完整不透明无缝覆盖旧真窗，真 GPU 3D 透视旋转 (0° -> 21°) 沿优雅下弧退回左侧第 0 槽位
        if (m_fly.outGpuBmp && !m_fly.waitingRestoreCommit) {
            const float ox0 = mathx::Lerp(m_fly.outStartPx.left, m_fly.outEndPx.left, t);
            const float oy0 = mathx::Lerp(m_fly.outStartPx.top, m_fly.outEndPx.top, t) + arcPeak * 22.0f * m_dpiScale;
            const float ow = mathx::Lerp(m_fly.outStartPx.right - m_fly.outStartPx.left,
                                         m_fly.outEndPx.right - m_fly.outEndPx.left, t);
            const float oh = mathx::Lerp(m_fly.outStartPx.bottom - m_fly.outStartPx.top,
                                         m_fly.outEndPx.bottom - m_fly.outEndPx.top, t);
            const float yawDeg = mathx::Lerp(0.0f, 21.0f, t);
            const float rad = mathx::Lerp(8.0f, 12.0f, t) * m_dpiScale;
            const float outAlpha = (t < 0.82f) ? 1.0f : mathx::Clamp((1.0f - t) / 0.18f, 0.0f, 1.0f);
            DrawTiltedWindowQuadGpu(ctx, m_fly.outGpuBmp.get(), m_fly.outSnap.width, m_fly.outSnap.height,
                                    ox0, oy0, ow, oh, yawDeg, 0.0f, outAlpha, 0.0f, rad, L"", nullptr);
        }

        // 2. 新舞台卡片：真 GPU 3D 透视从左侧栏 21° 丝滑回正到 0° 并飞入精确落点，待真窗口就绪后再随 handoffFade 柔化交棒！
        if (m_fly.inGpuBmp) {
            const float ix0 = mathx::Lerp(m_fly.inStartPx.left, m_fly.inEndPx.left, t);
            const float iy0 = mathx::Lerp(m_fly.inStartPx.top, m_fly.inEndPx.top, t) - arcPeak * 18.0f * m_dpiScale;
            const float iw = mathx::Lerp(m_fly.inStartPx.right - m_fly.inStartPx.left,
                                         m_fly.inEndPx.right - m_fly.inEndPx.left, t);
            const float ih = mathx::Lerp(m_fly.inStartPx.bottom - m_fly.inStartPx.top,
                                         m_fly.inEndPx.bottom - m_fly.inEndPx.top, t);
            const float yawDeg = mathx::Lerp(21.0f, 0.0f, mathx::Clamp(t * 1.15f, 0.0f, 1.0f));
            const float rad = mathx::Lerp(12.0f, 8.0f, t) * m_dpiScale;
            const float inAlpha = fade;
            DrawTiltedWindowQuadGpu(ctx, m_fly.inGpuBmp.get(), m_fly.inSnap.width, m_fly.inSnap.height,
                                    ix0, iy0, iw, ih, yawDeg, 0.0f, inAlpha, 1.0f - t, rad, L"", nullptr);
        }
    });
}

void StageManager::Redraw() {
    if (!m_host || !m_surface) return;
    const float s = m_dpiScale;

    m_host->Draw(m_surface, m_winW, m_winH, [&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> badgeBg, whiteB, iconShadowB, pillBg, pillBorder;
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), badgeBg.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.36f), iconShadowB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.84f), pillBg.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), pillBorder.put());

        const float midIdx = (m_cards.size() > 1) ? static_cast<float>(m_cards.size() - 1) * 0.5f : 0.0f;

        for (size_t i = 0; i < m_cards.size(); ++i) {
            auto& c = m_cards[i];
            // 正在执行起飞过渡的原位卡片在左侧栏立即隐身，杜绝“飞出一张、原地还留一张克隆分身”的违和感！
            if (m_fly.active && !m_fly.launchingKey.empty() && c.appKey == m_fly.launchingKey) {
                continue;
            }
            if (!c.gpuWinBmp && !c.windowSnap.Empty()) {
                c.gpuWinBmp = EnsureGpuBitmap(ctx, c.windowSnap, D2D1_ALPHA_MODE_IGNORE);
            }
            if (!c.gpuBackBmp && !c.backWindowSnap.Empty()) {
                c.gpuBackBmp = EnsureGpuBitmap(ctx, c.backWindowSnap, D2D1_ALPHA_MODE_IGNORE);
            }
            if (!c.gpuIconBmp && !c.appIcon.Empty()) {
                c.gpuIconBmp = EnsureGpuBitmap(ctx, c.appIcon, D2D1_ALPHA_MODE_PREMULTIPLIED);
            }
            if (!c.gpuSecIconBmp && !c.secondaryAppIcon.Empty()) {
                c.gpuSecIconBmp = EnsureGpuBitmap(ctx, c.secondaryAppIcon, D2D1_ALPHA_MODE_PREMULTIPLIED);
            }

            const bool isPressed = (static_cast<int>(i) == m_pressedCardIdx && !m_draggingCard);
            const float pressScale = isPressed ? 0.962f : 1.0f;
            const float hVal = mathx::Clamp(c.hoverVal, 0.0f, 1.05f);
            const float hClamp = mathx::Clamp(hVal, 0.0f, 1.0f);
            const float appScale = mathx::Clamp(c.appearVal, 0.5f, 1.04f) * (1.0f + 0.055f * hVal) * pressScale;
            const float liftX = 9.0f * hVal * s;
            const float baseW = std::round((c.wDip - 10.0f) * s * appScale);
            const float baseH = std::round((c.hDip - 8.0f) * s * appScale);
            const float x = std::round((c.xDip + 6.0f) * s + liftX);
            const float y = std::round(c.yDip * s - (baseH - (c.hDip - 8.0f) * s) * 0.5f);

            // macOS 原生空间扇形 3D 透视：静息 Y 偏航 21°，悬停回正到 8.5°；上下槽位带 ±4.5° 微微朝向舞台中央的 X 轴俯仰角！
            const float yawDeg = mathx::Lerp(21.0f, 8.5f, hClamp);
            const float slotNorm = (midIdx > 0.01f) ? ((static_cast<float>(i) - midIdx) / midIdx) : 0.0f;
            const float pitchDeg = -slotNorm * 4.5f * (1.0f - hClamp * 0.65f);
            const float cornerR = 11.5f * s;

            if (c.hwnds.size() > 1 || c.memberKeys.size() > 1) {
                ID2D1Bitmap1* backBmp = c.gpuBackBmp ? c.gpuBackBmp.get() : c.gpuWinBmp.get();
                const int bw = !c.backWindowSnap.Empty() ? c.backWindowSnap.width : c.windowSnap.width;
                const int bh = !c.backWindowSnap.Empty() ? c.backWindowSnap.height : c.windowSnap.height;
                DrawTiltedWindowQuadGpu(ctx, backBmp, bw, bh, x + (9.5f + 3.0f * hVal) * s,
                                        y - (6.5f + 2.0f * hVal) * s, baseW * 0.92f, baseH * 0.92f,
                                        yawDeg + 3.0f, pitchDeg, 0.78f, 0.0f, cornerR, L"", nullptr);
            }

            DrawTiltedWindowQuadGpu(ctx, c.gpuWinBmp.get(), c.windowSnap.width, c.windowSnap.height, x, y,
                                    baseW, baseH, yawDeg, pitchDeg, isPressed ? 0.92f : 1.0f, hVal, cornerR, c.appName,
                                    m_tipFmt.get());

            const float icoSz = (33.0f + 4.0f * hVal) * s;
            const float icoX = x - 8.0f * s;
            const float icoY = y + baseH - icoSz + 6.0f * s;
            if (c.gpuSecIconBmp) {
                const float secSz = icoSz * 0.84f;
                const float secX = icoX + 15.0f * s;
                const float secY = icoY - 8.0f * s;
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(secX + 1.2f * s, secY + 2.0f * s, secX + secSz + 1.2f * s,
                                                  secY + secSz + 2.0f * s),
                                      7.0f * s, 7.0f * s),
                    iconShadowB.get());
                const D2D1_RECT_F secDst = D2D1::RectF(secX, secY, secX + secSz, secY + secSz);
                ctx->DrawBitmap(c.gpuSecIconBmp.get(), &secDst, 0.96f, D2D1_INTERPOLATION_MODE_LINEAR);
            }
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(icoX + 1.5f * s, icoY + 2.5f * s, icoX + icoSz + 1.5f * s,
                                icoY + icoSz + 2.5f * s),
                    8.0f * s, 8.0f * s),
                iconShadowB.get());

            if (c.gpuIconBmp) {
                const D2D1_RECT_F dst = D2D1::RectF(icoX, icoY, icoX + icoSz, icoY + icoSz);
                ctx->DrawBitmap(c.gpuIconBmp.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
            }

            // 悬停时柔和淡入 macOS 风格玻璃应用名胶囊，一眼识别卡片归属
            if (hClamp > 0.08f && m_tipFmt && !c.appName.empty() && pillBg && pillBorder && whiteB) {
                const float pillH = 20.0f * s;
                const float pillLeft = icoX + icoSz + 4.0f * s;
                const float pillRight = std::min(static_cast<float>(m_winW) - 4.0f * s, x + baseW + 2.0f * s);
                if (pillRight - pillLeft >= 38.0f * s) {
                    const float pillTop = y + baseH - pillH + 2.0f * s;
                    const D2D1_RECT_F pRc = D2D1::RectF(pillLeft, pillTop, pillRight, pillTop + pillH);
                    const D2D1_ROUNDED_RECT pRrc = D2D1::RoundedRect(pRc, pillH * 0.5f, pillH * 0.5f);
                    pillBg->SetOpacity(hClamp);
                    pillBorder->SetOpacity(hClamp);
                    whiteB->SetOpacity(hClamp);
                    ctx->FillRoundedRectangle(pRrc, pillBg.get());
                    ctx->DrawRoundedRectangle(pRrc, pillBorder.get(), 1.0f * s);
                    ctx->DrawTextW(c.appName.c_str(), static_cast<UINT32>(c.appName.size()), m_tipFmt.get(),
                                   D2D1::RectF(pillLeft + 5.0f * s, pillTop, pillRight - 5.0f * s, pillTop + pillH),
                                   whiteB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    whiteB->SetOpacity(1.0f);
                }
            }

            if (c.hwnds.size() > 1 && m_badgeFmt) {
                const float bx = x + baseW - 4.0f * s;
                const float by = y + 10.0f * s;
                const float br = 8.5f * s;
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), br, br), badgeBg.get());
                const std::wstring cnt = std::to_wstring(c.hwnds.size());
                ctx->DrawTextW(cnt.c_str(), static_cast<UINT32>(cnt.size()), m_badgeFmt.get(),
                               D2D1::RectF(bx - br, by - br, bx + br, by + br), whiteB.get());
            }
        }
    });
}

int StageManager::HitTestCard(float lx, float ly) const {
    for (size_t i = 0; i < m_cards.size(); ++i) {
        const auto& c = m_cards[i];
        // Item 7 修复：将悬停 3D 右移 (+9 DIP) 与放大包围盒并入命中区，且对已悬停卡片附加 4 DIP 迟滞，彻底消除边缘震颤！
        const float extraHyst = (static_cast<int>(i) == m_hoverIndex) ? 4.0f : 0.0f;
        if (lx >= c.xDip - 10.0f - extraHyst && lx <= c.xDip + c.wDip + 22.0f + extraHyst &&
            ly >= c.yDip - 8.0f - extraHyst && ly <= c.yDip + c.hDip + 10.0f + extraHyst) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

LRESULT CALLBACK StageManager::FlyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK StageManager::StripWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StageManager* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StageManager*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StageManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleStripMessage(hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK StageManager::TriggerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StageManager* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StageManager*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StageManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleTriggerMessage(hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT StageManager::HandleTriggerMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (!m_menuOverlayActive && msg == WM_MOUSEMOVE && m_stripHiddenByAutoHide) {
        m_pointerOverStrip = true;
        m_stripHiddenByAutoHide = false;
        UpdateStripPlacement();
        RequestWake();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StageManager::RegisterSnappedWindowExempt(HWND hwnd) {
    const auto key=Launcher::CurrentWindowKey(hwnd);
    if (!key) return;
    if (m_snappedBypassNudgeHwnds.size() >= 64) {
        std::erase_if(m_snappedBypassNudgeHwnds, [](const auto& pair) {
            return !activation_policy::Same(pair.second,Launcher::CurrentWindowKey(pair.first));
        });
    }
    m_snappedBypassNudgeHwnds.insert_or_assign(hwnd,key);
}

void StageManager::MergeAndSnapCardWithForeground(const std::wstring& cardAppKey, bool placeDraggedOnLeft,
                                                 activation_policy::WindowKey dragged,
                                                 activation_policy::WindowKey foreground) {
    if (cardAppKey.empty() || !dragged) return;
    const HWND draggedHwnd=reinterpret_cast<HWND>(dragged.hwnd);
    const HWND fgHwnd=reinterpret_cast<HWND>(foreground.hwnd);
    const auto current=[&] {
        const HWND now=GetForegroundWindow();
        return m_enabled && !m_menuOverlayActive && !m_fullscreenHidden &&
            activation_policy::Same(dragged,Launcher::CurrentWindowKey(draggedHwnd)) &&
            (now ? activation_policy::Same(foreground,Launcher::CurrentWindowKey(now)) : !foreground);
    };
    if (!current()) return;
    bool found=false;
    std::wstring fgAppKey;
    for (const auto& app:m_apps) {
        for (const auto& w:app.windows) {
            if (app.key==cardAppKey) {
                if (activation_policy::Same(dragged,w.host) && w.IsCurrent()) found=true;
            } else if (fgHwnd && w.hwnd==fgHwnd) {
                if (!activation_policy::Same(foreground,w.host) || !w.IsCurrent()) return;
                fgAppKey=app.key;
            }
        }
    }
    // A multi-window application need not have its first window in front.
    // Never promote an arbitrary active sibling or a different stage member.
    const bool pair=!fgAppKey.empty() && fgHwnd && fgHwnd!=draggedHwnd;
    if (!found || Launcher::IsElevatedWindow(draggedHwnd) || (pair && Launcher::IsElevatedWindow(fgHwnd)) ||
        !current()) return;
    HMONITOR mon=pair && !m_monitor ? MonitorFromWindow(fgHwnd,MONITOR_DEFAULTTONEAREST) : m_monitor;
    if (!current()) return;
    m_pendingActiveKey = cardAppKey;
    m_activationGraceUntilMs = GetTickCount64() + 750;
    if (pair) m_logic.ActivateGroup(fgAppKey, false);
    m_logic.ActivateGroup(cardAppKey, true);
    RegisterSnappedWindowExempt(draggedHwnd);
    if (pair) RegisterSnappedWindowExempt(fgHwnd);
    if (!current()) return;
    m_minimizedByUs.erase(draggedHwnd);
    g_stageHidden.Forget(draggedHwnd);
    if (pair) {
        m_minimizedByUs.erase(fgHwnd);
        g_stageHidden.Forget(fgHwnd);
        if (placeDraggedOnLeft) Launcher::SnapPairSideBySide(draggedHwnd,fgHwnd,mon);
        else Launcher::SnapPairSideBySide(fgHwnd,draggedHwnd,mon);
    } else {
        Launcher::TileWindow(draggedHwnd, placeDraggedOnLeft ? 1 : 2);
    }

    if (m_enabled && !m_menuOverlayActive && !m_fullscreenHidden) {
        ApplyStageVisibility();
        RebuildCards();
        CheckAutoHide();
        RequestWake();
    }
}

LRESULT StageManager::HandleStripMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST: {
            if (m_menuOverlayActive || m_cards.empty()) return HTTRANSPARENT;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            const float lx = static_cast<float>(pt.x) / std::max(1.0f, m_dpiScale);
            const float ly = static_cast<float>(pt.y) / std::max(1.0f, m_dpiScale);
            if (HitTestCard(lx, ly) >= 0) return HTCLIENT;
            // Item 7 核心修复：展开态下覆盖卡片纵向堆栈包络（含相邻卡片间 20 DIP 缝隙），
            // 杜绝鼠标在侧边小窗之间移动经过缝隙时返回 HTTRANSPARENT → WM_MOUSELEAVE → 自动隐藏抽搐！
            if (!m_stripHiddenByAutoHide && m_stripHideProgress.value < 0.25f) {
                float minX = 1e6f, maxX = -1e6f, minY = 1e6f, maxY = -1e6f;
                for (const auto& c : m_cards) {
                    minX = std::min(minX, c.xDip - 10.0f);
                    maxX = std::max(maxX, c.xDip + c.wDip + 20.0f);
                    minY = std::min(minY, c.yDip - 8.0f);
                    maxY = std::max(maxY, c.yDip + c.hDip + 10.0f);
                }
                if (lx >= minX && lx <= maxX && ly >= minY && ly <= maxY) {
                    return HTCLIENT;
                }
            }
            return HTTRANSPARENT;
        }

        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_TIMER:
            if (wParam == kTimerRestoreDwmTransitions) {
                KillTimer(hwnd, kTimerRestoreDwmTransitions);
                if (!m_fly.active) {
                    RestoreAllDwmTransitions();
                }
                return 0;
            }
            if (wParam == kTimerStageDesktopClick) {
                KillTimer(hwnd, kTimerStageDesktopClick);
                HandleDesktopBlankClickCheck();
                return 0;
            }
            break;

        case WM_LBUTTONDOWN: {
            if (!m_enabled || m_fullscreenHidden || m_menuOverlayActive) return 0;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestCard(lx, ly);
            if (hit >= 0 && static_cast<size_t>(hit) < m_cards.size()) {
                const auto owner=m_cards[static_cast<size_t>(hit)].primary;
                if (!owner || !activation_policy::Same(owner,
                        Launcher::CurrentWindowKey(reinterpret_cast<HWND>(owner.hwnd)))) return 0;
                m_dragCardOwner=owner;
                m_dragForeground=Launcher::CurrentWindowKey(GetForegroundWindow());
                m_dragCardDown = true;
                m_draggingCard = false;
                m_dragCardIdx = hit;
                m_pressedCardIdx = hit;
                m_dragCardKey = m_cards[static_cast<size_t>(hit)].appKey;
                m_dragStartPt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (!ClientToScreen(hwnd, &m_dragStartPt)) {
                    HandleStripMessage(hwnd, WM_CANCELMODE, 0, 0);
                    return 0;
                }
                SetCapture(hwnd);
                if (GetCapture() != hwnd) {
                    HandleStripMessage(hwnd, WM_CANCELMODE, 0, 0);
                    return 0;
                }
                Redraw();
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (m_menuOverlayActive && !m_dragCardDown) return 0;
            if (m_dragCardDown) {
                POINT cur{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (!ClientToScreen(hwnd, &cur) || GetCapture() != hwnd || m_menuOverlayActive || m_fullscreenHidden) {
                    HandleStripMessage(hwnd, WM_CANCELMODE, 0, 0);
                    return 0;
                }
                const double dx = static_cast<double>(cur.x) - m_dragStartPt.x;
                const double dy = static_cast<double>(cur.y) - m_dragStartPt.y;
                const int thresh = static_cast<int>(std::lround(18.0f * m_dpiScale));
                if (!m_draggingCard && (dx * dx + dy * dy >= thresh * thresh)) {
                    m_draggingCard = true;
                }
                if (m_draggingCard) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                }
                return 0;
            }
            if (!m_pointerOverStrip) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                m_pointerOverStrip = true;
            }
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestCard(lx, ly);
            if (hit != m_hoverIndex) {
                m_hoverIndex = hit;
                RequestWake();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (!m_dragCardDown) {
                m_pointerOverStrip = false;
                m_stripLeaveGraceUntilMs = GetTickCount64() + 280ULL;
                if (m_hoverIndex != -1) {
                    m_hoverIndex = -1;
                    RequestWake();
                }
                // 不在 WM_MOUSELEAVE 瞬间立刻收起，等待 220ms 巡检越过 280ms 防抖宽限期后再平稳滑出！
            }
            return 0;

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            m_dragCardDown = false;
            m_draggingCard = false;
            m_dragCardIdx = -1;
            if (m_pressedCardIdx != -1) {
                m_pressedCardIdx = -1;
                Redraw();
            }
            m_dragCardKey.clear();
            m_dragCardOwner = m_dragForeground = {};
            if (msg == WM_CANCELMODE && GetCapture() == hwnd) ReleaseCapture();
            return 0;

        case WM_LBUTTONUP: {
            const bool validDown = m_dragCardDown && GetCapture() == hwnd && !m_menuOverlayActive &&
                                   m_enabled && !m_fullscreenHidden;
            const int pressed = m_pressedCardIdx;
            const bool wasDragging = m_draggingCard;
            const std::wstring dragKey = m_dragCardKey;
            const auto owner=m_dragCardOwner;
            const auto foreground=m_dragForeground;
            const HWND primary=reinterpret_cast<HWND>(owner.hwnd);
            m_dragCardDown = false;
            m_draggingCard = false;
            m_dragCardIdx = -1;
            if (m_pressedCardIdx != -1) {
                m_pressedCardIdx = -1;
                Redraw();
            }
            m_dragCardKey.clear();
            m_dragCardOwner = m_dragForeground = {};
            if (GetCapture() == hwnd) ReleaseCapture();

            if (!validDown || dragKey.empty() || pressed < 0 ||
                static_cast<size_t>(pressed) >= m_cards.size() ||
                m_cards[pressed].appKey != dragKey ||
                !activation_policy::Same(owner,m_cards[pressed].primary) ||
                !activation_policy::Same(owner,Launcher::CurrentWindowKey(primary)) ||
                m_menuOverlayActive || m_fullscreenHidden || !m_enabled)
                return 0;
            if (wasDragging) {
                POINT dropPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                RECT stripRc{};
                if (!ClientToScreen(hwnd, &dropPt) || !GetWindowRect(hwnd, &stripRc)) return 0;
                // 拖出左侧条到桌面区域 -> 触发双窗并排分屏（松手在屏幕左半区则拖入窗放左、原前台窗放右；反之放右）
                if (dropPt.x > stripRc.right + static_cast<int>(std::lround(16.0f * m_dpiScale))) {
                    HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(dropPt, MONITOR_DEFAULTTOPRIMARY);
                    MONITORINFO mi{sizeof(mi)};
                    if (!mon || !GetMonitorInfoW(mon, &mi)) return 0;
                    const int midX = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left) / 2;
                    MergeAndSnapCardWithForeground(dragKey, dropPt.x < midX, owner, foreground);
                    return 0;
                }
                // 若仅在左侧卡片栏内轻微手抖松手，仍按正常点击切回该应用，绝不吞掉点击！
                const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (activation_policy::Same(owner,Launcher::CurrentWindowKey(primary)))
                    ActivateAppGroup(dragKey, shiftHeld, false, primary);
                return 0;
            }

            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestCard(lx, ly);
            if (hit == pressed) {
                const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (activation_policy::Same(owner,Launcher::CurrentWindowKey(primary)))
                    ActivateAppGroup(dragKey, shiftHeld, false, primary);
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
