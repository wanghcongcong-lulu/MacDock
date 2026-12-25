#pragma once
#include <windows.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <cmath>

namespace panel_fit {
struct Card { float width, height, pad; };

// Keep card, shadow, hit tests and IME geometry on the same scale. Leave two
// physical pixels for independent rounding of the shadow and content.
inline float Scale(const RECT& area,float dpi,Card card) {
    const float width=static_cast<float>(std::max<LONG>(1,area.right-area.left-2));
    const float height=static_cast<float>(std::max<LONG>(1,area.bottom-area.top-2));
    return std::max(0.01f,std::min({dpi,width/(card.width+2*card.pad),height/(card.height+2*card.pad)}));
}
inline POINT Place(const RECT& area,int width,int height,LONG x,LONG y) {
    return {std::clamp(x,area.left,std::max(area.left,area.right-width)),
            std::clamp(y,area.top,std::max(area.top,area.bottom-height))};
}
inline MONITORINFO Monitor(HMONITOR monitor) {
    MONITORINFO mi{};
    mi.cbSize=sizeof(mi);
    if (!GetMonitorInfoW(monitor,&mi)) {
        mi.rcMonitor={0,0,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN)};
        if (!SystemParametersInfoW(SPI_GETWORKAREA,0,&mi.rcWork,0)) mi.rcWork=mi.rcMonitor;
    }
    return mi;
}
inline float Dpi(HMONITOR monitor,float fallback) {
    UINT x=0, y=0;
    if (monitor && SUCCEEDED(GetDpiForMonitor(monitor,MDT_EFFECTIVE_DPI,&x,&y)) && x)
        return static_cast<float>(x)/96.f;
    return std::max(1.f,fallback);
}
} // namespace panel_fit
