#include "pch.h"

#include "core/MathUtil.h"
#include "dock/DockMusicPopupWindow.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/SystemAudio.h"
#include "ui/MacIcons.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kMusicPopupClass[] = L"MacDockMusicPopup";
constexpr float kCardW = 328.0f;
constexpr float kCardH = 218.0f;
constexpr float kShadowPad = 14.0f;
constexpr UINT_PTR kTimerMediaTick = 601;
constexpr UINT_PTR kTimerAudioDeviceSync = 602;

uint64_t ComputeAlbumArtHash(const IconBitmap& bmp) {
    if (bmp.Empty()) return 0;
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix(static_cast<uint64_t>(bmp.width));
    mix(static_cast<uint64_t>(bmp.height));
    const size_t n = bmp.bgra.size();
    mix(static_cast<uint64_t>(n));
    const size_t step = std::max<size_t>(1, n / 64);
    for (size_t i = 0; i < n; i += step) mix(bmp.bgra[i]);
    return h ? h : 1ULL;
}

std::wstring FormatMmSs(double sec) {
    if (sec < 0.0) sec = 0.0;
    const int total = static_cast<int>(sec);
    wchar_t buf[24]{};
    swprintf_s(buf, L"%d:%02d", total / 60, total % 60);
    return buf;
}

}  // namespace

DockMusicPopupWindow::~DockMusicPopupWindow() {
    m_cachedArtBmp = nullptr;
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerMediaTick);
        KillTimer(m_hwnd, kTimerAudioDeviceSync);
        DestroyWindow(m_hwnd);
    }
}

void DockMusicPopupWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                      MediaSession& media, Callbacks callbacks) {
    m_media = &media;
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DockMusicPopupWindow::WndProc;
    wc.lpszClassName = kMusicPopupClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kMusicPopupClass, L"MacDockMusicPopup", WS_POPUP, 0, 0, 360, 220, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);

    const float btnY = 130.0f;
    m_rcHeader = {12.0f, 12.0f, kCardW - 24.0f, 64.0f};
    m_rcPrev = {16.0f, btnY, 34.0f, 30.0f};
    m_rcPlay = {56.0f, btnY - 2.0f, 38.0f, 34.0f};
    m_rcNext = {100.0f, btnY, 34.0f, 30.0f};
    m_rcMute = {152.0f, btnY + 3.0f, 24.0f, 24.0f};
    m_rcVolBar = {180.0f, btnY + 3.0f, kCardW - 196.0f, 24.0f};
    m_rcAudioPill = {16.0f, 174.0f, kCardW - 32.0f, 28.0f};
}

