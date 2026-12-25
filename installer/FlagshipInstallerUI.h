#pragma once
#include "UpgradeGuard.h"
#include "SetupViewport.h"

#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace flagship_ui {

using Microsoft::WRL::ComPtr;

constexpr UINT kMsgInstallProgress = WM_APP + 101;
constexpr UINT kMsgInstallDone = WM_APP + 102;
constexpr UINT kMsgUninstallDone = WM_APP + 103;
constexpr UINT kMsgLaunchDone = WM_APP + 104;
constexpr UINT_PTR kTimerAnim = 1;
constexpr UINT_PTR kTimerRemoval = 2;
constexpr int kIdPathEdit = 3001;

// DWM 属性常量兼容定义（兼容旧 SDK 与 Windows 10/11）
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaBorderColor = 34;
constexpr DWORD kDwmwcpRound = 2;

struct InstallRequest {
    std::wstring installDir;
    bool autoStart = true;
    bool createShortcuts = true;
    bool launchAfter = true;
    bool keepStartup = false; // in-place silent upgrade: keep the original startup choice
};

struct InstallOutcome {
    bool ok = false;
    bool helperPending = false;
    bool autoLaunchPending = false;
    bool launchRequested = false;
    bool launchUnconfirmed = false;
    bool replacing = false;
    std::wstring launchIssue;
    std::wstring finalInstallDir;
    std::wstring targetExe;
    std::wstring errorMessage;
    std::wstring warningMessage;
};

using ProgressCallback = std::function<void(int pct, const std::wstring& stage)>;
using PickFolderCallback = std::function<bool(HWND owner, std::wstring& ioPath, std::wstring& outWarn)>;
using ValidatePathCallback = std::function<bool(const std::wstring& rawPath, std::wstring& outNormalized, std::wstring& outReason)>;
using FormatSpaceCallback = std::function<std::wstring(const std::wstring& dirPath, bool& outLowOrInvalid)>;
using ExecuteInstallCallback = std::function<InstallOutcome(const InstallRequest& req, const ProgressCallback& onProgress)>;
using LaunchAppCallback = std::function<bool(InstallOutcome&,bool)>;

struct InstallerUiConfig {
    HINSTANCE hInst = nullptr;
    int iconResourceId = 101;
    int pngIconResourceId = 202;
    int bgImageResourceId = 203;
    std::wstring version;
    std::wstring publisher;
    std::wstring previousVersion;
    std::wstring defaultInstallDir;
    bool defaultAutoStart = true;
    bool defaultCreateShortcuts = true;
    bool defaultLaunchAfter = false;
    bool previewMode = false;

    PickFolderCallback onPickFolder;
    ValidatePathCallback onValidatePath;
    FormatSpaceCallback onFormatSpace;
    std::function<bool(const std::wstring&)> existingInstall;
    ExecuteInstallCallback onExecuteInstall;
    LaunchAppCallback onLaunchApp;
    std::function<std::wstring(const std::wstring&)> versionAt;
};

enum class UiStage {
    Ready,
    LicenseModal,
    Installing,
    Completed,
    Failed,
};

enum class HitId {
    None = 0,
    BtnMin,
    BtnClose,
    BtnPrimary,
    ChkAgree,
    LinkLicense,
    BtnToggleCustom,
    BtnBrowse,
    ChkAutoStart,
    ChkShortcuts,
    ChkLaunchAfter,
    BtnLicenseClose,
    BtnFinishLaunch,
    BtnFinishClose,
    BtnRetry,
    BtnBackToReady,
    BtnInstallDetails,
    SlideDot0,
    SlideDot1,
    SlideDot2,
    SlideDot3,
};

struct HitRegion {
    HitId id = HitId::None;
    D2D1_RECT_F rc{};
};

inline float ClampF(float v, float lo, float hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline float LerpF(float a, float b, float t) {
    return a + (b - a) * t;
}

inline float SmoothStep(float t) {
    t = ClampF(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline D2D1_COLOR_F Rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline bool PtInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

inline UINT QuerySystemDpiSafe() {
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using PFN_GetDpiForSystem = UINT(WINAPI*)();
        if (auto fn = reinterpret_cast<PFN_GetDpiForSystem>(GetProcAddress(u32, "GetDpiForSystem"))) {
            const UINT d = fn();
            if (d >= 96 && d <= 480) return d;
        }
    }
    return 96;
}

inline void ApplyModernWindowFrame(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
    DWORD corner = kDwmwcpRound;
    DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner));
    COLORREF borderCol = RGB(42, 54, 78);
    DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &borderCol, sizeof(borderCol));
}

inline ComPtr<ID2D1Bitmap> LoadPngResourceToD2DBitmap(HINSTANCE hInst, int resId, ID2D1RenderTarget* rt) {
    if (!rt) return nullptr;
    HRSRC hRes = FindResourceW(hInst, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hRes) return nullptr;
    HGLOBAL hMem = LoadResource(hInst, hRes);
    if (!hMem) return nullptr;
    const void* pData = LockResource(hMem);
    const DWORD sz = SizeofResource(hInst, hRes);
    if (!pData || sz == 0) return nullptr;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return nullptr;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return nullptr;
    if (FAILED(stream->InitializeFromMemory(reinterpret_cast<WICInProcPointer>(const_cast<void*>(pData)), sz))) {
        return nullptr;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder))) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter))) return nullptr;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr,
                                     0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bmp))) return nullptr;
    return bmp;
}

inline ComPtr<ID2D1Bitmap> LoadIconResourceToD2DBitmap(HINSTANCE hInst, int iconResId, ID2D1RenderTarget* rt) {
    if (!rt) return nullptr;
    HICON hIcon = static_cast<HICON>(
        LoadImageW(hInst, MAKEINTRESOURCEW(iconResId), IMAGE_ICON, 256, 256, LR_DEFAULTCOLOR));
    if (!hIcon) return nullptr;

    ComPtr<IWICImagingFactory> wic;
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        ComPtr<IWICBitmap> wicBmp;
        if (SUCCEEDED(wic->CreateBitmapFromHICON(hIcon, &wicBmp))) {
            ComPtr<IWICFormatConverter> conv;
            if (SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                           nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                rt->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp);
            }
        }
    }
    DestroyIcon(hIcon);
    return bmp;
}

class FlagshipInstallerWindow {
public:
    static constexpr float kWinW = 680.0f;
    static constexpr float kCompactH = 468.0f;
    static constexpr float kExpandedH = 616.0f;

    explicit FlagshipInstallerWindow(InstallerUiConfig cfg) : m_cfg(std::move(cfg)) {
        m_installDir = m_cfg.defaultInstallDir;
        m_autoStart = m_cfg.defaultAutoStart;
        m_createShortcuts = m_cfg.defaultCreateShortcuts;
        m_launchAfter = m_cfg.defaultLaunchAfter;
        m_dpi = QuerySystemDpiSafe();
        m_scale = static_cast<float>(m_dpi) / 96.0f;
        m_curWinH = kCompactH;
        RefreshSpaceHint();
    }

    ~FlagshipInstallerWindow() {
        JoinWorker();
        if (m_hEditFont) DeleteObject(m_hEditFont);
        if (m_hEditBgBrush) DeleteObject(m_hEditBgBrush);
    }

    int Run() {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.GetAddressOf()))) {
            return -1;
        }
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf())))) {
            return -1;
        }
        CreateTextFormats();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = m_cfg.hInst;
        wc.lpfnWndProc = &StaticWndProc;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(m_cfg.hInst, MAKEINTRESOURCEW(m_cfg.iconResourceId));
        wc.hIconSm = static_cast<HICON>(LoadImageW(m_cfg.hInst, MAKEINTRESOURCEW(m_cfg.iconResourceId), IMAGE_ICON,
                                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                                   LR_DEFAULTCOLOR));
        wc.lpszClassName = L"MacDockFlagshipSetupWindow";
        RegisterClassExW(&wc);

        // Size for the *open* drawer once, so expanding it never changes
        // text, edit-control or pointer scale halfway through the animation.
        m_work=setup_view::Work(MonitorFromPoint({0,0},MONITOR_DEFAULTTOPRIMARY));
        m_scale=setup_view::Fit(m_work,m_dpi,kWinW,kExpandedH);
        const RECT box=setup_view::Center(m_work,m_scale,kWinW,kCompactH);
        const int x=box.left,y=box.top,pxW=box.right-x,pxH=box.bottom-y;
        m_origin={x,y};
        UpdateMotionPreference();

        const std::wstring title = L"MacDock v" + m_cfg.version + L" 内部候选安装程序";
        m_hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, title.c_str(),
                                 WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN, x, y, pxW, pxH, nullptr,
                                 nullptr, m_cfg.hInst, this);
        if (!m_hwnd) return -1;

        ApplyModernWindowFrame(m_hwnd);
        ShowWindow(m_hwnd, SW_SHOW);
        UpdateWindow(m_hwnd);
        SetForegroundWindow(m_hwnd);

        m_startTick = GetTickCount64();
        m_lastFrameTick = m_startTick;
        m_haveTimer = SetTimer(m_hwnd, kTimerAnim, m_reduceMotion?80:32, nullptr)!=0;

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.hwnd==m_hEditPath && msg.message==WM_KEYDOWN &&
                (msg.wParam==VK_ESCAPE || msg.wParam==VK_RETURN)) {
                // Never let an edit box consume Escape or beep on Enter.
                if (msg.wParam==VK_ESCAPE) {
                    SetFocus(m_hwnd);
                    SetDrawer(false);
                } else if (!(msg.lParam & (1LL<<30))) {
                    SendMessageW(m_hwnd,WM_KEYDOWN,VK_RETURN,msg.lParam);
                }
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        JoinWorker();
        if (m_stage==UiStage::Completed && m_exitCode==0 &&
            (m_launchInFlight || !m_outcome.warningMessage.empty() || !m_outcome.launchIssue.empty())) return 3;
        return m_exitCode;
    }

