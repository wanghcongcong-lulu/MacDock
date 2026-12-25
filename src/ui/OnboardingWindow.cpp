#include "pch.h"
#include "app/DesignTokens.h"
#include "ui/PanelFit.h"

#include "app/Config.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "resource.h"
#include "ui/OnboardingWindow.h"

namespace {

constexpr wchar_t kOnboardingClass[] = L"MacDockOnboardingWindow";
constexpr UINT_PTR kTimerOnboardingAnim = 911;

constexpr UINT kSlideResourceIds[5] = {
    IDR_ONBOARDING_SLIDE_1,
    IDR_ONBOARDING_SLIDE_2,
    IDR_ONBOARDING_SLIDE_3,
    IDR_ONBOARDING_SLIDE_4,
    IDR_ONBOARDING_SLIDE_5,
};

struct SlideCopy {
    const wchar_t* eyebrow;
    const wchar_t* title;
    const wchar_t* body;
};

const SlideCopy kFreshSlides[5] = {
    {L"1 / 5　偏好设置", L"先找到设置和任务栏",
     L"右键程序坞，选择“偏好设置”。在设置中按 Ctrl+F 搜索“原生任务栏”，即可恢复 Windows 任务栏。"},
    {L"2 / 5　程序坞与菜单栏", L"选一种适合桌面的外观",
     L"打开“程序坞外观”，试试晨曦、夜航或专注。点“撤销”即可回到上一个方案。菜单栏颜色可以单独调整。"},
    {L"3 / 5　台前调度", L"把一组窗口放到一边",
     L"在控制中心打开台前调度。点桌面空白处收起当前窗口，再点屏幕边缘的分组，就能一起恢复。"},
    {L"4 / 5　小组件与便签", L"常用信息，放在手边",
     L"右键小组件可以调整大小。点菜单栏日期，切到“小组件与便签”，就能写下备忘，按 Esc 结束编辑。"},
    {L"5 / 5　快捷键", L"让快搜和聚焦随时可用",
     L"在“启动台与快捷键”中按需启用双击 Ctrl。试试输入 100+10% 或 3 公斤转斤。在聚焦里输入“专注 25 分钟”可启动计时。"},
};

const SlideCopy kUpgradeSlides[5] = {
    {L"1 / 5　设置导航", L"用 Ctrl+F 找到所需设置",
     L"输入关键词，用上下键选择，再按回车跳转。按 Alt+方向键可以前进或返回。要恢复 Windows 任务栏，可搜索“原生任务栏”。"},
    {L"2 / 5　程序坞与菜单栏", L"先看预览，再切换外观",
     L"在“程序坞外观”中选择晨曦、夜航或专注，点“撤销”即可恢复。顶部菜单栏和通知也能单独调整。"},
    {L"3 / 5　应用与窗口", L"同名应用也能分清",
     L"聚焦会列出不同路径和启动配置，启动台会给同名项编号。需要一起切换多个窗口时，可以在控制中心开启台前调度。"},
    {L"4 / 5　小组件与便签", L"小屏幕上也能查看和编辑",
     L"点菜单栏日期，切到“小组件与便签”。分辨率变化时，通知中心会跟随桌面调整，便签和当前页面会保留。"},
    {L"5 / 5　快搜与聚焦", L"计算、换算和专注计时",
     L"双击 Ctrl 打开快搜后，可以点示例试算。打开聚焦，输入“专注 25 分钟”，回车后在灵动岛暂停、继续或加时。"},
};

D2D1_RECT_F MakeDipRect(float x, float y, float w, float h, float s) {
    return D2D1::RectF(x * s, y * s, (x + w) * s, (y + h) * s);
}

IconBitmap DecodeRcDataImage(HINSTANCE hInst, UINT resId) {
    IconBitmap out;
    if (!hInst) return out;
    HRSRC hRes = FindResourceW(hInst, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hRes) return out;
    const DWORD byteCount = SizeofResource(hInst, hRes);
    HGLOBAL hMem = LoadResource(hInst, hRes);
    if (!hMem || byteCount == 0) return out;
    void* rawPtr = LockResource(hMem);
    if (!rawPtr) return out;

    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return out;
    }
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapDecoder> dec;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(rawPtr), byteCount)) ||
        FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, dec.put())) ||
        FAILED(dec->GetFrame(0, frame.put())) ||
        FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
        return out;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return out;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    if (FAILED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out.bgra.size()), out.bgra.data()))) {
        out = {};
    }
    return out;
}

}  // namespace

