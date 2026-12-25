#pragma once

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

#include <filesystem>
#include <string>

#include "core/Log.h"
#include "core/StringUtil.h"

namespace desktop_file_ops {

inline std::wstring JoinPathSafe(const std::wstring& dir, const std::wstring& leaf) {
    if (dir.empty()) return leaf;
    if (leaf.empty()) return dir;
    if (dir.back() == L'\\' || dir.back() == L'/') {
        return dir + leaf;
    }
    return dir + L"\\" + leaf;
}

inline std::wstring ToExtendedWin32Path(const std::wstring& path) {
    if (path.size() < 240) return path;
    if (path.rfind(L"\\\\?\\", 0) == 0) return path;
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
        return L"\\\\?\\UNC\\" + path.substr(2);
    }
    if (path.size() >= 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) {
        std::wstring norm = path;
        for (auto& ch : norm) {
            if (ch == L'/') ch = L'\\';
        }
        return L"\\\\?\\" + norm;
    }
    return path;
}

inline bool PathExistsAny(const std::wstring& p) {
    if (p.empty()) return false;
    const std::wstring ext = ToExtendedWin32Path(p);
    return GetFileAttributesW(ext.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline std::wstring NormalizePathForCompare(const std::wstring& p) {
    std::wstring s = p;
    for (auto& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return Str::ToLower(s);
}

inline bool IsSameOrSubPath(const std::wstring& ancestor, const std::wstring& candidate) {
    const std::wstring a = NormalizePathForCompare(ancestor);
    const std::wstring c = NormalizePathForCompare(candidate);
    if (a.empty() || c.empty()) return false;
    if (a == c) return true;
    return c.size() > a.size() && c.compare(0, a.size(), a) == 0 &&
           (a.back() == L'\\' || c[a.size()] == L'\\');
}

// 递归检查目录树中是否包含任意 NTFS Junction / 符号链接（重解析点），防止跨卷 copy 把外部挂载目录整棵深拷贝进来
inline bool DirectoryTreeContainsReparsePoint(const std::wstring& rootDir, int depth = 0) {
    if (depth > 32) return true;  // 过深目录保守拦截
    const std::wstring pattern = ToExtendedWin32Path(JoinPathSafe(rootDir, L"*"));
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_FILE_NOT_FOUND;
    bool found = false;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            found = true;
            break;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (DirectoryTreeContainsReparsePoint(JoinPathSafe(rootDir, fd.cFileName), depth + 1)) {
                found = true;
                break;
            }
        }
    } while (FindNextFileW(hFind, &fd));
    if (!found && GetLastError() != ERROR_NO_MORE_FILES) found = true;
    FindClose(hFind);
    return found;
}

// 跨卷回退逐项移动。只删除确认已空的源目录，遇到中断保留两端，禁止递归删除任何一端。
inline bool MoveDirectoryEntries(const std::wstring& src, const std::wstring& dst, unsigned depth = 0) {
    if (depth > 32 || IsSameOrSubPath(src, dst)) return false;
    const auto srcPath = ToExtendedWin32Path(src);
    const auto dstPath = ToExtendedWin32Path(dst);
    const DWORD attrs = GetFileAttributesW(srcPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !CreateDirectoryW(dstPath.c_str(), nullptr)) return false;

    const auto pattern = ToExtendedWin32Path(JoinPathSafe(src, L"*"));
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    bool ok = true;
    if (find == INVALID_HANDLE_VALUE) {
        ok = GetLastError() == ERROR_FILE_NOT_FOUND;
    } else {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            const auto from = JoinPathSafe(src, fd.cFileName);
            const auto to = JoinPathSafe(dst, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                ok = false;
            } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ok = MoveDirectoryEntries(from, to, depth + 1);
            } else {
                ok = MoveFileExW(ToExtendedWin32Path(from).c_str(), ToExtendedWin32Path(to).c_str(),
                                 MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH) && !PathExistsAny(from);
            }
            if (!ok) break;
        } while (FindNextFileW(find, &fd));
        if (ok && GetLastError() != ERROR_NO_MORE_FILES) ok = false;
        FindClose(find);
    }
    if (ok) {
        const DWORD srcAttrs = GetFileAttributesW(srcPath.c_str());
        if (srcAttrs != INVALID_FILE_ATTRIBUTES && (srcAttrs & FILE_ATTRIBUTE_READONLY)) {
            SetFileAttributesW(srcPath.c_str(), srcAttrs & ~FILE_ATTRIBUTE_READONLY);
        }
        if (RemoveDirectoryW(srcPath.c_str())) return true;
        if (srcAttrs != INVALID_FILE_ATTRIBUTES && (srcAttrs & FILE_ATTRIBUTE_READONLY)) {
            SetFileAttributesW(srcPath.c_str(), srcAttrs);
        }
    }
    RemoveDirectoryW(dstPath.c_str());  // 仅能移除空目录
    return false;
}

