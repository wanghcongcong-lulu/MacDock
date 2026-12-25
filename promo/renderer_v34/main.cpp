#include "audio_synth.h"
#include "glass_ui.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace promo_ui;
using namespace promo_audio;

static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static void drawCoverBmp(PromoGpu& g, ID2D1Bitmap1* bmp, float t, float alpha) {
    if (!bmp || alpha <= 0.005f) return;
    auto px = bmp->GetPixelSize();
    float sw = (float)px.width;
    float sh = (float)px.height;
    if (sw < 1.0f || sh < 1.0f) return;
    float cover = std::max((float)g.W / sw, (float)g.H / sh);
    // Subtle organic coastal horizon breathing (matches MacDock's live dynamic wallpaper layer!)
    float scale = cover * (1.010f + 0.004f * std::sin(t * 0.35f));
    float dw = sw * scale;
    float dh = sh * scale;
    float ox = (g.W - dw) * 0.5f;
    float oy = (g.H - dh) * 0.5f;
    g.dc->DrawBitmap(bmp, { ox, oy, ox + dw, oy + dh }, clamp01(alpha), D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
}

// 3D Perspective Window Swap Helper (Finder <-> Apple Music)
static void draw3DWindowSwap(PromoGpu& g, D2D1_RECT_F winR, float swapP) {
    if (swapP <= 0.001f) {
        g.drawGenieWindow(g.winBmpFinder.Get(), winR, { 0, 0 }, 0.0f);
        return;
    }
    if (swapP >= 0.999f) {
        g.drawGenieWindow(g.winBmpMusic.Get(), winR, { 0, 0 }, 0.0f);
        return;
    }
    float u = easeInOutCubic(swapP);
    float cx = (winR.left + winR.right) * 0.5f;
    float cy = (winR.top + winR.bottom) * 0.5f;

    auto drawOne = [&](ID2D1Bitmap1* bmp, float pOut) {
        D2D1_MATRIX_3X2_F sv;
        g.dc->GetTransform(&sv);
        float sc = lerpf(1.0f, 0.78f, pOut);
        float dx = lerpf(0.0f, -210.0f, pOut);
        float al = clamp01(1.0f - pOut * 0.85f);
        g.dc->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, { cx, cy }) *
                           D2D1::Matrix3x2F::Translation(dx, 14.0f * pOut) * sv);
        g.solid->SetColor(rgba(0, 0, 0, 0.24f * al));
        g.dc->FillRoundedRectangle(D2D1::RoundedRect({ winR.left + 8, winR.top + 14, winR.right + 8, winR.bottom + 16 }, 18, 18), g.solid.Get());
        g.dc->DrawBitmap(bmp, winR, al, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        g.dc->SetTransform(sv);
    };

    if (u < 0.5f) {
        drawOne(g.winBmpMusic.Get(), 1.0f - u);
        drawOne(g.winBmpFinder.Get(), u);
    } else {
        drawOne(g.winBmpFinder.Get(), u);
        drawOne(g.winBmpMusic.Get(), 1.0f - u);
    }
}

// =========================================================================
// Apple Cupertino Daylight Cinema Film (1920 x 1080 @ 60fps, 32.0 Seconds)
// 100% Authentic macOS Sonoma/Tahoe Visuals Based on User's Real Desktop
// =========================================================================
static std::vector<SfxEvent> buildCinemaSfx() {
    return {
        { 0.25, SfxEvent::Sparkle, 0.35f }, // Morning coastal light reveal
        { 2.20, SfxEvent::Pop,     0.28f }, // Dock fisheye wave settle
        { 6.30, SfxEvent::Chime,   0.52f }, // Incoming WeChat message -> circular droplet + red badge + bounce
        { 7.95, SfxEvent::Click,   0.38f }, // Click circular droplet beside Dynamic Island
        { 8.05, SfxEvent::Pop,     0.32f }, // WeChat macOS window blooms open
        { 10.05, SfxEvent::Click,  0.38f }, // Click yellow traffic-light minimize
        { 10.10, SfxEvent::Whoosh, 0.56f }, // 220-strip silky Genie funnel into Dock
        { 10.68, SfxEvent::Pop,    0.36f }, // Dock landing bounce
        { 12.85, SfxEvent::Pop,    0.34f }, // File drops cleanly into Organizer Box
        { 14.60, SfxEvent::Click,  0.30f }, // Scroll & highlight Document Mapping widget
        { 17.90, SfxEvent::Click,  0.36f }, // Click Apple Music in 3D Stage Manager
        { 18.00, SfxEvent::Sparkle,0.32f }, // 3D Fly-Swap to Apple Music Sing lyrics
        { 20.65, SfxEvent::Click,  0.36f }, // Click yellow minimize on Apple Music
        { 20.70, SfxEvent::Whoosh, 0.54f }, // Genie funnel into Dock
        { 22.35, SfxEvent::Click,  0.36f }, // Click Launchpad icon
        { 22.42, SfxEvent::Pop,    0.36f }, // Daylight Liquid Glass Launchpad blooms open
        { 24.75, SfxEvent::Click,  0.32f }, // Open Control Center & glide 1% linear glass
        { 27.10, SfxEvent::Impact, 0.58f }, // Studio Display pull-back reveal
        { 27.85, SfxEvent::Chime,  0.38f }  // Final Cupertino harmonic chord shimmer
    };
}

