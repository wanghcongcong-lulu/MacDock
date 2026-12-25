// LOCAL-421-311. The raw pixel index is not the pixel's centre.
// Pure layout/shape tests. No windows, system input, display enumeration, registry or services.
#include "dock/DockDisplayLogic.h"
#include <cstdio>

namespace {
int checks=0,failures=0;

void Check(bool ok,const char* condition,int line) {
    ++checks;
    if (!ok && ++failures<=12) std::printf("FAIL line %d: %s\n",line,condition);
}
#define CHECK(expr) Check(!!(expr),#expr,__LINE__)

void Run(float dpi,POINT origin,int round) {
    DockLayoutResult layout;
    layout.orientation=DockOrientation::Bottom;
    layout.interactiveLeft=20.0f/dpi;
    layout.interactiveRight=190.0f/dpi;
    layout.interactiveTop=72.0f/dpi;
    layout.interactiveBottom=140.0f/dpi;
    const RECT render{origin.x,origin.y,origin.x+200,origin.y+170};
    auto sm=dock_hide_logic::DockScreenMetrics{layout.orientation,dpi,render.left,render.top,
                                               render.right,render.bottom,render.left,render.top};
    dock_display::InputSurface input;
    const float wobble=float(round%5)*0.043f;
    input.stage=dock_display::StageMotion::For(layout.orientation,125.0f,.31f+wobble,false);
    const auto sprite=[&](float x,float y,float w,float h) {
        DockItemLayout item;
        item.kind=DockSlotKind::Pinned;
        item.x=(x-input.stage.x)/dpi;
        item.y=(y-input.stage.y)/dpi;
        item.width=w/dpi;
        item.height=h/dpi;
        item.centerX=item.x+item.width*.5f;
        item.centerY=item.y+item.height*.5f;
        return item;
    };
    layout.items={sprite(40.25f,60.25f,75.0f,34.0f),sprite(125.25f,60.25f,50.0f,34.0f)};
    const auto seat=[&] {
        input.shape=dock_display::ShapeForStage(layout,sm,render,input.stage,input.aligned,false);
    };
    const auto ids=[](int i)->uint64_t {return i==0?17u:i==1?42u:0u;};
    const auto hit=[&](int x,int y) {return input.Hit(layout,dpi,float(x)/dpi,float(y)/dpi);};
    const auto release=[&](uint64_t id,int x,int y) {
        return input.Release(layout,dpi,id,float(x)/dpi,float(y)/dpi,ids);
    };
    const auto contains=[&](int x,int y) {return input.shape.ContainsPoint({origin.x+x,origin.y+y});};
    seat();
    CHECK(contains(40,60));
    CHECK(hit(40,60)==0);
    CHECK(hit(64,60)==0);
    CHECK(hit(114,93)==0);
    CHECK(hit(64,61)==0);
    CHECK(release(17,64,60)==0);
    CHECK(release(42,64,60)==-1);
    CHECK(release(0,64,60)==-1);
    CHECK(!contains(10,60));

    // At x=80 the indexed pixel starts to the left of B's raw edge, but its
    // centre lies inside frontmost B. An old A press cannot be released on B.
    layout.items[1]=sprite(80.25f,60.25f,50.0f,34.0f);
    seat();
    CHECK(contains(80,61));
    CHECK(hit(80,61)==1);
    CHECK(release(17,80,61)==-1);
    CHECK(release(42,80,61)==1);
    CHECK(hit(79,61)==0);
    CHECK(release(42,79,61)==-1);
    CHECK(release(17,79,61)==0);

    // Outside of the actual monitor clip stays outside the shape, even if the
    // mathematical sprite crosses its edge. A later collapsed frame has no
    // clickable shape left. Handler capture/epoch cancellation is covered by
    // the isolated native-client and frame hosts, not presumed by this test.
    sm.monLeftPx=origin.x+81;
    seat();
    CHECK(!contains(80,61));
    CHECK(contains(81,61));
    CHECK(hit(81,61)==1);
    input.stage=dock_display::StageMotion::For(layout.orientation,125.0f,1.0f,false);
    seat();
    CHECK(input.shape.collapsed);
    CHECK(!contains(81,61));
}
}

int main() {
    for (const float scale:{106.0f/96.0f,168.0f/96.0f})
        for (const auto origin:{POINT{0,0},POINT{-3840,-2160},POINT{1920,-256},POINT{-1920,120}})
            for (int i=0;i<100;++i) Run(scale,origin,i);
    std::printf("Dock421PixelTests checks=%d failures=%d\n",checks,failures);
    return failures?1:0;
}
