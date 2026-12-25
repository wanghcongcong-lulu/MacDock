"""在 VS x64 开发者 PowerShell 下运行。仅向本进程的消息窗口发送合成事件。
使用产品分支、独立实例的真实灵动岛管道与 Win32 队列。桌面恢复、守护和音频使用计数替身。
"""
from pathlib import Path
import subprocess
import tempfile

source = Path(__file__).resolve().parents[1] / "src"

def extract(name, start, end):
    text = (source / name).read_text(encoding="utf-8-sig")
    pos = text.index(start)
    return text[pos:text.index(end, pos + len(start))]

code = r"""
#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <cstdio>
#include <atomic>
#include "shell/IslandIpc.h"
#include "shell/SessionShutdown.h"
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"FAIL %d: %s\n", __LINE__, #x); return 1; } } while(0)
int graceful=0, audio=0, stopped=0, restored=0, dispatched=0;
namespace WatchdogGuard {void NotifyGracefulExit(){++graceful;}}
namespace SystemAudio {void ShutdownTelemetryWorker(){++audio;}}
struct Stub {
    void Shutdown(){++stopped;}
    void Stop(){++stopped;}
    void StopEngine(){++stopped;}
    void ConfigureNativeToastSuppression(bool,void*,int,bool,bool,int){++stopped;}
    void DisableAll(){++stopped;}
    void RestoreAllManagedWindows(){++stopped;}
    void RestoreAll(){++restored;}
};
std::atomic<bool> m_stopAudioPulseThread{false};
Stub m_doubleCtrl,m_fileIndex,m_bugService,m_clipboardService,m_islandProcess,m_iphoneMirror,
     m_notificationFeed,m_hotkeys,m_stageManager,m_menuBar,m_taskbar;
std::vector<Stub*> m_secondaryDocks,m_secondaryMenuBars;
void ShutdownConfigSaveThread(){++stopped;}
LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch(msg) {
""" + extract("dock/DockWindow.cpp","case WM_ENDSESSION:", "case WM_DESTROY:") + r"""
        case WM_APP+71: ++dispatched; return 0;
    }
    return DefWindowProcW(hwnd,msg,wParam,lParam);
}
int main(){
    DWORD originalLevel{},originalFlags{};
    CHECK(GetProcessShutdownParameters(&originalLevel,&originalFlags));
    for(DWORD level : {session_shutdown::kHost,session_shutdown::kIsland,session_shutdown::kWatchdog}){
        DWORD applied{},flags{};
        CHECK(session_shutdown::Configure(level));
        CHECK(GetProcessShutdownParameters(&applied,&flags) && applied==level && flags==0);
        std::printf("MD-01: native shutdown level 0x%lx verified\n",applied);
    }
    CHECK(SetProcessShutdownParameters(originalLevel,originalFlags));
    const auto tag = L"WinProbe_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    CHECK(SetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG",tag.c_str()));
    CHECK(island_ipc::GetInstanceTagSuffix()==L"_"+tag);
    WNDCLASSW c{}; c.hInstance=GetModuleHandle(nullptr); c.lpfnWndProc=Proc; c.lpszClassName=L"MacDockProbeOnly";
    CHECK(RegisterClassW(&c));
    HWND own=CreateWindowExW(0,c.lpszClassName,L"",0,0,0,0,0,HWND_MESSAGE,nullptr,c.hInstance,nullptr);
    CHECK(own);
    static std::atomic<int> received{0};
    auto& server=island_ipc::HostPipeServer::Instance();
    server.Start([](const std::wstring& k,bool b) { if(k==L"islandAutoCollapse" && b) ++received; }, {});
    const auto pipe=island_ipc::ResolvePipeName();
    HANDLE client=INVALID_HANDLE_VALUE;
    for (int i=0;i<200 && client==INVALID_HANDLE_VALUE;++i) {
        client=CreateFileW(pipe.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr);
        if(client==INVALID_HANDLE_VALUE) Sleep(10);
    }
    CHECK(client!=INVALID_HANDLE_VALUE);
    for (int round=0;round<3;round++) {
        if (round) CHECK(SendMessageW(own,WM_ENDSESSION,FALSE,ENDSESSION_LOGOFF)==0);
        CHECK(!graceful && !audio && !stopped && !restored && !m_stopAudioPulseThread);
        auto frame=island_ipc::BuildConfigSetBoolFrame(L"islandAutoCollapse",true);
        DWORD sent=0;
        CHECK(WriteFile(client,frame.data(),static_cast<DWORD>(frame.size()),&sent,nullptr) && sent==frame.size());
        for(int i=0;i<200 && received!=round+1;++i) Sleep(10);
        CHECK(received==round+1 && server.IsClientConnected());
        std::printf("MD-01 round=%d received=%d connected=1 stopCounters=0\n",round,received.load());
    }
    CloseHandle(client);
    CHECK(SendMessageW(own,WM_ENDSESSION,TRUE,ENDSESSION_LOGOFF)==0);
    CHECK(graceful==1 && audio==1 && stopped>0 && restored==1 && m_stopAudioPulseThread && !server.IsClientConnected());
    std::puts("MD-01 simulated end: isolated server stopped, watchdog/audio/restore counters 1/1/1");
    MSG msg{};
""" + extract("app/App.cpp","auto flushCompositionCommit =", "\n    // 动画态受限消息泵") + r"""
    for(int i=0;i<25;i++) CHECK(PostMessageW(own,WM_APP+71,0,0));
    CHECK(flushCompositionCommit() && dispatched==16);
    CHECK(flushCompositionCommit() && dispatched==25);
    CHECK(PostMessageW(own,WM_APP+71,0,0));
    CHECK(PostThreadMessageW(GetCurrentThreadId(),WM_QUIT,37,0));
    CHECK(PostMessageW(own,WM_APP+71,0,0));
    const bool running=flushCompositionCommit();
    MSG pending{};
    BOOL queued=PeekMessageW(&pending,nullptr,0,0,PM_NOREMOVE);
    std::printf("MD-03 before check: continue=%d msg=%u code=%llu dispatch=%d next=%u queued=%d\n",
                running,msg.message,static_cast<unsigned long long>(msg.wParam),dispatched,pending.message,queued);
    CHECK(!running && msg.message==WM_QUIT && msg.wParam==37 && dispatched==26);
    CHECK(flushCompositionCommit() && dispatched==27);
    CHECK(PostMessageW(own,WM_NULL,0,0));
    CHECK(PostThreadMessageW(GetCurrentThreadId(),WM_QUIT,43,0));
    CHECK(PostMessageW(own,WM_APP+71,0,0));
    CHECK(!flushCompositionCommit() && msg.message==WM_QUIT && msg.wParam==43 && dispatched==27);
    CHECK(PeekMessageW(&pending,own,0,0,PM_REMOVE) && pending.message==WM_NULL);
    CHECK(flushCompositionCommit() && dispatched==28);
    PostQuitMessage(51);
    CHECK(!flushCompositionCommit() && msg.message==WM_QUIT && msg.wParam==51);
    CHECK(DestroyWindow(own));
    std::puts("MD-03: 16+9 dispatched; quit codes 37, 43 and 51 retained; later message preserved");
}
"""
with tempfile.TemporaryDirectory(prefix="MacDock-Session-") as temp:
    src = Path(temp) / "session.cpp"
    src.write_text(code, encoding="utf-8")
    subprocess.run(["cl", "/nologo", "/W4", "/std:c++20", "/EHsc", "/utf-8", "/MT",
                    "/I"+str(source), src.name, "user32.lib", "advapi32.lib"], cwd=temp, check=True)
    subprocess.run([str(Path(temp) / "session.exe")], cwd=temp, timeout=20, check=True)
