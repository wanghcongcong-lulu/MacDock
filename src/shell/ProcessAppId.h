#pragma once
#include <windows.h>
#include <appmodel.h>
#include <string>
#include "shell/AppResolver.h"

namespace process_app_id {
// 由打包应用启动的独立桌面程序可能继承宿主的包身份。只有已确认宿主位于
// WindowsApps、实际 EXE 在包外时才忽略它。查不到包路径时保留原有行为。
inline bool InheritedFromHost(const std::wstring& exeLower, const std::wstring& packageRootLower) {
    if (packageRootLower.find(L"\\windowsapps\\") == std::wstring::npos ||
        !AppResolver::UseDesktopPath(exeLower, L"")) return false;
    return exeLower.compare(0, packageRootLower.size(), packageRootLower) != 0 ||
           (exeLower.size() > packageRootLower.size() && exeLower[packageRootLower.size()] != L'\\');
}

inline std::wstring Read(HANDLE process, const std::wstring& exeLower) {
    UINT32 size = 0;
    if (GetApplicationUserModelId(process, &size, nullptr) != ERROR_INSUFFICIENT_BUFFER || size < 2) return {};
    std::wstring id(size, L'\0');
    if (GetApplicationUserModelId(process, &size, id.data()) != ERROR_SUCCESS) return {};
    while (!id.empty() && !id.back()) id.pop_back();
    if (id.find(L'!') == std::wstring::npos || !AppResolver::UseDesktopPath(exeLower, L"")) return id;
    wchar_t fullName[PACKAGE_FULL_NAME_MAX_LENGTH + 1]{};
    size = ARRAYSIZE(fullName);
    if (GetPackageFullName(process, &size, fullName) != ERROR_SUCCESS) return id;
    wchar_t root[MAX_PATH * 2]{};
    size = ARRAYSIZE(root);
    if (GetPackagePathByFullName(fullName, &size, root) == ERROR_SUCCESS &&
        InheritedFromHost(exeLower, AppResolver::NormalizeLower(root))) return {};
    return id;
}
}  // namespace process_app_id