OnboardingWindow::~OnboardingWindow() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerOnboardingAnim);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void OnboardingWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                  std::function<void(bool openSettings)> onDismissed) {
    m_hInst = hInst;
    m_host = &host;
    m_gfx = &gfx;
    m_onDismissed = std::move(onDismissed);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &OnboardingWindow::WndProc;
    wc.lpszClassName = kOnboardingClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kOnboardingClass,
                             L"欢迎使用 MacDock", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;
    m_glass.Attach(m_hwnd, host, gfx, true);
}

void OnboardingWindow::EnsureFormats() {
    if (!m_gfx || !m_gfx->DWriteFactory()) return;
    if (m_titleFmt && std::fabs(m_formatsDpi - m_dpiScale) < 0.01f &&
        m_formatsAppleFont == m_useAppleFont) {
        return;
    }
    m_formatsDpi = m_dpiScale;
    m_formatsAppleFont = m_useAppleFont;
    IDWriteFactory* dw = m_gfx->DWriteFactory();
    auto makeFmt = [&](float dipSize, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align, bool wrap) {
        auto fmt = m_useAppleFont
                       ? FontManager::CreateAppleTextFormat(dw, dipSize * m_dpiScale, weight, align, false)
                       : FontManager::CreateTextFormat(dw, dipSize * m_dpiScale, weight);
        if (fmt) {
            fmt->SetTextAlignment(align);
            fmt->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        return fmt;
    };
    m_headerFmt = makeFmt(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_eyebrowFmt = makeFmt(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    m_titleFmt = makeFmt(19.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    m_bodyFmt = makeFmt(12.2f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_btnFmt = makeFmt(12.2f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_calloutFmt = makeFmt(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
}

void OnboardingWindow::EnsureSlideBitmaps(ID2D1DeviceContext* ctx) {
    if (!ctx) return;
    if (!m_cpuBmpsLoaded) {
        m_cpuBmpsLoaded = true;
        for (int i = 0; i < kSlideCount; ++i) {
            m_slideCpuBmps[i] = DecodeRcDataImage(m_hInst, kSlideResourceIds[i]);
        }
    }
    if (m_gpuBmpOwnerCtx != ctx) {
        for (auto& b : m_slideGpuBmps) b = nullptr;
        m_gpuBmpOwnerCtx = ctx;
    }
    for (int i = 0; i < kSlideCount; ++i) {
        if (m_slideGpuBmps[i] || m_slideCpuBmps[i].Empty()) continue;
        const auto& src = m_slideCpuBmps[i];
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(src.width), static_cast<UINT32>(src.height)),
                          src.bgra.data(), static_cast<UINT32>(src.width * 4), &props, m_slideGpuBmps[i].put());
    }
}

void OnboardingWindow::Show(int onboardingMode, const Theme& sysTheme, HMONITOR monitor, float dpiScale,
                            bool useAppleFont) {
    if (!m_hwnd || !m_host || !m_gfx) return;
    m_mode = (onboardingMode == 2) ? 2 : 1;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_useAppleFont = useAppleFont;
    m_darkMode = sysTheme.dark;
    m_slide = 0;
    m_prevSlide = -1;
    m_slideDir = 1;
    m_hoverHit = 0;
    m_dismissNotified = false;
    m_slideStartMs = GetTickCount64();

    // 纯正 macOS 原生窗口材质（浅色：温润象牙白 #F6F6F9；深色：沉静石墨灰 #1E1E22），克制干净、零浮夸特效
    m_theme = m_darkMode ? Theme::Dark(sysTheme.transparency) : Theme::Light(sysTheme.transparency);
    if (m_darkMode) {
        m_theme.tint = RgbaColor{30, 30, 34, 242};
        m_theme.solidTint = RgbaColor{30, 30, 34, 250};
    } else {
        m_theme.tint = RgbaColor{246, 246, 249, 244};
        m_theme.solidTint = RgbaColor{246, 246, 249, 252};
    }

    m_pressedHit=0;
    m_visible=true;
    Layout(monitor);
    if (!mac_hig::a11y::ReducedMotion()) SetTimer(m_hwnd,kTimerOnboardingAnim,33,nullptr);
    LOG(L"OnboardingWindow: shown (mode=%d, version=%s)", m_mode, kMacDockVersionStr);
}

void OnboardingWindow::Layout(HMONITOR monitor,const RECT* suggested) {
    if(m_layingOut || !m_hwnd) return;
    m_layingOut=true;
    const auto mon=monitor ? monitor : MonitorFromWindow(m_hwnd,MONITOR_DEFAULTTONEAREST);
    const auto area=panel_fit::Monitor(mon).rcWork;
    m_dpiScale=panel_fit::Scale(area,panel_fit::Dpi(mon,m_dpiScale),{kCardWidthDip,kCardHeightDip,kShadowPadDip});
    m_glass.ConfigureCard(kCardWidthDip,kCardHeightDip,kShadowPadDip,kCornerRadiusDip,m_dpiScale,m_theme,20,.94f,true);
    const int width=m_glass.WindowWidthPx(),height=m_glass.WindowHeightPx();
    const auto pos=panel_fit::Place(area,width,height,
        suggested ? suggested->left : area.left+(area.right-area.left-width)/2,
        suggested ? suggested->top : area.top+(area.bottom-area.top-height)/2);
    m_pressedHit=0;
    EnsureFormats();
    Redraw();
    SetWindowPos(m_hwnd,HWND_TOPMOST,pos.x,pos.y,width,height,SWP_NOACTIVATE|SWP_SHOWWINDOW);
    m_layingOut=false;
}

void OnboardingWindow::Hide(bool notifyDismissed, bool openSettings) {
    if (!m_hwnd) return;
    KillTimer(m_hwnd, kTimerOnboardingAnim);
    const bool wasVisible = m_visible;
    m_visible = false;
    m_hoverHit = 0;
    ShowWindow(m_hwnd, SW_HIDE);
    ReleaseSurfaces();

    if (notifyDismissed && !m_dismissNotified) {
        m_dismissNotified = true;
        if (m_onDismissed) {
            m_onDismissed(openSettings);
        }
    } else if (wasVisible && !m_dismissNotified && openSettings) {
        m_dismissNotified = true;
        if (m_onDismissed) m_onDismissed(true);
    }
}

void OnboardingWindow::ReleaseSurfaces() {
    for (auto& b : m_slideGpuBmps) b = nullptr;
    for (auto& c : m_slideCpuBmps) c = {};
    m_gpuBmpOwnerCtx = nullptr;
    m_cpuBmpsLoaded = false;
    m_glass.ReleaseSurfaces();
    m_headerFmt = nullptr;
    m_eyebrowFmt = nullptr;
    m_titleFmt = nullptr;
    m_bodyFmt = nullptr;
    m_btnFmt = nullptr;
    m_calloutFmt = nullptr;
    m_formatsDpi = 0.0f;
}

void OnboardingWindow::SwitchToSlide(int nextSlide) {
    const int clamped = std::clamp(nextSlide, 0, kSlideCount - 1);
    if (clamped == m_slide) return;
    m_prevSlide = mac_hig::a11y::ReducedMotion() ? -1 : m_slide;
    m_slideDir = (clamped > m_slide) ? 1 : -1;
    m_slide = clamped;
    m_slideStartMs = GetTickCount64();
    if (m_prevSlide>=0) SetTimer(m_hwnd,kTimerOnboardingAnim,16,nullptr);
    Redraw();
}

int OnboardingWindow::HitTest(float dipX, float dipY) const {
    if (dipX < 0.0f || dipY < 0.0f || dipX > kCardWidthDip || dipY > kCardHeightDip) return 0;

    // 左上角红灯关闭圆点
    const float dxRed = dipX - 22.0f;
    const float dyRed = dipY - 24.0f;
    if (dxRed * dxRed + dyRed * dyRed <= 10.5f * 10.5f) return 4;

    // 右上角低调「跳过」按钮
    if (dipX >= kCardWidthDip - 96.0f && dipX <= kCardWidthDip - 20.0f && dipY >= 10.0f && dipY <= 38.0f) {
        return 1;
    }

    // 画面内交互式「偏好设置」入口聚焦标注（第 1 页点击可直接打开偏好设置！）
    if (m_slide == 0 && dipX >= kStageXDip && dipX <= kStageXDip + kStageWidthDip &&
        dipY >= kStageYDip && dipY <= kStageYDip + kStageHeightDip) {
        if (dipX <= kStageXDip + 250.0f && dipY <= kStageYDip + 86.0f) return 6;
        if (dipX >= kStageXDip + 190.0f && dipX <= kStageXDip + 474.0f &&
            dipY >= kStageYDip + kStageHeightDip - 92.0f) {
            return 7;
        }
    }

    // 底部操作栏（macOS 原生 sheet 布局，全程常驻「打开偏好设置」直达按钮）
    const float footerTop = kCardHeightDip - 56.0f;
    if (dipY >= footerTop && dipY <= kCardHeightDip - 6.0f) {
        if (dipX >= kCardWidthDip - 122.0f && dipX <= kCardWidthDip - 24.0f) return 3;
        if (m_slide > 0) {
            if (dipX >= kCardWidthDip - 214.0f && dipX <= kCardWidthDip - 132.0f) return 2;
            if (dipX >= kCardWidthDip - 344.0f && dipX <= kCardWidthDip - 224.0f) return 5;
        } else {
            if (dipX >= kCardWidthDip - 262.0f && dipX <= kCardWidthDip - 132.0f) return 5;
        }
        for (int i = 0; i < kSlideCount; ++i) {
            const float cx = 34.0f + static_cast<float>(i) * 18.0f;
            if (std::fabs(dipX - cx) <= 8.5f) return 10 + i;
        }
    }
    return 0;
}

void OnboardingWindow::HandleButtonClick(int hit) {
    if (hit == 1 || hit == 4) {
        Hide(true, false);
        return;
    }
    if (hit == 5 || hit == 6 || hit == 7) {
        Hide(true, true);
        return;
    }
    if (hit == 2) {
        if (m_slide > 0) SwitchToSlide(m_slide - 1);
        return;
    }
    if (hit == 3) {
        if (m_slide + 1 < kSlideCount) {
            SwitchToSlide(m_slide + 1);
        } else {
            Hide(true, false);
        }
        return;
    }
    if (hit >= 10 && hit < 10 + kSlideCount) {
        SwitchToSlide(hit - 10);
    }
}

void OnboardingWindow::DrawSlideImage(ID2D1DeviceContext* ctx, int slideIdx, const D2D1_RECT_F& stageRc,
                                      float s, float t, float alpha, float shiftXPx) {
    if (slideIdx < 0 || slideIdx >= kSlideCount || alpha <= 0.01f) return;
    ID2D1Bitmap* bmp = m_slideGpuBmps[slideIdx].get();
    const float w = stageRc.right - stageRc.left;
    const float h = stageRc.bottom - stageRc.top;

    if (bmp) {
        constexpr float zoom=1.f;
        const float drawW = w * zoom;
        const float drawH = h * zoom;
        const D2D1_RECT_F dstRc = D2D1::RectF(
            stageRc.left + (w - drawW) * 0.5f + shiftXPx,
            stageRc.top + (h - drawH) * 0.5f,
            stageRc.left + (w + drawW) * 0.5f + shiftXPx,
            stageRc.top + (h + drawH) * 0.5f);
        ctx->DrawBitmap(bmp, dstRc, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        winrt::com_ptr<ID2D1SolidColorBrush> fb;
        ctx->CreateSolidColorBrush(
            m_darkMode ? D2D1::ColorF(0.16f, 0.17f, 0.20f, alpha) : D2D1::ColorF(0.90f, 0.92f, 0.95f, alpha),
            fb.put());
        if (fb) ctx->FillRectangle(stageRc, fb.get());
    }

    // Item 26：在第 1 页（偏好设置入口专项指引）绘制直观交互式位置高亮框与可点击导引胶囊，明确指出左上角 Finder 栏与底部 Dock 右键两大入口！
    if ((slideIdx == 0 || slideIdx == 1) && alpha > 0.2f) {
        const float pulse = mac_hig::a11y::ReducedMotion() ? .5f : .5f+.5f*std::sin(std::min(t,.45f)*3.f);
        winrt::com_ptr<ID2D1SolidColorBrush> focusB, calloutBgB, calloutHovB, calloutTxtB, lineB;
        ctx->CreateSolidColorBrush(
            D2D1::ColorF(0.0f, 0.48f, 1.0f, (0.55f + 0.40f * pulse) * alpha), focusB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.10f, 0.18f, 0.88f * alpha), calloutBgB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.46f, 0.96f, 0.95f * alpha), calloutHovB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f * alpha), calloutTxtB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.62f, 1.0f, 0.85f * alpha), lineB.put());
        if (focusB) {
            const float pad = (1.5f + 2.5f * pulse) * s;
            const D2D1_RECT_F topLeftRc = D2D1::RectF(
                stageRc.left + w * 0.008f - pad + shiftXPx,
                stageRc.top + h * 0.004f - pad * 0.5f,
                stageRc.left + w * 0.088f + pad + shiftXPx,
                stageRc.top + h * 0.068f + pad * 0.5f);
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(topLeftRc, 7.0f * s, 7.0f * s), focusB.get(), 2.0f * s);

            if (slideIdx == 0 && calloutBgB && calloutTxtB && m_calloutFmt) {
                // 入口 ①：左上角 Finder 菜单栏 → 偏好设置
                const D2D1_RECT_F tip1Rc = D2D1::RectF(
                    stageRc.left + 14.0f * s + shiftXPx,
                    topLeftRc.bottom + 8.0f * s,
                    stageRc.left + 238.0f * s + shiftXPx,
                    topLeftRc.bottom + 36.0f * s);
                if (lineB) {
                    ctx->DrawLine(D2D1::Point2F(topLeftRc.left + 18.0f * s, topLeftRc.bottom + 1.0f * s),
                                  D2D1::Point2F(topLeftRc.left + 18.0f * s, tip1Rc.top), lineB.get(), 1.6f * s);
                }
                ctx->FillRoundedRectangle(D2D1::RoundedRect(tip1Rc, 8.0f * s, 8.0f * s),
                                          (m_hoverHit == 6 && calloutHovB) ? calloutHovB.get() : calloutBgB.get());
                ctx->DrawRoundedRectangle(D2D1::RoundedRect(tip1Rc, 8.0f * s, 8.0f * s), focusB.get(), 1.2f * s);
                const wchar_t* tip1Txt = L"① 点击左上角菜单 →「偏好设置」";
                ctx->DrawTextW(tip1Txt, static_cast<UINT32>(wcslen(tip1Txt)), m_calloutFmt.get(), tip1Rc,
                               calloutTxtB.get());

                // 入口 ②：底部程序坞右键 → 偏好设置
                const D2D1_RECT_F dockFocusRc = D2D1::RectF(
                    stageRc.left + w * 0.24f - pad + shiftXPx,
                    stageRc.bottom - h * 0.135f - pad * 0.5f,
                    stageRc.left + w * 0.76f + pad + shiftXPx,
                    stageRc.bottom - h * 0.02f + pad * 0.5f);
                ctx->DrawRoundedRectangle(D2D1::RoundedRect(dockFocusRc, 12.0f * s, 12.0f * s), focusB.get(),
                                          1.8f * s);
                const D2D1_RECT_F tip2Rc = D2D1::RectF(
                    stageRc.left + (w - 252.0f * s) * 0.5f + shiftXPx,
                    dockFocusRc.top - 36.0f * s,
                    stageRc.left + (w + 252.0f * s) * 0.5f + shiftXPx,
                    dockFocusRc.top - 8.0f * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(tip2Rc, 8.0f * s, 8.0f * s),
                                          (m_hoverHit == 7 && calloutHovB) ? calloutHovB.get() : calloutBgB.get());
                ctx->DrawRoundedRectangle(D2D1::RoundedRect(tip2Rc, 8.0f * s, 8.0f * s), focusB.get(), 1.2f * s);
                const wchar_t* tip2Txt = L"② 右击底部程序坞 →「偏好设置」";
                ctx->DrawTextW(tip2Txt, static_cast<UINT32>(wcslen(tip2Txt)), m_calloutFmt.get(), tip2Rc,
                               calloutTxtB.get());
            }
        }
    }
}

void OnboardingWindow::DrawDemoStage(ID2D1DeviceContext* ctx, const D2D1_RECT_F& stageRc, float s, float t) {
    EnsureSlideBitmaps(ctx);

    const float radiusPx = 12.0f * s;
    const D2D1_ROUNDED_RECT stageRR = D2D1::RoundedRect(stageRc, radiusPx, radiusPx);

    winrt::com_ptr<ID2D1RoundedRectangleGeometry> clipGeo;
    winrt::com_ptr<ID2D1Layer> clipLayer;
    bool pushedLayer = false;
    if (m_gfx && m_gfx->D2DFactory() &&
        SUCCEEDED(m_gfx->D2DFactory()->CreateRoundedRectangleGeometry(stageRR, clipGeo.put())) &&
        SUCCEEDED(ctx->CreateLayer(nullptr, clipLayer.put()))) {
        ctx->PushLayer(D2D1::LayerParameters(stageRc, clipGeo.get()), clipLayer.get());
        pushedLayer = true;
    } else {
        ctx->PushAxisAlignedClip(stageRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    }

    // 丝滑 macOS 交叉淡入 + 14 DIP 轻盈横移切页（0.30s 三次缓出）
    constexpr float kTransSec = 0.30f;
    const float rawP = (m_prevSlide >= 0) ? std::clamp(t / kTransSec, 0.0f, 1.0f) : 1.0f;
    const float easeP = 1.0f - (1.0f - rawP) * (1.0f - rawP) * (1.0f - rawP);
    if (m_prevSlide >= 0 && rawP < 0.999f) {
        const float outShift = -static_cast<float>(m_slideDir) * 14.0f * easeP * s;
        DrawSlideImage(ctx, m_prevSlide, stageRc, s, t + 1.2f, 1.0f - easeP, outShift);
        const float inShift = static_cast<float>(m_slideDir) * 14.0f * (1.0f - easeP) * s;
        DrawSlideImage(ctx, m_slide, stageRc, s, t, easeP, inShift);
    } else {
        m_prevSlide = -1;
        DrawSlideImage(ctx, m_slide, stageRc, s, t, 1.0f, 0.0f);
    }

    if (pushedLayer) {
        ctx->PopLayer();
    } else {
        ctx->PopAxisAlignedClip();
    }

}

void OnboardingWindow::Redraw() {
    if (!m_visible) return;
    EnsureFormats();
    const float s = m_dpiScale;
    const float t = static_cast<float>(GetTickCount64() - m_slideStartMs) * 0.001f;
    const SlideCopy& copy = (m_mode == 2) ? kUpgradeSlides[m_slide] : kFreshSlides[m_slide];
    const bool dark = m_darkMode;

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        // macOS 原生窗口极细外框线 + 交通灯按钮（无过度装饰）
        winrt::com_ptr<ID2D1SolidColorBrush> sepB, titleB, bodyB, accentB, skipTxtB, skipHovBgB,
            whiteB, dotB;
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f), sepB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(0.96f, 0.96f, 0.97f, 0.98f) : D2D1::ColorF(0.114f, 0.114f, 0.122f, 0.98f),
            titleB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(0.62f, 0.63f, 0.66f, 0.95f) : D2D1::ColorF(0.431f, 0.431f, 0.451f, 0.96f),
            bodyB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(0.039f, 0.518f, 1.0f, 1.0f) : D2D1::ColorF(0.0f, 0.443f, 0.890f, 1.0f),
            accentB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(0.70f, 0.71f, 0.74f, 0.95f) : D2D1::ColorF(0.42f, 0.43f, 0.46f, 0.95f),
            skipTxtB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f), skipHovBgB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f), whiteB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f), dotB.put());

        const D2D1_RECT_F fullRc = D2D1::RectF(0.5f * s, 0.5f * s, (kCardWidthDip - 0.5f) * s,
                                               (kCardHeightDip - 0.5f) * s);
        LiquidGlass::DrawGlassShell(ctx, fullRc, kCornerRadiusDip * s, dark, s);

        LiquidGlass::DrawMacTrafficLights(ctx, 22.0f * s, 24.0f * s, 18.0f * s, 6.0f * s,
                                          m_hoverHit == 4, (m_hoverHit == 4) ? 0 : -1, s);

        // 顶部居中窗口标题（经典 macOS 标题栏居中规范）
        if (m_headerFmt) {
            const std::wstring header =
                (m_mode == 2) ? (std::wstring(L"MacDock ") + kMacDockVersionStr + L" 新功能")
                              : (std::wstring(L"MacDock ") + kMacDockVersionStr);
            ctx->DrawTextW(header.c_str(), static_cast<UINT32>(header.size()), m_headerFmt.get(),
                           MakeDipRect(120.0f, 12.0f, kCardWidthDip - 240.0f, 24.0f, s), bodyB.get());
        }

        // 右上角低调 macOS 无框文字按钮「Skip 跳过」
        const D2D1_RECT_F skipRc = MakeDipRect(kCardWidthDip - 94.0f, 11.0f, 74.0f, 26.0f, s);
        if (m_hoverHit == 1 && skipHovBgB) {
            ctx->FillRoundedRectangle(D2D1::RoundedRect(skipRc, 6.0f * s, 6.0f * s), skipHovBgB.get());
        }
        if (m_btnFmt) {
            const wchar_t* skipLbl = L"跳过";
            ctx->DrawTextW(skipLbl, static_cast<UINT32>(wcslen(skipLbl)), m_btnFmt.get(), skipRc,
                           (m_hoverHit == 1) ? titleB.get() : skipTxtB.get());
        }

        // 16:9 原生 macOS 视觉演示图
        const D2D1_RECT_F stageRc = MakeDipRect(kStageXDip, kStageYDip, kStageWidthDip, kStageHeightDip, s);
        DrawDemoStage(ctx, stageRc, s, t);

        // 苹果风格克制清晰排版区
        if (m_eyebrowFmt) {
            ctx->DrawTextW(copy.eyebrow, static_cast<UINT32>(wcslen(copy.eyebrow)), m_eyebrowFmt.get(),
                           MakeDipRect(26.0f, 432.0f, kCardWidthDip - 52.0f, 18.0f, s), accentB.get());
        }
        if (m_titleFmt) {
            ctx->DrawTextW(copy.title, static_cast<UINT32>(wcslen(copy.title)), m_titleFmt.get(),
                           MakeDipRect(26.0f, 452.0f, kCardWidthDip - 52.0f, 28.0f, s), titleB.get());
        }
        if (m_bodyFmt) {
            ctx->DrawTextW(copy.body, static_cast<UINT32>(wcslen(copy.body)), m_bodyFmt.get(),
                           MakeDipRect(26.0f, 484.0f, kCardWidthDip - 52.0f, 44.0f, s), bodyB.get());
        }

        // macOS 原生底部 1px 分隔线 + 操作区
        const float divY = (kCardHeightDip - 58.0f) * s;
        if (sepB) {
            ctx->DrawLine(D2D1::Point2F(0.0f, divY), D2D1::Point2F(kCardWidthDip * s, divY), sepB.get(), 1.0f * s);
        }

        const float footerY = kCardHeightDip - 44.0f;
        for (int i = 0; i < kSlideCount; ++i) {
            const float cx = (34.0f + static_cast<float>(i) * 18.0f) * s;
            const float cy = (footerY + 15.0f) * s;
            const float rad = (i == m_slide) ? 4.0f * s : 3.2f * s;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad),
                             (i == m_slide) ? accentB.get() : dotB.get());
        }

        // 全程常驻「立即打开偏好设置」交互直达按钮（Item 26 核心要求）
        {
            const float setLeft = (m_slide > 0) ? (kCardWidthDip - 344.0f) : (kCardWidthDip - 262.0f);
            const float setWidth = (m_slide > 0) ? 120.0f : 130.0f;
            const D2D1_RECT_F setRc = MakeDipRect(setLeft, footerY, setWidth, 30.0f, s);
            LiquidGlass::DrawGlassPill(ctx, setRc, 15.0f * s, m_hoverHit == 5, false, accentB->GetColor(), dark, s);
            if (m_btnFmt) {
                const wchar_t* lbl = L"打开偏好设置";
                ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_btnFmt.get(), setRc,
                               (m_hoverHit == 5) ? accentB.get() : titleB.get());
            }
        }

        // 次按钮：「上一步」
        if (m_slide > 0) {
            const D2D1_RECT_F prevRc = MakeDipRect(kCardWidthDip - 214.0f, footerY, 82.0f, 30.0f, s);
            LiquidGlass::DrawGlassPill(ctx, prevRc, 15.0f * s, m_hoverHit == 2, false, accentB->GetColor(), dark, s);
            if (m_btnFmt) {
                const wchar_t* lbl = L"上一步";
                ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_btnFmt.get(), prevRc, titleB.get());
            }
        }

        // 主按钮：蓝色玻璃胶囊「继续」/「开始使用」
        const D2D1_RECT_F nextRc = MakeDipRect(kCardWidthDip - 122.0f, footerY, 98.0f, 30.0f, s);
        LiquidGlass::DrawGlassPill(ctx, nextRc, 15.0f * s, m_hoverHit == 3, true, accentB->GetColor(), dark, s);
        if (m_btnFmt) {
            const wchar_t* lbl = (m_slide + 1 < kSlideCount) ? L"继续" : L"开始使用";
            ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_btnFmt.get(), nextRc, whiteB.get());
        }
    });
}

