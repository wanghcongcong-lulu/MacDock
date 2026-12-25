#pragma once

#include <functional>
#include <string>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/MediaSession.h"
#include "shell/SystemAudio.h"

class CompositionHost;
class GraphicsDevice;

// 悬停 Dock 音乐区域时弹出的 macOS 毛玻璃音乐控台：
// 专辑封面 + 歌名/歌手（点击直达关联音乐软件）+ 网易云/全球双引擎实时滚动歌词 + 播放进度条 + 切歌/暂停 + 音量调节。
class DockMusicPopupWindow {
public:
    struct Callbacks {
        std::function<void()> onPointerLeave;
        std::function<void()> onStateChanged;
        std::function<void()> onOpenPlayer;
    };

    DockMusicPopupWindow() = default;
    DockMusicPopupWindow(const DockMusicPopupWindow&) = delete;
    DockMusicPopupWindow& operator=(const DockMusicPopupWindow&) = delete;
    ~DockMusicPopupWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, MediaSession& media,
                    Callbacks callbacks);
    void Show(int anchorScreenX, int anchorScreenY, const Theme& theme, float dpiScale, int sideMode = 0,
              HMONITOR owner = nullptr);
    void Hide();
    void ApplyTheme(const Theme& theme);

    bool IsVisible() const { return m_visible; }
    bool IsPointerOver() const {
        if (!m_visible || !m_hwnd) return false;
        if (m_draggingVol) return true;
        POINT pt{};
        RECT rc{};
        if (GetCursorPos(&pt) && GetWindowRect(m_hwnd, &rc)) {
            return PtInRect(&rc, pt) != FALSE;
        }
        return m_pointerOver;
    }
    HWND Hwnd() const { return m_hwnd; }

private:
    enum class HitId { None, OpenPlayer, Prev, PlayPause, Next, Mute, VolumeBar, AudioDevicePill };

    struct RectF {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool Contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HitId HitTest(float lx, float ly) const;
    void UpdateVolumeFromX(float lx, bool forceCommit = false);
    void CycleNextAudioOutputDevice();
    void CancelPress();
    void Redraw();

    HWND m_hwnd = nullptr;
    MediaSession* m_media = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;

    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_subFmt;
    winrt::com_ptr<IDWriteTextFormat> m_lyricActiveFmt;
    winrt::com_ptr<IDWriteTextFormat> m_lyricNextFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallFmt;
    winrt::com_ptr<ID2D1Bitmap1> m_cachedArtBmp;
    uint64_t m_cachedArtHash = 0;
    uint32_t m_cachedArtRevision = 0;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    bool m_visible = false;
    bool m_pointerOver = false;
    HitId m_hoverId = HitId::None;
    HitId m_pressedId = HitId::None;
    uint64_t m_placement = 0;
    bool m_draggingVol = false;
    ULONGLONG m_lastVolWriteMs = 0;

    MediaSnapshot m_snap{};
    float m_volume = 0.6f;
    bool m_muted = false;
    std::vector<AudioOutputDevice> m_audioDevices;

    RectF m_rcHeader{};
    RectF m_rcPrev{};
    RectF m_rcPlay{};
    RectF m_rcNext{};
    RectF m_rcMute{};
    RectF m_rcVolBar{};
    RectF m_rcAudioPill{};
};