struct CinemaCamera {
    float zoom = 1.0f;
    float focusX = 960.0f;
    float focusY = 540.0f;
    float rotX = 0.0f; // degrees
    float rotY = 0.0f; // degrees
    float rotZ = 0.0f; // degrees
    float studioPullback = 0.0f; // 0 = full-bleed desktop, 1 = framed in Apple Studio Display
};

static CinemaCamera evaluateCamera(float t, float W, float H) {
    CinemaCamera c;
    c.focusX = W * 0.5f;
    c.focusY = H * 0.5f;

    if (t < 5.4f) {
        // Shot 1: Intimate 3D low-angle macro Dock glide -> pulls back to 1:1 full Sonoma Horizon desktop!
        float uPull = easeInOutCubic(seg(t, 1.8f, 4.3f));
        float uPan  = easeInOutCubic(seg(t, 0.0f, 3.2f));
        c.zoom   = lerpf(1.46f, 1.00f, uPull);
        c.focusX = lerpf(lerpf(W * 0.30f, W * 0.62f, uPan), W * 0.5f, uPull);
        c.focusY = lerpf(H * 0.86f, H * 0.5f, uPull);
        c.rotX   = lerpf(4.2f, 0.0f, uPull);
        c.rotY   = lerpf(-4.5f, 0.0f, uPull);
    } else if (t < 11.0f) {
        // Shot 2: Crisp top-pinned cinema dolly onto Transparent Finder Bar + Dynamic Island + WeChat Droplet + Notification Banner!
        float uIn  = easeInOutCubic(seg(t, 5.4f, 6.2f));
        float uOut = easeInOutCubic(seg(t, 7.7f, 8.6f));
        float macro = uIn * (1.0f - uOut);
        c.zoom   = lerpf(1.00f, 1.32f, macro);
        c.focusX = lerpf(W * 0.5f, W * 0.64f, macro);
        c.focusY = lerpf(H * 0.5f, 0.0f, macro);
    } else if (t < 16.6f) {
        // Shot 3: Crisp right-aligned dolly gliding down the 4-Card Frosted Glass Column (zero right-edge clipping!)
        float uIn   = easeInOutCubic(seg(t, 11.0f, 11.9f));
        float uDown = easeInOutCubic(seg(t, 12.0f, 15.4f));
        float uOut  = easeInOutCubic(seg(t, 15.7f, 16.6f));
        float amt = uIn * (1.0f - uOut);
        c.zoom   = lerpf(1.00f, 1.25f, amt);
        c.focusX = lerpf(W * 0.5f, W, amt);
        c.focusY = lerpf(H * 0.5f, lerpf(H * 0.24f, H * 0.62f, uDown), amt);
    } else if (t < 22.0f) {
        // Shot 4: Full-frame 1:1 view showcasing 3D Stage Manager + Apple Music Sing + 220-strip Genie Funnel + full Finder & Dock!
        c.zoom = 1.00f;
    } else if (t < 27.0f) {
        // Shot 5: Crisp centered view for Daylight Launchpad -> top-right focus for 1% Linear Glass Slider & 4K Wallpaper Morph
        float uCC = easeInOutCubic(seg(t, 24.5f, 25.3f)) * (1.0f - easeInOutCubic(seg(t, 26.4f, 27.0f)));
        c.zoom   = lerpf(1.00f, 1.22f, uCC);
        c.focusX = lerpf(W * 0.5f, W, uCC);
        c.focusY = lerpf(H * 0.5f, 0.0f, uCC);
    } else {
        // Shot 6: Iconic Cupertino Studio Display Pull-Back Finale!
        c.studioPullback = easeInOutCubic(seg(t, 27.0f, 28.3f));
        c.rotY = std::sin((t - 27.0f) * 0.55f) * 2.2f * c.studioPullback;
    }
    return c;
}

