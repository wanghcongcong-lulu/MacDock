#pragma once
#include <windows.h>
#include <cwchar>
#include <string>

// A window class alone is not an address. This is a local duplicate-click
// hand-off, not a broadcast, an elevation path, or proof of foreground focus.
namespace instance_gate {
struct Handle {
    HANDLE value{};
    ~Handle(){if(value) CloseHandle(value);}
    Handle()=default;
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
};
struct Scope {
    wchar_t mutex[128]{},property[128]{};
    bool Read() {
        wchar_t tag[64]{};
        SetLastError(ERROR_SUCCESS);
        const DWORD n=GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG",tag,ARRAYSIZE(tag));
        const DWORD err=GetLastError();
        if (n>=ARRAYSIZE(tag) || (!n && err!=ERROR_SUCCESS && err!=ERROR_ENVVAR_NOT_FOUND && err!=ERROR_FILE_NOT_FOUND)) return false;
        return swprintf_s(mutex,ARRAYSIZE(mutex),L"Local\\MacDockSingleInstanceMutex%s%s",n?L"_":L"",tag)>0 &&
               swprintf_s(property,ARRAYSIZE(property),L"MacDock.Primary.421%s%s",n?L".":L"",tag)>0;
    }
};
inline HANDLE Marker(DWORD pid) noexcept {
    return reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(pid));
}
inline bool Publish(HWND hwnd) {
    Scope scope;
    return hwnd && scope.Read() && SetPropW(hwnd,scope.property,Marker(GetCurrentProcessId()));
}
inline void Retire(HWND hwnd) {
    Scope scope;
    if (hwnd && scope.Read()) RemovePropW(hwnd,scope.property);
}
inline bool SameUserSession(HANDLE process,DWORD pid) {
    DWORD local{},remote{},bytes{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(),&local) ||
        !ProcessIdToSessionId(pid,&remote) || local!=remote) return false;
    Handle ours,theirs;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&ours.value) ||
        !OpenProcessToken(process,TOKEN_QUERY,&theirs.value)) return false;
    alignas(TOKEN_USER) BYTE a[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};
    alignas(TOKEN_USER) BYTE b[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};
    return GetTokenInformation(ours.value,TokenUser,a,sizeof(a),&bytes) &&
           GetTokenInformation(theirs.value,TokenUser,b,sizeof(b),&bytes) &&
           EqualSid(reinterpret_cast<TOKEN_USER*>(a)->User.Sid,reinterpret_cast<TOKEN_USER*>(b)->User.Sid);
}
inline std::wstring Image(HANDLE process) {
    std::wstring value(32768,L'\0');
    DWORD size=static_cast<DWORD>(value.size());
    if (!QueryFullProcessImageNameW(process,0,value.data(),&size) || !size || size>=value.size()) return {};
    value.resize(size);
    return value;
}
inline bool Bound(const Scope& scope,HWND window,DWORD tid,DWORD pid,HANDLE process) {
    wchar_t cls[64]{};
    DWORD fresh=0;
    return window && tid && pid && process && WaitForSingleObject(process,0)==WAIT_TIMEOUT &&
           GetClassNameW(window,cls,ARRAYSIZE(cls))>0 && wcscmp(cls,L"MacDockInputWindow")==0 &&
           GetPropW(window,scope.property)==Marker(pid) &&
           GetWindowThreadProcessId(window,&fresh)==tid && fresh==pid;
}
inline DWORD WakeConfirmedOwner(const Scope& scope) {
    const auto image=Image(GetCurrentProcess());
    if (image.empty()) return ERROR_ACCESS_DENIED;
    HWND selected=nullptr,previous=nullptr;
    DWORD pid=0,tid=0;
    Handle owner;
    for (unsigned i=0;;++i) {
        if (i>=64) return ERROR_BUSY;
        const auto candidate=FindWindowExW(nullptr,previous,L"MacDockInputWindow",nullptr);
        if (!candidate) break;
        if (candidate==previous) return ERROR_BUSY;
        previous=candidate;
        DWORD found=0;
        const auto thread=GetWindowThreadProcessId(candidate,&found);
        if (!thread || !found || found==GetCurrentProcessId() ||
            GetPropW(candidate,scope.property)!=Marker(found)) continue;
        Handle peer;
        peer.value=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,found);
        if (!peer.value || !SameUserSession(peer.value,found)) continue;
        const auto other=Image(peer.value);
        if (other.empty() || CompareStringOrdinal(image.c_str(),-1,other.c_str(),-1,TRUE)!=CSTR_EQUAL ||
            !Bound(scope,candidate,thread,found,peer.value)) continue;
        if (selected) return ERROR_BUSY;
        selected=candidate;pid=found;tid=thread;
        owner.value=peer.value;peer.value=nullptr;
    }
    if (!selected) return ERROR_NOT_READY;
    const auto signal=RegisterWindowMessageW(L"MacDock_SecondInstanceWake");
    if (!signal || !Bound(scope,selected,tid,pid,owner.value)) return ERROR_NOT_READY;
    SetLastError(ERROR_SUCCESS);
    if (PostMessageW(selected,signal,0,0)) return ERROR_SUCCESS; // delivered to queue only
    const auto error=GetLastError();
    return error ? error : ERROR_NOT_READY;
}
inline DWORD Enter(bool upgrade,HANDLE& primary) {
    primary=nullptr;
    Scope scope;
    if (!scope.Read()) return ERROR_INVALID_PARAMETER;
    for (unsigned attempt=0;;++attempt) {
        SetLastError(ERROR_SUCCESS);
        const auto h=CreateMutexW(nullptr,TRUE,scope.mutex);
        const DWORD error=GetLastError();
        if (!h) return error ? error : ERROR_ACCESS_DENIED;
        if (error!=ERROR_ALREADY_EXISTS) {
            primary=h;
            return ERROR_SUCCESS;
        }
        Handle existing; existing.value=h;
        if (!upgrade) return WakeConfirmedOwner(scope);
        // An installer must not activate settings of an unrelated or old
        // running instance. Release our reference before re-checking.
        if (attempt>=30) return ERROR_ALREADY_EXISTS;
        CloseHandle(existing.value);
        existing.value=nullptr;
        Sleep(100);
    }
}
} // namespace instance_gate
