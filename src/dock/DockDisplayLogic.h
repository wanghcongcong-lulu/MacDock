#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "dock/DockHideAndMonitorLogic.h"
#include "shell/ActivationClick.h"
#include "shell/ActivationPolicy.h"
#include "shell/Launcher.h"

// Policy only. Coordinates crossing an HWND boundary are physical desktop pixels.
namespace dock_display {

struct SpriteBounds {
    float x, y, w, h;
    bool Contains(float px, float py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
};

// Scale from DIP once, then pass physical pixels here. At rest, equal-size icons
// must stay equal and their centers may move by at most half a pixel per axis.
// Never quantize a moving spring or feed rounded values back into the layout.
inline SpriteBounds SpritePixels(float x, float y, float w, float h, bool settled) {
    w = std::max(1.0f, w);
    h = std::max(1.0f, h);
    if (!settled) return {x, y, w, h};
    const float width = std::round(w);
    const float height = std::round(h);
    return {std::round(x + (w - width) * 0.5f), std::round(y + (h - height) * 0.5f), width, height};
}

template <typename Visual>
SpriteBounds PlaceSprite(Visual& visual, float x, float y, float w, float h, bool settled) {
    const auto px = SpritePixels(x, y, w, h, settled);
    visual.Offset({px.x, px.y, 0.0f});
    visual.Size({px.w, px.h});
    return px;
}

struct SharedPopups {
    HMONITOR preview = nullptr;
    HMONITOR music = nullptr;
    bool OwnedBy(HMONITOR monitor) const {
        return monitor && (monitor == preview || monitor == music);
    }
};

enum class RelativeZ { Above, Below, Unknown };

// Bound the walk even if the top-level list mutates during an Explorer restart.
template <typename Previous>
RelativeZ CompareZ(HWND window, HWND reference, Previous previous) {
    if (!window || !reference || window == reference) return RelativeZ::Unknown;
    HWND current = window;
    for (int i = 0; i < 1024; ++i) {
        const HWND above = previous(current);
        if (!above) return RelativeZ::Above;
        if (above == reference) return RelativeZ::Below;
        if (above == current || above == window) break;
        current = above;
    }
    return RelativeZ::Unknown;
}

inline bool Contains(const RECT& r, POINT p) {
    return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}

// The compositor translates the stage, not the individual slot coordinates.
// Retain the actual submitted transform for input, including during reversal.
struct StageMotion {
    float x = 0, y = 0;
    bool visible = false;
    static StageMotion For(DockOrientation side, float distance, float progress, bool suspended) {
        const float delta = distance * progress;
        const bool visible = !suspended && progress < 0.995f;
        switch (side) {
            case DockOrientation::Bottom: return {0, delta, visible};
            case DockOrientation::Top: return {0, -delta, visible};
            case DockOrientation::Left: return {-delta, 0, visible};
            default: return {delta, 0, visible};
        }
    }
};

struct InputShape {
    RECT bounds{};
    RECT base{};
    std::vector<RECT> extensions;
    bool collapsed = true;
    POINT renderOriginPx{};

    bool ContainsPoint(POINT pt) const {
        if (collapsed || !Contains(bounds, pt)) return false;
        if (Contains(base, pt)) return true;
        return std::any_of(extensions.begin(), extensions.end(), [pt](const RECT& r) { return Contains(r, pt); });
    }
    bool SameRegion(const InputShape& other) const {
        if (extensions.empty() && other.extensions.empty()) return true;
        return EqualRect(&bounds, &other.bounds) && EqualRect(&base, &other.base) &&
            std::equal(extensions.begin(), extensions.end(), other.extensions.begin(), other.extensions.end(),
                       [](const RECT& a, const RECT& b) { return EqualRect(&a, &b) != FALSE; });
    }
};

// A bounding box does not prove that the OS region covers the jumping
// icon, or that the gaps beside it remain open to another thread. Retain
// two private scratch regions only after the first shaped frame. USER owns
// the separate handle passed to SetWindowRgn on success.
struct RegionProof {
    HRGN expected = nullptr;
    HRGN observed = nullptr;

    RegionProof() = default;
    RegionProof(const RegionProof&) = delete;
    RegionProof& operator=(const RegionProof&) = delete;
    ~RegionProof() {
        if (expected) DeleteObject(expected);
        if (observed) DeleteObject(observed);
    }