void DockMusicPopupWindow::Show(int anchorScreenX, int anchorScreenY, const Theme& theme, float dpiScale,
                                int sideMode, HMONITOR owner) {
    if (!m_hwnd) return;
    const uint64_t request = ++m_placement;
    CancelPress();
    if (request != m_placement) return;
    m_pointerOver = false;
    m_hoverId = HitId::None;

    // LOCAL-313: a shared panel must not jump to the primary display on unplug.
    const POINT anchor{anchorScreenX, anchorScreenY};
    const HMONITOR mon = owner ? owner : MonitorFromPoint(anchor, MONITOR_DEFAULTTONULL);
    MONITORINFO mi{sizeof(mi)};
    if (!mon || !GetMonitorInfoW(mon, &mi) || IsRectEmpty(&mi.rcMonitor)) {
        Hide();
        return;
    }

    if (m_media) {
        m_media->RequestRefresh();
        auto snapshot = m_media->Snapshot();
        if (request != m_placement) return;
        m_snap = std::move(snapshot);
    }
    float volume = m_volume;
    bool muted = m_muted;
    SystemAudio::GetVolume(volume, muted);
    if (request != m_placement) return;
    auto devices = SystemAudio::EnumerateOutputDevices();
    if (request != m_placement) return;
    m_volume = volume;
    m_muted = muted;
    m_audioDevices = std::move(devices);
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);

    m_glass.ConfigureCard(kCardW, kCardH, kShadowPad, 22.0f, m_dpiScale, m_theme, 30.0f,
                          m_theme.dark ? 0.36f : 0.48f);
    m_titleFmt = m_glass.CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_subFmt = m_glass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_lyricActiveFmt =
        m_glass.CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_lyricNextFmt =
        m_glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_smallFmt = m_glass.CreateTextFormat(10.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, false);

    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int padPx = static_cast<int>(m_glass.ShadowPadPx());
    const int gapPx = static_cast<int>(6.0f * m_dpiScale);
    int left = anchorScreenX - winW / 2;
    int top = anchorScreenY - winH + padPx - gapPx;
    if (sideMode == 2) {  // Left dock -> pop to right
        left = anchorScreenX + gapPx - padPx;
        top = anchorScreenY - winH / 2;
    } else if (sideMode == 3) {  // Right dock -> pop to left
        left = anchorScreenX - winW + padPx - gapPx;
        top = anchorScreenY - winH / 2;
    } else if (sideMode == 1 || top < mi.rcMonitor.top + 32) {
        top = anchorScreenY + gapPx - padPx;
    }
    const int minLeft = static_cast<int>(mi.rcMonitor.left) + 8 - padPx;
    const int maxLeft = std::max(minLeft, static_cast<int>(mi.rcMonitor.right) - winW + padPx - 8);
    const int minTop = static_cast<int>(mi.rcMonitor.top) + 30 - padPx;
    const int maxTop = std::max(minTop, static_cast<int>(mi.rcMonitor.bottom) - winH + padPx - 8);
    left = std::clamp(left, minLeft, maxLeft);
    top = std::clamp(top, minTop, maxTop);

    Redraw();
    const auto sameScreen = [&] {
        MONITORINFO current{sizeof(current)};
        return GetMonitorInfoW(mon, &current) && EqualRect(&current.rcMonitor, &mi.rcMonitor);
    };
    const bool placed = request == m_placement && sameScreen() &&
                        SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, winW, winH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (!placed || request != m_placement || !sameScreen()) {
        if (request == m_placement && m_visible) {
            Hide();
        } else if (!m_visible) {
            if (placed) ShowWindow(m_hwnd, SW_HIDE);
            if (!m_visible) {
                m_cachedArtBmp = nullptr;
                m_cachedArtHash = 0;
                m_glass.ReleaseSurfaces();
            }
        }
        return;
    }
    m_visible = true;
    SetTimer(m_hwnd, kTimerMediaTick, 250, nullptr);
}

void DockMusicPopupWindow::CancelPress() {
    m_pressedId = HitId::None;
    m_draggingVol = false;
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
}

void DockMusicPopupWindow::Hide() {
    ++m_placement;
    const bool wasVisible = m_visible;
    m_visible = false;
    m_pointerOver = false;
    if (wasVisible) {
        KillTimer(m_hwnd, kTimerMediaTick);
        KillTimer(m_hwnd, kTimerAudioDeviceSync);
    }
    CancelPress();
    if (!wasVisible || m_visible) return;
    ShowWindow(m_hwnd, SW_HIDE);
    if (m_visible) return;  // A synchronous callback already displayed the next card.
    m_cachedArtBmp = nullptr;
    m_cachedArtHash = 0;
    m_glass.ReleaseSurfaces();
}

void DockMusicPopupWindow::ApplyTheme(const Theme& theme) {
    m_theme = theme;
    if (!m_visible || !m_hwnd) return;
    m_glass.ApplyTheme(theme, theme.dark ? 0.36f : 0.48f);
    Redraw();
}

