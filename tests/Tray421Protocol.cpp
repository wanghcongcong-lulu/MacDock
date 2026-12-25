// Table-driven wire and recipient check for both *actual* press/up/timer
// handlers compiled in Tray421Tests.cpp. This is a contract for the known
// in-tree adapters. It is not an assertion about a particular vendor build.
// No UI automation or real external tray application is used by this test.
#ifdef TRAY421_WINDOW
#error Deterministic test only
#endif
#define main tray421_standard_replay
#include "Tray421Tests.cpp"
#undef main

namespace wire {
using namespace sim;
enum class Left {None, V4Select, V4Up, Button, UpOnly, Restore};
struct Contract {
    const char* name;
    const wchar_t* cls;
    UINT msg;
    Left left;
    bool doubleGesture, context;
    const wchar_t* title = L"";
    bool hasRight=true;
    DWORD uid=42;
};
constexpr Contract matrix[]{
    {"qt",L"QSystemTrayIconSys",0x8065,Left::V4Select,false,true},
    {"qt-title",L"QMessageHandler",0x8065,Left::V4Select,false,true,L"QTrayIconMessageWindow"},
    {"wechat4",L"WxTrayIconMessageWindowClass",0x8385,Left::V4Select,false,true},
    {"wechat4-title",L"MessageHandler",0x8385,Left::V4Select,false,true,L"WxTrayIconMessageWindow"},
    {"electron",L"Chrome_StatusTrayWindow",0x8001,Left::Button,true,false},
    {"chromium",L"ProductNotifyIconHostWindow",0x8001,Left::Button,true,false},
    {"listary",L"ListaryRustTrayHost",0x8055,Left::V4Up,false,true},
    {"tauri",L"tray_icon_app",0x1772,Left::Button,true,false},
    {"gemini",L"Gemini.AppLauncher.MessageWindow",0x8000,Left::UpOnly,false,false},
    {"mochi",L"HwndWrapper[Mochi.Desktop;;sample]",0x042a,Left::UpOnly,false,false},
    {"douyin",L"TRAY_CLASS",0x041b,Left::UpOnly,false,false},
    {"gameviewer",L"GameViewer",0x07e9,Left::UpOnly,true,false,L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20"},
    {"hnotify",L"H.NotifyIcon_42",0x0401,Left::Button,true,true},
    {"wpf",L"WindowMessageSink",0x0400,Left::Button,true,false},
    {"wpf-class",L"WPFTaskbarIcon42",0x0400,Left::Button,true,false},
    {"winforms",L"WindowsForms10.Window.8.app.0.test",0x0800,Left::Button,true,false},
    {"wechat3",L"WeChatMainWndForPC",WM_SYSCOMMAND,Left::Restore,false,false,L"",false},
    {"everything",L"EVERYTHING_TASKBAR_NOTIFICATION",WM_USER,Left::None,false,false,L"",true,0},
    {"wp",L"WPTray",WM_USER+1,Left::None,false,false},
    {"wp-class",L"WallpaperEngineTray42",WM_USER+1,Left::None,false,false},
};
enum class Gesture{One,Two,Menu};
bool frames(const Contract& c, Gesture gesture, bool drawer) {
    const bool right = gesture==Gesture::Menu;
    const auto packet=[&](size_t i,WPARAM wp,LPARAM lp) {
        if(i>=s.traffic.size())return false;
        auto& f=s.traffic[i];
        return f.recipient==cb && f.msg==c.msg && f.wp==wp && f.lp==lp;
    };
    const auto only=[&](WPARAM wp,LPARAM lp){return s.traffic.size()==1 && packet(0,wp,lp);};
    const auto pair=[&](UINT down,UINT up) {
        return s.traffic.size()==2 && packet(0,c.uid,down) && packet(1,c.uid,up);
    };
    if(right){
        // 37.5 is the first bar item centre, drawer uses the release point.
        const int x=drawer?-1867:-1862, y=drawer?16:36;
        if(c.context)return only(MAKEWPARAM(x,y),MAKELPARAM(WM_CONTEXTMENU,c.uid));
        return pair(WM_RBUTTONDOWN,WM_RBUTTONUP);
    }
    if(gesture==Gesture::Two && c.doubleGesture)return only(c.uid,WM_LBUTTONDBLCLK);
    switch(c.left) {
        case Left::Button:return pair(WM_LBUTTONDOWN,WM_LBUTTONUP);
        case Left::UpOnly:return only(c.uid,WM_LBUTTONUP);
        case Left::V4Select:return only(MAKEWPARAM(-1700,80),MAKELPARAM(NIN_SELECT,c.uid));
        case Left::V4Up:return only(MAKEWPARAM(-1700,80),MAKELPARAM(WM_LBUTTONUP,c.uid));
        case Left::Restore:return only(SC_RESTORE,0);
        default:return false;
    }
}

template<class UI>
int check(const Contract& c, Gesture g){
    constexpr bool drawer=std::is_same_v<UI,DockTrayPopupWindow>;
    const bool right=g==Gesture::Menu,dbl=(g==Gesture::Two && c.doubleGesture);
    int ok=0,duplicate=0,wrong=0,timeout=0,unavailable=0,badWire=0,errors=0,fallback=0;
    for(int n=0;n<100;++n){
        s.reset(c.cls);
        s.windows.at(cb).title=c.title;
        auto selected=replay::app();
        selected.notifyUid=c.uid;
        UI ui;replay::init(ui,selected);
        replay::click(ui,right);
        if(g==Gesture::Two) {s.advance(35);replay::click(ui);}
        run();
        for(int i=0;i<150 && s.timer;++i){
            s.advance(32);ui.HandleMessage(owner,WM_TIMER,s.timer,0);run();
        }
        s.advance(1000);
        const auto received=s.clickA+s.doubleA+s.menuA+int(!right && c.left==Left::Restore && !s.traffic.empty());
        const bool contract=frames(c,g,drawer);
        const bool effect=right?(s.menuA==1 && visible(menu) && s.moved==1):
            dbl?s.doubleA==1:c.left==Left::Restore?contract:s.clickA==1;
        const bool good=contract && effect && received==1 && !s.wrong && !s.timer &&
            !s.local && s.errors.empty() && !s.launch && !s.movedWrong && !s.closeA &&
            !s.providerInvokes && !s.providerMenus;
        if(good)++ok;
        else if(!n){
            std::printf("sample protocol=%s route=%s gesture=%d raw=%zu callback=%d timeout=%d A=%d error=%08lX",
                c.name,drawer?"drawer":"bar",int(g),s.traffic.size(),contract,int(s.timer!=0),received,
                s.errors.empty()?0:s.errors.front());
            for(const auto& f:s.traffic)std::printf(" [%s,%04x,%llx,%llx]",f.recipient==cb?"A":"other",
                f.msg,static_cast<unsigned long long>(f.wp),static_cast<unsigned long long>(f.lp));
            std::printf("\n");
        }
        duplicate+=received>1;wrong+=!!s.wrong;timeout+=!!s.timer;
        unavailable+=!received;badWire+=!contract;errors+=!s.errors.empty();fallback+=!!s.local;
    }
    std::printf("protocol=%s route=%s gesture=%s good=%d/100 duplicate=%d wrong=%d timer=%d missing=%d bad_wire=%d errors=%d fallback=%d\n",
        c.name,drawer?"drawer":"bar",right?"menu":g==Gesture::Two?"two-taps":"one-tap",ok,duplicate,wrong,
        timeout,unavailable,badWire,errors,fallback);
    return ok;
}
}
int main() {
    using namespace wire;
    int total=0,ok=0;
    for(auto& c:matrix)for(auto g:{Gesture::One,Gesture::Two,Gesture::Menu}) {
        if(g==Gesture::Menu?!c.hasRight:c.left==Left::None)continue;
        ok+=wire::check<MenuBarWindow>(c,g);
        ok+=wire::check<DockTrayPopupWindow>(c,g);
        total+=200;
    }
    std::printf("cases=%d good=%d failures=%d\n",total,ok,total-ok);
    return ok==total?0:2;
}
