#pragma once
#include "../src/ui/PanelFit.h"

// The setup UI runs before MacDock has stopped. The Windows work area may
// include a topmost Dock and menu bar, especially when the taskbar is hidden.
namespace setup_view {
inline void ReserveEdge(RECT& work, RECT bar, bool menu) {
    RECT overlap{};
    if (!IntersectRect(&overlap,&work,&bar)) return;
    const LONG w=overlap.right-overlap.left,h=overlap.bottom-overlap.top;
    // Never infer an edge from an arbitrary floating window, or reserve most
    // of the desktop when the current display topology is still changing.
    if (w>=h && h*3<work.bottom-work.top) {
        if (overlap.top==work.top) work.top=overlap.bottom;
        else if (!menu && overlap.bottom==work.bottom) work.bottom=overlap.top;
    } else if (!menu && h>w && w*3<work.right-work.left) {
        if (overlap.left==work.left) work.left=overlap.right;
        else if (overlap.right==work.right) work.right=overlap.left;
    }
}
inline RECT Work(HMONITOR monitor) {
    RECT work=panel_fit::Monitor(monitor).rcWork;
    for (bool menu:{true,false}) {
        const HWND window=FindWindowW(menu?L"MacDockMenuBar":L"MacDockInputWindow",nullptr);
        RECT bar{};
        if(window && IsWindowVisible(window) && !IsIconic(window) &&
           MonitorFromWindow(window,MONITOR_DEFAULTTONULL)==monitor && GetWindowRect(window,&bar))
            ReserveEdge(work,bar,menu);
    }
    return work;
}
inline float Fit(RECT work, UINT dpi, float width, float height) {
    return panel_fit::Scale(work,static_cast<float>(dpi?dpi:96)/96.f,{width,height,0});
}
inline RECT Place(RECT work,float scale,float width,float height,LONG x,LONG y) {
    const int w=std::max(1,static_cast<int>(std::lround(scale*width)));
    const int h=std::max(1,static_cast<int>(std::lround(scale*height)));
    const auto pt=panel_fit::Place(work,w,h,x,y);
    return {pt.x,pt.y,pt.x+w,pt.y+h};
}
inline RECT Center(RECT work,float scale,float width,float height) {
    const LONG x=work.left+(work.right-work.left-static_cast<LONG>(std::lround(width*scale)))/2;
    const LONG y=work.top+(work.bottom-work.top-static_cast<LONG>(std::lround(height*scale)))/2;
    return Place(work,scale,width,height,x,y);
}
} // namespace setup_view