DockMusicPopupWindow::HitId DockMusicPopupWindow::HitTest(float lx, float ly) const {
    if (m_rcPrev.Contains(lx, ly)) return HitId::Prev;
    if (m_rcPlay.Contains(lx, ly)) return HitId::PlayPause;
    if (m_rcNext.Contains(lx, ly)) return HitId::Next;
    if (m_rcMute.Contains(lx, ly)) return HitId::Mute;
    if (m_rcVolBar.Contains(lx, ly)) return HitId::VolumeBar;
    if (m_rcAudioPill.Contains(lx, ly)) return HitId::AudioDevicePill;
    if (m_rcHeader.Contains(lx, ly)) return HitId::OpenPlayer;
    return HitId::None;
}

void DockMusicPopupWindow::CycleNextAudioOutputDevice() {
    const uint64_t placement = m_placement;
    auto devices = SystemAudio::EnumerateOutputDevices();
    if (!m_visible || placement != m_placement) return;
    m_audioDevices = std::move(devices);
    if (m_audioDevices.size() < 2) {
        Redraw();
        return;
    }
    size_t curIdx = 0;
    for (size_t i = 0; i < m_audioDevices.size(); ++i) {
        if (m_audioDevices[i].isDefault) {
            curIdx = i;
            break;
        }
    }
    const size_t nextIdx = (curIdx + 1) % m_audioDevices.size();
    // COM calls may dispatch a nested transfer. Do not pass a reference into
    // a vector that can be replaced before the endpoint change returns.
    const auto deviceId = m_audioDevices[nextIdx].id;
    const bool switched = SystemAudio::SetDefaultOutputDevice(deviceId);
    if (!m_visible || placement != m_placement) return;
    if (switched) {
        // 异步定时器刷新切换后的设备状态，禁止 UI 线程 Sleep(40)
        if (m_hwnd) SetTimer(m_hwnd, kTimerAudioDeviceSync, 60, nullptr);
    }
    Redraw();
}

void DockMusicPopupWindow::UpdateVolumeFromX(float lx, bool forceCommit) {
    const float ratio = mathx::Clamp((lx - m_rcVolBar.x) / std::max(1.0f, m_rcVolBar.w), 0.0f, 1.0f);
    m_volume = ratio;
    m_muted = (ratio <= 0.005f);
    const ULONGLONG now = GetTickCount64();
    if (forceCommit || (now - m_lastVolWriteMs >= 16ULL)) {
        m_lastVolWriteMs = now;
        SystemAudio::SetVolume(ratio);
    }
    Redraw();
}

void DockMusicPopupWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(22.0f * s);

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, lyricB, cardBg, accentB,
            pinkB, trackB, whiteB;
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.66f;
        if (FAILED(ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put())) || !textB ||
            FAILED(ctx->CreateSolidColorBrush(sc, subB.put())) || !subB ||
            FAILED(ctx->CreateSolidColorBrush(
                m_theme.dark ? D2D1::ColorF(1.0f, 0.48f, 0.64f, 0.98f)
                             : D2D1::ColorF(0.88f, 0.14f, 0.34f, 0.98f),
                lyricB.put())) ||
            !lyricB ||
            FAILED(ctx->CreateSolidColorBrush(
                m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.10f) : D2D1::ColorF(1, 1, 1, 0.42f), cardBg.put())) ||
            !cardBg ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.95f),
                                              accentB.put())) ||
            !accentB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.24f, 0.42f, 0.95f), pinkB.put())) || !pinkB ||
            FAILED(ctx->CreateSolidColorBrush(
                m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(0, 0, 0, 0.14f), trackB.put())) ||
            !trackB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put())) || !whiteB) {
            return;
        }

        if (m_hoverId == HitId::OpenPlayer) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(10.0f * s, 10.0f * s, (kCardW - 10.0f) * s, 76.0f * s), 12.0f * s,
                                  12.0f * s),
                cardBg.get());
        }

        // 1. 封面图（56x56 圆角，按内容哈希复用 GPU 纹理，杜绝 250ms 重复上传）
        const D2D1_RECT_F artRect = D2D1::RectF(14.0f * s, 14.0f * s, 70.0f * s, 70.0f * s);
        const D2D1_ROUNDED_RECT artRR = D2D1::RoundedRect(artRect, 12.0f * s, 12.0f * s);
        bool drewArt = false;
        if (!m_snap.albumArt.Empty()) {
            const uint64_t artHash = ComputeAlbumArtHash(m_snap.albumArt);
            // LOCAL-316: a regular 64-sample stride can miss every interior
            // pixel of a square cover. Honor the media service's revision too.
            if (!m_cachedArtBmp || m_cachedArtRevision != m_snap.artRevision || m_cachedArtHash != artHash) {
                m_cachedArtBmp = nullptr;
                m_cachedArtHash = 0;
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(ctx->CreateBitmap(
                        D2D1::SizeU(static_cast<UINT32>(m_snap.albumArt.width),
                                    static_cast<UINT32>(m_snap.albumArt.height)),
                        m_snap.albumArt.bgra.data(), static_cast<UINT32>(m_snap.albumArt.width) * 4, props,
                        m_cachedArtBmp.put())) &&
                    m_cachedArtBmp) {
                    m_cachedArtHash = artHash;
                    m_cachedArtRevision = m_snap.artRevision;
                }
            }
            if (m_cachedArtBmp) {
                winrt::com_ptr<ID2D1BitmapBrush1> bb;
                if (SUCCEEDED(ctx->CreateBitmapBrush(m_cachedArtBmp.get(), bb.put())) && bb) {
                    const float sx = (artRect.right - artRect.left) / static_cast<float>(m_snap.albumArt.width);
                    const float sy = (artRect.bottom - artRect.top) / static_cast<float>(m_snap.albumArt.height);
                    bb->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) *
                                     D2D1::Matrix3x2F::Translation(artRect.left, artRect.top));
                    bb->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    ctx->FillRoundedRectangle(artRR, bb.get());
                    drewArt = true;
                }
            }
        } else {
            m_cachedArtBmp = nullptr;
            m_cachedArtHash = 0;
        }
        if (!drewArt) {
            ctx->FillRoundedRectangle(artRR, pinkB.get());
            const float cx = 42.0f * s;
            const float cy = 42.0f * s;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 7.0f * s, cy + 7.5f * s), 4.5f * s, 3.6f * s),
                             whiteB.get());
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 6.5f * s, cy + 5.0f * s), 4.5f * s, 3.6f * s),
                             whiteB.get());
            ctx->DrawLine(D2D1::Point2F(cx - 3.0f * s, cy + 7.0f * s),
                          D2D1::Point2F(cx - 3.0f * s, cy - 10.0f * s), whiteB.get(), 2.4f * s);
            ctx->DrawLine(D2D1::Point2F(cx + 10.5f * s, cy + 4.5f * s),
                          D2D1::Point2F(cx + 10.5f * s, cy - 12.5f * s), whiteB.get(), 2.4f * s);
            ctx->DrawLine(D2D1::Point2F(cx - 3.0f * s, cy - 10.0f * s),
                          D2D1::Point2F(cx + 10.5f * s, cy - 12.5f * s), whiteB.get(), 3.6f * s);
        }

        // 2. 歌曲标题 + 歌手/来源 + 进度条
        const std::wstring title = m_snap.hasSession && !m_snap.title.empty() ? m_snap.title : L"尚未播放";
        std::wstring artist = m_snap.artist;
        if (artist.empty()) {
            artist = m_snap.hasSession ? (m_snap.sourceApp.empty() ? L"系统媒体会话" : m_snap.sourceApp)
                                       : L"支持网易云音乐 / QQ音乐 / Spotify 实时歌词";
        } else if (!m_snap.sourceApp.empty()) {
            artist += L" · " + m_snap.sourceApp;
        }

        if (m_titleFmt) {
            ctx->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_titleFmt.get(),
                           D2D1::RectF(82.0f * s, 16.0f * s, (kCardW - 16.0f) * s, 36.0f * s), textB.get());
        }
        if (m_subFmt) {
            ctx->DrawTextW(artist.c_str(), static_cast<UINT32>(artist.size()), m_subFmt.get(),
                           D2D1::RectF(82.0f * s, 36.0f * s, (kCardW - 16.0f) * s, 53.0f * s), subB.get());
        }

        const float px0 = 82.0f * s;
        const float px1 = (kCardW - 16.0f) * s;
        const float py = 61.0f * s;
        const float ph = 3.5f * s;
        ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py, px1, py + ph), ph * 0.5f, ph * 0.5f),
                                  trackB.get());
        const float prog = (m_snap.durationSec > 1.0)
                               ? mathx::Clamp(static_cast<float>(m_snap.positionSec / m_snap.durationSec), 0.0f, 1.0f)
                               : (m_snap.playing ? 0.35f : 0.0f);
        if (prog > 0.005f) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(px0, py, px0 + (px1 - px0) * prog, py + ph), ph * 0.5f, ph * 0.5f),
                pinkB.get());
        }
        if (m_smallFmt && m_snap.durationSec > 1.0) {
            const std::wstring ts = FormatMmSs(m_snap.positionSec) + L" / " + FormatMmSs(m_snap.durationSec);
            ctx->DrawTextW(ts.c_str(), static_cast<UINT32>(ts.size()), m_smallFmt.get(),
                           D2D1::RectF(px0, 66.0f * s, px1, 79.0f * s), subB.get());
        }

        // 3. 实时同步歌词
        std::wstring curLyric;
        if (!m_snap.currentLyric.empty()) {
            curLyric = L"♪ " + m_snap.currentLyric;
        } else if (!m_snap.hasSession) {
            curLyric = L"点击上方封面即可启动关联音乐播放器";
        } else if (m_snap.lyricsLoading || !m_snap.lyricsChecked) {
            curLyric = L"♪ 正在同步匹配双引擎歌词…";
        } else {
            curLyric = L"♪ 纯音乐或暂无时间轴歌词（点击封面打开播放器）";
        }
        if (m_lyricActiveFmt) {
            ctx->DrawTextW(curLyric.c_str(), static_cast<UINT32>(curLyric.size()), m_lyricActiveFmt.get(),
                           D2D1::RectF(20.0f * s, 85.0f * s, (kCardW - 20.0f) * s,
                                       m_snap.nextLyric.empty() ? 118.0f * s : 103.0f * s),
                           m_snap.hasSyncedLyrics ? lyricB.get() : textB.get());
        }
        if (m_lyricNextFmt && !m_snap.nextLyric.empty()) {
            ctx->DrawTextW(m_snap.nextLyric.c_str(), static_cast<UINT32>(m_snap.nextLyric.size()),
                           m_lyricNextFmt.get(),
                           D2D1::RectF(20.0f * s, 102.0f * s, (kCardW - 20.0f) * s, 118.0f * s), subB.get());
        }

        // 4. 播放控制按钮（1:1 SF Symbols 矢量图标）
        auto drawBtnBg = [&](const RectF& rc, HitId id, bool primary) {
            const D2D1_RECT_F r = D2D1::RectF(rc.x * s, rc.y * s, (rc.x + rc.w) * s, (rc.y + rc.h) * s);
            const float rad = (rc.h * 0.5f) * s;
            LiquidGlass::DrawGlassPill(ctx, r, rad, m_hoverId == id, primary, pinkB->GetColor(), m_theme.dark, s);
        };

        drawBtnBg(m_rcPrev, HitId::Prev, false);
        MacIcons::DrawMediaPrev(ctx, (m_rcPrev.x + m_rcPrev.w * 0.5f) * s,
                                (m_rcPrev.y + m_rcPrev.h * 0.5f) * s, 14.0f * s, textB.get());

        drawBtnBg(m_rcPlay, HitId::PlayPause, true);
        if (m_snap.playing) {
            MacIcons::DrawMediaPause(ctx, (m_rcPlay.x + m_rcPlay.w * 0.5f) * s,
                                     (m_rcPlay.y + m_rcPlay.h * 0.5f) * s, 15.0f * s, whiteB.get());
        } else {
            MacIcons::DrawMediaPlay(ctx, (m_rcPlay.x + m_rcPlay.w * 0.5f) * s,
                                    (m_rcPlay.y + m_rcPlay.h * 0.5f) * s, 15.0f * s, whiteB.get());
        }

        drawBtnBg(m_rcNext, HitId::Next, false);
        MacIcons::DrawMediaNext(ctx, (m_rcNext.x + m_rcNext.w * 0.5f) * s,
                                (m_rcNext.y + m_rcNext.h * 0.5f) * s, 14.0f * s, textB.get());

        // 5. 静音与音量滑块
        MacIcons::DrawSpeaker(ctx, (m_rcMute.x + m_rcMute.w * 0.5f) * s,
                              (m_rcMute.y + m_rcMute.h * 0.5f) * s, 16.0f * s, textB.get(), subB.get(),
                              m_volume, m_muted);
        {
            const float vx0 = m_rcVolBar.x * s;
            const float vx1 = (m_rcVolBar.x + m_rcVolBar.w) * s;
            const float vy = (m_rcVolBar.y + m_rcVolBar.h * 0.5f) * s;
            LiquidGlass::DrawGlassSlider(ctx, vx0, vx1, vy, m_muted ? 0.0f : m_volume, accentB->GetColor(),
                                         m_theme.dark, s, m_hoverId == HitId::VolumeBar, m_draggingVol);
        }

        // 6. 音频输出设备一键切换胶囊（耳机 / 音响直接切换，无需跳 Windows 界面！）
        {
            const D2D1_RECT_F ar =
                D2D1::RectF(m_rcAudioPill.x * s, m_rcAudioPill.y * s,
                            (m_rcAudioPill.x + m_rcAudioPill.w) * s, (m_rcAudioPill.y + m_rcAudioPill.h) * s);
            LiquidGlass::DrawGlassPill(ctx, ar, (ar.bottom - ar.top) * 0.5f, m_hoverId == HitId::AudioDevicePill,
                                       false, {}, m_theme.dark, s);
            std::wstring devName = L"系统默认输出";
            const wchar_t* prefix = L"🔊 ";
            for (const auto& d : m_audioDevices) {
                if (d.isDefault) {
                    devName = d.name;
                    prefix = (d.deviceKind == 1) ? L"🎧 " : (d.deviceKind == 2 ? L"🖥️ " : L"🔊 ");
                    break;
                }
            }
            const std::wstring lbl = std::wstring(prefix) + devName;
            if (m_subFmt) {
                ctx->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), m_subFmt.get(),
                               D2D1::RectF((m_rcAudioPill.x + 10.0f) * s, m_rcAudioPill.y * s,
                                           (m_rcAudioPill.x + m_rcAudioPill.w - 66.0f) * s,
                                           (m_rcAudioPill.y + m_rcAudioPill.h) * s),
                               textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (m_smallFmt) {
                const wchar_t* act = (m_audioDevices.size() > 1) ? L"切换设备 ›" : L"当前输出";
                ctx->DrawTextW(act, static_cast<UINT32>(wcslen(act)), m_smallFmt.get(),
                               D2D1::RectF((m_rcAudioPill.x + m_rcAudioPill.w - 64.0f) * s, m_rcAudioPill.y * s,
                                           (m_rcAudioPill.x + m_rcAudioPill.w - 8.0f) * s,
                                           (m_rcAudioPill.y + m_rcAudioPill.h) * s),
                               (m_audioDevices.size() > 1) ? accentB.get() : subB.get());
            }
        }
    });
}