private:
    int DipToPx(float dip) const {
        return static_cast<int>(dip * m_scale + 0.5f);
    }

    void JoinWorker() {
        if (m_worker.joinable()) {
            m_worker.join();
        }
    }

    void CreateTextFormats() {
        auto makeFmt = [&](float pt, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                           ComPtr<IDWriteTextFormat>& out) {
            m_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, pt, L"zh-CN", out.ReleaseAndGetAddressOf());
            if (out) {
                out->SetTextAlignment(align);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        makeFmt(31.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtHeroTitle);
        makeFmt(13.0f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtHeroSub);
        makeFmt(16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtBtnPrimary);
        makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtChip);
        makeFmt(12.5f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtBody);
        makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtBodyBold);
        makeFmt(11.5f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtSmall);
        makeFmt(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtSmallCenter);
        makeFmt(21.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtSlideTitle);
        makeFmt(13.0f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtSlideDesc);
        makeFmt(22.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, m_fmtPct);
        makeFmt(12.0f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtLicense);
        if (m_fmtSlideDesc) {
            m_fmtSlideDesc->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
        if (m_fmtLicense) {
            m_fmtLicense->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            m_fmtLicense->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
        if (m_fmtBody) {
            m_fmtBody->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
    }

    void EnsureRenderTarget() {
        if (m_rt) return;
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f * m_scale, 96.0f * m_scale,
            D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
        HRESULT hr = m_d2dFactory->CreateDCRenderTarget(&props, m_rt.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
            hr = m_d2dFactory->CreateDCRenderTarget(&props, m_rt.ReleaseAndGetAddressOf());
        }
        if (SUCCEEDED(hr) && m_rt) {
            m_rt->SetDpi(96.0f * m_scale, 96.0f * m_scale);
            m_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            m_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            m_rt->CreateSolidColorBrush(Rgba(255, 255, 255, 1.0f), m_brush.ReleaseAndGetAddressOf());
            m_iconBmp = LoadPngResourceToD2DBitmap(m_cfg.hInst, m_cfg.pngIconResourceId, m_rt.Get());
            if (!m_iconBmp) {
                m_iconBmp = LoadIconResourceToD2DBitmap(m_cfg.hInst, m_cfg.iconResourceId, m_rt.Get());
            }
            if (m_cfg.bgImageResourceId > 0) {
                m_bgBmp = LoadPngResourceToD2DBitmap(m_cfg.hInst, m_cfg.bgImageResourceId, m_rt.Get());
            }
        }
    }

    void EnsureBackBuffer(HDC refDc, int w, int h) {
        if (m_memDc && m_memBmp && m_bufW == w && m_bufH == h) return;
        DiscardBackBuffer();
        m_memDc = CreateCompatibleDC(refDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        m_memBmp = CreateDIBSection(m_memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (m_memBmp) {
            m_oldBmp = SelectObject(m_memDc, m_memBmp);
            m_bufW = w;
            m_bufH = h;
        }
    }

    void DiscardBackBuffer() {
        if (m_memDc && m_oldBmp) {
            SelectObject(m_memDc, m_oldBmp);
            m_oldBmp = nullptr;
        }
        if (m_memBmp) {
            DeleteObject(m_memBmp);
            m_memBmp = nullptr;
        }
        if (m_memDc) {
            DeleteDC(m_memDc);
            m_memDc = nullptr;
        }
        m_bufW = 0;
        m_bufH = 0;
    }

    void DiscardRenderTarget() {
        m_bgBmp.Reset();
        m_iconBmp.Reset();
        m_brush.Reset();
        m_rt.Reset();
        DiscardBackBuffer();
    }

    void CreateOrUpdateEditControl() {
        if (!m_hEditBgBrush) {
            m_hEditBgBrush = CreateSolidBrush(RGB(17, 23, 37));
        }
        const HFONT previousFont=m_hEditFont;
        m_hEditFont = CreateFontW(-DipToPx(13.0f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        if (!m_hEditPath) {
            m_hEditPath = CreateWindowExW(
                0, L"EDIT", m_installDir.c_str(),
                WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | ES_LEFT,
                DipToPx(48.0f), DipToPx(498.0f), DipToPx(462.0f), DipToPx(24.0f),
                m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdPathEdit)), m_cfg.hInst, nullptr);
        }
        if (m_hEditPath) {
            SendMessageW(m_hEditPath, WM_SETFONT, reinterpret_cast<WPARAM>(m_hEditFont), TRUE);
            LayoutEditControl();
        }
        if (previousFont) DeleteObject(previousFont);
    }

    void LayoutEditControl() {
        if (!m_hEditPath) return;
        const bool show = (m_stage == UiStage::Ready && m_customExpanded && m_customAnim > 0.85f);
        if (show) {
            MoveWindow(m_hEditPath, DipToPx(50.0f), DipToPx(499.0f), DipToPx(460.0f), DipToPx(22.0f), TRUE);
            if (!IsWindowVisible(m_hEditPath)) {
                ShowWindow(m_hEditPath, SW_SHOW);
            }
        } else {
            if (IsWindowVisible(m_hEditPath)) {
                ShowWindow(m_hEditPath, SW_HIDE);
            }
        }
    }

    void RefreshSpaceHint() {
        m_spaceCheckAt=0;
        m_pathWarning.clear();
        m_spaceInvalid = false;
        m_existingInstall = m_cfg.existingInstall && m_cfg.existingInstall(m_installDir);
        if (m_cfg.versionAt) m_cfg.previousVersion=m_existingInstall ? m_cfg.versionAt(m_installDir) : std::wstring{};
        if (m_cfg.onFormatSpace) {
            m_spaceText = m_cfg.onFormatSpace(m_installDir, m_spaceInvalid);
        } else {
            m_spaceText = L"请核对本地目录，升级时需额外临时空间";
        }
    }

    void UpdateMotionPreference() {
        BOOL animations=TRUE;
        m_reduceMotion=SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&animations,0) && !animations;
    }

    void SyncWindowHeightToTarget() {
        if (IsIconic(m_hwnd)) return;
        RECT current{};
        GetWindowRect(m_hwnd,&current);
        const auto box=setup_view::Place(m_work,m_scale,kWinW,m_curWinH,m_origin.x,m_origin.y);
        if (!EqualRect(&box,&current))
            SetWindowPos(m_hwnd,nullptr,box.left,box.top,box.right-box.left,box.bottom-box.top,
                         SWP_NOZORDER|SWP_NOACTIVATE);
    }

    void Refit(const RECT* suggested=nullptr) {
        RECT rc{};
        if (suggested) rc=*suggested;
        else if (IsIconic(m_hwnd) || !GetWindowRect(m_hwnd,&rc)) return;
        m_origin={rc.left,rc.top};
        m_work=setup_view::Work(MonitorFromRect(&rc,MONITOR_DEFAULTTONEAREST));
        const float scale=setup_view::Fit(m_work,m_dpi,kWinW,kExpandedH);
        const bool rescale=(scale!=m_scale);
        m_scale=scale;
        if (rescale) {
            m_hits.clear();
            m_downHit=HitId::None;
            DiscardRenderTarget();
        }
        SyncWindowHeightToTarget();
        if (rescale) CreateOrUpdateEditControl();
        InvalidateRect(m_hwnd,nullptr,FALSE);
    }

    void SetDrawer(bool open) {
        m_customExpanded=open;
        if (m_reduceMotion || !m_haveTimer) {
            m_customAnim=open?1.f:0.f;
            m_curWinH=open?kExpandedH:kCompactH;
            SyncWindowHeightToTarget();
            LayoutEditControl();
        }
        InvalidateRect(m_hwnd,nullptr,FALSE);
    }

    std::wstring ReadEditPath() const {
        // Read the entire edit, never a different truncated destination.
        const int length=GetWindowTextLengthW(m_hEditPath);
        std::wstring path(static_cast<size_t>(length)+1,L'\0');
        path.resize(GetWindowTextW(m_hEditPath,path.data(),length+1));
        return path;
    }

    void StartInstallation() {
        if ((m_stage!=UiStage::Ready && m_stage!=UiStage::Failed) || m_outcome.helperPending) return;
        if (!m_agreed) {
            m_agreeShake = m_reduceMotion?0.f:1.0f;
            return;
        }
        if (m_hEditPath) {
            m_installDir=ReadEditPath();
        }

        std::wstring normalizedDir = m_installDir;
        std::wstring reason;
        if (m_cfg.onValidatePath && !m_cfg.onValidatePath(m_installDir, normalizedDir, reason)) {
            m_pathWarning = reason.empty() ? L"安装目录无效，请重新选择本地磁盘目录。" : reason;
            if (!m_customExpanded) {
                SetDrawer(true);
            }
            return;
        }

        m_installDir = normalizedDir;
        if (m_hEditPath) SetWindowTextW(m_hEditPath, m_installDir.c_str());
        m_pathWarning.clear();
        SetDrawer(false);
        LayoutEditControl();

        m_stage = UiStage::Installing;
        m_exitCode=1; // an interrupted worker is not a completed install
        m_spaceCheckAt=0;
        m_targetPct = 4.0f;
        m_displayPct = 0.0f;
        m_stageText = L"正在检查安装目录…";
        m_slideIndex = 0;
        m_slideElapsed = 0.0f;
        m_installStartTick = GetTickCount64();
        m_finishPending = false;

        InstallRequest req;
        req.installDir = m_installDir;
        const auto prefs=upgrade_guard::InteractivePreferences(
            m_cfg.existingInstall && m_cfg.existingInstall(m_installDir),m_autoEdited,m_shortcutsEdited,
            m_autoStart,m_createShortcuts);
        req.autoStart=prefs.autoStart;
        req.keepStartup=prefs.keepStartup;
        req.createShortcuts=prefs.createShortcuts;
        req.launchAfter = m_launchAfter;

        JoinWorker();
        {
            std::lock_guard<std::mutex> lk(m_progressMu);
            m_resultReady = false;
            m_pendingPct = 0;
            m_pendingStage.clear();
            m_outcome={};
        }
        HWND notifyHwnd = m_hwnd;

        try {
        if (m_cfg.previewMode) {
            // 预览模式：丝滑演示全部安装阶段与轮播动画，绝不修改本机磁盘！
            m_worker = std::thread([this, req, notifyHwnd]() {
                const std::pair<int, const wchar_t*> kDemoSteps[] = {
                    {12, L"正在检查系统环境并准备无损升级…"},
                    {28, L"正在解压程序坞与渲染组件…"},
                    {48, L"正在部署贴顶灵动岛与 Finder 增强套件…"},
                    {68, L"正在部署 44 款 4K 动态壁纸与双生态镜像引擎…"},
                    {86, L"正在校验核心文件版本号与完整性…"},
                    {95, L"正在配置开机零延迟计划任务与快捷方式…"},
                    {100, L"安装校验通过，即将就绪…"},
                };
                for (const auto& s : kDemoSteps) {
                    if (m_closing.load()) return;
                    {
                        std::lock_guard<std::mutex> lk(m_progressMu);
                        m_pendingPct = s.first;
                        m_pendingStage = s.second;
                    }
                    PostMessageW(notifyHwnd, kMsgInstallProgress, 0, 0);
                    Sleep(680);
                }
                InstallOutcome out;
                out.ok = true;
                out.finalInstallDir = req.installDir;
                out.targetExe = req.installDir + L"\\MacDock.exe";
                {
                    std::lock_guard<std::mutex> lk(m_progressMu);
                    m_outcome = std::move(out);
                    m_resultReady = true;
                }
                PostMessageW(notifyHwnd, kMsgInstallDone, 0, 0);
            });
            return;
        }

        m_worker = std::thread([this, req, notifyHwnd]() {
            InstallOutcome out;
            try {
                if (m_cfg.onExecuteInstall) {
                    out = m_cfg.onExecuteInstall(req, [this, notifyHwnd](int pct, const std::wstring& stage) {
                        {
                            std::lock_guard<std::mutex> lk(m_progressMu);
                            m_pendingPct = std::clamp(pct, 0, 100);
                            m_pendingStage = stage;
                        }
                        PostMessageW(notifyHwnd, kMsgInstallProgress, 0, 0);
                    });
                }
            } catch (...) {
                out.ok = false;
                if (out.errorMessage.empty()) {
                    out.errorMessage = L"安装过程遇到意外异常，请确认目标目录权限与磁盘空间后重试。";
                }
            }
            {
                std::lock_guard<std::mutex> lk(m_progressMu);
                m_outcome = std::move(out);
                m_resultReady = true;
            }
            PostMessageW(notifyHwnd, kMsgInstallDone, 0, 0);
        });
        } catch (...) {
            m_outcome={};
            m_outcome.errorMessage=L"无法创建安装工作线程，未开始安装。";
            m_stage=UiStage::Failed;
            m_exitCode=1;
        }
    }

    // Installation warnings belong to the file/registration transaction.
    // A launch failure can be retried separately without rewriting its result.
    void StartLaunch(bool automatic) {
        if (m_stage!=UiStage::Completed || m_launchInFlight || m_cfg.previewMode ||
            m_outcome.launchRequested || m_outcome.launchUnconfirmed || !m_outcome.ok) return;
        m_outcome.autoLaunchPending=false;
        if (!m_cfg.onLaunchApp || m_outcome.targetExe.empty()) {
            m_outcome.launchIssue=L"启动入口不可用，未提交启动请求。请核对安装目录。";
            InvalidateRect(m_hwnd,nullptr,FALSE);
            return;
        }
        m_launchInFlight=true;
        m_launchManual=!automatic;
        m_downHit=HitId::None;
        InvalidateRect(m_hwnd,nullptr,FALSE);
        try {
            // Installation has published its terminal result. Reap that
            // worker before using the slot, with no progress lock held.
            JoinWorker();
            const HWND target=m_hwnd;
            m_worker=std::thread([this,target,automatic,out=m_outcome]() mutable {
                try {
                    out.launchIssue.clear();
                    if (m_cfg.onLaunchApp(out,automatic)) out.launchRequested=true;
                    if (!out.launchRequested && out.launchIssue.empty())
                        out.launchIssue=L"未能发出启动请求。请核对权限和安装目录。";
                } catch (...) {
                    // Unknown submission: never permit another launch from this page.
                    out.launchUnconfirmed=true;
                    out.launchIssue=L"未能核实启动请求。请先核对已运行的程序，勿重复启动。";
                }
                {
                    std::lock_guard<std::mutex> lk(m_progressMu);
                    m_launchReply=std::move(out);
                    m_launchReplyReady=true;
                }
                PostMessageW(target,kMsgLaunchDone,0,0);
            });
        } catch (...) {
            m_launchInFlight=false;
            m_outcome.launchIssue=L"未能创建启动任务，未提交启动请求。可稍后重试。";
        }
    }

    bool ConsumeLaunchResult() {
        if (!m_launchInFlight) return false;
        {
            std::lock_guard<std::mutex> lk(m_progressMu);
            if (!m_launchReplyReady) return false;
            m_launchReplyReady=false;
            m_outcome.launchRequested=m_launchReply.launchRequested;
            m_outcome.launchUnconfirmed=m_launchReply.launchUnconfirmed;
            m_outcome.launchIssue=std::move(m_launchReply.launchIssue);
        }
        m_launchInFlight=false;
        m_downHit=HitId::None;
        if (m_launchManual && m_outcome.launchRequested && !m_outcome.launchUnconfirmed) {
            DestroyWindow(m_hwnd);
            return true;
        }
        InvalidateRect(m_hwnd,nullptr,FALSE);
        return false;
    }

    void LaunchIfReady() {
        if (m_stage==UiStage::Completed && m_outcome.autoLaunchPending && !m_cfg.previewMode)
            StartLaunch(true);
    }

    // Completion messages are hints only. Poll the published result from the
    // existing animation timer too, in case the message queue was full.
    void ConsumeInstallResult() {
        if (m_stage!=UiStage::Installing || m_finishPending) return;
        {
            std::lock_guard<std::mutex> lk(m_progressMu);
            if (!m_resultReady) return;
            m_resultReady=false;
            if (m_outcome.ok) {
                m_targetPct = 100.0f;
                m_stageText = L"部署与版本验收完成，即将就绪…";
                m_finishPending = m_haveTimer;
                m_finishDelay = 0.0f;
                if (!m_haveTimer) {
                    m_stage=UiStage::Completed;
                    m_doneAnim=1.0f;
                    m_downHit=HitId::None;
                    m_exitCode=0;
                }
            } else {
                m_stage = UiStage::Failed;
                m_exitCode = 1;
                m_downHit=HitId::None;
            }
        }
        LaunchIfReady();
        InvalidateRect(m_hwnd,nullptr,FALSE);
    }

    void OnTick() {
        if (ConsumeLaunchResult()) return;
        ConsumeInstallResult();
        const ULONGLONG now = GetTickCount64();
        const bool hintDue=m_stage==UiStage::Ready && m_spaceCheckAt && now>=m_spaceCheckAt;
        if (hintDue) RefreshSpaceHint();
        if (m_stage!=UiStage::Installing && (IsIconic(m_hwnd) || (m_reduceMotion && !hintDue))) return;
        const float dt = ClampF(static_cast<float>(now - m_lastFrameTick) / 1000.0f, 0.004f, 0.05f);
        m_lastFrameTick = now;
        m_timeSec = m_reduceMotion ? 0.f : static_cast<float>(now - m_startTick) / 1000.0f;

        // 弹簧平滑展开/收起自定义抽屉高度
        const float targetAnim = m_customExpanded ? 1.0f : 0.0f;
        if (m_customAnim!=targetAnim) {
            m_customAnim += (targetAnim - m_customAnim) * std::min(1.0f, dt * 13.0f);
            if (std::fabs(m_customAnim - targetAnim) < 0.004f) m_customAnim = targetAnim;
            m_curWinH = LerpF(kCompactH, kExpandedH, SmoothStep(m_customAnim));
            SyncWindowHeightToTarget();
            LayoutEditControl();
        }

        if (m_agreeShake > 0.0f) {
            m_agreeShake = std::max(0.0f, m_agreeShake - dt * 2.8f);
        }

        if (m_stage == UiStage::Installing) {
            m_slideElapsed += dt;
            if (m_slideElapsed >= 2.6f) {
                m_slideElapsed = 0.0f;
                m_slideIndex = (m_slideIndex + 1) % 4;
            }
            const float diff = m_targetPct - m_displayPct;
            const float step = std::max(10.0f * dt, diff * std::min(1.0f, dt * 6.5f));
            if (diff > 0.05f) {
                m_displayPct = std::min(m_targetPct, m_displayPct + step);
            } else {
                m_displayPct = m_targetPct;
            }

            if (m_finishPending && m_displayPct >= 99.6f) {
                m_finishDelay += dt;
                if (m_finishDelay >= 0.34f) {
                    m_finishPending = false;
                    m_doneAnim = m_reduceMotion ? 1.f : 0.0f;
                    bool okNow = false;
                    {
                        std::lock_guard<std::mutex> lk(m_progressMu);
                        okNow = m_outcome.ok;
                    }
                    m_stage = okNow ? UiStage::Completed : UiStage::Failed;
                    m_exitCode = okNow ? 0 : 1;
                    LaunchIfReady();
                    m_downHit=HitId::None;
                }
            }
        } else if (m_stage == UiStage::Completed) {
            m_doneAnim = m_reduceMotion ? 1.f : std::min(1.0f, m_doneAnim + dt * 2.2f);
        }

        InvalidateRect(m_hwnd, nullptr, FALSE);
    }

    // ---- 渲染工具方法 ----
    void DrawGlassPill(const D2D1_RECT_F& rc, float radius, D2D1_COLOR_F fillTop, D2D1_COLOR_F fillBot,
                       D2D1_COLOR_F strokeTop, D2D1_COLOR_F strokeBot, float strokeW = 1.0f) {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, radius, radius);
        {
            D2D1_GRADIENT_STOP stops[2] = {{0.0f, fillTop}, {1.0f, fillBot}};
            ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(m_rt->CreateGradientStopCollection(stops, 2, &sc))) {
                ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(m_rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top),
                                                            D2D1::Point2F(rc.left, rc.bottom)),
                        sc.Get(), &br))) {
                    m_rt->FillRoundedRectangle(rr, br.Get());
                }
            }
        }
        if (strokeW > 0.0f) {
            D2D1_GRADIENT_STOP sstops[2] = {{0.0f, strokeTop}, {1.0f, strokeBot}};
            ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(m_rt->CreateGradientStopCollection(sstops, 2, &sc))) {
                ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(m_rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top),
                                                            D2D1::Point2F(rc.right, rc.bottom)),
                        sc.Get(), &br))) {
                    m_rt->DrawRoundedRectangle(rr, br.Get(), strokeW);
                }
            }
        }
    }

    void DrawRadialGlow(float cx, float cy, float rx, float ry, D2D1_COLOR_F inner, D2D1_COLOR_F outer) {
        D2D1_GRADIENT_STOP stops[2] = {{0.0f, inner}, {1.0f, outer}};
        ComPtr<ID2D1GradientStopCollection> sc;
        if (SUCCEEDED(m_rt->CreateGradientStopCollection(stops, 2, &sc))) {
            ComPtr<ID2D1RadialGradientBrush> br;
            if (SUCCEEDED(m_rt->CreateRadialGradientBrush(
                    D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), rx, ry),
                    sc.Get(), &br))) {
                m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), br.Get());
            }
        }
    }

    void DrawTextCenter(const std::wstring& text, const ComPtr<IDWriteTextFormat>& fmt, const D2D1_RECT_F& rc,
                        D2D1_COLOR_F col) {
        if (!fmt || text.empty()) return;
        m_brush->SetColor(col);
        m_rt->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fmt.Get(), rc, m_brush.Get(),
                        D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    void DrawCheckbox(HitId id, float x, float y, bool checked, const std::wstring& label,
                      const std::wstring& linkText = {}, HitId linkId = HitId::None) {
        const float box = 16.0f;
        const D2D1_RECT_F boxRc = D2D1::RectF(x, y + 2.0f, x + box, y + 2.0f + box);
        const bool hov = (m_hoverHit == id);

        if (checked) {
            DrawGlassPill(boxRc, 5.0f, Rgba(56, 178, 255, 0.96f), Rgba(37, 99, 235, 0.98f),
                          Rgba(186, 230, 253, 0.85f), Rgba(59, 130, 246, 0.50f), 1.0f);
            m_brush->SetColor(Rgba(255, 255, 255, 0.98f));
            m_rt->DrawLine(D2D1::Point2F(x + 4.0f, y + 10.2f), D2D1::Point2F(x + 7.1f, y + 13.4f), m_brush.Get(), 1.9f);
            m_rt->DrawLine(D2D1::Point2F(x + 7.1f, y + 13.4f), D2D1::Point2F(x + 12.6f, y + 6.8f), m_brush.Get(), 1.9f);
        } else {
            const float warnBoost = (id == HitId::ChkAgree && m_agreeShake > 0.0f) ? m_agreeShake : 0.0f;
            DrawGlassPill(boxRc, 5.0f,
                          Rgba(255, 255, 255, hov ? 0.14f : 0.07f),
                          Rgba(255, 255, 255, 0.04f),
                          warnBoost > 0.01f ? Rgba(251, 113, 133, 0.95f) : Rgba(255, 255, 255, hov ? 0.50f : 0.30f),
                          Rgba(255, 255, 255, 0.14f), 1.15f);
        }

        const float textX = x + box + 8.0f;
        const float labelW = static_cast<float>(label.size()) * 11.8f + 16.0f;
        DrawTextCenter(label, m_fmtSmall, D2D1::RectF(textX, y, textX + labelW, y + 20.0f),
                       Rgba(212, 224, 244, hov ? 0.98f : 0.84f));

        const D2D1_RECT_F fullHit = D2D1::RectF(x - 2.0f, y - 2.0f, textX + labelW, y + 22.0f);
        m_hits.push_back({id, fullHit});

        if (!linkText.empty() && linkId != HitId::None) {
            const float linkX = textX + static_cast<float>(label.size()) * 11.2f + 2.0f;
            const float linkW = static_cast<float>(linkText.size()) * 11.5f + 16.0f;
            const bool lhov = (m_hoverHit == linkId);
            DrawTextCenter(linkText, m_fmtSmall, D2D1::RectF(linkX, y, linkX + linkW, y + 20.0f),
                           lhov ? Rgba(125, 211, 252, 1.0f) : Rgba(78, 178, 255, 0.95f));
            m_hits.push_back({linkId, D2D1::RectF(linkX - 2.0f, y - 2.0f, linkX + linkW, y + 22.0f)});
        }
    }

    // 绘制视频同款：黑曜石虚空 + 真实物理光学厚玻璃棱镜色散底图 + 60fps 呼吸极光
    void DrawLiquidGlassBackdrop(float W, float H) {
        const float t = m_timeSec;
        // 1. 深邃黑曜石基底
        m_rt->Clear(Rgba(7, 10, 18, 1.0f));

        // 2. 视频同款物理光学厚玻璃彩虹棱镜底图（柔和呼吸缩放 + 零硬边截断）
        if (m_bgBmp) {
            const float breathe = 1.0f + 0.014f * std::sin(t * 0.45f);
            const float bw = W * breathe;
            const float bh = kExpandedH * breathe;
            const float ox = (W - bw) * 0.5f + std::sin(t * 0.30f) * 6.0f;
            const float oy = (kCompactH - bh) * 0.36f + std::cos(t * 0.28f) * 4.0f;
            m_rt->DrawBitmap(m_bgBmp.Get(), D2D1::RectF(ox, oy, ox + bw, oy + bh), 0.96f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }

        // 3. 缓慢呼吸漂移的 Apple Keynote 光学色散极光（全窗覆盖，彻底消除任何水平截断边）
        const float cx1 = W * 0.22f + std::sin(t * 0.42f) * 32.0f;
        const float cy1 = 96.0f + std::cos(t * 0.35f) * 18.0f;
        DrawRadialGlow(cx1, cy1, 280.0f, 200.0f, Rgba(40, 210, 255, 0.14f), Rgba(40, 210, 255, 0.0f));

        const float cx2 = W * 0.78f + std::cos(t * 0.38f) * 30.0f;
        const float cy2 = 132.0f + std::sin(t * 0.46f) * 20.0f;
        DrawRadialGlow(cx2, cy2, 270.0f, 195.0f, Rgba(139, 92, 246, 0.14f), Rgba(139, 92, 246, 0.0f));

        const float cx3 = W * 0.50f + std::sin(t * 0.28f + 1.2f) * 42.0f;
        const float cy3 = H * 0.74f;
        DrawRadialGlow(cx3, cy3, 310.0f, 185.0f, Rgba(245, 178, 86, 0.08f), Rgba(245, 178, 86, 0.0f));

        // 4. 整窗极细白冰菲涅尔玻璃内描边（顶亮底柔，模拟 Apple 光学切角玻璃）
        DrawGlassPill(D2D1::RectF(0.75f, 0.75f, W - 0.75f, H - 0.75f), 11.0f,
                      Rgba(255, 255, 255, 0.0f), Rgba(255, 255, 255, 0.0f),
                      Rgba(255, 255, 255, 0.30f), Rgba(125, 211, 252, 0.16f), 1.1f);
    }

    void DrawTopBar(float W) {
        // 左侧极简品牌文字与版本胶囊
        DrawTextCenter(L"MacDock", m_fmtBodyBold, D2D1::RectF(24.0f, 12.0f, 110.0f, 38.0f), Rgba(242, 247, 255, 0.96f));

        const std::wstring verBadge = L"v" + m_cfg.version;
        const D2D1_RECT_F verRc = D2D1::RectF(96.0f, 16.0f, 154.0f, 35.0f);
        DrawGlassPill(verRc, 9.5f, Rgba(56, 189, 248, 0.24f), Rgba(99, 102, 241, 0.18f),
                      Rgba(214, 242, 255, 0.55f), Rgba(129, 140, 248, 0.30f), 1.0f);
        DrawTextCenter(verBadge, m_fmtSmallCenter, verRc, Rgba(224, 244, 255, 0.98f));

        if (!m_cfg.previousVersion.empty()) {
            const bool sameVer = (m_cfg.previousVersion == m_cfg.version);
            const std::wstring upgBadge = sameVer
                                              ? (L"已安装 v" + m_cfg.previousVersion + L" · 覆盖修复安装")
                                              : (L"已检测到 v" + m_cfg.previousVersion + L" · 安装前核对版本");
            const D2D1_RECT_F upgRc = D2D1::RectF(164.0f, 16.0f, 368.0f, 35.0f);
            DrawGlassPill(upgRc, 9.5f, Rgba(16, 185, 129, 0.20f), Rgba(6, 182, 212, 0.14f),
                          Rgba(110, 231, 183, 0.46f), Rgba(34, 211, 238, 0.26f), 1.0f);
            DrawTextCenter(upgBadge, m_fmtSmallCenter, upgRc, Rgba(167, 243, 208, 0.96f));
        }

        // 右上角液态玻璃控制圆钮（最小化 + 关闭）
        const D2D1_RECT_F minRc = D2D1::RectF(W - 84.0f, 12.0f, W - 54.0f, 38.0f);
        const bool minHov = (m_hoverHit == HitId::BtnMin);
        DrawGlassPill(minRc, 8.0f,
                      Rgba(255, 255, 255, minHov ? 0.16f : 0.05f),
                      Rgba(255, 255, 255, minHov ? 0.08f : 0.02f),
                      Rgba(255, 255, 255, minHov ? 0.36f : 0.14f),
                      Rgba(255, 255, 255, 0.06f), 1.0f);
        m_brush->SetColor(Rgba(230, 238, 252, minHov ? 1.0f : 0.78f));
        m_rt->DrawLine(D2D1::Point2F(minRc.left + 9.5f, 25.0f), D2D1::Point2F(minRc.right - 9.5f, 25.0f),
                       m_brush.Get(), 1.5f);
        m_hits.push_back({HitId::BtnMin, minRc});

        const bool canClose = (m_stage != UiStage::Installing);
        const D2D1_RECT_F clsRc = D2D1::RectF(W - 46.0f, 12.0f, W - 16.0f, 38.0f);
        const bool clsHov = (canClose && m_hoverHit == HitId::BtnClose);
        DrawGlassPill(clsRc, 8.0f,
                      clsHov ? Rgba(239, 68, 68, 0.85f) : Rgba(255, 255, 255, canClose ? 0.05f : 0.02f),
                      clsHov ? Rgba(185, 28, 28, 0.92f) : Rgba(255, 255, 255, 0.02f),
                      clsHov ? Rgba(254, 202, 202, 0.65f) : Rgba(255, 255, 255, canClose ? 0.14f : 0.06f),
                      Rgba(255, 255, 255, 0.06f), 1.0f);
        m_brush->SetColor(Rgba(245, 248, 255, canClose ? (clsHov ? 1.0f : 0.82f) : 0.26f));
        const float cx = (clsRc.left + clsRc.right) * 0.5f;
        const float cy = (clsRc.top + clsRc.bottom) * 0.5f;
        m_rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 4.5f), m_brush.Get(), 1.5f);
        m_rt->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx - 4.5f, cy + 4.5f), m_brush.Get(), 1.5f);
        if (canClose) {
            m_hits.push_back({HitId::BtnClose, clsRc});
        }
    }

    void DrawPrimaryLiquidButton(HitId id, const D2D1_RECT_F& rc, const std::wstring& label, bool enabled,
                                 bool greenStyle = false) {
        const bool hov = enabled && (m_hoverHit == id);
        const bool down = enabled && (m_downHit == id);
        const float radius = (rc.bottom - rc.top) * 0.5f;

        // 柔和底光晕
        if (enabled) {
            const float cx = (rc.left + rc.right) * 0.5f;
            const float cy = rc.bottom - 2.0f;
            DrawRadialGlow(cx, cy, (rc.right - rc.left) * 0.48f, 26.0f,
                           greenStyle ? Rgba(16, 185, 129, hov ? 0.34f : 0.22f)
                                      : Rgba(56, 152, 255, hov ? 0.38f : 0.24f),
                           Rgba(56, 152, 255, 0.0f));
        }

        D2D1_RECT_F btnRc = rc;
        if (down) {
            btnRc.top += 1.2f;
            btnRc.bottom += 1.2f;
        }

        const D2D1_COLOR_F cTop = !enabled
                                      ? Rgba(70, 82, 108, 0.45f)
                                      : (greenStyle ? Rgba(34, 211, 153, hov ? 1.0f : 0.94f)
                                                    : Rgba(56, 189, 248, hov ? 1.0f : 0.95f));
        const D2D1_COLOR_F cBot = !enabled
                                      ? Rgba(48, 58, 78, 0.48f)
                                      : (greenStyle ? Rgba(5, 150, 105, hov ? 1.0f : 0.96f)
                                                    : Rgba(37, 99, 235, hov ? 1.0f : 0.98f));

        DrawGlassPill(btnRc, radius, cTop, cBot,
                      Rgba(255, 255, 255, enabled ? (hov ? 0.72f : 0.52f) : 0.16f),
                      Rgba(125, 211, 252, enabled ? 0.28f : 0.08f), 1.15f);

        // 苹果发布会级流光扫光条（每 3.4 秒优雅掠过按钮表面）
        if (enabled) {
            const float cycle = std::fmod(m_timeSec, 3.4f);
            if (cycle < 1.15f) {
                const float p = cycle / 1.15f;
                const float sweepX = LerpF(btnRc.left - 60.0f, btnRc.right + 60.0f, SmoothStep(p));
                m_rt->PushAxisAlignedClip(btnRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                D2D1_GRADIENT_STOP sstops[3] = {
                    {0.0f, Rgba(255, 255, 255, 0.0f)},
                    {0.5f, Rgba(255, 255, 255, 0.26f)},
                    {1.0f, Rgba(255, 255, 255, 0.0f)},
                };
                ComPtr<ID2D1GradientStopCollection> sc;
                if (SUCCEEDED(m_rt->CreateGradientStopCollection(sstops, 3, &sc))) {
                    ComPtr<ID2D1LinearGradientBrush> br;
                    if (SUCCEEDED(m_rt->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(sweepX - 42.0f, btnRc.top),
                                                                D2D1::Point2F(sweepX + 42.0f, btnRc.bottom)),
                            sc.Get(), &br))) {
                        m_rt->FillRoundedRectangle(D2D1::RoundedRect(btnRc, radius, radius), br.Get());
                    }
                }
                m_rt->PopAxisAlignedClip();
            }
        }

        DrawTextCenter(label, m_fmtBtnPrimary, btnRc, Rgba(255, 255, 255, enabled ? 0.99f : 0.55f));
        m_hits.push_back({id, btnRc});
    }

    void DrawHeroIconBadge(float cx, float cy, float size) {
        const float pulse = 0.5f + 0.5f * std::sin(m_timeSec * 1.9f);
        // 液态玻璃折射星环三色色散辉光（青 + 紫 + 落日金）
        DrawRadialGlow(cx - 18.0f, cy + 4.0f, size * 0.90f, size * 0.80f,
                       Rgba(56, 189, 248, 0.26f + pulse * 0.08f), Rgba(56, 189, 248, 0.0f));
        DrawRadialGlow(cx + 20.0f, cy - 10.0f, size * 0.78f, size * 0.72f,
                       Rgba(168, 85, 247, 0.20f + (1.0f - pulse) * 0.07f), Rgba(168, 85, 247, 0.0f));
        DrawRadialGlow(cx + 6.0f, cy + 28.0f, size * 0.66f, size * 0.36f,
                       Rgba(251, 191, 36, 0.14f + pulse * 0.05f), Rgba(251, 191, 36, 0.0f));

        // 图标本体霸气悬浮（无需多余外方框，完整释放 Apple Squircle 与物理光学玻璃切角魅力）
        const float floatY = std::sin(m_timeSec * 1.7f) * 2.4f;
        const D2D1_RECT_F iconRc = D2D1::RectF(cx - size * 0.5f, cy - size * 0.5f + floatY,
                                               cx + size * 0.5f, cy + size * 0.5f + floatY);
        if (m_iconBmp) {
            m_rt->DrawBitmap(m_iconBmp.Get(), iconRc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            DrawGlassPill(iconRc, 24.0f, Rgba(56, 189, 248, 0.85f), Rgba(79, 70, 229, 0.90f),
                          Rgba(255, 255, 255, 0.65f), Rgba(125, 211, 252, 0.25f), 1.2f);
        }
    }

    // ---- Stage 1: Ready 首页 ----
    void DrawReadyStage(float W, float H) {
        const float cx = W * 0.5f;
        DrawHeroIconBadge(cx, 126.0f, 118.0f);

        // 主标题 & 副标题
        DrawTextCenter(L"MacDock", m_fmtHeroTitle, D2D1::RectF(40.0f, 192.0f, W - 40.0f, 234.0f),
                       Rgba(248, 251, 255, 0.99f));
        const std::wstring sub = L"内部测试候选（未签名），请勿覆盖日用版";
        DrawTextCenter(sub, m_fmtHeroSub, D2D1::RectF(40.0f, 236.0f, W - 40.0f, 258.0f),
                       Rgba(186, 204, 232, 0.92f));

        // 3 枚极简微玻璃亮点胶囊
        const wchar_t* chips[3] = {L"液态玻璃外观", L"空闲时降频", L"保留已有配置"};
        const float chipW = 148.0f;
        const float chipGap = 12.0f;
        const float startX = cx - (chipW * 3.0f + chipGap * 2.0f) * 0.5f;
        for (int i = 0; i < 3; ++i) {
            const D2D1_RECT_F cRc = D2D1::RectF(startX + i * (chipW + chipGap), 270.0f,
                                                startX + i * (chipW + chipGap) + chipW, 294.0f);
            DrawGlassPill(cRc, 12.0f, Rgba(255, 255, 255, 0.11f), Rgba(10, 16, 28, 0.36f),
                          Rgba(255, 255, 255, 0.28f), Rgba(125, 211, 252, 0.16f), 0.95f);
            DrawTextCenter(chips[i], m_fmtSmallCenter, cRc, Rgba(224, 236, 255, 0.94f));
        }

        // 居中大号 Apple 光学液态玻璃主安装按钮
        std::wstring primaryLabel = L"立即安装";
        if (!m_cfg.previousVersion.empty()) {
            primaryLabel = (m_cfg.previousVersion == m_cfg.version)
                               ? (L"覆盖安装 / 修复 v" + m_cfg.version)
                               : (L"安装 v" + m_cfg.version);
        }
        const D2D1_RECT_F btnRc = D2D1::RectF(cx - 134.0f, 324.0f, cx + 134.0f, 376.0f);
        DrawPrimaryLiquidButton(HitId::BtnPrimary, btnRc, primaryLabel, m_agreed, false);

        // 底部控制栏（左：同意协议；右：自定义安装 ▾）
        const float barY = 414.0f;
        const float shakeX = (m_agreeShake > 0.0f) ? std::sin(m_agreeShake * 28.0f) * 5.0f : 0.0f;
        DrawCheckbox(HitId::ChkAgree, 36.0f + shakeX, barY, m_agreed,
                     L"已阅读并同意", L"《MacDock 用户许可协议》", HitId::LinkLicense);

        const D2D1_RECT_F customRc = D2D1::RectF(W - 154.0f, barY - 5.0f, W - 32.0f, barY + 25.0f);
        const bool cusHov = (m_hoverHit == HitId::BtnToggleCustom);
        DrawGlassPill(customRc, 15.0f,
                      Rgba(255, 255, 255, cusHov ? 0.14f : 0.06f),
                      Rgba(255, 255, 255, cusHov ? 0.07f : 0.02f),
                      Rgba(255, 255, 255, cusHov ? 0.36f : 0.16f),
                      Rgba(125, 211, 252, 0.10f), 1.0f);
        DrawTextCenter(m_customExpanded ? L"自定义安装 ▴" : L"自定义安装 ▾", m_fmtSmallCenter, customRc,
                       Rgba(220, 234, 255, cusHov ? 1.0f : 0.88f));
        m_hits.push_back({HitId::BtnToggleCustom, customRc});

        // 展开后的「自定义安装」液态玻璃抽屉（y = 458 .. 600）
        if (m_customAnim > 0.03f && H > kCompactH + 4.0f) {
            const float a = SmoothStep(m_customAnim);
            const D2D1_RECT_F drawerRc = D2D1::RectF(32.0f, 456.0f, W - 32.0f, 594.0f);
            DrawGlassPill(drawerRc, 16.0f,
                          Rgba(255, 255, 255, 0.065f * a), Rgba(15, 23, 42, 0.32f * a),
                          Rgba(255, 255, 255, 0.18f * a), Rgba(56, 189, 248, 0.12f * a), 1.0f);

            DrawTextCenter(L"安装路径", m_fmtBodyBold, D2D1::RectF(48.0f, 468.0f, 140.0f, 488.0f),
                           Rgba(226, 236, 252, 0.92f * a));

            // 路径玻璃框（容纳原生深色 EDIT 控件）
            const D2D1_RECT_F pathBoxRc = D2D1::RectF(46.0f, 492.0f, 518.0f, 526.0f);
            DrawGlassPill(pathBoxRc, 10.0f, Rgba(17, 23, 37, 0.96f * a), Rgba(13, 18, 30, 0.98f * a),
                          m_pathWarning.empty() ? Rgba(125, 211, 252, 0.35f * a) : Rgba(251, 113, 133, 0.85f * a),
                          Rgba(255, 255, 255, 0.10f * a), 1.1f);

            // 更改目录按钮
            const D2D1_RECT_F brwRc = D2D1::RectF(528.0f, 492.0f, W - 46.0f, 526.0f);
            const bool brwHov = (m_hoverHit == HitId::BtnBrowse);
            DrawGlassPill(brwRc, 10.0f,
                          Rgba(255, 255, 255, (brwHov ? 0.18f : 0.10f) * a),
                          Rgba(255, 255, 255, (brwHov ? 0.10f : 0.04f) * a),
                          Rgba(255, 255, 255, (brwHov ? 0.48f : 0.24f) * a),
                          Rgba(125, 211, 252, 0.16f * a), 1.0f);
            DrawTextCenter(L"更改目录…", m_fmtSmallCenter, brwRc, Rgba(236, 244, 255, 0.95f * a));
            m_hits.push_back({HitId::BtnBrowse, brwRc});

            // 磁盘空间 / 错误提醒行
            const std::wstring& infoLine = m_pathWarning.empty() ? m_spaceText : m_pathWarning;
            const D2D1_COLOR_F infoCol = (!m_pathWarning.empty() || m_spaceInvalid)
                                             ? Rgba(253, 164, 175, 0.96f * a)
                                             : Rgba(148, 176, 214, 0.85f * a);
            DrawTextCenter(infoLine, m_fmtSmall, D2D1::RectF(48.0f, 532.0f, W - 48.0f, 550.0f), infoCol);

            // 底部 3 枚简洁开关
            if (m_customAnim > 0.7f) {
                DrawCheckbox(HitId::ChkAutoStart, 48.0f, 559.0f, m_autoStart, m_existingInstall && !m_autoEdited ? L"沿用开机设置" : L"开机自动启动");
                DrawCheckbox(HitId::ChkShortcuts, 248.0f, 559.0f, m_createShortcuts, m_existingInstall && !m_shortcutsEdited ? L"保留原快捷方式" : L"创建桌面及菜单快捷方式");
                DrawCheckbox(HitId::ChkLaunchAfter, 486.0f, 559.0f, m_launchAfter, L"安装后自动启动");
            }
        }
    }

    // ---- Stage 1B: 协议浮层 ----
    void DrawLicenseModal(float W, float H) {
        const D2D1_RECT_F card = D2D1::RectF(42.0f, 58.0f, W - 42.0f, H - 30.0f);
        DrawGlassPill(card, 18.0f, Rgba(14, 20, 34, 0.92f), Rgba(9, 13, 24, 0.96f),
                      Rgba(255, 255, 255, 0.28f), Rgba(56, 189, 248, 0.16f), 1.15f);

        DrawTextCenter(L"MacDock 软件使用与隐私许可协议", m_fmtSlideTitle,
                       D2D1::RectF(64.0f, 76.0f, W - 64.0f, 110.0f), Rgba(244, 248, 255, 0.98f));

        const std::wstring body =
            L"1. 软件性质与版权：MacDock 由开发者「爱运动的Cc」基于原生 C++20 / DirectComposition 独立研发，"
            L"免费提供给个人用户使用，官方唯一在线更新与发布站点为 https://macdock-win.pages.dev。\n\n"
            L"2. 本地优先与零隐私采集：您的 Dock 布局、小组件便签、文件索引与剪贴板历史均 100% 存储在本地"
            L"（%APPDATA%\\MacDock），软件绝不上传您的个人文件、密码或剪贴板数据。\n\n"
            L"3. 安全安装与无痕卸载：本安装程序仅写入您指定的目标目录，不修改系统核心文件；卸载时将自动恢复"
            L" Windows 原生主副屏任务栏与桌面图标，并安全保留您的历史个人配置以便日后无缝重装。\n\n"
            L"4. 零后台静默捆绑：本软件绝不包含任何广告弹窗、流氓驱动或第三方捆绑软件。";

        DrawTextCenter(body, m_fmtLicense, D2D1::RectF(68.0f, 124.0f, W - 68.0f, H - 96.0f),
                       Rgba(200, 214, 236, 0.90f));

        const D2D1_RECT_F okRc = D2D1::RectF(W * 0.5f - 96.0f, H - 84.0f, W * 0.5f + 96.0f, H - 44.0f);
        DrawPrimaryLiquidButton(HitId::BtnLicenseClose, okRc, L"我已阅读并同意", true, false);
    }

    // ---- Stage 2: Installing 安装进行态（极简 Apple 光学水晶徽标 + 纯物理液态玻璃折射进度条）----
    void DrawInstallingStage(float W, float H) {
        const float cx = W * 0.5f;
        const float iconCy = 154.0f;
        const float pulse = 0.5f + 0.5f * std::sin(m_timeSec * 2.2f);

        // 双层同心光学玻璃折射星环（克制、纯净、呼吸脉动）
        const float ringR1 = 76.0f + pulse * 5.0f;
        const float ringR2 = 98.0f + (1.0f - pulse) * 6.0f;
        m_brush->SetColor(Rgba(186, 230, 253, 0.20f + pulse * 0.08f));
        m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, iconCy), ringR1, ringR1), m_brush.Get(), 1.15f);
        m_brush->SetColor(Rgba(255, 255, 255, 0.09f + (1.0f - pulse) * 0.05f));
        m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, iconCy), ringR2, ringR2), m_brush.Get(), 0.9f);

        DrawHeroIconBadge(cx, iconCy, 112.0f);

        const std::wstring title = L"正在安装 MacDock v" + m_cfg.version;
        DrawTextCenter(title, m_fmtSlideTitle, D2D1::RectF(48.0f, 236.0f, W - 48.0f, 270.0f),
                       Rgba(248, 251, 255, 0.98f));

        // 阶段文案与等宽百分比同行对称排布
        const float barLeft = 64.0f;
        const float barRight = W - 64.0f;
        const float barY = 334.0f;
        const float barH = 11.0f;

        DrawTextCenter(m_stageText, m_fmtSlideDesc, D2D1::RectF(barLeft, 294.0f, barRight - 84.0f, 322.0f),
                       Rgba(198, 214, 238, 0.90f));

        wchar_t pctBuf[32]{};
        swprintf_s(pctBuf, L"%d%%", static_cast<int>(m_displayPct + 0.5f));
        DrawTextCenter(pctBuf, m_fmtPct, D2D1::RectF(barRight - 84.0f, 290.0f, barRight, 324.0f),
                       Rgba(148, 222, 255, 0.98f));

        // 纯物理液态玻璃胶囊轨道（高透无雾底座 + 顶部菲涅尔高光边）
        const D2D1_RECT_F trackRc = D2D1::RectF(barLeft, barY, barRight, barY + barH);
        DrawGlassPill(trackRc, barH * 0.5f, Rgba(255, 255, 255, 0.09f), Rgba(15, 23, 42, 0.34f),
                      Rgba(255, 255, 255, 0.32f), Rgba(125, 211, 252, 0.14f), 1.0f);

        const float frac = ClampF(m_displayPct / 100.0f, 0.02f, 1.0f);
        const float fillRight = barLeft + (barRight - barLeft) * frac;
        const D2D1_RECT_F fillRc = D2D1::RectF(barLeft, barY, fillRight, barY + barH);
        {
            D2D1_GRADIENT_STOP stops[3] = {
                {0.0f, Rgba(125, 211, 252, 0.96f)},
                {0.55f, Rgba(56, 189, 248, 0.98f)},
                {1.0f, Rgba(99, 102, 241, 0.98f)},
            };
            ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(m_rt->CreateGradientStopCollection(stops, 3, &sc))) {
                ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(m_rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(barLeft, barY),
                                                            D2D1::Point2F(barRight, barY)),
                        sc.Get(), &br))) {
                    m_rt->FillRoundedRectangle(D2D1::RoundedRect(fillRc, barH * 0.5f, barH * 0.5f), br.Get());
                }
            }
            // 填充柱顶部冰晶镜面细高光
            m_brush->SetColor(Rgba(255, 255, 255, 0.55f));
            m_rt->DrawLine(D2D1::Point2F(barLeft + 4.0f, barY + 1.4f),
                           D2D1::Point2F((std::max)(barLeft + 5.0f, fillRight - 4.0f), barY + 1.4f),
                           m_brush.Get(), 1.0f);
        }

        // 进度条前端光学焦散光珠
        DrawRadialGlow(fillRight, barY + barH * 0.5f, 18.0f, 13.0f,
                       Rgba(224, 242, 254, 0.76f), Rgba(56, 189, 248, 0.0f));

        DrawTextCenter(L"目标位置：" + m_installDir, m_fmtSmallCenter,
                       D2D1::RectF(barLeft, 366.0f, barRight, 390.0f), Rgba(148, 168, 198, 0.78f));
        (void)H;
    }

    // ---- Stage 3: Completed 安装完成态 ----
    void DrawCompletedStage(float W, float H) {
        const float cx = W * 0.5f;
        const float ease = SmoothStep(m_doneAnim);

        // 翠绿液态玻璃完成光环 + 动态对勾
        DrawRadialGlow(cx, 128.0f, 108.0f, 92.0f, Rgba(16, 185, 129, 0.28f * ease), Rgba(16, 185, 129, 0.0f));
        const float ringR = 46.0f * (0.82f + 0.18f * ease);
        DrawGlassPill(D2D1::RectF(cx - ringR, 128.0f - ringR, cx + ringR, 128.0f + ringR), ringR,
                      Rgba(34, 211, 153, 0.26f), Rgba(5, 150, 105, 0.34f),
                      Rgba(167, 243, 208, 0.82f), Rgba(16, 185, 129, 0.45f), 1.8f);

        // 渐进绘制翠白对勾
        m_brush->SetColor(Rgba(240, 253, 248, 0.98f));
        const float p1 = ClampF(ease * 2.0f, 0.0f, 1.0f);
        const float p2 = ClampF((ease - 0.45f) / 0.55f, 0.0f, 1.0f);
        const D2D1_POINT_2F a = D2D1::Point2F(cx - 18.0f, 128.0f);
        const D2D1_POINT_2F b = D2D1::Point2F(cx - 5.0f, 141.0f);
        const D2D1_POINT_2F c = D2D1::Point2F(cx + 21.0f, 113.0f);
        if (p1 > 0.01f) {
            m_rt->DrawLine(a, D2D1::Point2F(LerpF(a.x, b.x, p1), LerpF(a.y, b.y, p1)), m_brush.Get(), 3.6f);
        }
        if (p2 > 0.01f) {
            m_rt->DrawLine(b, D2D1::Point2F(LerpF(b.x, c.x, p2), LerpF(b.y, c.y, p2)), m_brush.Get(), 3.6f);
        }

        const std::wstring doneTitle = !m_outcome.replacing
                                           ? (L"MacDock v" + m_cfg.version + L" 安装完成")
                                           : (L"已更新至 MacDock v" + m_cfg.version);
        DrawTextCenter(doneTitle, m_fmtSlideTitle, D2D1::RectF(40.0f, 190.0f, W - 40.0f, 224.0f),
                       Rgba(248, 251, 255, 0.98f));

        // 摘要玻璃信息卡片
        const D2D1_RECT_F infoCard = D2D1::RectF(74.0f, 238.0f, W - 74.0f, 322.0f);
        DrawGlassPill(infoCard, 16.0f, Rgba(255, 255, 255, 0.07f), Rgba(15, 23, 42, 0.34f),
                      Rgba(255, 255, 255, 0.22f), Rgba(16, 185, 129, 0.18f), 1.0f);
        DrawTextCenter(L"安装目录：" + m_outcome.finalInstallDir, m_fmtSmall,
                       D2D1::RectF(infoCard.left + 20.0f, infoCard.top + 14.0f, infoCard.right - 20.0f, infoCard.top + 38.0f),
                       Rgba(214, 230, 252, 0.92f));
        const std::wstring note = m_cfg.previewMode ? L"预览结束，未改动本机文件。"
            : m_launchInFlight ? L"正在等待 Windows 响应启动请求，请勿重复启动。"
            : m_outcome.launchUnconfirmed ? L"启动结果待核实，勿重复启动。点击查看详情。"
            : !m_outcome.launchIssue.empty() ? L"未启动，请点击查看原因；核实后可重试。"
            : !m_outcome.warningMessage.empty() ? L"部分项目需要核对，点击这里查看详情。"
            : m_outcome.launchRequested ? L"已发出启动请求，请等待客户端显示。"
                                        : L"文件已安装，可从安装目录运行 MacDock.exe。";
        if(!m_outcome.warningMessage.empty() || !m_outcome.launchIssue.empty())
            m_hits.push_back({HitId::BtnInstallDetails,infoCard});
        DrawTextCenter(note, m_fmtSmall,
                       D2D1::RectF(infoCard.left + 20.0f, infoCard.top + 44.0f, infoCard.right - 20.0f, infoCard.top + 70.0f),
                       Rgba(167, 243, 208, 0.88f));

        // 立即体验主按钮 + 完成退出
        const D2D1_RECT_F launchRc = D2D1::RectF(cx - 134.0f, 348.0f, cx + 134.0f, 400.0f);
        DrawPrimaryLiquidButton(HitId::BtnFinishLaunch, launchRc,
                                m_cfg.previewMode ? L"结束预览" : m_launchInFlight ? L"正在等待系统响应" : (m_outcome.launchRequested || m_outcome.launchUnconfirmed) ? L"完成" : L"立即体验 MacDock", true, true);

        const D2D1_RECT_F closeRc = D2D1::RectF(cx - 104.0f, 412.0f, cx + 104.0f, 438.0f);
        const bool chov = (m_hoverHit == HitId::BtnFinishClose);
        DrawTextCenter(m_launchInFlight ? L"等待系统响应后可关闭" : (m_outcome.launchRequested || m_outcome.launchUnconfirmed) ? L"关闭窗口" : L"暂不启动，关闭窗口", m_fmtSmallCenter, closeRc,
                       Rgba(178, 198, 228, chov ? 0.98f : 0.78f));
        m_hits.push_back({HitId::BtnFinishClose, closeRc});
        (void)H;
    }

    // ---- Stage 4: Failed 异常态 ----
    void DrawFailedStage(float W, float H) {
        const float cx = W * 0.5f;
        DrawRadialGlow(cx, 128.0f, 102.0f, 88.0f, Rgba(239, 68, 68, 0.25f), Rgba(239, 68, 68, 0.0f));
        DrawGlassPill(D2D1::RectF(cx - 42.0f, 86.0f, cx + 42.0f, 170.0f), 42.0f,
                      Rgba(239, 68, 68, 0.24f), Rgba(185, 28, 28, 0.34f),
                      Rgba(254, 202, 202, 0.78f), Rgba(239, 68, 68, 0.42f), 1.6f);
        DrawTextCenter(L"!", m_fmtHeroTitle, D2D1::RectF(cx - 42.0f, 86.0f, cx + 42.0f, 170.0f),
                       Rgba(255, 241, 242, 0.98f));

        DrawTextCenter(m_outcome.helperPending ? L"正在等待安装助手" : L"安装未能完成", m_fmtSlideTitle, D2D1::RectF(40.0f, 188.0f, W - 40.0f, 222.0f),
                       Rgba(254, 226, 226, 0.98f));

        const D2D1_RECT_F errCard = D2D1::RectF(68.0f, 236.0f, W - 68.0f, 330.0f);
        DrawGlassPill(errCard, 16.0f, Rgba(239, 68, 68, 0.10f), Rgba(15, 23, 42, 0.44f),
                      Rgba(252, 165, 165, 0.40f), Rgba(239, 68, 68, 0.18f), 1.0f);
        const std::wstring errMsg =
            m_outcome.errorMessage.empty()
                ? L"请检查磁盘空间和安装目录的写入权限。"
                : m_outcome.errorMessage;
        DrawTextCenter(errMsg, m_fmtBody,
                       D2D1::RectF(errCard.left + 20.0f, errCard.top + 12.0f, errCard.right - 20.0f, errCard.bottom - 12.0f),
                       Rgba(254, 226, 226, 0.92f));

        if(!m_outcome.errorMessage.empty()) m_hits.push_back({HitId::BtnInstallDetails,errCard});
        if(m_outcome.helperPending) {
            DrawPrimaryLiquidButton(HitId::BtnFinishClose,D2D1::RectF(cx-106,358,cx+106,404),L"关闭此窗口",true,false);
            return;
        }
        const D2D1_RECT_F retryRc = D2D1::RectF(cx - 166.0f, 358.0f, cx - 10.0f, 404.0f);
        DrawPrimaryLiquidButton(HitId::BtnRetry, retryRc, L"重试安装", true, false);

        const D2D1_RECT_F backRc = D2D1::RectF(cx + 10.0f, 358.0f, cx + 166.0f, 404.0f);
        const bool bhov = (m_hoverHit == HitId::BtnBackToReady);
        DrawGlassPill(backRc, 23.0f, Rgba(255, 255, 255, bhov ? 0.16f : 0.08f), Rgba(255, 255, 255, 0.04f),
                      Rgba(255, 255, 255, bhov ? 0.45f : 0.24f), Rgba(255, 255, 255, 0.10f), 1.1f);
        DrawTextCenter(L"更换目录", m_fmtBtnPrimary, backRc, Rgba(235, 243, 255, 0.94f));
        m_hits.push_back({HitId::BtnBackToReady, backRc});
        (void)H;
    }

    void PaintToDc(HDC targetDc) {
        if (!targetDc) return;
        RECT cli{};
        GetClientRect(m_hwnd, &cli);
        const int pxW = std::max<int>(1, cli.right - cli.left);
        const int pxH = std::max<int>(1, cli.bottom - cli.top);

        EnsureRenderTarget();
        if (!m_rt) return;
        EnsureBackBuffer(targetDc, pxW, pxH);
        if (!m_memDc || !m_memBmp) return;

        const RECT bindRc{0, 0, pxW, pxH};
        if (FAILED(m_rt->BindDC(m_memDc, &bindRc))) return;

        m_hits.clear();
        const float W = static_cast<float>(pxW) / m_scale;
        const float H = static_cast<float>(pxH) / m_scale;

        m_rt->BeginDraw();
        DrawLiquidGlassBackdrop(W, H);
        DrawTopBar(W);

        switch (m_stage) {
            case UiStage::Ready:
                DrawReadyStage(W, H);
                break;
            case UiStage::LicenseModal:
                DrawLicenseModal(W, H);
                break;
            case UiStage::Installing:
                DrawInstallingStage(W, H);
                break;
            case UiStage::Completed:
                DrawCompletedStage(W, H);
                break;
            case UiStage::Failed:
                DrawFailedStage(W, H);
                break;
        }

        const HRESULT hr = m_rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            DiscardRenderTarget();
            return;
        }
        BitBlt(targetDc, 0, 0, pxW, pxH, m_memDc, 0, 0, SRCCOPY);
    }

    HitId HitTestDip(float x, float y) const {
        for (auto it = m_hits.rbegin(); it != m_hits.rend(); ++it) {
            if (PtInRectF(it->rc, x, y)) return it->id;
        }
        return HitId::None;
    }

    void HandleClick(HitId id) {
        if (m_launchInFlight && id!=HitId::BtnMin) {
            ConsumeLaunchResult();
            return;
        }
        if (m_stage==UiStage::Installing && id!=HitId::BtnMin &&
            !(id>=HitId::SlideDot0 && id<=HitId::SlideDot3)) return;
        if(m_stage==UiStage::Failed && m_outcome.helperPending && id!=HitId::BtnMin &&
           id!=HitId::BtnClose && id!=HitId::BtnFinishClose && id!=HitId::BtnInstallDetails) return;
        switch (id) {
            case HitId::BtnInstallDetails:
                if (m_stage==UiStage::Failed || m_stage==UiStage::Completed) {
                    auto text=m_stage==UiStage::Failed ? m_outcome.errorMessage : m_outcome.warningMessage;
                    if (m_stage==UiStage::Completed && !m_outcome.launchIssue.empty()) {
                        if (!text.empty()) text+=L"\n";
                        text+=m_outcome.launchIssue;
                    }
                    if (!text.empty()) MessageBoxW(m_hwnd,text.c_str(),L"安装详情",MB_OK|MB_ICONINFORMATION);
                }
                break;
            case HitId::BtnMin:
                ShowWindow(m_hwnd, SW_MINIMIZE);
                break;
            case HitId::BtnClose:
            case HitId::BtnFinishClose:
                if (m_stage != UiStage::Installing) {
                    DestroyWindow(m_hwnd);
                }
                break;
            case HitId::ChkAgree:
                m_agreed = !m_agreed;
                break;
            case HitId::LinkLicense:
                m_stage = UiStage::LicenseModal;
                LayoutEditControl();
                break;
            case HitId::BtnLicenseClose:
                m_agreed = true;
                m_stage = UiStage::Ready;
                LayoutEditControl();
                break;
            case HitId::BtnToggleCustom:
                SetDrawer(!m_customExpanded);
                if (m_customExpanded && m_hEditPath) {
                    SetWindowTextW(m_hEditPath, m_installDir.c_str());
                }
                break;
            case HitId::BtnBrowse: {
                if (m_cfg.onPickFolder) {
                    std::wstring chosen = m_installDir;
                    std::wstring warn;
                    if (m_cfg.onPickFolder(m_hwnd, chosen, warn)) {
                        m_installDir = chosen;
                        if (m_hEditPath) SetWindowTextW(m_hEditPath, m_installDir.c_str());
                        RefreshSpaceHint();
                        if (!warn.empty()) m_pathWarning = warn;
                    } else if (!warn.empty()) {
                        m_pathWarning = warn;
                    }
                }
                break;
            }
            case HitId::ChkAutoStart:
                m_autoEdited=true;
                m_autoStart = !m_autoStart;
                break;
            case HitId::ChkShortcuts:
                m_shortcutsEdited=true;
                m_createShortcuts = !m_createShortcuts;
                break;
            case HitId::ChkLaunchAfter:
                m_launchAfter = !m_launchAfter;
                break;
            case HitId::BtnPrimary:
            case HitId::BtnRetry:
                StartInstallation();
                break;
            case HitId::BtnBackToReady:
                m_stage = UiStage::Ready;
                SetDrawer(true);
                break;
            case HitId::BtnFinishLaunch:
                if(m_stage!=UiStage::Completed || m_launchInFlight) return;
                if (m_cfg.previewMode || m_outcome.launchRequested || m_outcome.launchUnconfirmed) {
                    DestroyWindow(m_hwnd);
                    return;
                }
                StartLaunch(false);
                break;
            case HitId::SlideDot0:
            case HitId::SlideDot1:
            case HitId::SlideDot2:
            case HitId::SlideDot3:
                m_slideIndex = static_cast<int>(id) - static_cast<int>(HitId::SlideDot0);
                m_slideElapsed = 0.0f;
                break;
            default:
                break;
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        FlagshipInstallerWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<FlagshipInstallerWindow*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->m_hwnd = hwnd;
        } else {
            self = reinterpret_cast<FlagshipInstallerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->WndProc(hwnd, msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
            case WM_CREATE:
                CreateOrUpdateEditControl();
                return 0;

            case WM_TIMER:
                if (wParam == kTimerAnim) {
                    OnTick();
                    return 0;
                }
                break;

            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                PaintToDc(hdc);
                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_PRINTCLIENT: {
                PaintToDc(reinterpret_cast<HDC>(wParam));
                return 0;
            }

            case WM_CTLCOLOREDIT: {
                HDC hdc = reinterpret_cast<HDC>(wParam);
                SetTextColor(hdc, RGB(238, 245, 255));
                SetBkColor(hdc, RGB(17, 23, 37));
                return reinterpret_cast<LRESULT>(m_hEditBgBrush);
            }

            case WM_COMMAND:
                if (LOWORD(wParam) == kIdPathEdit && HIWORD(wParam) == EN_CHANGE && m_hEditPath) {
                    m_installDir=ReadEditPath();
                    // Coalesce typing. The actual install revalidates synchronously
                    // regardless of this advisory disk-space hint.
                    m_pathWarning.clear();
                    m_spaceInvalid=false;
                    if (m_haveTimer) m_spaceCheckAt=GetTickCount64()+200;
                    else RefreshSpaceHint();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                break;

            case WM_MOUSEMOVE: {
                const float x = static_cast<float>(GET_X_LPARAM(lParam)) / m_scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / m_scale;
                const HitId next = HitTestDip(x, y);
                if (next != m_hoverHit) {
                    m_hoverHit = next;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, next != HitId::None ? IDC_HAND : IDC_ARROW));
                if (!m_trackingLeave) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                    m_trackingLeave = true;
                }
                return 0;
            }

            case WM_MOUSELEAVE:
                m_trackingLeave = false;
                if (m_hoverHit != HitId::None) {
                    m_hoverHit = HitId::None;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;

            case WM_LBUTTONDOWN: {
                const float x = static_cast<float>(GET_X_LPARAM(lParam)) / m_scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / m_scale;
                const HitId hit = HitTestDip(x, y);
                if (hit != HitId::None) {
                    m_downHit = hit;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    // 任意空白区支持平滑拖拽移动窗口（腾讯软件安装包招牌手势）
                    ReleaseCapture();
                    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                }
                return 0;
            }

            case WM_CAPTURECHANGED:
            case WM_CANCELMODE:
                m_downHit=HitId::None;
                return DefWindowProcW(hwnd,msg,wParam,lParam);
            case WM_LBUTTONUP: {
                const bool captured=GetCapture()==hwnd;
                const HitId down=captured?m_downHit:HitId::None;
                m_downHit=HitId::None;
                if (captured) ReleaseCapture();
                const float x = static_cast<float>(GET_X_LPARAM(lParam)) / m_scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / m_scale;
                const HitId hit = HitTestDip(x, y);
                if (hit != HitId::None && hit == down) {
                    HandleClick(hit);
                } else {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            case WM_KEYDOWN:
                if (wParam == VK_ESCAPE) {
                    if (m_launchInFlight) { ConsumeLaunchResult(); return 0; }
                    if (m_stage == UiStage::LicenseModal) {
                        m_stage = UiStage::Ready;
                        LayoutEditControl();
                    } else if (m_stage != UiStage::Installing) {
                        DestroyWindow(hwnd);
                    }
                    return 0;
                }
                if (wParam == VK_RETURN && m_stage == UiStage::Ready) {
                    StartInstallation();
                    return 0;
                }
                if (wParam == VK_RETURN && m_stage == UiStage::Completed) {
                    HandleClick(HitId::BtnFinishLaunch);
                    return 0;
                }
                break;

            case WM_DPICHANGED:
                m_dpi=HIWORD(wParam);
                Refit(reinterpret_cast<const RECT*>(lParam));
                return 0;
            case WM_DISPLAYCHANGE:
            case WM_EXITSIZEMOVE:
                Refit();
                return 0;
            case WM_SIZE:
                if (wParam==SIZE_MINIMIZED) m_minimized=true;
                else if (m_minimized) { m_minimized=false; Refit(); }
                break;
            case WM_SETTINGCHANGE:
                if (wParam==SPI_SETWORKAREA) Refit();
                if (wParam==SPI_SETCLIENTAREAANIMATION) {
                    UpdateMotionPreference();
                    if (m_haveTimer) m_haveTimer=SetTimer(m_hwnd,kTimerAnim,m_reduceMotion?80:32,nullptr)!=0;
                    SetDrawer(m_customExpanded);
                }
                break;

            case kMsgInstallProgress: {
                if (m_stage!=UiStage::Installing || m_finishPending) return 0;
                std::lock_guard<std::mutex> lk(m_progressMu);
                m_targetPct = std::max(m_targetPct, static_cast<float>(m_pendingPct));
                if (!m_pendingStage.empty()) m_stageText = m_pendingStage;
                return 0;
            }

            case kMsgInstallDone:
                ConsumeInstallResult();
                return 0;
            case kMsgLaunchDone:
                ConsumeLaunchResult();
                return 0;

            case WM_CLOSE:
                if (m_launchInFlight) { ConsumeLaunchResult(); return 0; }
                if (m_stage == UiStage::Installing) {
                    ConsumeInstallResult();
                    return 0;
                }
                DestroyWindow(hwnd);
                return 0;

            case WM_DESTROY:
                m_closing.store(true);
                KillTimer(hwnd, kTimerAnim);
                DiscardRenderTarget();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    InstallerUiConfig m_cfg;
    HWND m_hwnd = nullptr;
    HWND m_hEditPath = nullptr;
    HFONT m_hEditFont = nullptr;
    HBRUSH m_hEditBgBrush = nullptr;
    UINT m_dpi = 96;
    float m_scale = 1.0f;
    int m_exitCode = ERROR_CANCELLED;

    ComPtr<ID2D1Factory> m_d2dFactory;
    ComPtr<IDWriteFactory> m_dwriteFactory;
    ComPtr<ID2D1DCRenderTarget> m_rt;
    ComPtr<ID2D1SolidColorBrush> m_brush;
    ComPtr<ID2D1Bitmap> m_iconBmp;
    ComPtr<ID2D1Bitmap> m_bgBmp;
    HDC m_memDc = nullptr;
    HBITMAP m_memBmp = nullptr;
    HGDIOBJ m_oldBmp = nullptr;
    int m_bufW = 0;
    int m_bufH = 0;

    ComPtr<IDWriteTextFormat> m_fmtHeroTitle;
    ComPtr<IDWriteTextFormat> m_fmtHeroSub;
    ComPtr<IDWriteTextFormat> m_fmtBtnPrimary;
    ComPtr<IDWriteTextFormat> m_fmtChip;
    ComPtr<IDWriteTextFormat> m_fmtBody;
    ComPtr<IDWriteTextFormat> m_fmtBodyBold;
    ComPtr<IDWriteTextFormat> m_fmtSmall;
    ComPtr<IDWriteTextFormat> m_fmtSmallCenter;
    ComPtr<IDWriteTextFormat> m_fmtSlideTitle;
    ComPtr<IDWriteTextFormat> m_fmtSlideDesc;
    ComPtr<IDWriteTextFormat> m_fmtPct;
    ComPtr<IDWriteTextFormat> m_fmtLicense;

    UiStage m_stage = UiStage::Ready;
    std::wstring m_installDir;
    std::wstring m_spaceText;
    std::wstring m_pathWarning;
    bool m_spaceInvalid = false;
    ULONGLONG m_spaceCheckAt=0;
    bool m_agreed = true;
    bool m_customExpanded = false;
    bool m_autoStart = true;
    bool m_createShortcuts = true;
    bool m_launchAfter = false;
    bool m_existingInstall=false, m_autoEdited=false, m_shortcutsEdited=false, m_launchInFlight=false;

    float m_customAnim = 0.0f;
    float m_curWinH = kCompactH;
    float m_agreeShake = 0.0f;
    float m_timeSec = 0.0f;
    ULONGLONG m_startTick = 0;
    ULONGLONG m_lastFrameTick = 0;
    ULONGLONG m_installStartTick = 0;

    int m_slideIndex = 0;
    float m_slideElapsed = 0.0f;
    float m_displayPct = 0.0f;
    float m_targetPct = 0.0f;
    float m_finishDelay = 0.0f;
    float m_doneAnim = 0.0f;
    bool m_resultReady = false; // protected by m_progressMu
    bool m_haveTimer = false;
    bool m_reduceMotion = false;
    bool m_minimized = false;
    RECT m_work{};
    POINT m_origin{};
    bool m_finishPending = false;
    std::wstring m_stageText;

    HitId m_hoverHit = HitId::None;
    HitId m_downHit = HitId::None;
    bool m_trackingLeave = false;
    std::vector<HitRegion> m_hits;

    std::mutex m_progressMu;
    int m_pendingPct = 0;
    std::wstring m_pendingStage;
    InstallOutcome m_outcome;
    InstallOutcome m_launchReply;   // worker -> UI, published under m_progressMu
    bool m_launchReplyReady=false;
    bool m_launchManual=false;
    std::thread m_worker;
    std::atomic<bool> m_closing{false};
};

// ============================================================================
// 统一美学卸载向导卡片（告别原生丑陋 MessageBox，与主安装器共享黑曜石液态玻璃体系）
// ============================================================================
struct UninstallOutcome {
    bool ok = true;
    std::wstring warningMessage;
};

class FlagshipUninstallerWindow {
public:
    static constexpr float kW = 540.0f;
    static constexpr float kH = 368.0f;

    FlagshipUninstallerWindow(HINSTANCE hInst, int iconResId, int pngResId, std::wstring version,
                              std::wstring cacheSizeLabel,
                              std::function<UninstallOutcome(bool cleanCache)> onUninstall)
        : m_hInst(hInst),
          m_iconResId(iconResId),
          m_pngResId(pngResId),
          m_version(std::move(version)),
          m_cacheSizeLabel(std::move(cacheSizeLabel)),
          m_onUninstall(std::move(onUninstall)) {
        m_dpi = QuerySystemDpiSafe();
        m_scale = static_cast<float>(m_dpi) / 96.0f;
    }

    ~FlagshipUninstallerWindow() {
        if (m_worker.joinable()) m_worker.join();
    }

    int Run() {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2d.GetAddressOf()))) return 1;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(m_dw.GetAddressOf())))) {
            return 1;
        }
        auto mk = [&](float pt, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT al, ComPtr<IDWriteTextFormat>& out) {
            m_dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                   DWRITE_FONT_STRETCH_NORMAL, pt, L"zh-CN", out.ReleaseAndGetAddressOf());
            if (out) {
                out->SetTextAlignment(al);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        };
        mk(20.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtTitle);
        mk(12.5f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtBody);
        mk(12.0f, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_TEXT_ALIGNMENT_LEADING, m_fmtCheck);
        mk(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, m_fmtBtn);
        if (m_fmtBody) m_fmtBody->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = m_hInst;
        wc.lpfnWndProc = &StaticProc;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(m_hInst, MAKEINTRESOURCEW(m_iconResId));
        wc.lpszClassName = L"MacDockFlagshipUninstallWindow";
        RegisterClassExW(&wc);

        const auto work=setup_view::Work(MonitorFromPoint({0,0},MONITOR_DEFAULTTOPRIMARY));
        m_scale=setup_view::Fit(work,m_dpi,kW,kH);
        const auto box=setup_view::Center(work,m_scale,kW,kH);
        const int x=box.left,y=box.top,pw=box.right-x,ph=box.bottom-y;

        m_hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"卸载 MacDock",
                                 WS_POPUP | WS_SYSMENU, x, y, pw, ph, nullptr, nullptr, m_hInst, this);
        if (!m_hwnd) return 1;
        ApplyModernWindowFrame(m_hwnd);
        ShowWindow(m_hwnd, SW_SHOW);
        UpdateWindow(m_hwnd);
        SetForegroundWindow(m_hwnd);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (m_worker.joinable()) m_worker.join();
        return upgrade_guard::CompletionCode(m_phase!=Phase::Confirm,m_phase==Phase::Done,
                                             m_outcome.ok,!m_outcome.warningMessage.empty());
    }