// 优先通过原生 Windows Shell IFileOperation::MoveItem 完成跨卷目录无损移动（内置只读/权限/原子语义）
inline bool TryShellMoveItem(const std::wstring& src, const std::wstring& dst) {
    const std::filesystem::path dstPath(dst);
    const std::wstring dstParent = dstPath.parent_path().wstring();
    const std::wstring dstLeaf = dstPath.filename().wstring();
    if (dstParent.empty() || dstLeaf.empty()) return false;

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needUninit = (hrCo == S_OK || hrCo == S_FALSE);

    bool ok = false;
    {
        winrt::com_ptr<IFileOperation> op;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(op.put()))) && op) {
            op->SetOperationFlags(FOF_NO_UI | FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_NOCONFIRMMKDIR);
            winrt::com_ptr<IShellItem> srcItem;
            winrt::com_ptr<IShellItem> dstFolderItem;
            if (SUCCEEDED(SHCreateItemFromParsingName(src.c_str(), nullptr, IID_PPV_ARGS(srcItem.put()))) &&
                SUCCEEDED(
                    SHCreateItemFromParsingName(dstParent.c_str(), nullptr, IID_PPV_ARGS(dstFolderItem.put()))) &&
                srcItem && dstFolderItem) {
                if (SUCCEEDED(op->MoveItem(srcItem.get(), dstFolderItem.get(), dstLeaf.c_str(), nullptr))) {
                    const HRESULT hrPerf = op->PerformOperations();
                    BOOL anyAborted = FALSE;
                    op->GetAnyOperationsAborted(&anyAborted);
                    if (SUCCEEDED(hrPerf) && !anyAborted && PathExistsAny(dst) && !PathExistsAny(src)) {
                        ok = true;
                    }
                }
            }
        }
    }

    if (needUninit) CoUninitialize();
    return ok;
}

// P0-6 统一无损安全移动（收纳盒 + 桌面文档小组件共用）：
// 1. 严格防御自身/子目录递归、目标已存在覆盖、\\?\ 长路径；
// 2. 符号链接/联接仅允许同卷原子重命名，跨卷目录递归检测子目录 NTFS Junction，含嵌套联接点一律拒绝防深拷贝外部盘；
// 3. 跨卷目录优先走 Windows Shell。部分失败时保留已移动内容，绝不回删目标树。
inline bool MovePathSafe(const std::wstring& src, const std::wstring& dst) {
    if (src.empty() || dst.empty()) return false;
    const std::wstring extSrc = ToExtendedWin32Path(src);
    const std::wstring extDst = ToExtendedWin32Path(dst);

    const DWORD srcAttr = GetFileAttributesW(extSrc.c_str());
    if (srcAttr == INVALID_FILE_ATTRIBUTES) return false;
    if (IsSameOrSubPath(src, dst)) return false;
    if (PathExistsAny(dst)) return false;

    const bool isDir = (srcAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isReparsePoint = (srcAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    if (isReparsePoint) {
        return MoveFileExW(extSrc.c_str(), extDst.c_str(), 0) != FALSE;
    }

    const DWORD moveFlags = isDir ? 0u : (MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH);
    if (MoveFileExW(extSrc.c_str(), extDst.c_str(), moveFlags)) {
        // MOVEFILE_COPY_ALLOWED 在复制成功但源未删除时也可能返回成功。
        return !PathExistsAny(src);
    }

    const DWORD err = GetLastError();
    if (!isDir || err != ERROR_NOT_SAME_DEVICE) {
        return false;
    }

    // 跨卷目录：先递归检查是否存在嵌套 NTFS Junction/符号链接，存在则拒绝跨卷复制防外部目录被深拷贝
    if (DirectoryTreeContainsReparsePoint(src)) {
        LOG(L"MovePathSafe: blocked cross-volume move with a nested junction or reparse point");
        return false;
    }

    if (PathExistsAny(dst)) return false;

    // 优先交由 Windows Shell IFileOperation 原生跨卷移动
    if (src.size() < 240 && dst.size() < 240 && TryShellMoveItem(src, dst)) {
        return true;
    }
    if (PathExistsAny(dst) || !PathExistsAny(src)) {
        LOG(L"MovePathSafe: partial shell move, retaining both locations.");
        return false;
    }
    return MoveDirectoryEntries(src, dst);
}

// 统一过滤收纳盒扫描与定时轮询中的隐藏/系统/Office临时锁文件，杜绝 2.2s 轮询与显示列表不对称导致的无限空转重绘
inline bool ShouldSkipBoxEntryName(const wchar_t* fileName, DWORD attrs, const wchar_t* markerName = L".macdock_box") {
    if (!fileName || !fileName[0]) return true;
    if (wcscmp(fileName, L".") == 0 || wcscmp(fileName, L"..") == 0) return true;
    if (_wcsicmp(fileName, L"desktop.ini") == 0 || _wcsicmp(fileName, L"thumbs.db") == 0) return true;
    if (markerName && _wcsicmp(fileName, markerName) == 0) return true;
    if (wcsncmp(fileName, L"~$", 2) == 0) return true;  // Office 临时锁文件
    if ((attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) return true;
    return false;
}

}  // namespace desktop_file_ops