    bool Matches(HWND input) const {
        if (!expected || !observed) return false;
        const int kind = GetWindowRgn(input, observed);
        return (kind == SIMPLEREGION || kind == COMPLEXREGION) && EqualRgn(expected, observed);
    }
    bool Install(HWND input, const InputShape& shape) {
        if (shape.extensions.empty()) return SetWindowRgn(input, nullptr, FALSE) != 0;
        if (!expected) expected = CreateRectRgn(0, 0, 0, 0);
        if (!observed) observed = CreateRectRgn(0, 0, 0, 0);
        if (!expected || !observed || !SetRectRgn(expected, 0, 0, 0, 0)) return false;
        const auto append = [&](const RECT& r) {
            RECT part{};
            if (!IntersectRect(&part, &r, &shape.bounds)) return true;
            OffsetRect(&part, -shape.bounds.left, -shape.bounds.top);
            return SetRectRgn(observed, part.left, part.top, part.right, part.bottom) &&
                   CombineRgn(expected, expected, observed, RGN_OR) != ERROR;
        };
        if (!append(shape.base) || !std::all_of(shape.extensions.begin(), shape.extensions.end(), append)) return false;
        HRGN target = CreateRectRgn(0, 0, 0, 0);
        if (!target) return false;
        if (CombineRgn(target, expected, nullptr, RGN_COPY) != ERROR &&
            SetWindowRgn(input, target, FALSE)) return true;
        DeleteObject(target);
        return false;
    }
};

inline InputShape ShapeForStage(const DockLayoutResult& layout, const dock_hide_logic::DockScreenMetrics& sm,
                                const RECT& render, StageMotion stage, bool aligned, bool hover) {
    InputShape shape;
    shape.renderOriginPx = {sm.winLeftPx, sm.winTopPx};
    const RECT monitor{sm.monLeftPx, sm.monTopPx, sm.monRightPx, sm.monBottomPx};
    RECT clip{};
    if (!IntersectRect(&clip, &monitor, &render)) return shape;
    const float dpi = sm.dpiScale;
    if (stage.visible && !layout.items.empty()) {
        const auto px = [&](float x, float y, float w, float h) {
            return RECT{sm.winLeftPx + static_cast<LONG>(std::floor(x + stage.x)),
                        sm.winTopPx + static_cast<LONG>(std::floor(y + stage.y)),
                        sm.winLeftPx + static_cast<LONG>(std::ceil(x + w + stage.x)),
                        sm.winTopPx + static_cast<LONG>(std::ceil(y + h + stage.y))};
        };
        RECT base = px(layout.interactiveLeft * dpi, layout.interactiveTop * dpi,
                       (layout.interactiveRight - layout.interactiveLeft) * dpi,
                       (layout.interactiveBottom - layout.interactiveTop) * dpi);
        // Keep the existing edge and gap allowances, not the large tracking
        // rectangle that used to survive a still-invisible reveal.
        const LONG side = std::lround(4.0f * dpi);
        const LONG inner = hover ? std::lround(dpi) : 0;
        if (DockLayout::IsVertical(layout.orientation)) {
            base.top -= side;
            base.bottom += side;
            if (layout.orientation == DockOrientation::Left) {
                base.left = clip.left;
                base.right += inner;
            } else {
                base.right = clip.right;
                base.left -= inner;
            }
        } else {
            base.left -= side;
            base.right += side;
            if (layout.orientation == DockOrientation::Top) {
                base.top = clip.top;
                base.bottom += inner;
            } else {
                base.bottom = clip.bottom;
                base.top -= inner;
            }
        }
        IntersectRect(&shape.base, &base, &clip);
        shape.bounds = shape.base;
        // DockLayout's hover hull intentionally omits bounce and spring
        // offsets. Include painted protrusions without growing the whole hull.
        for (const auto& item : layout.items) {
            if (item.kind == DockSlotKind::Separator || item.width <= 0 || item.height <= 0) continue;
            const auto sprite = SpritePixels(item.x * dpi, item.y * dpi, item.width * dpi, item.height * dpi, aligned);
            const auto raw = px(sprite.x, sprite.y, sprite.w, sprite.h);
            RECT part{};
            if (!IntersectRect(&part, &raw, &clip)) continue;
            if (part.left >= shape.base.left && part.right <= shape.base.right &&
                part.top >= shape.base.top && part.bottom <= shape.base.bottom) continue;
            shape.extensions.push_back(part);
            UnionRect(&shape.bounds, &shape.bounds, &part);
        }
    }
    shape.collapsed = IsRectEmpty(&shape.bounds) != FALSE;
    if (shape.collapsed) shape.bounds = dock_hide_logic::ComputeDockInputBoundsPx(layout, sm, true);
    return shape;
}

inline bool MatchesPlacement(HWND hwnd, const RECT& expected) {
    RECT actual{};
    return hwnd && !IsRectEmpty(&expected) && IsWindowVisible(hwnd) && !IsIconic(hwnd) &&
           GetWindowRect(hwnd, &actual) && EqualRect(&actual, &expected);
}

inline bool PairedZ(HWND input, HWND render) {
    return input && render &&
           (GetWindow(input, GW_HWNDPREV) == render || GetWindow(render, GW_HWNDPREV) == input);
}

// WS_EX_NOACTIVATE can receive a full down/up without owning capture. This
// proof is only for that case, never a replacement for lost capture or drag.
struct PassivePress {
    uint64_t id = 0, epoch = 0, down = 0;
    int slot = -1;
    POINT origin{};
    activation_policy::WindowKey foreground{};
    HWND active = nullptr, focus = nullptr;