private:
    enum class Phase { Confirm, Removing, Done };
    enum class Btn { None, Close, ChkCleanCache, Confirm, Cancel, DoneOk, Details };

    Btn ButtonAt(LPARAM point) const {
        if (m_phase==Phase::Removing) return Btn::None;
        const float x=static_cast<float>(GET_X_LPARAM(point))/m_scale;
        const float y=static_cast<float>(GET_Y_LPARAM(point))/m_scale;
        for (const auto& b:m_btns) {
            const bool done=(b.first==Btn::DoneOk || b.first==Btn::Details);
            if (done==(m_phase==Phase::Done) && PtInRectF(b.second,x,y)) return b.first;
        }
        return Btn::None;
    }

    void Refit(const RECT* suggested=nullptr) {
        RECT rc{};
        if (suggested) rc=*suggested;
        else if (!GetWindowRect(m_hwnd,&rc)) return;
        const auto work=setup_view::Work(MonitorFromRect(&rc,MONITOR_DEFAULTTONEAREST));
        m_scale=setup_view::Fit(work,m_dpi,kW,kH);
        const auto box=setup_view::Place(work,m_scale,kW,kH,rc.left,rc.top);
        m_pressed=m_hover=Btn::None;
        m_btns.clear();
        m_iconBmp.Reset();
        m_br.Reset();
        m_rt.Reset();
        SetWindowPos(m_hwnd,nullptr,box.left,box.top,box.right-box.left,box.bottom-box.top,
                     SWP_NOZORDER|SWP_NOACTIVATE);
        InvalidateRect(m_hwnd,nullptr,FALSE);
    }

    void ConsumeRemovalResult() {
        if (m_phase!=Phase::Removing) return;
        {
            std::lock_guard<std::mutex> lk(m_outcomeMutex);
            if (!m_resultReady) return;
            m_resultReady=false;
            m_phase=Phase::Done;
        }
        KillTimer(m_hwnd,kTimerRemoval);
        InvalidateRect(m_hwnd,nullptr,FALSE);
    }

    void EnsureRt() {
        if (m_rt) return;
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f * m_scale, 96.0f * m_scale,
            D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
        if (FAILED(m_d2d->CreateDCRenderTarget(&props, m_rt.ReleaseAndGetAddressOf()))) {
            props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
            m_d2d->CreateDCRenderTarget(&props, m_rt.ReleaseAndGetAddressOf());
        }
        if (m_rt) {
            m_rt->SetDpi(96.0f * m_scale, 96.0f * m_scale);
            m_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            m_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            m_rt->CreateSolidColorBrush(Rgba(255, 255, 255, 1.0f), m_br.ReleaseAndGetAddressOf());
            m_iconBmp = LoadPngResourceToD2DBitmap(m_hInst, m_pngResId, m_rt.Get());
            if (!m_iconBmp) m_iconBmp = LoadIconResourceToD2DBitmap(m_hInst, m_iconResId, m_rt.Get());
        }
    }

    void FillRounded(const D2D1_RECT_F& rc, float rad, D2D1_COLOR_F fill, D2D1_COLOR_F border) {
        m_br->SetColor(fill);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), m_br.Get());
        m_br->SetColor(border);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), m_br.Get(), 1.0f);
    }

    void DrawTxt(const std::wstring& s, const ComPtr<IDWriteTextFormat>& f, const D2D1_RECT_F& rc, D2D1_COLOR_F c) {
        if (!f) return;
        m_br->SetColor(c);
        m_rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f.Get(), rc, m_br.Get());
    }

    void Paint(HDC targetDc) {
        if (!targetDc) return;
        RECT cli{};
        GetClientRect(m_hwnd, &cli);
        const int pw = std::max<int>(1, cli.right - cli.left);
        const int ph = std::max<int>(1, cli.bottom - cli.top);
        EnsureRt();
        if (!m_rt) return;

        HDC memDc = CreateCompatibleDC(targetDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = pw;
        bmi.bmiHeader.biHeight = -ph;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP memBmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!memBmp) {
            DeleteDC(memDc);
            return;
        }
        HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
        const RECT bindRc{0, 0, pw, ph};
        if (FAILED(m_rt->BindDC(memDc, &bindRc))) {
            SelectObject(memDc, oldBmp);
            DeleteObject(memBmp);
            DeleteDC(memDc);
            return;
        }

        m_btns.clear();
        m_rt->BeginDraw();
        m_rt->Clear(Rgba(9, 13, 24, 1.0f));

        // 边框
        FillRounded(D2D1::RectF(0.75f, 0.75f, kW - 0.75f, kH - 0.75f), 11.0f,
                    Rgba(10, 14, 25, 1.0f), Rgba(255, 255, 255, 0.22f));

        // 图标
        const float cx = kW * 0.5f;
        if (m_iconBmp) {
            m_rt->DrawBitmap(m_iconBmp.Get(), D2D1::RectF(cx - 32.0f, 30.0f, cx + 32.0f, 94.0f), 1.0f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }

        if (m_phase == Phase::Confirm) {
            DrawTxt(L"确定要卸载 MacDock v" + m_version + L" 吗？", m_fmtTitle,
                    D2D1::RectF(32.0f, 108.0f, kW - 32.0f, 142.0f), Rgba(248, 251, 255, 0.98f));
            DrawTxt(L"只移除已登记的当前版本；其他安装共用的设置会保留。\n个人配置、备份、壁纸原图和剪贴板历史不会清除。",
                    m_fmtBody, D2D1::RectF(36.0f, 148.0f, kW - 36.0f, 204.0f), Rgba(182, 200, 226, 0.88f));

            // 只清理可识别、可再生成的文件，不扫描或删除整个本地目录。
            const D2D1_RECT_F chkRow = D2D1::RectF(52.0f, 214.0f, kW - 52.0f, 250.0f);
            FillRounded(chkRow, 10.0f,
                        m_hover == Btn::ChkCleanCache ? Rgba(255, 255, 255, 0.10f) : Rgba(255, 255, 255, 0.05f),
                        m_cleanCache ? Rgba(56, 189, 248, 0.55f) : Rgba(255, 255, 255, 0.16f));
            const D2D1_RECT_F boxRc = D2D1::RectF(chkRow.left + 12.0f, chkRow.top + 10.0f,
                                                  chkRow.left + 28.0f, chkRow.top + 26.0f);
            FillRounded(boxRc, 4.5f,
                        m_cleanCache ? Rgba(14, 165, 233, 0.96f) : Rgba(255, 255, 255, 0.06f),
                        m_cleanCache ? Rgba(186, 230, 253, 0.85f) : Rgba(255, 255, 255, 0.36f));
            if (m_cleanCache) {
                m_br->SetColor(Rgba(255, 255, 255, 1.0f));
                m_rt->DrawLine(D2D1::Point2F(boxRc.left + 3.5f, boxRc.top + 8.5f),
                               D2D1::Point2F(boxRc.left + 6.8f, boxRc.top + 12.0f), m_br.Get(), 2.0f);
                m_rt->DrawLine(D2D1::Point2F(boxRc.left + 6.8f, boxRc.top + 12.0f),
                               D2D1::Point2F(boxRc.left + 12.8f, boxRc.top + 4.5f), m_br.Get(), 2.0f);
            }
            const std::wstring chkLabel =
                L"同时清理可重建缓存（壁纸缩略图 / 图标 / 日志" +
                (m_cacheSizeLabel.empty() ? L"" : (L"，" + m_cacheSizeLabel)) + L"）";
            DrawTxt(chkLabel, m_fmtCheck,
                    D2D1::RectF(boxRc.right + 10.0f, chkRow.top, chkRow.right - 10.0f, chkRow.bottom),
                    Rgba(226, 238, 255, 0.92f));
            m_btns.push_back({Btn::ChkCleanCache, chkRow});

            const D2D1_RECT_F yesRc = D2D1::RectF(cx - 142.0f, 278.0f, cx - 10.0f, 320.0f);
            FillRounded(yesRc, 21.0f,
                        m_hover == Btn::Confirm ? Rgba(239, 68, 68, 0.96f) : Rgba(220, 38, 38, 0.86f),
                        Rgba(254, 202, 202, 0.52f));
            DrawTxt(L"确认卸载", m_fmtBtn, yesRc, Rgba(255, 255, 255, 0.98f));
            m_btns.push_back({Btn::Confirm, yesRc});

            const D2D1_RECT_F noRc = D2D1::RectF(cx + 10.0f, 278.0f, cx + 142.0f, 320.0f);
            FillRounded(noRc, 21.0f,
                        m_hover == Btn::Cancel ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.08f),
                        Rgba(255, 255, 255, 0.28f));
            DrawTxt(L"保留软件", m_fmtBtn, noRc, Rgba(236, 244, 255, 0.95f));
            m_btns.push_back({Btn::Cancel, noRc});
        } else if (m_phase == Phase::Removing) {
            DrawTxt(L"正在安全卸载 MacDock…", m_fmtTitle, D2D1::RectF(32.0f, 138.0f, kW - 32.0f, 174.0f),
                    Rgba(244, 248, 255, 0.96f));
            DrawTxt(L"正在核对目标程序、安装文件和共享设置…", m_fmtBody,
                    D2D1::RectF(38.0f, 186.0f, kW - 38.0f, 246.0f), Rgba(176, 196, 224, 0.86f));
        } else {
            if (m_outcome.ok && m_outcome.warningMessage.empty()) {
                DrawTxt(L"MacDock 已安全卸载完成", m_fmtTitle, D2D1::RectF(32.0f, 118.0f, kW - 32.0f, 152.0f),
                        Rgba(167, 243, 208, 0.98f));
                const std::wstring bodyTxt =
                    m_cleanCache
                        ? L"已处理当前安装和可识别的缓存，保留配置、壁纸原图及剪贴板历史。\n您的个人配置仍保留于 %APPDATA%\\MacDock，期待再次相见。"
                        : L"已处理当前安装，未清理本地缓存。\n您的个人配置仍保留于 %APPDATA%\\MacDock，期待再次相见。";
                DrawTxt(bodyTxt, m_fmtBody, D2D1::RectF(38.0f, 160.0f, kW - 38.0f, 236.0f),
                        Rgba(196, 214, 238, 0.90f));
            } else {
                DrawTxt(m_outcome.ok ? L"卸载已完成（存在部分提示）" : L"卸载未能完全清理部分组件", m_fmtTitle,
                        D2D1::RectF(32.0f, 114.0f, kW - 32.0f, 148.0f),
                        m_outcome.ok ? Rgba(253, 224, 71, 0.98f) : Rgba(252, 165, 165, 0.98f));
                const auto detailRc=D2D1::RectF(34.0f, 154.0f, kW - 34.0f, 256.0f);
                DrawTxt(m_outcome.warningMessage.empty()
                            ? L"请核对仍在运行的进程、安装位置及文件占用。"
                            : m_outcome.warningMessage.size()>46 ? L"部分文件或设置需要核对。点击这里查看完整说明。"
                                                                 : m_outcome.warningMessage,
                        m_fmtBody, detailRc, Rgba(236, 216, 200, 0.92f));
                if (!m_outcome.warningMessage.empty()) m_btns.push_back({Btn::Details,detailRc});
            }
            const D2D1_RECT_F okRc = D2D1::RectF(cx - 88.0f, 278.0f, cx + 88.0f, 320.0f);
            FillRounded(okRc, 21.0f,
                        m_hover == Btn::DoneOk ? Rgba(56, 189, 248, 0.96f) : Rgba(37, 99, 235, 0.92f),
                        Rgba(186, 230, 253, 0.65f));
            DrawTxt(L"完成", m_fmtBtn, okRc, Rgba(255, 255, 255, 0.98f));
            m_btns.push_back({Btn::DoneOk, okRc});
        }

        if (m_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
            m_iconBmp.Reset();
            m_br.Reset();
            m_rt.Reset();
        } else {
            BitBlt(targetDc, 0, 0, pw, ph, memDc, 0, 0, SRCCOPY);
        }
        SelectObject(memDc, oldBmp);
        DeleteObject(memBmp);
        DeleteDC(memDc);
    }

    static LRESULT CALLBACK StaticProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        FlagshipUninstallerWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            self = reinterpret_cast<FlagshipUninstallerWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->m_hwnd = hwnd;
        } else {
            self = reinterpret_cast<FlagshipUninstallerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                self->Paint(hdc);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_PRINTCLIENT: {
                self->Paint(reinterpret_cast<HDC>(wp));
                return 0;
            }
            case WM_MOUSEMOVE: {
                const auto h=self->ButtonAt(lp);
                TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,hwnd,0};
                TrackMouseEvent(&track);
                if (h != self->m_hover) {
                    self->m_hover = h;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                SetCursor(LoadCursorW(nullptr, h != Btn::None ? IDC_HAND : IDC_ARROW));
                return 0;
            }
            case WM_MOUSELEAVE:
                self->m_hover=Btn::None;
                InvalidateRect(hwnd,nullptr,FALSE);
                return 0;
            case WM_DPICHANGED:
                self->m_dpi=HIWORD(wp);
                self->Refit(reinterpret_cast<const RECT*>(lp));
                return 0;
            case WM_DISPLAYCHANGE:
            case WM_EXITSIZEMOVE:
                self->Refit();
                return 0;
            case WM_SETTINGCHANGE:
                if (wp==SPI_SETWORKAREA) self->Refit();
                break;
            case WM_KEYDOWN:
                if (wp==VK_ESCAPE && self->m_phase!=Phase::Removing) {
                    DestroyWindow(hwnd);
                    return 0;
                }
                break;
            case WM_CAPTURECHANGED:
            case WM_CANCELMODE:
                self->m_pressed=Btn::None;
                return DefWindowProcW(hwnd,msg,wp,lp);
            case WM_LBUTTONDOWN: {
                if (self->m_phase==Phase::Removing) return 0;
                self->m_pressed=self->ButtonAt(lp);
                if (self->m_pressed!=Btn::None) SetCapture(hwnd);
                else SendMessageW(hwnd,WM_NCLBUTTONDOWN,HTCAPTION,0);
                return 0;
            }
            case WM_LBUTTONUP: {
                // Removal and cache selection are cancellable until release.
                const bool captured=GetCapture()==hwnd;
                const auto pressed=captured?self->m_pressed:Btn::None;
                self->m_pressed=Btn::None;
                if (captured) ReleaseCapture();
                if (pressed==Btn::None || pressed!=self->ButtonAt(lp)) return 0;
                if (pressed==Btn::Details) {
                    MessageBoxW(hwnd,self->m_outcome.warningMessage.c_str(),L"卸载详情",MB_OK|MB_ICONINFORMATION);
                } else if (pressed == Btn::ChkCleanCache) {
                    self->m_cleanCache = !self->m_cleanCache;
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (pressed == Btn::Cancel || pressed == Btn::DoneOk) {
                    DestroyWindow(hwnd);
                } else if (pressed == Btn::Confirm) {
                    if(self->m_phase!=Phase::Confirm || self->m_worker.joinable()) return 0;
                    self->m_phase = Phase::Removing;
                    SetTimer(hwnd,kTimerRemoval,250,nullptr);
                    const bool cleanCacheFlag = self->m_cleanCache;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    HWND nh = hwnd;
                    try {
                    self->m_worker = std::thread([self, nh, cleanCacheFlag]() {
                        UninstallOutcome res{};
                        try {
                            if (self->m_onUninstall) res = self->m_onUninstall(cleanCacheFlag);
                        } catch (...) {
                            res.ok=false;
                            res.warningMessage=L"卸载未完成。请检查安装目录、备份和进程状态。";
                        }
                        {
                            std::lock_guard<std::mutex> lk(self->m_outcomeMutex);
                            self->m_outcome = std::move(res);
                            self->m_resultReady=true;
                        }
                        PostMessageW(nh, kMsgUninstallDone, 0, 0);
                    });
                    } catch (...) {
                        KillTimer(hwnd,kTimerRemoval);
                        self->m_phase=Phase::Done;
                        self->m_outcome.ok=false;
                        self->m_outcome.warningMessage=L"无法启动卸载工作线程，未开始卸载。";
                        InvalidateRect(hwnd,nullptr,FALSE);
                    }
                }
                return 0;
            }
            case WM_CLOSE:
                if (self->m_phase==Phase::Removing) {
                    self->ConsumeRemovalResult();
                    return 0;
                }
                DestroyWindow(hwnd);
                return 0;
            case WM_TIMER:
                if (wp!=kTimerRemoval) break;
                [[fallthrough]];
            case kMsgUninstallDone:
                self->ConsumeRemovalResult();
                return 0;
            case WM_DESTROY:
                KillTimer(hwnd,kTimerRemoval);
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HINSTANCE m_hInst = nullptr;
    int m_iconResId = 101;
    int m_pngResId = 202;
    std::wstring m_version;
    std::wstring m_cacheSizeLabel;
    std::function<UninstallOutcome(bool)> m_onUninstall;
    bool m_cleanCache = false;
    std::mutex m_outcomeMutex;
    bool m_resultReady=false; // protected by m_outcomeMutex
    UninstallOutcome m_outcome;
    HWND m_hwnd = nullptr;
    UINT m_dpi = 96;
    float m_scale = 1.0f;
    Phase m_phase = Phase::Confirm;
    Btn m_hover = Btn::None;
    Btn m_pressed = Btn::None;
    std::vector<std::pair<Btn, D2D1_RECT_F>> m_btns;
    ComPtr<ID2D1Factory> m_d2d;
    ComPtr<IDWriteFactory> m_dw;
    ComPtr<ID2D1DCRenderTarget> m_rt;
    ComPtr<ID2D1SolidColorBrush> m_br;
    ComPtr<ID2D1Bitmap> m_iconBmp;
    ComPtr<IDWriteTextFormat> m_fmtTitle;
    ComPtr<IDWriteTextFormat> m_fmtBody;
    ComPtr<IDWriteTextFormat> m_fmtCheck;
    ComPtr<IDWriteTextFormat> m_fmtBtn;
    std::thread m_worker;
};

}  // namespace flagship_ui
