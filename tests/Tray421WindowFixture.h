#pragma once
// Test-only receiver on a newly created non-input desktop. No switching, input
// injection, process creation, external HWND discovery, shell or user settings.
#include <chrono>
#include <thread>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <windows.h>
#include <psapi.h>

namespace tray421_window {
inline HDESK desk{};
inline HWND source{}, first{}, second{}, neutral{};
inline DWORD rxThread{};
inline std::atomic<bool> ready{}, unavailable{}, shutdownRequest{}, completeMenu{}, sendChoice{};
inline std::atomic<HWND> popup{};
inline std::atomic<unsigned> opens{}, doubles{}, menus{}, nativeShown{}, exits{}, cancels{}, wrong{},
    malformed{}, closeAttempts{}, moves{}, enteredMenu{}, finishedMenu{}, rxDown{}, uiEvents{};
inline std::atomic<DWORD> menuLag{};
inline std::atomic<LONGLONG> receivedTick{};
inline ULONGLONG menuStart{};
inline bool choiceSent{};
inline std::atomic<int> focusSlot{};
inline std::atomic<unsigned> focusA{},focusB{};
inline const ULONGLONG begin=GetTickCount64();

inline std::thread receiver;
inline LONGLONG stamp() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
inline double milliseconds(LONGLONG start, LONGLONG end) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    return 1000.0*static_cast<double>(end-start)/static_cast<double>(f.QuadPart);
}
inline bool assigned() {
    return desk && GetThreadDesktop(GetCurrentThreadId()) == desk;
}
inline bool own(HWND hwnd,DWORD expected) {
    DWORD pid=0;
    return hwnd && expected && GetWindowThreadProcessId(hwnd,&pid)==expected && pid==GetCurrentProcessId();
}
inline bool ourPopup(HWND h){
    if (!own(h,rxThread) || !IsWindowVisible(h))return false;
    wchar_t cls[32]{};
    return GetClassNameW(h,cls,ARRAYSIZE(cls)) && !wcscmp(cls,L"#32768");
}
inline bool inspect(RECT& bounds){
    const HWND p=popup.load();
    return assigned() && ourPopup(p) && GetWindowRect(p,&bounds)!=FALSE;
}
inline BOOL move(int x,int y,UINT flags){
    const HWND p=popup.load();
    if(!assigned() || !ourPopup(p) || !(flags&SWP_NOACTIVATE) || !(flags&SWP_NOZORDER))return FALSE;
    if(!SetWindowPos(p,nullptr,x,y,0,0,flags))return FALSE;
    ++moves;
    return TRUE;
}
// Only the receiver thread changes its own active/focus window, on its
// private desktop. No SetForegroundWindow, hooks, input or joined queues.
inline void focus(HWND h,bool active) {
    if(!assigned() || (h!=first && h!=second) || !own(h,GetCurrentThreadId())){
        ++malformed;return;
    }
    if(active){
        ShowWindow(h,SW_SHOWNOACTIVATE);
        SetActiveWindow(h);
        SetFocus(h);
        if(GetActiveWindow()!=h || GetFocus()!=h){++malformed;return;}
        if(h==first)++focusA;else ++focusB;
        focusSlot=h==first?1:2;
    } else {
        if(!own(neutral,GetCurrentThreadId())){++malformed;return;}
        SetActiveWindow(neutral);
        SetFocus(neutral);
        ShowWindow(h,SW_HIDE);
        if(GetFocus()!=neutral || GetActiveWindow()!=neutral){
            ++malformed;
            std::printf("neutral focus denied local=%d active=%d\n",GetFocus()==neutral,GetActiveWindow()==neutral);
        }
        focusSlot=0;
    }
}
inline bool pointAtSibling(bool active) {
    if(!assigned() || !own(second,rxThread) || !PostMessageW(second,WM_APP+3,active?1:0,0))return false;
    const auto end=GetTickCount64()+1000;
    while(focusSlot!=(active?2:0) && GetTickCount64()<end)Sleep(1);
    return focusSlot==(active?2:0);
}
inline void observeMenu(HWND target) {
    if(!assigned() || target!=first || !own(target,GetCurrentThreadId()))return;
    if(!popup.load()){
        EnumThreadWindows(GetCurrentThreadId(),[](HWND hwnd,LPARAM)->BOOL{
            if(!ourPopup(hwnd))return TRUE;
            popup=hwnd;
            ++nativeShown;
            return FALSE;
        },0);
    }
    const auto age=GetTickCount64()-menuStart;
    if(completeMenu && popup && sendChoice && !choiceSent){
        // Local Win32 message to the test target's own loop, never system input.
        // The first item is Exit; the other is Cancel. No external menu is addressed.
        choiceSent=true;
        PostMessageW(target,WM_KEYDOWN,VK_DOWN,0);
        PostMessageW(target,WM_KEYDOWN,VK_RETURN,0);
    } else if((completeMenu && !sendChoice) || shutdownRequest || age>1600) {
        EndMenu();
    }
}
inline void nativeMenu(HWND target) {
    ++menus;
    if(auto lag=menuLag.load())Sleep(lag);
    focus(target,true);
    HMENU m=CreatePopupMenu();
    if(!m || !AppendMenuW(m,MF_STRING,701,L"E&xit fixture") ||
       !AppendMenuW(m,MF_STRING,702,L"&Cancel") || !SetTimer(target,910,10,nullptr)){
        if(m)DestroyMenu(m);
        focus(target,false);++malformed;++finishedMenu;return;
    }
    menuStart=GetTickCount64();choiceSent=false;
    const int id=TrackPopupMenuEx(m,TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                  480,280,target,nullptr);
    KillTimer(target,910);
    popup=nullptr;
    DestroyMenu(m);
    if(id==701) ++exits;
    else ++cancels;
    focus(target,false);
    ++finishedMenu;
}
#ifdef TRAY421_SURFACE
inline std::atomic<int> showContract{};
inline std::atomic<unsigned> activations{}, focusses{};
inline std::atomic<LONGLONG> shownAt{};
// The receiver, not the sender, decides whether this gesture opens a window.
// Cross-check its own WM_ACTIVATE + WM_SETFOCUS with the live thread state.
inline bool checkSurface(unsigned beforeActive,unsigned beforeFocus) {
    if(!assigned() || !own(first,rxThread) || !own(second,rxThread) ||
       !own(neutral,rxThread) || !rxThread)return false;
    GUITHREADINFO gui{sizeof(gui)};
    RECT r{};
    const bool seen=shownAt && IsWindowVisible(first) && !IsWindowVisible(second) &&
        GetWindowRect(first,&r) && r.right>r.left && r.bottom>r.top &&
        activations==beforeActive+1 && focusses==beforeFocus+1 &&
        GetGUIThreadInfo(rxThread,&gui) && gui.hwndActive==first && gui.hwndFocus==first;
    if(!PostMessageW(first,WM_APP+4,0,0))return false;
    auto stop=GetTickCount64()+1000;
    while(focusSlot!=0 && GetTickCount64()<stop)Sleep(1);
    gui={sizeof(gui)};
    const bool reset=!focusSlot && !IsWindowVisible(first) &&
        GetGUIThreadInfo(rxThread,&gui) && gui.hwndActive==neutral && gui.hwndFocus==neutral;
    if(!seen || !reset){
        std::printf("surface failed: seen=%d reset=%d activated=%u focused=%u\n",seen,reset,
            activations-beforeActive,focusses-beforeFocus);
    }
    return seen && reset;
}
#endif
inline LRESULT CALLBACK receiverProc(HWND h,UINT msg,WPARAM wp,LPARAM lp){
#ifdef TRAY421_SURFACE
    if(h==first && msg==WM_ACTIVATE && LOWORD(wp)!=WA_INACTIVE)++activations;
    if(h==first && msg==WM_SETFOCUS)++focusses;
    if(h==first && msg==WM_APP+4){focus(h,false);return 0;}
#endif
    if(msg==WM_APP+3 && h==second){focus(h,wp!=0);return 0;}
    if(msg==WM_TIMER && wp==910){observeMenu(h);return 0;}
    if(msg==WM_ENTERMENULOOP){++enteredMenu;return 0;}
    if(msg==WM_CLOSE){++closeAttempts;return 0;}
    if(msg==WM_APP+1 || msg==0x8065 || msg==0x8385){
        if(h!=first){++wrong;return 0;}
        const bool version4=msg!=WM_APP+1;
        if((version4?HIWORD(lp):wp)!=42){++malformed;return 0;}
        const auto what=LOWORD(lp);
        if(what==WM_LBUTTONDOWN || what==WM_RBUTTONDOWN){++rxDown;return 0;}
        const auto arrival=stamp();
        if(what==WM_LBUTTONUP || what==0x400)++opens;
        else if(what==WM_LBUTTONDBLCLK)++doubles;
        else if(what==WM_RBUTTONUP || what==WM_CONTEXTMENU){
            receivedTick=arrival;nativeMenu(h);return 0;
        } else ++malformed;
#ifdef TRAY421_SURFACE
        if(showContract==(what==WM_LBUTTONDBLCLK?2:1)){
            focus(h,true);
            shownAt=stamp();
        }
#endif
        receivedTick=arrival;
        return 0;
    }
    return DefWindowProcW(h,msg,wp,lp);
}
inline void receive(){
    if(!desk || !SetThreadDesktop(desk) || !assigned()){unavailable=true;return;}
    rxThread=GetCurrentThreadId();
    WNDCLASSW wc{};
    wc.hInstance=GetModuleHandleW(nullptr);wc.lpfnWndProc=receiverProc;wc.lpszClassName=L"MacDock421_QA_Callback";
    if(!RegisterClassW(&wc)){unavailable=true;return;}
    first=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,wc.lpszClassName,L"fixture A",WS_POPUP,
                        10,10,200,80,nullptr,nullptr,wc.hInstance,nullptr);
    second=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,wc.lpszClassName,L"fixture B",WS_POPUP,
                        10,10,200,80,nullptr,nullptr,wc.hInstance,nullptr);
    neutral=CreateWindowExW(WS_EX_TOOLWINDOW,wc.lpszClassName,L"fixture initial",WS_POPUP,
                        10,100,200,80,nullptr,nullptr,wc.hInstance,nullptr);
    if(neutral){
        ShowWindow(neutral,SW_SHOWNOACTIVATE);
        SetActiveWindow(neutral);SetFocus(neutral);
    }
    if(!first || !second || !neutral || GetActiveWindow()!=neutral || GetFocus()!=neutral)
        unavailable=true;
    else ready=true;
    MSG msg{};
    while(!shutdownRequest && ready && GetMessageW(&msg,nullptr,0,0)>0){
        TranslateMessage(&msg);DispatchMessageW(&msg);
    }
    if(neutral)DestroyWindow(neutral);
    if(second)DestroyWindow(second);
    if(first)DestroyWindow(first);
    UnregisterClassW(wc.lpszClassName,wc.hInstance);
}
inline BOOL post(bool other,UINT msg,WPARAM wp,LPARAM lp) {
    const HWND h=other?second:first;
    return assigned() && own(h,rxThread) && PostMessageW(h,msg,wp,lp);
}
using UiRoute=LRESULT(*)(void*,UINT,WPARAM,LPARAM);
inline UiRoute route{};
inline void* context{};
inline LRESULT CALLBACK inputProc(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
    if(h==source && route && context &&
      (msg==WM_LBUTTONDOWN || msg==WM_LBUTTONUP || msg==WM_RBUTTONDOWN || msg==WM_RBUTTONUP || msg==WM_TIMER)){
        ++uiEvents;
        return route(context,msg,wp,lp);
    }
    return DefWindowProcW(h,msg,wp,lp);
}
inline bool start(){
    if(!desk || !SetThreadDesktop(desk) || !assigned())return false;
    WNDCLASSW wc{};
    wc.hInstance=GetModuleHandleW(nullptr);wc.lpfnWndProc=inputProc;wc.lpszClassName=L"MacDock421_QA_Input";
    if(!RegisterClassW(&wc))return false;
    source=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,wc.lpszClassName,L"fixture UI",WS_POPUP,
        0,0,320,180,nullptr,nullptr,wc.hInstance,nullptr);
    if(!source)return false;
    receiver=std::thread(receive);
    auto end=GetTickCount64()+3500;
    while(!ready && !unavailable && GetTickCount64()<end)Sleep(1);
    return ready && own(first,rxThread) && own(second,rxThread);
}
inline bool stop() {
    route=nullptr;context=nullptr;shutdownRequest=true;
    if(ready && own(first,rxThread))PostMessageW(first,WM_NULL,0,0);
    if(receiver.joinable())receiver.join();
    bool closed=source && DestroyWindow(source);
    return closed && UnregisterClassW(L"MacDock421_QA_Input",GetModuleHandleW(nullptr)) &&
        !own(first,rxThread) && !own(second,rxThread) && !own(neutral,rxThread);
}
inline void input(UINT msg,WPARAM wp,LPARAM lp) {
    if(!assigned() || !own(source,GetCurrentThreadId())){++malformed;return;}
    SendMessageW(source,msg,wp,lp);
}
inline ULONGLONG now(){return GetTickCount64();}
inline void pause(DWORD n){Sleep(n);}
inline bool bind(){return SetThreadDesktop(desk) && assigned();}
inline bool setTimer(UINT_PTR id,UINT ms){return assigned() && SetTimer(source,id,ms,nullptr)!=0;}
inline void killTimer(UINT_PTR id){KillTimer(source,id);}
inline void pump(){
    MSG message{};
    while(PeekMessageW(&message,source,WM_TIMER,WM_TIMER,PM_REMOVE))DispatchMessageW(&message);
}
inline void stats(const char* stage){
    const auto process=GetCurrentProcess();DWORD handles=0;GetProcessHandleCount(process,&handles);
    PROCESS_MEMORY_COUNTERS_EX pc{};
    pc.cb=sizeof(pc);
    FILETIME started{},stopped{},kernel{},user{};
    if(!GetProcessTimes(process,&started,&stopped,&kernel,&user) ||
       !K32GetProcessMemoryInfo(process,reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pc),sizeof(pc)))++malformed;
    const auto ns=[](FILETIME t){return (ULONGLONG{t.dwHighDateTime}<<32)|t.dwLowDateTime;};
    std::printf("resource=%s ms=%llu handles=%lu GDI=%lu USER=%lu private=%zu workset=%zu cpu_ms=%.3f focusA=%u focusB=%u\n",
        stage,GetTickCount64()-begin,handles,GetGuiResources(process,GR_GDIOBJECTS),
        GetGuiResources(process,GR_USEROBJECTS),pc.PrivateUsage,pc.WorkingSetSize,
        double(ns(kernel)+ns(user))/10000.,focusA.load(),focusB.load());
    std::fflush(stdout);
}
inline int onDesktop(int (*scenario)()){
    // No switch or hook rights. A worker that cannot bind never creates a window.
    wchar_t name[80]{};
    swprintf_s(name,L"MD421_Tray_%lu_%llu_%lld",GetCurrentProcessId(),GetTickCount64(),stamp());
    SetLastError(ERROR_SUCCESS);
    desk=CreateDesktopW(name,nullptr,nullptr,0,DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU |
                     DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE,nullptr);
    const DWORD error=GetLastError();
    if(!desk || error==ERROR_ALREADY_EXISTS){
        if(desk)CloseDesktop(desk);
        std::printf("desktop unavailable: %lu\n",error);return 71;
    }
    int rc=72;
    std::thread driver([&]{
        if(start())rc=scenario();
        if(!stop() && rc==0)rc=73;
    });
    driver.join();
    const bool released=CloseDesktop(desk)!=FALSE;
    std::printf("rc=%d desktop_released=%d UI=%u native_menu_loop=%u shown=%u moved=%u exit_selected=%u cancelled=%u errors=%u B=%u\n",
        rc,released,uiEvents.load(),enteredMenu.load(),nativeShown.load(),moves.load(),exits.load(),cancels.load(),
        malformed.load(),wrong.load());
    return released ? rc:74;
}
} // namespace tray421_window