    static activation_policy::WindowKey Foreground() {
#ifdef MACDOCK_INTERNAL_VERIFY
        return Launcher::CurrentWindowKey(GetActiveWindow());  // private probe desktop
#else
        return Launcher::CurrentWindowKey(GetForegroundWindow());
#endif
    }
    static PassivePress Observe(uint64_t id, uint64_t epoch, int slot, POINT origin) {
        return {id, epoch, GetTickCount64(), slot, origin, Foreground(), GetActiveWindow(), GetFocus()};
    }
    bool Near(POINT pt, float dpi) const {
        const auto dx = static_cast<float>(pt.x - origin.x);
        const auto dy = static_cast<float>(pt.y - origin.y);
        return dx * dx + dy * dy <= 100.0f * dpi * dpi;
    }
    bool Fresh(uint64_t pressed, uint64_t currentEpoch, int index, POINT pt, float dpi) const {
        // The existing watchdog discards an uncaptured press after 250 ms.
        // Check wall time too if no frames arrived between the messages.
        return id && id == pressed && epoch == currentEpoch && slot >= 0 && slot == index &&
               GetTickCount64() - down <= 250 && !GetCapture() && Near(pt, dpi) &&
               activation_policy::Same(foreground, Foreground()) &&
               active == GetActiveWindow() && focus == GetFocus();
    }
};

struct InputSurface {
    StageMotion stage{};
    bool aligned = false;
    InputShape shape{};
    bool regionInstalled = false;
    RegionProof regionProof{};
    uint64_t sequence = 0;
    PassivePress passive{};

