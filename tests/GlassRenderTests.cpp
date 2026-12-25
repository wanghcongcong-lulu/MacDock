#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <winrt/base.h>
#include <cstdio>
#include <stdexcept>
#include <string>
#include "render/LiquidGlass.h"
#include "ui/LookPreview.h"
#include "ui/NotificationLayout.h"
#include "ui/TextEditLogic.h"

// Render the actual controls off-screen. No shell windows, screen capture, or user profile.
namespace {
using winrt::check_hresult;
using winrt::com_ptr;
using namespace LiquidGlass;
constexpr unsigned width = 1640, height = 936;
constexpr float s = 2;
using D2D1::RectF;
using D2D1::ColorF;

void Label(ID2D1DeviceContext* ctx, IDWriteFactory* dw, const wchar_t* text, float size, D2D1_RECT_F box,
           D2D1_COLOR_F color, bool centered = false, bool bold = false) {
    com_ptr<IDWriteTextFormat> font;
    check_hresult(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD :
                  DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size * s,
                  L"zh-CN", font.put()));
    font->SetTextAlignment(centered ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
    font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    com_ptr<ID2D1SolidColorBrush> brush;
    check_hresult(ctx->CreateSolidColorBrush(color, brush.put()));
    ctx->DrawTextW(text, static_cast<UINT32>(std::wcslen(text)), font.get(), box, brush.get(),
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void DrawPanel(ID2D1DeviceContext* ctx, IDWriteFactory* dw, float origin, bool dark, bool surfaceOnly = false) {
    auto rect = [=](float x, float y, float w, float h) {
        return RectF((origin + x) * s, y * s, (origin + x + w) * s, (y + h) * s);
    };
    const auto ink = dark ? ColorF(0xf8fbff) : ColorF(0x102039);
    const auto sub = dark ? ColorF(0xc6d6ed) : ColorF(0x364968);
    const auto blue = ColorF(0x0878fc);
    const auto panel = rect(0, 31, 364, 406);
    lens::Shadow(ctx, panel, 19*s, 2.3f*s, 0.09f);
    lens::Fill(ctx, panel, 19*s, ColorF(dark ? 0x121620 : 0xf6faff, ContentTint(dark)));
    DrawGlassShell(ctx, panel, 19*s, dark, s);
    if (surfaceOnly) return;
    DrawMacTrafficLights(ctx, (origin+25)*s, 55*s, 16*s, 5.5f*s, false, -1, s);
    Label(ctx,dw,L"MacDock",13,rect(80,43,204,24),ink,true,true);
    Label(ctx,dw,dark ? L"深色" : L"浅色",11,rect(306,43,39,24),sub,true);
    Label(ctx,dw,L"程序坞与外观",22,rect(22,77,300,36),ink,false,true);
    const wchar_t* names[] = {L"外观",L"布局",L"行为"};
    for(int i=0; i<3; ++i) {
        const auto rc = rect(23 + i*106.0f,127,106,31);
        if(i==0) DrawGlassPill(ctx,rc,14*s,false,dark,blue,dark,s);
        Label(ctx,dw,names[i],13,rc,ink,true,i==0);
    }
    const wchar_t* titles[]{L"实时毛玻璃",L"自动隐藏",L"图标大小"};
    for(int i=0;i<3;++i) {
        const float y = 175+i*58.0f;
        Label(ctx,dw,titles[i],14,rect(23,y,145,58),ink);
        if(i<2) {
            DrawGlassSwitch(ctx,rect(295,y+17,46,24),i==0,false,blue,dark,s);
            lens::Fill(ctx,rect(23,y+57.5f,318,0.5f),0,dark?ColorF(0xffffff,0.17f):ColorF(0x0d2349,0.12f));
        }
    }
    DrawGlassSlider(ctx,(origin+137)*s,(origin+294)*s,320*s,0.62f,blue,dark,s,true,dark);
    Label(ctx,dw,L"56",13,rect(307,301,38,38),sub,true);
    auto reset = rect(20,369,145,43), apply = rect(177,369,167,43);
    DrawGlassPill(ctx,reset,21.5f*s,false,false,{},dark,s);
    DrawGlassPill(ctx,apply,21.5f*s,true,true,blue,dark,s);
    Label(ctx,dw,L"恢复默认",14,reset,ink,true,true);
    Label(ctx,dw,L"打开控制中心",14,apply,ColorF(0xffffff),true,true);
}

void SavePng(const wchar_t* path, const D2D1_MAPPED_RECT& src) {
    com_ptr<IWICImagingFactory> wic;
    check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put())));
    com_ptr<IWICStream> stream;
    check_hresult(wic->CreateStream(stream.put()));
    check_hresult(stream->InitializeFromFilename(path,GENERIC_WRITE));
    com_ptr<IWICBitmapEncoder> png;
    check_hresult(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, png.put()));
    check_hresult(png->Initialize(stream.get(), WICBitmapEncoderNoCache));
    com_ptr<IWICBitmapFrameEncode> frame;
    check_hresult(png->CreateNewFrame(frame.put(), nullptr));
    check_hresult(frame->Initialize(nullptr));
    check_hresult(frame->SetSize(width,height));
    auto fmt = GUID_WICPixelFormat32bppBGRA;
    check_hresult(frame->SetPixelFormat(&fmt));
    if (fmt != GUID_WICPixelFormat32bppBGRA) throw std::runtime_error("unexpected PNG format");
    check_hresult(frame->WritePixels(height,src.pitch,src.pitch*height,src.bits));
    check_hresult(frame->Commit());
    check_hresult(png->Commit());
}