LRESULT CALLBACK OnboardingWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    OnboardingWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<OnboardingWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<OnboardingWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT OnboardingWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER:
            if (wParam == kTimerOnboardingAnim && m_visible) {
                Redraw();
                if (m_prevSlide<0 && GetTickCount64()-m_slideStartMs>=450)
                    KillTimer(hwnd,kTimerOnboardingAnim);
            }
            return 0;

        case WM_MOUSEMOVE: {
            const float dipX = (GET_X_LPARAM(lParam)-m_glass.ShadowPadPx())/m_dpiScale;
            const float dipY = (GET_Y_LPARAM(lParam)-m_glass.ShadowPadPx())/m_dpiScale;
            const int hit = HitTest(dipX, dipY);
            if (hit != m_hoverHit) {
                m_hoverHit = hit;
                Redraw();
            }
            SetCursor(LoadCursorW(nullptr, hit != 0 ? IDC_HAND : IDC_ARROW));
            return 0;
        }

        case WM_LBUTTONDOWN: {
            const float dipX = (GET_X_LPARAM(lParam)-m_glass.ShadowPadPx())/m_dpiScale;
            const float dipY = (GET_Y_LPARAM(lParam)-m_glass.ShadowPadPx())/m_dpiScale;
            const int hit = HitTest(dipX, dipY);
            if (hit != 0) {
                m_pressedHit=hit;
                SetCapture(hwnd);
            } else if (dipY >= 0.0f && dipY <= 48.0f && dipX >= 0.0f && dipX <= kCardWidthDip) {
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const auto pressed=std::exchange(m_pressedHit,0);
            if (GetCapture()==hwnd) ReleaseCapture();
            const float x=(GET_X_LPARAM(lParam)-m_glass.ShadowPadPx())/m_dpiScale;
            const float y=(GET_Y_LPARAM(lParam)-m_glass.ShadowPadPx())/m_dpiScale;
            if (pressed && pressed==HitTest(x,y)) HandleButtonClick(pressed);
            return 0;
        }
        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            m_pressedHit=0;
            return 0;
        case WM_KEYDOWN:
            if ((lParam & (1LL<<30))!=0) return 0;
            if (wParam == VK_ESCAPE) {
                Hide(true, false);
                return 0;
            }
            if (wParam == VK_RIGHT || wParam == VK_SPACE || wParam == VK_RETURN) {
                HandleButtonClick(3);
                return 0;
            }
            if (wParam == VK_LEFT) {
                HandleButtonClick(2);
                return 0;
            }
            return 0;

        case WM_SETTINGCHANGE:
            if(wParam!=SPI_SETWORKAREA) break;
            [[fallthrough]];
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED: {
            if(!m_visible) return 0;
            RECT old{};
            GetWindowRect(hwnd,&old);
            const auto* proposed=msg==WM_DPICHANGED && lParam ? reinterpret_cast<const RECT*>(lParam) : &old;
            Layout(MonitorFromRect(proposed,MONITOR_DEFAULTTONEAREST),proposed);
            return 0;
        }

        case WM_CLOSE:
            Hide(true, false);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