static void renderDesktopScene(PromoGpu& g, float t) {
    const float W = (float)g.W, H = (float)g.H;
    const float barH = 28.0f;

    // 1. Wallpaper Backdrop (Sonoma Horizon -> brief Dolomites Alpenglow showcase at 24.6..26.5s -> Sonoma Horizon)
    float wp2 = easeInOutCubic(seg(t, 24.4f, 25.3f)) * (1.0f - easeInOutCubic(seg(t, 26.2f, 27.1f)));

    g.dc->SetTarget(g.bgRenderBmp.Get());
    g.dc->BeginDraw();
    g.dc->SetTransform(D2D1::Matrix3x2F::Identity());
    g.dc->Clear(hexColor(0x101824));
    drawCoverBmp(g, g.wallpaperBmp.Get(), t, 1.0f);
    if (wp2 > 0.005f && g.wallpaperBmp2) {
        drawCoverBmp(g, g.wallpaperBmp2.Get(), t + 1.5f, wp2);
    }
    g.dc->EndDraw();

    g.updateBackdropBlur(26.0f);

    // 2. Render Complete 1:1 Authentic macOS Sonoma Desktop into sceneBmp
    g.dc->SetTarget(g.sceneBmp.Get());
    g.dc->BeginDraw();
    g.dc->SetTransform(D2D1::Matrix3x2F::Identity());
    g.dc->DrawBitmap(g.bgRenderBmp.Get(), { 0, 0, W, H }, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);

    // Top-left MacDock desktop shortcut (exact match to user's screenshot!)
    g.drawMacDockDesktopShortcut(42.0f, 66.0f, 44.0f, 1.0f);

    // Right-side 4-Card Stacked Frosted Glass Column (Clock + Weather + Organizer Box + Document Mapping)
    float fileDropP = seg(t, 12.20f, 12.95f) * (1.0f - easeInOutCubic(seg(t, 16.0f, 16.5f)));
    float docScroll = easeInOutCubic(seg(t, 14.1f, 15.3f)) * (1.0f - easeInOutCubic(seg(t, 16.0f, 16.5f)));
    int docHover = (t >= 13.8f && t <= 15.8f) ? ((t < 14.7f) ? 1 : 2) : -1;
    // Politely fade right stack slightly only when Launchpad is full-center in Shot 5a
    float lpOpen = easeOutCubic(seg(t, 22.38f, 22.85f)) * (1.0f - easeInOutCubic(seg(t, 24.30f, 24.75f)));
    g.drawExactUserRightStack(W, barH, t, 1.0f - lpOpen * 0.65f, fileDropP, docHover, docScroll);

    // Dock hover & bounce choreography
    bool dockCurActive = (t >= 0.15f && t <= 3.6f) || (t >= 21.9f && t <= 22.6f);
    float dockCurX = (t < 5.0f)
        ? lerpf(W * 0.22f, W * 0.72f, easeInOutCubic(seg(t, 0.15f, 3.2f)))
        : (W * 0.185f);

    int wxPinIdx = g.findRealIndex(L"微信");
    int wxSlot   = (wxPinIdx >= 0) ? (wxPinIdx + 1) : 9;
    int musPinIdx = g.findRealIndex(L"网易云");
    int musSlot   = (musPinIdx >= 0) ? (musPinIdx + 1) : 10;

    int bounceSlot = -1;
    float bouncePhase = 0.0f;
    if (t >= 6.30f && t <= 7.45f)  { bounceSlot = wxSlot;  bouncePhase = seg(t, 6.30f, 7.45f); }
    if (t >= 10.65f && t <= 11.20f){ bounceSlot = wxSlot;  bouncePhase = seg(t, 10.65f, 11.20f); }
    if (t >= 21.25f && t <= 21.80f){ bounceSlot = musSlot; bouncePhase = seg(t, 21.25f, 21.80f); }

    int wxUnread = (t >= 6.30f && t < 8.05f) ? 2 : 0;

    D2D1_POINT_2F finderPt = { W * 0.21f, H - 38.0f };
    D2D1_POINT_2F musicPt  = { W * 0.50f, H - 38.0f };
    D2D1_POINT_2F wxPt     = { W * 0.46f, H - 38.0f };
    D2D1_POINT_2F lpPt     = { W * 0.18f, H - 38.0f };

    g.drawExactUserDock(W * 0.5f, H - 10.0f, 43.0f, t,
                        dockCurX, dockCurActive,
                        bounceSlot, bouncePhase, wxUnread,
                        finderPt, musicPt, wxPt, lpPt);

    // Shot 2: Incoming WeChat window wakes on droplet click (8.02s), then 220-strip Genie minimizes into WeChat Dock icon (10.08..10.70s)!
    if (t >= 8.00f && t <= 10.72f) {
        D2D1_RECT_F winR = { W * 0.5f - 440.0f, 168.0f, W * 0.5f + 400.0f, 688.0f };
        if (t < 10.08f) {
            float pop = springPop(seg(t, 8.00f, 8.52f));
            D2D1_MATRIX_3X2_F sv;
            g.dc->GetTransform(&sv);
            float cxw = (winR.left + winR.right) * 0.5f, cyw = (winR.top + winR.bottom) * 0.5f;
            g.dc->SetTransform(D2D1::Matrix3x2F::Scale(lerpf(0.86f, 1.0f, pop), lerpf(0.86f, 1.0f, pop), { cxw, cyw }) * sv);
            g.drawGenieWindow(g.winBmpWeChat.Get(), winR, wxPt, 0.0f);
            g.dc->SetTransform(sv);
        } else {
            g.drawGenieWindow(g.winBmpWeChat.Get(), winR, wxPt, seg(t, 10.08f, 10.70f));
        }
    }

    // Shot 4: 3D Stage Manager Strip + Finder <-> Apple Music 3D Swap + Genie Minimize (16.7..21.4s)
    float stageVis = easeInOutCubic(seg(t, 16.65f, 17.25f)) * (1.0f - easeInOutCubic(seg(t, 21.35f, 21.85f)));
    if (stageVis > 0.01f) {
        int activeIdx = (t >= 17.90f) ? 1 : 0;
        g.drawStageManager3D(34.0f, 186.0f, 236.0f, 148.0f, 28.0f, activeIdx, stageVis, t);

        if (t <= 21.32f) {
            D2D1_RECT_F winR = { 336.0f, 172.0f, 1176.0f, 692.0f };
            if (t < 20.68f) {
                float pop = easeOutCubic(stageVis);
                D2D1_MATRIX_3X2_F sv;
                g.dc->GetTransform(&sv);
                g.dc->SetTransform(D2D1::Matrix3x2F::Scale(lerpf(0.94f, 1.0f, pop), lerpf(0.94f, 1.0f, pop), { 756.0f, 432.0f }) * sv);
                draw3DWindowSwap(g, winR, seg(t, 17.92f, 18.48f));
                g.dc->SetTransform(sv);
            } else {
                g.drawGenieWindow(g.winBmpMusic.Get(), winR, musicPt, seg(t, 20.68f, 21.30f));
            }
        }
    }

    // Shot 5a: Unified Sonoma Daylight Liquid Glass Launchpad (22.38..24.75s)
    if (lpOpen > 0.01f) {
        g.drawDaylightLaunchpad(W * 0.5f, H * 0.47f, 940.0f, 560.0f, lpOpen);
    }

    // Top Adaptive Transparent Finder Bar + Dynamic Island + Circular App Droplet
    float ccOpen = easeInOutCubic(seg(t, 24.75f, 25.15f)) * (1.0f - easeInOutCubic(seg(t, 26.55f, 26.95f)));
    float glassDemoPct = (ccOpen > 0.01f)
        ? (0.02f + 0.26f * std::sin(seg(t, 25.1f, 26.5f) * PIF))
        : 0.0f;
    bool wxMode = (t >= 6.30f && t < 8.05f);
    float dropPop = 1.0f;
    if (t >= 6.30f && t < 6.75f) dropPop = seg(t, 6.30f, 6.75f);
    else if (t >= 8.02f && t < 8.45f) dropPop = 1.0f - easeOutCubic(seg(t, 8.02f, 8.45f));
    else if (t >= 8.45f && t < 9.2f) dropPop = 0.0f; // Handled message -> droplet disappears cleanly!
    else if (t >= 9.2f && t < 9.7f) dropPop = seg(t, 9.2f, 9.7f);

    float dropletCx = W * 0.5f + 116.0f;
    float ccCx = W - 156.0f;
    g.drawDaylightFinderAndIsland(W, barH, t, glassDemoPct, wxMode, dropPop, dropletCx, ccCx);

    // Shot 2 Notification Banner (slides in at 6.32s, clears cleanly at 8.05s when user clicks droplet!)
    float notifVis = easeOutCubic(seg(t, 6.32f, 6.72f)) * (1.0f - easeInOutCubic(seg(t, 7.98f, 8.35f)));
    g.drawDaylightNotification(W, barH + 12.0f, notifVis);

    // Shot 5b Control Center Popup
    g.drawDaylightControlCenter(ccCx, barH, ccOpen, glassDemoPct);

    // Natural macOS Cursor Choreography
    if (t >= 0.2f && t <= 26.5f) {
        float mx = W * 0.5f, my = H * 0.5f, rip = 0.0f, ca = 1.0f;
        if (t < 4.2f) {
            mx = dockCurX;
            my = H - 38.0f;
            ca = 1.0f - easeInOutCubic(seg(t, 3.4f, 4.1f));
        } else if (t >= 7.0f && t < 10.6f) {
            ca = easeOutCubic(seg(t, 7.0f, 7.4f)) * (1.0f - easeInOutCubic(seg(t, 10.2f, 10.6f)));
            if (t < 8.3f) {
                float u = easeInOutCubic(seg(t, 7.1f, 7.92f));
                mx = lerpf(W * 0.62f, dropletCx, u);
                my = lerpf(160.0f, 16.0f, u);
                rip = seg(t, 7.94f, 8.30f);
            } else {
                float u = easeInOutCubic(seg(t, 9.1f, 10.02f));
                mx = lerpf(dropletCx, W * 0.5f - 440.0f + 54.0f, u);
                my = lerpf(16.0f, 168.0f + 34.0f, u);
                rip = seg(t, 10.04f, 10.40f);
            }
        } else if (t >= 12.0f && t < 15.9f) {
            ca = easeOutCubic(seg(t, 12.0f, 12.3f)) * (1.0f - easeInOutCubic(seg(t, 15.5f, 15.9f)));
            if (t < 13.3f) {
                float u = easeInOutCubic(seg(t, 12.15f, 12.90f));
                mx = lerpf(W - 410.0f, W - 82.0f, u);
                my = lerpf(430.0f, 474.0f, u);
                rip = seg(t, 12.88f, 13.25f);
            } else {
                float u = easeInOutCubic(seg(t, 13.4f, 14.3f));
                mx = lerpf(W - 82.0f, W - 150.0f, u);
                my = lerpf(474.0f, 646.0f, u);
                rip = seg(t, 14.58f, 14.95f);
            }
        } else if (t >= 17.2f && t < 21.2f) {
            ca = easeOutCubic(seg(t, 17.2f, 17.5f)) * (1.0f - easeInOutCubic(seg(t, 20.8f, 21.2f)));
            if (t < 18.6f) {
                float u = easeInOutCubic(seg(t, 17.25f, 17.88f));
                mx = lerpf(640.0f, 142.0f, u);
                my = lerpf(420.0f, 430.0f, u);
                rip = seg(t, 17.89f, 18.25f);
            } else {
                float u = easeInOutCubic(seg(t, 19.7f, 20.62f));
                mx = lerpf(142.0f, 336.0f + 54.0f, u);
                my = lerpf(430.0f, 172.0f + 34.0f, u);
                rip = seg(t, 20.64f, 21.00f);
            }
        } else if (t >= 21.8f && t <= 26.4f) {
            if (t < 23.2f) {
                float u = easeInOutCubic(seg(t, 21.85f, 22.34f));
                mx = lerpf(480.0f, lpPt.x, u);
                my = lerpf(620.0f, lpPt.y, u);
                rip = seg(t, 22.35f, 22.72f);
            } else {
                float u = easeInOutCubic(seg(t, 24.1f, 24.72f));
                mx = lerpf(lpPt.x, ccCx, u);
                my = lerpf(lpPt.y, 14.0f, u);
                if (t >= 25.1f) {
                    float u2 = easeInOutCubic(seg(t, 25.1f, 25.8f));
                    mx = lerpf(ccCx, W - 180.0f + 60.0f * std::sin(seg(t, 25.1f, 26.4f) * PIF), u2);
                    my = lerpf(14.0f, 152.0f, u2);
                }
                rip = seg(t, 24.73f, 25.08f);
                ca = 1.0f - easeInOutCubic(seg(t, 26.1f, 26.45f));
            }
        } else {
            ca = 0.0f;
        }
        g.drawCursor(mx, my, rip, ca);
    }

    g.dc->EndDraw();
}

