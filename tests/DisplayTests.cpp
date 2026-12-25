// MacDock display regression checks. Synthetic handles only, no shell or desktop enumeration.
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>
#include "dock/DockDisplayLogic.h"
#include "ui/GenieGeometry.h"
#include "ui/WidgetLayerLogic.h"
#include <vector>
#include <climits>
#include <cstdint>

namespace {
int checks = 0;
int failed = 0;
void Check(bool value, const char* expr, int line) {
    ++checks;
    if (!value) {
        ++failed;
        std::fprintf(stderr, "DisplayTests.cpp:%d: %s\n", line, expr);
    }
}
#define CHECK(x) Check(!!(x), #x, __LINE__)
constexpr float kScales[]{1.0f, 1.25f, 1.5f, 1.75f, 2.0f};

void SpritePlacement() {
    struct Probe {
        struct Offset3 { float x, y, z; } pos{};
        struct Size2 { float w, h; } size{};
        void Offset(Offset3 xyz) { pos = xyz; }
        void Size(Size2 wh) { size = wh; }
    } visual;
    for (float scale : kScales) {
        for (float dip : {1.5f, 17.5f, 48.0f, 52.0f, 81.12f, 216.0f}) {
            for (float fraction : {-0.625f, -0.5f, -0.25f, 0.0f, 0.5f, 0.75f}) {
                const float x = 41.0f * scale + fraction;
                const float y = -21.0f * scale - fraction;
                const float w = dip * scale;
                const float h = 23.75f * scale;
                const auto fixed = dock_display::PlaceSprite(visual, x, y, w, h, true);
                CHECK(fixed.x == std::round(fixed.x) && fixed.y == std::round(fixed.y));
                CHECK(fixed.w == std::round(w) && fixed.h == std::round(h));
                CHECK(visual.pos.x == fixed.x && visual.pos.y == fixed.y && visual.pos.z == 0.0f);
                CHECK(visual.size.w == fixed.w && visual.size.h == fixed.h);
                CHECK(std::fabs((fixed.x + fixed.w * 0.5f) - (x + w * 0.5f)) <= 0.5001f);
                CHECK(std::fabs((fixed.y + fixed.h * 0.5f) - (y + h * 0.5f)) <= 0.5001f);
                CHECK(fixed.Contains(fixed.x, fixed.y));
                CHECK(!fixed.Contains(fixed.x + fixed.w, fixed.y));
                CHECK(!fixed.Contains(fixed.x, fixed.y + fixed.h));
                const auto moving = dock_display::PlaceSprite(visual, x, y, w, h, false);
                CHECK(moving.x == x && moving.y == y && moving.w == w && moving.h == h);
                CHECK(visual.pos.x == x && visual.pos.y == y && visual.size.w == w && visual.size.h == h);
            }
        }
    }
    CHECK(dock_display::SpritePixels(0, 0, 0, -0.5f, true).w == 1);
}

void PopupOwnership() {
    const auto primary = reinterpret_cast<HMONITOR>(1);
    const auto left = reinterpret_cast<HMONITOR>(2);
    const auto upper = reinterpret_cast<HMONITOR>(3);
    for (int i = 0; i < 100; ++i) {
        const auto owner = (i & 1) ? left : primary;
        const auto remote = (i & 1) ? primary : left;
        const dock_display::SharedPopups music{nullptr, owner};
        const dock_display::SharedPopups preview{owner, nullptr};
        CHECK(music.OwnedBy(owner));
        CHECK(!music.OwnedBy(remote));
        CHECK(preview.OwnedBy(owner));
        CHECK(!preview.OwnedBy(remote));
        CHECK(!preview.OwnedBy(upper));
        CHECK(!preview.OwnedBy(nullptr));
        CHECK(!dock_display::SharedPopups{}.OwnedBy(owner));
    }
}

void CardClicks() {
    const auto app = reinterpret_cast<HWND>(1);
    const auto other = reinterpret_cast<HWND>(2);
    using Action = dock_display::PreviewAction;
    for (bool middle : {false, true}) {
        for (bool close : {false, true}) {
            const dock_display::PreviewPress press{1, app, 42, middle, close};
            const auto release = [&](int index, HWND target, DWORD pid, bool middleUp, bool overClose) {
                return press.Release(index, target, pid, middleUp, overClose);
            };
            const auto expected = (close || middle) ? Action::Close : Action::Activate;
            CHECK(release(1, app, 42, middle, close) == expected);
            CHECK(release(1, app, 42, !middle, close) == Action::None);
            CHECK(release(1, app, 42, middle, !close) == (middle ? Action::Close : Action::None));
            CHECK(release(1, app, 0, middle, close) == Action::None);
            CHECK(release(1, app, 88, middle, close) == Action::None);
            CHECK(release(1, other, 42, middle, close) == Action::None);
            CHECK(release(2, app, 42, middle, close) == Action::None);
            CHECK(dock_display::PreviewPress{}.Release(1, app, 42, middle, close) == Action::None);
        }
    }
}

void PreviewPlacement() {
    // First verify the original 100% dual 2560x1440 scenario, then swapped/negative, portrait and mixed DPI.
    const RECT monitors[]{{0, 0, 2560, 1440}, {2560, 0, 5120, 1440}, {-2560, -400, 0, 1040},
                          {0, -1080, 1920, 0}, {-1080, 0, 0, 1920}, {-768, -1366, 0, 0}};
    for (float dpi : kScales) {
        for (const RECT& mon : monitors) {
            for (int count = 1; count <= 5; ++count) {
                const float w = dock_display::PreviewCardWidth(mon.right - mon.left, dpi, count, 10, 10, 212);
                const int width = static_cast<int>(std::ceil((w * count + (count - 1) * 10 + 20) * dpi));
                const int height = static_cast<int>(std::ceil(176 * dpi));
                const int pad = static_cast<int>(std::lround(12 * dpi));
                CHECK(w > 24.0f && w <= 212.0f);
                CHECK(width <= mon.right - mon.left);
                for (int side = 0; side < 4; ++side) {
                    for (const POINT anchor : {POINT{mon.left, mon.top}, POINT{mon.right, mon.bottom},
                                               POINT{mon.right + 1, mon.bottom + 1}}) {
                        const POINT p = dock_display::PreviewOrigin(mon, anchor, width, height, pad, dpi, side);
                        CHECK(p.x + pad >= mon.left && p.x + pad + width <= mon.right);
                        CHECK(p.y + pad >= mon.top && p.y + pad + height <= mon.bottom);
                    }
                }
            }
        }
    }
}

void GenieGeometry() {
    using namespace genie_geometry;
    const RECT screen{0, 0, 3072, 1920};
    const RECT left{-2560, -720, 0, 720};
    const POINT dock{1340, 1820};
    Plan p{};
    const RECT delayed[]{{0, 0, 0, 0}, {540, 0, 541, 1900}, {540, 0, 582, 1900},
                         {-32000, -32000, -30400, -31000}, {3071, 0, 3900, 1300},
                         {1100, 200, 670, 1200}, {LONG_MIN, 20, LONG_MAX, 1200}};
    for (const auto& r : delayed) {
        CHECK(!BuildPlan(r, dock, screen, screen, 2560, 1600, p));
    }
    const RECT portrait{360, 110, 1040, 1650};
    CHECK(BuildPlan(portrait, dock, screen, screen, 2560, 1600, p));
    CHECK(p.box.left == 340 && p.box.right == 1408);
    CHECK(p.box.top == 90 && p.box.bottom == 1888);
    CHECK(!BuildPlan(portrait, dock, screen, {}, 2560, 1600, p));
    CHECK(!BuildPlan(portrait, {-1, 600}, screen, screen, 2560, 1600, p));
    CHECK(BuildPlan({-2480, -720, -480, 680}, {3010, 1800}, left, screen, 2560, 1600, p));
    CHECK(p.box.left == -2500 && p.box.top == -720);
    CHECK(p.surface.cx <= 2560 && p.surface.cy <= 1600);
    // Hot-unplug, recover, then restore at the edge. Failure must not invent a (0,0) start.
    for (int i = 0; i < 100; ++i) {
        const RECT absent{};
        CHECK(!BuildPlan(portrait, dock, absent, screen, 2560, 1600, p));
        CHECK(BuildPlan(portrait, dock, screen, screen, 2560, 1600, p));
        CHECK(BuildPlan({-20, -20, 420, 340}, {0, 0}, screen, screen, 2560, 1600, p));
        CHECK(p.box.left == 0 && p.box.top == 0 && p.box.right == 440 && p.box.bottom == 360);
    }
}

void RelativeOrder() {
    const auto dock = reinterpret_cast<HWND>(10);
    const auto tray = reinterpret_cast<HWND>(11);
    const auto other = reinterpret_cast<HWND>(12);
    using dock_display::CompareZ;
    using dock_display::RelativeZ;
    CHECK(CompareZ(dock, tray, [](HWND) { return nullptr; }) == RelativeZ::Above);
    CHECK(CompareZ(dock, tray, [&](HWND h) { return h == dock ? other : tray; }) == RelativeZ::Below);
    CHECK(CompareZ(dock, tray, [&](HWND h) { return h == dock ? other : dock; }) == RelativeZ::Unknown);
    CHECK(CompareZ(dock, nullptr, [](HWND h) { return h; }) == RelativeZ::Unknown);
    int visited = 0;
    CHECK(CompareZ(dock, tray, [&](HWND) {
        return reinterpret_cast<HWND>(static_cast<uintptr_t>(1000 + ++visited));
    }) == RelativeZ::Unknown);
    CHECK(visited <= 1024);
    CHECK(dock_display::Contains({-2560, -720, 0, 720}, {-1, 719}));
    CHECK(!dock_display::Contains({-2560, -720, 0, 720}, {0, 719}));
    CHECK(!dock_display::Contains({-2560, -720, 0, 720}, {-1, 720}));
}

void ThumbnailGeometry() {
    RECT result{};
    const RECT area{56, 100, 456, 344};
    for (SIZE s : {SIZE{0, 0}, SIZE{1, 1800}, SIZE{0, 1800}, SIZE{1900, 1}, SIZE{42, 1900}, SIZE{-1, 200}}) {
        CHECK(!dock_display::FitThumbnail(s, area, result));
    }
    CHECK(!dock_display::FitThumbnail({720, 1600}, {0, 0, 1, 1}, result));
    CHECK(dock_display::FitThumbnail({720, 1600}, area, result));
    CHECK(result.top == 100 && result.bottom == 344 && result.left == 201 && result.right == 311);
    CHECK(dock_display::FitThumbnail({2560, 1440}, area, result));
    CHECK(result.left == 56 && result.right == 456 && result.bottom - result.top == 225);
}
void WidgetLayer() {
    using Kind = widget_layer::Kind;
    const auto self = reinterpret_cast<HWND>(10);
    const auto desktop = reinterpret_cast<HWND>(11);
    const auto app = reinterpret_cast<HWND>(12);
    const auto companion = reinterpret_cast<HWND>(13);
    const auto wallpaper = reinterpret_cast<HWND>(14);
    const auto topmost = reinterpret_cast<HWND>(15);
    auto classify = [&](HWND w) {
        if (w == topmost) return Kind::Topmost;
        if (w == wallpaper || w == desktop) return Kind::Desktop;
        if (w == companion || w == self) return Kind::Companion;
        return Kind::App;
    };
    auto locate = [&](const std::vector<HWND>& order, bool explorer = true) {
        return widget_layer::Locate(self, explorer ? desktop : nullptr, [&](HWND w, UINT dir) -> HWND {
            const auto it = std::find(order.begin(), order.end(), w);
            if (it == order.end()) return nullptr;
            if (dir == GW_HWNDPREV) return it != order.begin() ? *(it - 1) : nullptr;
            return it + 1 != order.end() ? *(it + 1) : nullptr;
        }, classify);
    };
    auto anchor = locate({self, app, desktop});
    CHECK(anchor.move && anchor.after == app);
    CHECK(!locate({app, companion, self, desktop}).move);
    CHECK(!locate({app, self, companion, desktop}).move);
    CHECK(!locate({topmost, self, desktop}).move);
    anchor = locate({app, wallpaper, self, desktop});
    CHECK(anchor.move && anchor.after == app);
    CHECK(locate({topmost, desktop, self}).move);
    anchor = locate({self, app}, false);
    CHECK(anchor.move && anchor.after == HWND_BOTTOM);
    CHECK(!locate({app, self, companion}, false).move);
    int hops = 0;
    anchor = widget_layer::Locate(self, desktop, [&](HWND, UINT) {
        ++hops;
        return companion;
    }, classify);
    CHECK(anchor.after == HWND_BOTTOM && hops < 10);
    hops = 0;
    anchor = widget_layer::Locate(self, desktop, [&](HWND, UINT) {
        return reinterpret_cast<HWND>(static_cast<uintptr_t>(1000 + ++hops));
    }, [](HWND) { return Kind::Companion; });
    CHECK(anchor.after == HWND_BOTTOM && hops <= 2048);
}
}  // namespace

int main() {
    SpritePlacement();
    PopupOwnership();
    CardClicks();
    GenieGeometry();
    ThumbnailGeometry();
    WidgetLayer();
    RelativeOrder();
    PreviewPlacement();
    std::printf("Display checks: %d; failed: %d\n", checks, failed);
    return failed ? 1 : 0;
}
