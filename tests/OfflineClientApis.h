#pragma once
#ifndef MACDOCK_INTERNAL_VERIFY
#error The client substitutes must never be compiled into a normal app.
#endif
#include "core/FixtureBoundary.h"

// Fail closed on an unplanned API call, even in a handler reached through
// synchronous window messages. Rendering still uses real private HWNDs.
namespace client_offline {
inline void Deny() noexcept {
    (void)fixture_boundary::BlockExternal();
    SetLastError(ERROR_ACCESS_DENIED);
}
inline BOOL WINAPI Clipboard(HWND) { Deny(); return FALSE; }
inline BOOL WINAPI Clear() { Deny(); return FALSE; }
inline HANDLE WINAPI GetData(UINT) { Deny(); return nullptr; }
inline HANDLE WINAPI SetData(UINT,HANDLE) { Deny(); return nullptr; }
inline DWORD WINAPI Sequence() { Deny(); return 0; }
inline BOOL WINAPI Register(HWND,int,UINT,UINT) { Deny(); return FALSE; }
inline BOOL WINAPI Unregister(HWND,int) { Deny(); return FALSE; }
inline HHOOK WINAPI Hook(int,HOOKPROC,HINSTANCE,DWORD) { Deny(); return nullptr; }
inline UINT WINAPI Input(UINT,LPINPUT,int) { Deny(); return 0; }
inline SHORT WINAPI Key(int) { Deny(); return 0; }
inline BOOL WINAPI Cursor(LPPOINT) { Deny(); return FALSE; }
inline BOOL WINAPI Move(int,int) { Deny(); return FALSE; }
inline BOOL WINAPI Activate(HWND) { Deny(); return FALSE; }
inline HINSTANCE WINAPI Execute(HWND,LPCWSTR,LPCWSTR,LPCWSTR,LPCWSTR,int) {
    Deny(); return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(SE_ERR_ACCESSDENIED));
}
inline BOOL WINAPI ExecuteEx(SHELLEXECUTEINFOW*) { Deny(); return FALSE; }
inline BOOL WINAPI Spawn(LPCWSTR,LPWSTR,LPSECURITY_ATTRIBUTES,LPSECURITY_ATTRIBUTES,BOOL,DWORD,
                         LPVOID,LPCWSTR,LPSTARTUPINFOW,LPPROCESS_INFORMATION) {
    Deny(); return FALSE;
}
inline BOOL WINAPI SpawnAs(HANDLE,LPCWSTR,LPWSTR,LPSECURITY_ATTRIBUTES,LPSECURITY_ATTRIBUTES,BOOL,DWORD,
                           LPVOID,LPCWSTR,LPSTARTUPINFOW,LPPROCESS_INFORMATION) {
    Deny(); return FALSE;
}
inline BOOL WINAPI Tray(DWORD,PNOTIFYICONDATAW) { Deny(); return FALSE; }
inline BOOL WINAPI Raw(PCRAWINPUTDEVICE,UINT,UINT) { Deny(); return FALSE; }
inline HANDLE WINAPI Process(DWORD,BOOL,DWORD) { Deny(); return nullptr; }
inline BOOL WINAPI Account(LPWSTR,LPDWORD) { Deny(); return FALSE; }
inline LSTATUS WINAPI RegRead(HKEY,LPCWSTR,LPCWSTR,DWORD,LPDWORD,PVOID,LPDWORD) {
    Deny(); return ERROR_ACCESS_DENIED;
}
inline LSTATUS WINAPI RegOpen(HKEY,LPCWSTR,DWORD,REGSAM,PHKEY) { Deny(); return ERROR_ACCESS_DENIED; }
inline LSTATUS WINAPI RegWrite(HKEY,LPCWSTR,DWORD,DWORD,const BYTE*,DWORD) { Deny(); return ERROR_ACCESS_DENIED; }
inline LSTATUS WINAPI RegNew(HKEY,LPCWSTR,DWORD,LPWSTR,DWORD,REGSAM,const LPSECURITY_ATTRIBUTES,PHKEY,LPDWORD) {
    Deny(); return ERROR_ACCESS_DENIED;
}
inline LSTATUS WINAPI RegRemove(HKEY,LPCWSTR) { Deny(); return ERROR_ACCESS_DENIED; }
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
    Deny(); return FALSE;
}
} // namespace client_offline
#define OpenClipboard client_offline::Clipboard
#define EmptyClipboard client_offline::Clear
#define GetClipboardData client_offline::GetData
#define SetClipboardData client_offline::SetData
#define AddClipboardFormatListener client_offline::Clipboard
#define GetClipboardSequenceNumber client_offline::Sequence
#define RegisterHotKey client_offline::Register
#define UnregisterHotKey client_offline::Unregister
#define SetWindowsHookExW client_offline::Hook
#define SendInput client_offline::Input
#define GetAsyncKeyState client_offline::Key
#define GetCursorPos client_offline::Cursor
#define SetCursorPos client_offline::Move
#define SetForegroundWindow client_offline::Activate

#define ShellExecuteW client_offline::Execute
#define ShellExecuteExW client_offline::ExecuteEx
#define CreateProcessW client_offline::Spawn
#define CreateProcessAsUserW client_offline::SpawnAs
#define Shell_NotifyIconW client_offline::Tray
#define RegisterRawInputDevices client_offline::Raw
#define RegisterShellHookWindow client_offline::Clipboard
#define OpenProcess client_offline::Process
#define GetUserNameW client_offline::Account
#define RegGetValueW client_offline::RegRead
#define RegOpenKeyExW client_offline::RegOpen
#define RegSetValueExW client_offline::RegWrite
#define RegCreateKeyExW client_offline::RegNew
#define RegDeleteValueW client_offline::RegRemove
#define SystemParametersInfoW client_offline::Parameters
