#pragma once
#include "render/LiquidGlass.h"
#include "ui/DockLooks.h"
namespace dock_looks {
// Shared between SettingsWindow and the WARP pixel fixture. All coordinates
// are in physical pixels, just like the surrounding LiquidGlass controls.
inline void Draw(ID2D1DeviceContext* dc, D2D1_RECT_F box, float s, int i, bool selected, bool hover,
                 IDWriteTextFormat* font, ID2D1Brush* ink, bool dark) {
    using D2D1::ColorF;
    using D2D1::RectF;
    using LiquidGlass::lens::Fill;
    const auto title=RectF(box.left,box.bottom-23*s,box.right,box.bottom);
    if (font && ink) dc->DrawTextW(names[i],2,font,title,ink,D2D1_DRAW_TEXT_OPTIONS_CLIP);
    const float l=box.left+4*s,r=box.right-4*s,t=box.top+4*s,b=title.top-1*s;
    const float w=r-l,h=b-t,mid=(l+r)*.5f;
    if (w<50*s || h<16*s) return;
    const auto sky=RectF(l,t,r,b);
    constexpr unsigned colors[][4]={{0x729fd9,0xffcab5,0xcf7791,0x85558c},
                                    {0x161945,0x7060a2,0x494589,0x272959},
                                    {0x79b1af,0xcce2c7,0x699f8f,0x356b6d}};
    const auto& c=colors[i];
    winrt::com_ptr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(ColorF(c[0]),brush.put()))) return;
    const D2D1_GRADIENT_STOP stops[]={{0,ColorF(c[0])},{.68f,ColorF(c[1])},{1,ColorF(c[2])}};
    winrt::com_ptr<ID2D1GradientStopCollection> collection;
    winrt::com_ptr<ID2D1LinearGradientBrush> grad;
    auto rt=static_cast<ID2D1RenderTarget*>(dc);
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops,3,collection.put())) &&
        SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({l,t},{l,b}),collection.get(),grad.put())))
        dc->FillRoundedRectangle(D2D1::RoundedRect(sky,10*s,10*s),grad.get());
    else Fill(dc,sky,10*s,ColorF(c[0]));
    const float sun=l+w*(i==1?.73f:.30f), y=t+h*.31f;
    for (int j=3;j>=0;--j) {
        const float radius=(6.f+j*3)*s;
        brush->SetColor(ColorF(i==1?0xe1e8ff:0xfff3d1,j?.065f:.95f));
        dc->FillEllipse(D2D1::Ellipse({sun,y},radius,radius),brush.get());
    }
    if (i==1) {
        brush->SetColor(ColorF(0xeeeaff,.9f));
        for (int n=0;n<13;++n)
            dc->FillEllipse(D2D1::Ellipse({l+w*(.08f+.066f*n),t+h*(.12f+.042f*((n*13)%8))},.64f*s,.64f*s),brush.get());
    }
    // Rounded silhouettes share the same lower edge and leave the corners clear.
    for (int k=0;k<2;++k) {
        winrt::com_ptr<ID2D1Factory> factory;
        dc->GetFactory(factory.put());
        winrt::com_ptr<ID2D1PathGeometry> shape;
        winrt::com_ptr<ID2D1GeometrySink> sink;
        if (!factory || FAILED(factory->CreatePathGeometry(shape.put())) || FAILED(shape->Open(sink.put()))) continue;
        sink->BeginFigure({l,t+h*(k?.66f:.40f)},D2D1_FIGURE_BEGIN_FILLED);
        sink->AddBezier(D2D1::BezierSegment({l+w*.29f,t+h*(k?.32f:.77f)},
                         {l+w*.63f,t+h*(k?.95f:.16f)}, {r,t+h*(k?.49f:.36f)}));
        sink->AddLine({r,b-10*s});
        sink->AddBezier(D2D1::BezierSegment({r,b-4*s},{r-4*s,b},{r-10*s,b}));
        sink->AddLine({l+10*s,b});
        sink->AddBezier(D2D1::BezierSegment({l+4*s,b},{l,b-4*s},{l,b-10*s}));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (SUCCEEDED(sink->Close())) {
            brush->SetColor(ColorF(c[k+2],k?.92f:.72f));
            dc->FillGeometry(shape.get(),brush.get());
        }
    }
    const float unit=std::min(w/8.0f,stock[i].size*s*.26f);
    const float cy=b-unit*.94f;
    auto tray=RectF(mid-unit*3.04f,cy-.65f*unit,mid+unit*3.04f,cy+.65f*unit);
    Fill(dc,tray,.45f*unit,ColorF(i==1?0x131630:0xffffff,i==0?.32f:.58f));
    brush->SetColor(ColorF(0xffffff,.59f));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(tray,.45f*unit,.45f*unit),brush.get(),.65f*s);
    constexpr unsigned icons[]={0x45acff,0x51dc9e,0xfff7ee,0xff805f,0x9884ff};
    for (int n=0;n<5;++n) {
        const float x=mid+(n-2)*unit*1.15f,d=unit*.43f;
        Fill(dc,RectF(x-d,cy-d,x+d,cy+d),d*.5f,ColorF(icons[n]));
        if (n==2) Fill(dc,RectF(x-d,cy-d,x+d,cy-d*.32f),.8f*s,ColorF(0xff515d));
    }
    if (selected || hover) {
        brush->SetColor(selected ? ColorF(dark?0x56b4ff:0x007aff) : ColorF(0x8aa9cb,.85f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(LiquidGlass::lens::Expand(sky,2*s,2*s),12*s,12*s),
                                 brush.get(),(selected?2.f:1.f)*s);
    }
}
} // namespace dock_looks