static void renderCinemaFrame(PromoGpu& g, float t) {
    const float W = (float)g.W, H = (float)g.H;
    renderDesktopScene(g, t);

    CinemaCamera cam = evaluateCamera(t, W, H);

    g.dc->SetTarget(g.finalBmp.Get());
    g.dc->BeginDraw();
    g.dc->SetTransform(D2D1::Matrix3x2F::Identity());

    if (cam.studioPullback <= 0.001f) {
        // Stage A: Render clamped 2D focal dolly-pan into camViewBmp so [0..W, 0..H] is 100% full-bleed!
        float z = std::max(1.0f, cam.zoom);
        float ox = std::min(0.0f, std::max(W - W * z, W * 0.5f - cam.focusX * z));
        float oy = std::min(0.0f, std::max(H - H * z, H * 0.5f - cam.focusY * z));

        if (std::abs(cam.rotX) > 0.02f || std::abs(cam.rotY) > 0.02f) {
            g.dc->EndDraw();

            g.dc->SetTarget(g.camViewBmp.Get());
            g.dc->BeginDraw();
            g.dc->SetTransform(D2D1::Matrix3x2F::Identity());
            g.dc->DrawBitmap(g.sceneBmp.Get(), { ox, oy, ox + W * z, oy + H * z },
                             1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            g.dc->EndDraw();

            g.dc->SetTarget(g.finalBmp.Get());
            g.dc->BeginDraw();
            g.dc->SetTransform(D2D1::Matrix3x2F::Identity());
            g.dc->DrawBitmap(g.blurBmp.Get(), { 0, 0, W, H }, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);

            ComPtr<ID2D1Effect> fx3d;
            g.dc->CreateEffect(CLSID_D2D13DPerspectiveTransform, &fx3d);
            if (fx3d) {
                // Guaranteed center-origin overscan so all 4 tilted corners extend cleanly outside [0..W, 0..H]
                float overscan = 1.0f + 0.022f * (std::abs(cam.rotX) + std::abs(cam.rotY));
                fx3d->SetInput(0, g.camViewBmp.Get());
                fx3d->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_DEPTH, 1850.0f);
                fx3d->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_PERSPECTIVE_ORIGIN, D2D1::Vector2F(W * 0.5f, H * 0.5f));
                fx3d->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION_ORIGIN, D2D1::Vector3F(W * 0.5f, H * 0.5f, 0.0f));
                fx3d->SetValue(D2D1_3DPERSPECTIVETRANSFORM_PROP_ROTATION, D2D1::Vector3F(cam.rotX, cam.rotY, cam.rotZ));

                g.dc->SetTransform(D2D1::Matrix3x2F::Scale(overscan, overscan, { W * 0.5f, H * 0.5f }));
                g.dc->DrawImage(fx3d.Get(), D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                g.dc->SetTransform(D2D1::Matrix3x2F::Identity());
            } else {
                g.dc->DrawBitmap(g.camViewBmp.Get(), { 0, 0, W, H }, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            }
        } else {
            g.dc->DrawBitmap(g.sceneBmp.Get(), { ox, oy, ox + W * z, oy + H * z },
                             1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }

        // Whisper-clean Apple Keynote Minimalist Captions (placed in open negative space, zero clutter!)
        if (t >= 2.2f && t <= 5.0f) {
            g.drawAppleMinimalCaption(96.0f, 108.0f, L"MACDOCK 3.4.8", L"一眼，恍若原生 Mac。",
                                      seg(t, 2.2f, 2.9f), seg(t, 4.4f, 5.0f), true);
        } else if (t >= 11.6f && t <= 15.8f) {
            g.drawAppleMinimalCaption(88.0f, H - 208.0f, L"SPATIAL DESKTOP", L"空间组件，井然有序。",
                                      seg(t, 11.6f, 12.3f), seg(t, 15.1f, 15.8f), false);
        }
    } else {
        // Shot 6 (27.0..32.0s): Iconic Cupertino Studio Display Architectural Reveal!
        float p = cam.studioPullback;

        // Warm obsidian Cupertino studio cyclorama backdrop
        auto cyc = g.makeRadGrad(W * 0.5f, H * 0.38f, W * 0.72f, H * 0.68f, {
            { 0.0f, hexColor(0x1b212d) },
            { 0.55f, hexColor(0x0d1017) },
            { 1.0f, hexColor(0x06080c) }
        });
        g.dc->FillRectangle({ 0, 0, W, H }, cyc.Get());

        float sc = lerpf(1.00f, 0.64f, p);
        float dw = W * sc;
        float dh = H * sc;
        float dx = (W - dw) * 0.5f;
        float dy = lerpf(0.0f, 76.0f, p);

        // Anodized Silver-Aluminum Apple Studio Display Stand & Foot (fades in smoothly with p)
        if (p > 0.15f) {
            float sa = clamp01((p - 0.15f) / 0.65f);
            float standW = 112.0f, standTop = dy + dh + 10.0f, standBot = standTop + 74.0f;
            auto alum = g.makeLinGrad(W * 0.5f - standW * 0.5f, standTop, W * 0.5f + standW * 0.5f, standTop, {
                { 0.0f, hexColor(0x94a3b8, sa) },
                { 0.35f, hexColor(0xe2e8f0, sa) },
                { 0.65f, hexColor(0xcbd5e1, sa) },
                { 1.0f, hexColor(0x64748b, sa) }
            });
            g.dc->FillRectangle({ W * 0.5f - standW * 0.5f, standTop, W * 0.5f + standW * 0.5f, standBot }, alum.Get());
            // Precision aluminum base plate + studio desk shadow
            g.solid->SetColor(rgba(0, 0, 0, 0.55f * sa));
            g.dc->FillEllipse(D2D1::Ellipse({ W * 0.5f, standBot + 6.0f }, 156.0f, 11.0f), g.solid.Get());
            g.dc->FillRoundedRectangle(D2D1::RoundedRect({ W * 0.5f - 104.0f, standBot - 5.0f, W * 0.5f + 104.0f, standBot + 4.0f }, 3.5f, 3.5f), alum.Get());
        }

        // Studio Display Outer Silver-Titanium Rim + Obsidian Glass Bezel
        float bezel = 12.0f * p;
        D2D1_RECT_F outerR = { dx - bezel, dy - bezel, dx + dw + bezel, dy + dh + bezel };
        if (p > 0.02f) {
            g.solid->SetColor(rgba(0, 0, 0, 0.58f * p));
            g.dc->FillRoundedRectangle(D2D1::RoundedRect({ outerR.left, outerR.top + 22.0f, outerR.right, outerR.bottom + 26.0f }, 22.0f * p, 22.0f * p), g.solid.Get());

            g.solid->SetColor(hexColor(0x090b10, 0.98f));
            g.dc->FillRoundedRectangle(D2D1::RoundedRect(outerR, 18.0f * p, 18.0f * p), g.solid.Get());
            auto rim = g.makeLinGrad(outerR.left, outerR.top, outerR.right, outerR.bottom, {
                { 0.0f, rgba(226, 232, 240, 0.85f * p) },
                { 0.5f, rgba(148, 163, 184, 0.45f * p) },
                { 1.0f, rgba(203, 213, 225, 0.72f * p) }
            });
            g.dc->DrawRoundedRectangle(D2D1::RoundedRect(outerR, 18.0f * p, 18.0f * p), rim.Get(), 2.0f);
        }

        // Live Sonoma Desktop inside Studio Display
        ComPtr<ID2D1RoundedRectangleGeometry> scrGeo;
        g.d2dFac->CreateRoundedRectangleGeometry(D2D1::RoundedRect({ dx, dy, dx + dw, dy + dh }, 8.0f * p, 8.0f * p), &scrGeo);
        g.dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), scrGeo.Get()), nullptr);
        g.dc->DrawBitmap(g.sceneBmp.Get(), { dx, dy, dx + dw, dy + dh }, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        g.dc->PopLayer();

        // Minimalist Apple Cupertino Closing Typography below Studio Display
        float txtA = easeOutCubic(seg(t, 28.0f, 28.9f)) * (1.0f - easeInOutCubic(seg(t, 31.3f, 32.0f)));
        if (txtA > 0.01f) {
            float ty = dy + dh + 102.0f;
            g.drawText(L"MacDock 3.4.8", { 0, ty, W, ty + 46.0f },
                       34.0f, rgba(248, 250, 252, 0.98f * txtA),
                       DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
            g.drawText(L"macdock-win.pages.dev", { 0, ty + 44.0f, W, ty + 76.0f },
                       16.5f, rgba(148, 163, 184, 0.88f * txtA),
                       DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    // Gentle morning fade-in (0.0..0.45s) & cinema black fade-out (31.4..32.0s)
    if (t < 0.45f) {
        g.solid->SetColor(rgba(248, 246, 242, 1.0f - easeOutCubic(t / 0.45f)));
        g.dc->FillRectangle({ 0, 0, W, H }, g.solid.Get());
    } else if (t > 31.35f) {
        g.solid->SetColor(rgba(6, 8, 12, easeInOutCubic(seg(t, 31.35f, 32.0f))));
        g.dc->FillRectangle({ 0, 0, W, H }, g.solid.Get());
    }

    g.dc->EndDraw();
}

int main(int argc, char** argv) {
    std::string bgPath;
    std::string bg2Path;
    std::string iconsDir;
    std::string outPath;
    std::string stillsDir;
    std::string ffmpegPath = "ffmpeg";

    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        std::string v = argv[i + 1];
        if (k == "--bg") bgPath = v;
        else if (k == "--bg2") bg2Path = v;
        else if (k == "--icons") iconsDir = v;
        else if (k == "--out") outPath = v;
        else if (k == "--dump-stills") stillsDir = v;
        else if (k == "--ffmpeg") ffmpegPath = v;
    }

    if (outPath.empty()) {
        std::cerr << "Usage: macdock_promo --bg <sonoma.jpg> [--bg2 <img2.jpg>] [--icons <dir>] [--dump-stills <dir>] --out <video.mp4>\n";
        return 1;
    }

    const int W = 1920;
    const int H = 1080;
    const int FPS = 60;
    const double DURATION = 32.0;
    const int TOTAL_FRAMES = static_cast<int>(DURATION * FPS);

    std::string wavPath = outPath + ".tmp_audio.wav";
    std::cout << "[Audio] Synthesizing Cupertino Felt-Piano & Warm Cello score -> " << wavPath << "\n";
    if (!generateSoundtrackWav(wavPath, DURATION, 26.8, 27.1, 27.2, buildCinemaSfx())) {
        std::cerr << "Failed to generate soundtrack WAV!\n";
        return 2;
    }

    PromoGpu gpu;
    if (!gpu.init(W, H, utf8ToWide(bgPath))) {
        std::cerr << "Failed to initialize GPU renderer!\n";
        return 3;
    }
    if (!bg2Path.empty()) gpu.loadBitmap(utf8ToWide(bg2Path), gpu.wallpaperBmp2);
    if (!iconsDir.empty()) {
        bool ok = gpu.loadRealIcons(utf8ToWide(iconsDir));
        std::cout << "[Icons] Loaded " << gpu.realPinned.size() << " real desktop PNG icons (ok=" << ok << ")\n";
    }

    if (!stillsDir.empty()) {
        std::filesystem::create_directories(utf8ToWide(stillsDir));
    }

    std::ostringstream cmd;
    cmd << "\"" << ffmpegPath << "\" -y -loglevel warning "
        << "-f rawvideo -pix_fmt bgra -s " << W << "x" << H << " -r " << FPS << " -i - "
        << "-i \"" << wavPath << "\" "
        << "-c:v libx264 -preset slow -crf 19 -maxrate 5200k -bufsize 10400k -profile:v high -level 4.2 -pix_fmt yuv420p "
        << "-c:a aac -b:a 192k -ar 48000 -movflags +faststart -shortest "
        << "\"" << outPath << "\"";

    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE hPipeRd = nullptr, hPipeWr = nullptr;
    if (!CreatePipe(&hPipeRd, &hPipeWr, &sa, 4 * 1024 * 1024)) return 4;
    SetHandleInformation(hPipeWr, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hPipeRd;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi = {};
    std::string cmdStr = cmd.str();
    if (!CreateProcessA(nullptr, &cmdStr[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(hPipeRd);
        CloseHandle(hPipeWr);
        return 4;
    }
    CloseHandle(hPipeRd);

    auto writeAll = [&](const uint8_t* ptr, size_t bytes) -> bool {
        while (bytes > 0) {
            DWORD chunk = (bytes > 1024 * 1024) ? (1024 * 1024) : static_cast<DWORD>(bytes);
            DWORD written = 0;
            if (!WriteFile(hPipeWr, ptr, chunk, &written, nullptr) || written == 0) return false;
            ptr += written;
            bytes -= written;
        }
        return true;
    };

    std::vector<uint8_t> frameBuf((size_t)W * H * 4);
    DWORD tStart = GetTickCount();
    bool writeOk = true;

    for (int f = 0; f < TOTAL_FRAMES; ++f) {
        float t = static_cast<float>(f) / static_cast<float>(FPS);
        renderCinemaFrame(gpu, t);

        // Save ultra-crisp 1080p showcase stills for website & user preview!
        if (!stillsDir.empty()) {
            std::wstring sd = utf8ToWide(stillsDir);
            if (f == 306)  gpu.saveFinalBmpAsJpg(sd + L"\\still_01_full_desktop.jpg");     // t=5.10s pure 1:1 desktop
            if (f == 435)  gpu.saveFinalBmpAsJpg(sd + L"\\still_02_island_droplet.jpg");   // t=7.25s Dynamic Island + WeChat droplet
            if (f == 870)  gpu.saveFinalBmpAsJpg(sd + L"\\still_03_spatial_widgets.jpg");  // t=14.50s 4-card glass column
            if (f == 1140) gpu.saveFinalBmpAsJpg(sd + L"\\still_04_stage_music.jpg");      // t=19.00s 3D Stage + Apple Music
            if (f == 1410) gpu.saveFinalBmpAsJpg(sd + L"\\still_05_launchpad.jpg");        // t=23.50s Daylight Launchpad
            if (f == 1755) gpu.saveFinalBmpAsJpg(sd + L"\\still_06_studio_display.jpg");   // t=29.25s Studio Display Finale
        }

        gpu.d3dCtx->CopyResource(gpu.stagingTex.Get(), gpu.finalTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(gpu.d3dCtx->Map(gpu.stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            const size_t rowBytes = (size_t)W * 4;
            if (mapped.RowPitch == rowBytes) {
                writeOk = writeAll(static_cast<const uint8_t*>(mapped.pData), rowBytes * H);
            } else {
                const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
                for (int y = 0; y < H; ++y) {
                    memcpy(frameBuf.data() + y * rowBytes, src + y * mapped.RowPitch, rowBytes);
                }
                writeOk = writeAll(frameBuf.data(), rowBytes * H);
            }
            gpu.d3dCtx->Unmap(gpu.stagingTex.Get(), 0);
        }
        if (!writeOk) break;

        if ((f + 1) % 360 == 0 || f + 1 == TOTAL_FRAMES) {
            double elapsed = (GetTickCount() - tStart) / 1000.0;
            std::cout << "  Frame " << (f + 1) << "/" << TOTAL_FRAMES
                      << " (" << std::fixed << std::setprecision(1) << ((f + 1) * 100.0 / TOTAL_FRAMES) << "%)"
                      << " | " << elapsed << "s\n" << std::flush;
        }
    }

    CloseHandle(hPipeWr);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    DeleteFileA(wavPath.c_str());

    if (!writeOk || exitCode != 0) return 5;
    std::cout << "[DONE] Wrote " << outPath << " successfully!\n";
    return 0;
}