void Render(const wchar_t* output, const wchar_t* profiles) {
    com_ptr<ID3D11Device> d3;
    check_hresult(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    nullptr,0,D3D11_SDK_VERSION,d3.put(),nullptr,nullptr));
    com_ptr<ID2D1Device> d2;
    check_hresult(D2D1CreateDevice(d3.as<IDXGIDevice>().get(),nullptr,d2.put()));
    com_ptr<ID2D1DeviceContext> dc;
    check_hresult(d2->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,dc.put()));
    com_ptr<IDWriteFactory> dw;
    check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(dw.put())));
    const auto fmt=D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED);
    const auto size=D2D1::SizeU(width,height);
    com_ptr<ID2D1Bitmap1> target, read;
    auto props=D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,fmt);
    check_hresult(dc->CreateBitmap(size,nullptr,0,props,target.put()));
    props.bitmapOptions=D2D1_BITMAP_OPTIONS_CANNOT_DRAW | D2D1_BITMAP_OPTIONS_CPU_READ;
    check_hresult(dc->CreateBitmap(size,nullptr,0,props,read.put()));
    dc->SetTarget(target.get());
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    // Exercise device-scoped reuse, clipping, unusual aspect ratios and pointer states.
    for (float scale : {1.0f,1.25f,1.5f,2.0f,3.0f}) {
        dc->BeginDraw();
        dc->Clear(ColorF(0,0,0,0));
        for (int j=0;j<6;++j) {
            const float y=26.0f+46.0f*j*scale;
            DrawGlassSwitch(dc.get(),RectF(30,y,30+42*scale,y+22*scale),j>2,j==2,ColorF(0x0088ff),true,scale,j/5.0f);
            DrawGlassSlider(dc.get(),260,540,y+12*scale,j/5.0f,ColorF(0x0088ff),false,scale,j==2,j==3);
            DrawGlassOrb(dc.get(),610,y+12*scale,14*scale,j==1,j%2,ColorF(0x0088ff),true,scale,j==3);
            DrawWindowGlass(dc.get(),RectF(705,y,1200,y+42*scale),18*scale,true,scale,800,y+6,j==2);
        }
        if (dc->GetAntialiasMode() != D2D1_ANTIALIAS_MODE_PER_PRIMITIVE)
            throw std::runtime_error("slider leaked its antialias setting");
        check_hresult(dc->EndDraw());
        ClearBrushCache();
        if (lens::State().owner || lens::State().solid || detail::LinearBrushCache().owner ||
            !detail::LinearBrushCache().entries.empty()) throw std::runtime_error("stale device cache");
    }
    // MD-13 使用通知中心实际编辑控件、中文内容和选区，直接读回 WARP 像素。
    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f, 3.0f}) {
        com_ptr<IDWriteTextFormat> font;
        check_hresult(dw->CreateTextFormat(L"Microsoft YaHei UI",nullptr,DWRITE_FONT_WEIGHT_NORMAL,
                       DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,12.0f*scale,L"zh-CN",font.put()));
        com_ptr<ID2D1SolidColorBrush> ink;
        check_hresult(dc->CreateSolidColorBrush(ColorF(0x202020),ink.put()));
        std::wstring note;
        for (int i=0; i<40; ++i) note+=L"中文便签 第三行 😀\n";
        note+=L"末尾文字";
        for (float panel : {320.0f,476.0f,504.0f,512.0f,528.0f,640.0f}) {
            const float h=(panel-22.0f-notif_layout::NoteCardTop(panel)-34.0f)*scale;
            if (h<43.9f*scale) throw std::runtime_error("note height is too small");
            const auto box=RectF(12,12,12+300*scale,12+h);
            text_edit::TextEditState state;
            state.ResetToEnd(note.size());
            state.anchor=0;
            dc->BeginDraw();
            dc->Clear(ColorF(0,0,0,0));
            const auto result=text_edit::DrawEditableText(dc.get(),dw.get(),font.get(),box,note,L"",
                state,true,true,true,false,scale,ink.get(),ink.get());
            check_hresult(dc->EndDraw());
            if (state.scrollY<=0 || state.scrollY>result.maxScrollY || result.caretH<=0 ||
                result.caretRelY<0 || result.caretRelY+result.caretH>h+1)
                throw std::runtime_error("note caret or scrolling out of bounds");
            dc->SetTarget(nullptr);
            check_hresult(read->CopyFromBitmap(nullptr,target.get(),nullptr));
            D2D1_MAPPED_RECT mapped{};
            check_hresult(read->Map(D2D1_MAP_OPTIONS_READ,&mapped));
            int tinted=0;
            for (int y=13;y<static_cast<int>(box.bottom);++y) {
                const auto* row=mapped.bits+mapped.pitch*y;
                for (int x=13;x<static_cast<int>(box.right);++x)
                    if (row[x*4]>row[x*4+2]+20) ++tinted;
            }
            check_hresult(read->Unmap());
            if (tinted<80) throw std::runtime_error("missing note selection highlight");
            dc->SetTarget(target.get());
        }
    }
    std::puts("MD-13: 30 WARP note layouts, Chinese selection pixels, end caret and scrolling OK");
    // Soft multicolour reference background for consistent comparisons, independent of wallpaper.
    std::vector<uint32_t> pixels(width*height);
    for (unsigned y=0;y<height;++y) for (unsigned x=0;x<width;++x) {
        const float u=static_cast<float>(x)/width,v=static_cast<float>(y)/height;
        const float wave=v-0.55f+0.26f*std::sin(5.0f*u+0.42f)+0.1f*std::sin(u*8.0f+v*1.4f);
        const float a=optics::Smooth(-0.42f,0.2f,wave);
        const float b=std::exp(-wave*wave*42);
        const float g=optics::Smooth(0.08f,0.85f,u);
        optics::Pixel px;
        px.Over(0.13f+0.43f*u,0.69f-0.42f*g,0.96f,1);
        px.Over(0.12f,0.28f,0.68f,a);
        px.Over(0.28f+0.72f*g,0.92f-0.36f*g,0.99f-0.26f*g,b*0.9f);
        px.Over(0.28f,0.06f,0.48f,optics::Smooth(0.45f,1.15f,v)*0.62f);
        pixels[y*width+x]=px.Pack(1);
    }
    // Compare the row margins and inactive segment with a bare, tinted shell.
    // Also check a selected tab and both switches, so empty renders cannot pass.
    auto sample = [](const D2D1_MAPPED_RECT& frame, int x, int y) {
        return reinterpret_cast<const uint32_t*>(frame.bits + y * frame.pitch)[x];
    };
    constexpr int probes[][2] = {{210,130}, {144,150}, {190,182}, {300,242}, {192,340},
                                 {49,135}, {301,204}, {332,262}};
    constexpr size_t count = std::size(probes);
    uint32_t baseline[2][count]{};
    check_hresult(target->CopyFromMemory(nullptr,pixels.data(),width*4));
    dc->BeginDraw();
    DrawPanel(dc.get(),dw.get(),32,false,true);
    DrawPanel(dc.get(),dw.get(),424,true,true);
    check_hresult(dc->EndDraw());
    dc->SetTarget(nullptr);
    check_hresult(read->CopyFromBitmap(nullptr,target.get(),nullptr));
    D2D1_MAPPED_RECT reference{};
    check_hresult(read->Map(D2D1_MAP_OPTIONS_READ,&reference));
    for (int theme=0; theme<2; ++theme) {
        for (size_t p=0; p<count; ++p)
            baseline[theme][p] = sample(reference, (32+392*theme+probes[p][0])*2, probes[p][1]*2);
    }
    check_hresult(read->Unmap());
    check_hresult(target->CopyFromMemory(nullptr,pixels.data(),width*4));
    dc->SetTarget(target.get());
    dc->BeginDraw();
    DrawPanel(dc.get(),dw.get(),32,false);
    DrawPanel(dc.get(),dw.get(),424,true);
    check_hresult(dc->EndDraw());
    if (lens::State().hand < 5) throw std::runtime_error("missing optical maps");
    dc->SetTarget(nullptr);
    check_hresult(read->CopyFromBitmap(nullptr,target.get(),nullptr));
    D2D1_MAPPED_RECT src{};
    check_hresult(read->Map(D2D1_MAP_OPTIONS_READ,&src));
    auto at=[&](int x,int y){return reinterpret_cast<uint32_t*>(src.bits+y*src.pitch)[x];};
    if (at(3,3)!=pixels[3*width+3] || at(186,360)==pixels[360*width+186] ||
        at(1140,392)==pixels[392*width+1140]) throw std::runtime_error("empty or clipped glass");
    bool valid = true;
    for (int theme=0; theme<2; ++theme) {
        for (size_t p=0; p<count; ++p) {
            const auto value = sample(src, (32+392*theme+probes[p][0])*2, probes[p][1]*2);
            if ((value == baseline[theme][p]) != (p < 5)) valid = false;
        }
    }
    if (!valid) {
        check_hresult(read->Unmap());
        throw std::runtime_error("unexpected inner plate or missing selection/switch");
    }
    if (output) SavePng(output,src);
    check_hresult(read->Unmap());
    dc->SetTarget(target.get());
    dc->BeginDraw();
    dc->Clear(ColorF(0xe2eafa));
    com_ptr<IDWriteTextFormat> font;
    check_hresult(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr,DWRITE_FONT_WEIGHT_MEDIUM,
        DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,11.3f*s,L"zh-CN",font.put()));
    font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    for(int row=0;row<2;++row){
        const float y=22+row*220.f;
        const bool dark=row==1;
        const auto ink=ColorF(dark?0xf4f8ff:0x192946);
        com_ptr<ID2D1SolidColorBrush> brush;
        check_hresult(dc->CreateSolidColorBrush(ink,brush.put()));
        auto panel=RectF(46*s,y*s,774*s,(y+202)*s);
        lens::Shadow(dc.get(),panel,20*s,s,.1f);
        lens::Fill(dc.get(),panel,20*s,ColorF(dark?0x1b253b:0xf8fbff));
        DrawGlassShell(dc.get(),panel,20*s,dark,s);
        Label(dc.get(),dw.get(),L"程序坞方案",16,RectF(78*s,(y+14)*s,410*s,(y+46)*s),ink,false,true);
        Label(dc.get(),dw.get(),dark?L"深色外观":L"浅色外观",11,RectF(650*s,(y+14)*s,740*s,(y+46)*s),ink,true);
        for(int i=0;i<3;++i){
            const float x=74+188.f*i;
            dock_looks::Draw(dc.get(),RectF(x*s,(y+53)*s,(x+188)*s,(y+139)*s),s,i,
                             row==i,false,font.get(),brush.get(),dark);
        }
        const auto undo=RectF(650*s,(y+70)*s,742*s,(y+101)*s);
        DrawGlassPill(dc.get(),undo,15*s,false,false,ColorF(0x007aff),dark,s);
        Label(dc.get(),dw.get(),L"撤销切换",11.3f,undo,ink,true);
        Label(dc.get(),dw.get(),dark?L"夜航    ·    黑曜石底托    /    流光胶囊    /    1.55 倍放大":
              L"晨曦    ·    纯液态玻璃    /    经典圆点    /    1.70 倍放大",
              12,RectF(78*s,(y+147)*s,735*s,(y+184)*s),ink);
    }
    check_hresult(dc->EndDraw());
    dc->SetTarget(nullptr);
    check_hresult(read->CopyFromBitmap(nullptr,target.get(),nullptr));
    check_hresult(read->Map(D2D1_MAP_OPTIONS_READ,&src));
    if (at(200,178)==at(576,178) || at(576,178)==at(952,178))
        throw std::runtime_error("missing appearance previews");
    if(profiles) SavePng(profiles,src);
    check_hresult(read->Unmap());
    ClearBrushCache();
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        Render(argc>1?argv[1]:nullptr,argc>2?argv[2]:nullptr);
        winrt::uninit_apartment();
        std::puts("GlassRenderTests passed: 5 scales, 2 themes, WARP readback.");
        return 0;
    } catch (const winrt::hresult_error& e) {
        std::fprintf(stderr,"Direct2D error %08X\n",static_cast<unsigned>(e.code().value));
    } catch (const std::exception& e) {
        std::fprintf(stderr,"%s\n",e.what());
    }
    return 1;
}
