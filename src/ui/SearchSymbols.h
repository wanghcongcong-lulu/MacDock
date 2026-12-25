#pragma once
#include "ui/MacIcons.h"
#include "render/LiquidGlass.h"

namespace search_symbols {
enum class Symbol { Search, Paper, Folder, Photo, Filter, Equals, Convert, Speed, Clock, Display, Stage, Dark,
                    Night, Launch, Settings, Lock, Trash, Speaker, Web };
inline void Paint(ID2D1DeviceContext* ctx, Symbol symbol, float x, float y, float side, ID2D1Brush* fg) {
    if (!ctx || !fg || side<=0) return;
    const float s=side/32.0f;
    const float cx=x+side/2,cy=y+side/2;
    uint32_t color=0x0076EB;
    switch(symbol) {
        case Symbol::Paper: case Symbol::Folder: case Symbol::Web: color=0x057ADB; break;
        case Symbol::Stage: case Symbol::Photo: case Symbol::Launch: color=0x7950D3; break;
        case Symbol::Dark: case Symbol::Settings: case Symbol::Lock: color=0x53617B; break;
        case Symbol::Clock: case Symbol::Night: case Symbol::Equals: color=0xE87407; break;
        case Symbol::Convert: case Symbol::Speed: case Symbol::Filter: color=0x008C7F; break;
        case Symbol::Trash: color=0xC6363B; break;
        default: break;
    }
    const auto base=D2D1::ColorF(color);
    const D2D1_GRADIENT_STOP stops[]={{0,D2D1::ColorF(base.r*.81f+.19f,base.g*.81f+.19f,base.b*.81f+.19f,1)},
                                          {1,base}};
    const auto tile=D2D1::RoundedRect(D2D1::RectF(x,y,x+side,y+side),8*s,8*s);
    if (auto fill=LiquidGlass::detail::CachedLinearBrush(ctx,{x,y},{x,y+side},stops,2)) ctx->FillRoundedRectangle(tile,fill.get());
    auto point=[&](float u,float v){return D2D1::Point2F(x+u*s,y+v*s);};
    auto line=[&](float a,float b,float c,float d,float w=1.65f){ctx->DrawLine(point(a,b),point(c,d),fg,w*s);};
    auto frame=[&](float l,float t,float r,float b){
        ctx->DrawRoundedRectangle(D2D1::RoundedRect({x+l*s,y+t*s,x+r*s,y+b*s},2*s,2*s),fg,1.55f*s);
    };
    switch(symbol) {
        case Symbol::Paper: frame(9,6.5f,23,25.5f); line(12,12,20,12); line(12,16,20,16); line(12,20,17,20); break;
        case Symbol::Folder: frame(6,11,26,23); line(7,11,7,8); line(7,8,14,8);line(14,8,17,11);break;
        case Symbol::Photo:
            frame(6,8,26,24);ctx->FillEllipse({point(20,12),2*s,2*s},fg);
            line(7,21,13,14);line(13,14,18,20);line(18,20,21,17);line(21,17,25,21);break;
        case Symbol::Filter: line(6,10,26,10,2);line(9,16,23,16,2);line(13,22,19,22,2);break;
        case Symbol::Equals: line(8,12.5f,24,12.5f,2.8f);line(8,19.5f,24,19.5f,2.8f);break;
        case Symbol::Convert:
            line(7,12,24,12);line(20,8,24,12);line(24,12,20,16);
            line(25,20,8,20);line(12,16,8,20);line(8,20,12,24);break;
        case Symbol::Speed: case Symbol::Clock:
            ctx->DrawEllipse({point(16,16),9*s,9*s},fg,1.9f*s);
            if (symbol==Symbol::Speed) {line(16,16,22,11,2);line(12,21,20,21,1.5f);}
            else {line(16,16,16,10);line(16,16,20,19);} break;
        case Symbol::Display: MacIcons::DrawDisplay(ctx,cx,cy,20*s,fg);break;
        case Symbol::Stage: MacIcons::DrawStageManager(ctx,cx,cy,21*s,fg);break;
        case Symbol::Dark: MacIcons::DrawDarkMode(ctx,cx,cy,19*s,fg);break;
        case Symbol::Night: MacIcons::DrawNightShift(ctx,cx,cy,20*s,fg);break;
        case Symbol::Launch: MacIcons::DrawTaskbarGlyph(ctx,cx,cy,20*s,fg);break;
        case Symbol::Lock: MacIcons::DrawLock(ctx,cx,cy,20*s,fg);break;
        case Symbol::Settings: MacIcons::DrawControlCenter(ctx,cx,cy,21*s,fg,fg);break;
        case Symbol::Trash: frame(10,11,22,25);line(7,10,25,10);line(13,7,19,7);line(14,14,14,22);line(18,14,18,22);break;
        case Symbol::Speaker: MacIcons::DrawSpeaker(ctx,cx,cy,19*s,fg,fg,0.75f,false);break;
        case Symbol::Web:
            ctx->DrawEllipse({point(16,16),9*s,9*s},fg,1.65f*s);
            ctx->DrawEllipse({point(16,16),4*s,9*s},fg,1.35f*s);line(7,16,25,16,1.3f);break;
        default: MacIcons::DrawSearch(ctx,cx,cy,18*s,fg);break;
    }
}
} // namespace search_symbols