    static bool HasInputAlpha(HWND input) {
        BYTE alpha = 0;
        DWORD flags = 0;
        return GetLayeredWindowAttributes(input, nullptr, &alpha, &flags) &&
               alpha == 1 && flags == LWA_ALPHA;
    }
    bool RegionMatches(HWND input) const {
        if (regionInstalled) return regionProof.Matches(input);
        RECT unused{};
        return GetWindowRgnBox(input, &unused) == ERROR;  // no custom region
    }
    bool Healthy(HWND input, const RECT& expected, bool through) const {
        return MatchesPlacement(input, expected) && HasInputAlpha(input) && RegionMatches(input) &&
               (((GetWindowLongPtrW(input, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0) == through);
    }

    int PaintedIconAtPixel(const DockLayoutResult& layout, float dpi, float x, float y) const {
        if (!stage.visible || shape.collapsed || !(dpi > 0.0f)) return -1;
        // These coordinates came from ClientToScreen: recover their integer pixel
        // indices after the DIP round trip, then sample the physical pixel centre.
        const double localX = std::round(static_cast<double>(x) * dpi);
        const double localY = std::round(static_cast<double>(y) * dpi);
        const double screenX = localX + shape.renderOriginPx.x;
        const double screenY = localY + shape.renderOriginPx.y;
        if (!std::isfinite(screenX) || !std::isfinite(screenY) ||
            screenX < shape.bounds.left || screenX >= shape.bounds.right ||
            screenY < shape.bounds.top || screenY >= shape.bounds.bottom ||
            !shape.ContainsPoint({static_cast<LONG>(screenX), static_cast<LONG>(screenY)})) return -1;
        const float px = static_cast<float>(localX) + 0.5f - stage.x;
        const float py = static_cast<float>(localY) + 0.5f - stage.y;
        // Use the same sprite rounding and stacking order as ApplyLayout. This
        // is the fill rectangle, not the icon texture's transparent pixel mask.
        for (size_t n = layout.items.size(); n > 0; --n) {
            const auto& item = layout.items[n - 1];
            if (!activation_click::Visible(item)) continue;
            const auto sprite = SpritePixels(item.x * dpi, item.y * dpi,
                                             item.width * dpi, item.height * dpi, aligned);
            if (sprite.Contains(px, py)) return static_cast<int>(n - 1);
        }
        return -1;
    }

    bool ExactPoint(HWND input, HWND render, const DockLayoutResult& layout, float dpi,
                    POINT pt, float x, float y, int slot) const {
        return slot >= 0 && !shape.collapsed && shape.ContainsPoint(pt) &&
               Healthy(input, shape.bounds, false) && PairedZ(input, render) &&
               IsWindowVisible(render) && !IsIconic(render) &&
               PaintedIconAtPixel(layout, dpi, x, y) == slot;
    }

    bool ArmPassive(HWND input, HWND render, const DockLayoutResult& layout, float dpi,
                    const PassivePress& press, float x, float y, bool& tracking) {
        if (!press.Fresh(press.id, press.epoch, press.slot, press.origin, dpi) ||
            !ExactPoint(input, render, layout, dpi, press.origin, x, y, press.slot)) return false;
        if (!tracking) {
            TRACKMOUSEEVENT leave{sizeof(leave), TME_LEAVE, input, 0};
            if (!TrackMouseEvent(&leave)) return false;
            tracking = true;
        }
        passive = press;
        return true;
    }

    POINT MenuPoint(const DockItemLayout& item, bool top, float dpi, int left, int y,
                    const RECT& monitor) const {
        POINT p{left + std::lround(item.centerX * dpi + stage.x),
                y + std::lround((top ? item.y + item.height : item.y) * dpi + stage.y)};
        // A partial reveal can put the icon centre on the adjacent monitor.
        // Keep the menu on the display where the hit was delivered.
        if (!IsRectEmpty(&monitor)) {
            p.x = std::clamp(p.x, monitor.left, monitor.right - 1);
            p.y = std::clamp(p.y, monitor.top, monitor.bottom - 1);
        }
        return p;
    }

    int Hit(const DockLayoutResult& layout, float dpi, float x, float y) const {
        const int painted = PaintedIconAtPixel(layout, dpi, x, y);
        // Keep the existing gap and screen-edge affordances outside direct paint.
        return painted >= 0 ? painted : activation_click::Hit(layout, x - stage.x / dpi, y - stage.y / dpi);
    }

    template<class IdAt>
    int Release(const DockLayoutResult& layout, float dpi, uint64_t pressed, float x, float y, IdAt idAt) const {
        if (!pressed) return -1;
        const int painted = PaintedIconAtPixel(layout, dpi, x, y);
        if (painted >= 0) return activation_click::Matches(pressed, idAt(painted)) ? painted : -1;
        return activation_click::Release(layout, pressed, x - stage.x / dpi, y - stage.y / dpi, idAt);
    }

    // A stale cache is not evidence of the HWND's current size, visibility,
    // or minimized state. Restore before moving: restoring afterwards can
    // reapply the minimized window's previous normal position.
    template<class StillCurrent>
    bool Seat(HWND input, HWND render, HWND after, const RECT& renderRect, InputShape next,
              bool through, RECT& lastRect, HWND& lastAfter, StillCurrent current) {
        const auto ticket = ++sequence;
        const bool renderReady = MatchesPlacement(render, renderRect);
        const auto ex = GetWindowLongPtrW(input, GWL_EXSTYLE);
        const bool sameStyle = ((ex & WS_EX_TRANSPARENT) != 0) == through;
        const bool inputBand = after != HWND_TOPMOST || (ex & WS_EX_TOPMOST) != 0;
        const bool renderBand = after != HWND_TOPMOST || (GetWindowLongPtrW(render, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        const bool sameLayer = lastAfter == after && inputBand && renderBand;
        const bool sameRegion = (regionInstalled ? !IsRectEmpty(&lastRect) && !next.extensions.empty() &&
                                                    shape.SameRegion(next) : next.extensions.empty()) &&
                                RegionMatches(input);
        const bool sameAlpha = HasInputAlpha(input);
        if (renderReady && sameStyle && sameLayer && sameRegion && sameAlpha && shape.collapsed == next.collapsed &&
            EqualRect(&next.bounds, &lastRect) && MatchesPlacement(input, next.bounds) && PairedZ(input, render)) {
            shape = std::move(next);
            return true;
        }
        lastRect = {};
        lastAfter = nullptr;
        if (!render || IsRectEmpty(&next.bounds) || IsRectEmpty(&renderRect)) return false;
        if (IsIconic(input)) ShowWindow(input, SW_SHOWNOACTIVATE);
        if (!renderReady && IsIconic(render)) ShowWindow(render, SW_SHOWNOACTIVATE);
        if (ticket != sequence) return true;
        if (!current()) return false;
        if (!sameStyle) {
            const auto liveEx = GetWindowLongPtrW(input, GWL_EXSTYLE);
            SetWindowLongPtrW(input, GWL_EXSTYLE, through ? liveEx | WS_EX_TRANSPARENT : liveEx & ~WS_EX_TRANSPARENT);
        }
        if (ticket != sequence) return true;
        if (!current() || ((GetWindowLongPtrW(input, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0) != through)
            return false;
        // This is the private alpha=1 hit surface only. The no-redirection
        // render host must never receive SetLayeredWindowAttributes.
        if (!sameAlpha && (!SetLayeredWindowAttributes(input, 0, 1, LWA_ALPHA) || !HasInputAlpha(input))) return false;
        if (ticket != sequence) return true;
        if (!current()) return false;
        if (!sameRegion) {
            if (!regionProof.Install(input, next)) return false;
            if (ticket != sequence) return true;
            regionInstalled = !next.extensions.empty();
        }
        constexpr UINT flags = SWP_NOACTIVATE | SWP_NOSENDCHANGING;
        const RECT rc = next.bounds;
        const UINT inputFlags = flags | (sameLayer ? SWP_NOZORDER : 0U) | (IsWindowVisible(input) ? 0U : SWP_SHOWWINDOW);
        if (!current() || !SetWindowPos(input, after, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                                        inputFlags)) return false;
        if (ticket != sequence) return true;
        if (!current() || !MatchesPlacement(input, rc)) return false;
        if (!renderReady || !sameLayer) {
            const UINT renderFlags = flags | (sameLayer ? SWP_NOZORDER : 0U) |
                                     (IsWindowVisible(render) ? 0U : SWP_SHOWWINDOW);
            if (!SetWindowPos(render, after, renderRect.left, renderRect.top, renderRect.right - renderRect.left,
                              renderRect.bottom - renderRect.top, renderFlags)) return false;
            if (ticket != sequence) return true;
        }
        // A third-party topmost window can sit *between* two correctly placed
        // TOPMOST HWNDs. Anchor input immediately behind our transparent render,
        // without moving the render over an unrelated application or popup.
        if (!PairedZ(input, render)) {
            if (!current() || !SetWindowPos(input, render, 0, 0, 0, 0, flags | SWP_NOMOVE | SWP_NOSIZE)) return false;
            if (ticket != sequence) return true;
        }
        if (!current() || !PairedZ(input, render) ||
            !MatchesPlacement(render, renderRect) || !MatchesPlacement(input, rc)) return false;
        lastRect = rc;
        lastAfter = after;
        shape = std::move(next);
        return true;
    }
};

inline HWND TrayOnDockMonitor(HMONITOR monitor) {
    // A "secondary" MacDock can be on the Windows primary display after a role switch.
    for (const auto* name : {L"Shell_SecondaryTrayWnd", L"Shell_TrayWnd"}) {
        HWND tray = nullptr;
        for (int i = 0; i < 64; ++i) {
            const HWND next = FindWindowExW(nullptr, tray, name, nullptr);
            if (!next || next == tray) break;
            tray = next;
            if (IsWindowVisible(tray) && MonitorFromWindow(tray, MONITOR_DEFAULTTONULL) == monitor) return tray;
        }
    }
    return nullptr;
}

inline void RepairDockLayer(HWND window, HWND peer, bool yield, bool edgeReveal = false) {
    if (!window || !IsWindow(window)) return;
    const auto relative = CompareZ(window, peer, [](HWND h) { return GetWindow(h, GW_HWNDPREV); });
    constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING;
    if (yield) {
        if (relative == RelativeZ::Above && IsWindow(peer)) {
            SetWindowPos(window, peer, 0, 0, 0, 0, flags);
        }
        return;
    }

    const bool visible = IsWindowVisible(window) != FALSE;
    const bool topmost = (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    if (edgeReveal || !visible || !topmost || relative == RelativeZ::Below) {
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, flags | (visible ? 0U : SWP_SHOWWINDOW));
    }
}

enum class PreviewAction { None, Activate, Close };

// A released button is never a new gesture. A PID check also rejects recycled HWNDs.
struct PreviewPress {
    int index = -1;
    HWND target = nullptr;
    DWORD pid = 0;
    bool middle = false;
    bool close = false;
    activation_policy::WindowKey host{};

    PreviewAction Release(int hit, HWND window, DWORD livePid, bool middleUp, bool hitClose) const {
        if (index < 0 || hit != index || !target || window != target || !pid || livePid != pid ||
            middleUp != middle || (!middle && hitClose != close)) {
            return PreviewAction::None;
        }
        return (middle || close) ? PreviewAction::Close : PreviewAction::Activate;
    }
};

inline float PreviewCardWidth(LONG screenWidthPx, float scale, int count, float pad, float gap, float preferred) {
    const float n = static_cast<float>(std::max(1, count));
    const float available = static_cast<float>(screenWidthPx) / scale - 24.0f - 2.0f * pad - (n - 1) * gap;
    // At high DPI on a portrait screen a 108 DIP lower bound hid whole cards off-screen.
    return std::clamp(std::floor(available * scale / n) / scale, 28.0f, preferred);
}

inline bool FitThumbnail(SIZE source, const RECT& area, RECT& destination) {
    const int64_t w = source.cx, h = source.cy;
    if (w < 8 || h < 8 || w > 24 * h || h > 24 * w) return false;
    const LONG aw = area.right - area.left, ah = area.bottom - area.top;
    if (aw < 2 || ah < 2) return false;
    const double scale = std::min(static_cast<double>(aw) / source.cx, static_cast<double>(ah) / source.cy);
    const LONG fw = std::lround(source.cx * scale), fh = std::lround(source.cy * scale);
    if (fw < 2 || fh < 2) return false;
    const LONG x = area.left + (aw - fw) / 2;
    const LONG y = area.top + (ah - fh) / 2;
    destination = {x, y, x + fw, y + fh};
    return true;
}

inline POINT PreviewOrigin(const RECT& screen, POINT anchor, LONG width, LONG height, LONG shadow,
                           float scale, int side) {
    const LONG margin = static_cast<LONG>(8.0f * scale);
    const LONG gap = static_cast<LONG>(6.0f * scale);
    LONG x = anchor.x - width / 2;
    LONG y = anchor.y - height - gap;
    if (side == 2 || side == 3) {
        x = side == 2 ? anchor.x + gap : anchor.x - width - gap;
        y = anchor.y - height / 2;
    } else if (side == 1 || y < screen.top + margin) {
        y = anchor.y + gap;
    }
    const LONG minX = screen.left + margin;
    const LONG minY = screen.top + margin;
    return {std::clamp(x, minX, std::max(minX, screen.right - margin - width)) - shadow,
            std::clamp(y, minY, std::max(minY, screen.bottom - margin - height)) - shadow};
}

}  // namespace dock_display
