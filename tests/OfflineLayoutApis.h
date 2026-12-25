#pragma once
#ifndef MACDOCK_TEST_SOURCE_ROOT
#error Layout stubs may not be included by an application.
#endif

#include "core/FixtureBoundary.h"

// Last line of defense for LayoutTests only (after Windows headers in the
// target's PCH). An unexpected call fails the suite at the final seal check,
// rather than installing a hook, inspecting another process or starting an app.
// Hidden fixture windows and the checked child instance are created separately.
namespace layout_offline {
inline void Deny() noexcept {
    (void)fixture_boundary::BlockExternal();
    SetLastError(ERROR_ACCESS_DENIED);
}
inline BOOL WINAPI Register(HWND,int,UINT,UINT) { Deny(); return FALSE; }
inline BOOL WINAPI Unregister(HWND,int) { Deny(); return FALSE; }
inline HHOOK WINAPI Hook(int,HOOKPROC,HINSTANCE,DWORD) { Deny(); return nullptr; }
inline UINT WINAPI Input(UINT,LPINPUT,int) { Deny(); return 0; }
inline SHORT WINAPI Key(int) { Deny(); return 0; }
inline BOOL WINAPI Cursor(LPPOINT) { Deny(); return FALSE; }
inline HWND WINAPI Foreground() { Deny(); return nullptr; }
inline BOOL WINAPI Activate(HWND) { Deny(); return FALSE; }
inline BOOL WINAPI Allow(DWORD) { Deny(); return FALSE; }
inline HANDLE WINAPI Process(DWORD,BOOL,DWORD) { Deny(); return nullptr; }
inline HINSTANCE WINAPI Execute(HWND,LPCWSTR,LPCWSTR,LPCWSTR,LPCWSTR,int) {
    Deny(); return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(SE_ERR_ACCESSDENIED));
}
inline BOOL WINAPI ExecuteEx(SHELLEXECUTEINFOW*) { Deny(); return FALSE; }
inline BOOL WINAPI Parameters(UINT action,UINT size,void* output,UINT flags) {
    if (!flags && output) {
        if (action==SPI_GETCLIENTAREAANIMATION && !size) {
            *static_cast<BOOL*>(output)=TRUE;
            return TRUE;
        }
        if (action==SPI_GETHIGHCONTRAST && size==sizeof(HIGHCONTRASTW)) {
            auto& hc=*static_cast<HIGHCONTRASTW*>(output);
            hc={}; hc.cbSize=size;
            return TRUE;
        }
    }
    Deny();
    return FALSE;
}
} // namespace layout_offline

#define RegisterHotKey layout_offline::Register
#define UnregisterHotKey layout_offline::Unregister
#define SetWindowsHookExW layout_offline::Hook
#define SendInput layout_offline::Input
#define GetAsyncKeyState layout_offline::Key
#define GetCursorPos layout_offline::Cursor
#define GetForegroundWindow layout_offline::Foreground
#define SetForegroundWindow layout_offline::Activate
#define AllowSetForegroundWindow layout_offline::Allow
#define OpenProcess layout_offline::Process
#define ShellExecuteW layout_offline::Execute
#define ShellExecuteExW layout_offline::ExecuteEx
#define SystemParametersInfoW layout_offline::Parameters