LRESULT CALLBACK DockMusicPopupWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockMusicPopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockMusicPopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockMusicPopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DockMusicPopupWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST: {
            // 透明阴影外扩带彻底穿透鼠标，严禁覆盖 Dock 图标顶部边缘吞掉点击！
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!m_visible || !ScreenToClient(hwnd, &pt)) return HTTRANSPARENT;
            const int padPx = static_cast<int>(std::lround(m_glass.ShadowPadPx()));
            const int cardR = padPx + static_cast<int>(std::lround(m_glass.CardWidthPx()));
            const int cardB = padPx + static_cast<int>(std::lround(m_glass.CardHeightPx()));
            if (pt.x < padPx || pt.x >= cardR || pt.y < padPx || pt.y >= cardB) {
                return HTTRANSPARENT;
            }
            return HTCLIENT;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_TIMER:
            if (wParam == kTimerAudioDeviceSync) {
                KillTimer(hwnd, kTimerAudioDeviceSync);
                if (m_visible) {
                    const uint64_t placement = m_placement;
                    auto devices = SystemAudio::EnumerateOutputDevices();
                    if (!m_visible || placement != m_placement) return 0;
                    m_audioDevices = std::move(devices);
                    if (!m_draggingVol) {
                        float volume = m_volume;
                        bool muted = m_muted;
                        SystemAudio::GetVolume(volume, muted);
                        if (!m_visible || placement != m_placement) return 0;
                        if (!m_draggingVol) {
                            m_volume = volume;
                            m_muted = muted;
                        }
                    }
                    Redraw();
                    if (m_visible && placement == m_placement && m_callbacks.onStateChanged) {
                        m_callbacks.onStateChanged();
                    }
                }
                return 0;
            }
            if (wParam == kTimerMediaTick && m_visible) {
                const uint64_t placement = m_placement;
                bool changed = false;
                if (m_media) {
                    m_media->RequestRefresh();
                    auto nextSnap = m_media->Snapshot();
                    if (!m_visible || placement != m_placement) return 0;
                    const bool sourceChanged = nextSnap.hasSession != m_snap.hasSession ||
                        nextSnap.rawAppId != m_snap.rawAppId || nextSnap.sourceApp != m_snap.sourceApp;
                    if (sourceChanged && (m_pressedId == HitId::OpenPlayer || m_pressedId == HitId::Prev ||
                                          m_pressedId == HitId::PlayPause || m_pressedId == HitId::Next)) {
                        CancelPress();
                        if (!m_visible || placement != m_placement) return 0;
                    }
                    if (sourceChanged || nextSnap.playing != m_snap.playing ||
                        nextSnap.title != m_snap.title || nextSnap.artist != m_snap.artist ||
                        nextSnap.currentLyric != m_snap.currentLyric || nextSnap.nextLyric != m_snap.nextLyric ||
                        nextSnap.lyricsLoading != m_snap.lyricsLoading || nextSnap.lyricsChecked != m_snap.lyricsChecked ||
                        nextSnap.hasSyncedLyrics != m_snap.hasSyncedLyrics || nextSnap.artRevision != m_snap.artRevision ||
                        std::floor(nextSnap.positionSec) != std::floor(m_snap.positionSec) ||
                        std::floor(nextSnap.durationSec) != std::floor(m_snap.durationSec) ||
                        (nextSnap.durationSec > 1.0) != (m_snap.durationSec > 1.0) ||
                        ComputeAlbumArtHash(nextSnap.albumArt) != ComputeAlbumArtHash(m_snap.albumArt)) {
                        m_snap = std::move(nextSnap);
                        changed = true;
                    }
                }
                if (!m_draggingVol) {
                    float nextVol = m_volume;
                    bool nextMuted = m_muted;
                    SystemAudio::GetVolume(nextVol, nextMuted);
                    if (!m_visible || placement != m_placement) return 0;
                    if (!m_draggingVol && (std::fabs(nextVol - m_volume) > 0.004f || nextMuted != m_muted)) {
                        m_volume = nextVol;
                        m_muted = nextMuted;
                        changed = true;
                    }
                }
                if (changed) Redraw();
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!m_visible) return 0;
            if (!m_pointerOver && GetCapture() != hwnd) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                m_pointerOver = TrackMouseEvent(&tme) != FALSE;
            }
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            if (m_draggingVol) {
                if (!(wParam & MK_LBUTTON) || GetCapture() != hwnd) CancelPress();
                else UpdateVolumeFromX(lx);
                return 0;
            }
            const HitId hit = HitTest(lx, ly);
            if (hit != m_hoverId) {
                m_hoverId = hit;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            // TME_LEAVE is one-shot, even when we keep a captured gesture.
            m_pointerOver = false;
            m_hoverId = HitId::None;
            if (!m_visible || m_draggingVol || GetCapture() == hwnd) return 0;
            m_pressedId = HitId::None;
            Redraw();
            if (m_callbacks.onPointerLeave) m_callbacks.onPointerLeave();
            return 0;

        case WM_LBUTTONDOWN: {
            if (!m_visible) return 0;
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            m_pressedId = HitTest(lx, ly);
            m_draggingVol = false;
            if (m_pressedId != HitId::None) SetCapture(hwnd);
            if (m_pressedId == HitId::VolumeBar) {
                m_draggingVol = GetCapture() == hwnd;
                if (!m_draggingVol) m_pressedId = HitId::None;
                UpdateVolumeFromX(lx, true);
            }
            return 0;
        }

        case WM_CANCELMODE:
            CancelPress();
            return 0;

        case WM_CAPTURECHANGED:
            m_pressedId = HitId::None;
            m_draggingVol = false;
            return 0;

        case WM_LBUTTONUP: {
            // LOCAL-314: no unsolicited button release may switch outputs or control playback.
            const uint64_t placement = m_placement;
            const HitId pressed = m_pressedId;
            const bool dragging = m_draggingVol;
            CancelPress();
            if (!m_visible || placement != m_placement || pressed == HitId::None) return 0;
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            if (dragging) {
                UpdateVolumeFromX(lx, true);
                return 0;
            }
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const HitId hit = HitTest(lx, ly);
            if (pressed != hit) return 0;
            if (hit == HitId::OpenPlayer) {
                Hide();
                if (m_callbacks.onOpenPlayer) m_callbacks.onOpenPlayer();
            } else if (hit == HitId::Prev && m_media) {
                m_media->PrevTrack();
                m_media->RequestRefresh();
                if (m_callbacks.onStateChanged) m_callbacks.onStateChanged();
            } else if (hit == HitId::PlayPause && m_media) {
                m_media->TogglePlayPause();
                m_snap.playing = !m_snap.playing;
                m_media->RequestRefresh();
                Redraw();
                if (m_callbacks.onStateChanged) m_callbacks.onStateChanged();
            } else if (hit == HitId::Next && m_media) {
                m_media->NextTrack();
                m_media->RequestRefresh();
                if (m_callbacks.onStateChanged) m_callbacks.onStateChanged();
            } else if (hit == HitId::Mute) {
                m_muted = !m_muted;
                SystemAudio::SetMute(m_muted);
                Redraw();
            } else if (hit == HitId::AudioDevicePill) {
                CycleNextAudioOutputDevice();
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (!m_visible || !delta) return 0;
            // LOCAL-314: retain the placement check across snapshot access.
            // Queue a relative change; never write a previous device's level
            // to the new output when the default endpoint changes.
            const uint64_t placement = m_placement;
            float level = m_volume;
            bool muted = m_muted;
            SystemAudio::GetVolume(level, muted);
            if (!m_visible || placement != m_placement) return 0;
            if (SystemAudio::AdjustVolume(delta > 0 ? 0.05f : -0.05f) &&
                SystemAudio::GetVolume(level, muted) && m_visible && placement == m_placement) {
                m_volume = level;
                m_muted = muted;
                Redraw();
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
