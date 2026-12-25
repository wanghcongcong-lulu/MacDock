#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#ifndef MINIZ_NO_STDIO
#define MINIZ_NO_STDIO
#endif
#include "../third_party/miniz/miniz.h"

namespace miniz_extract {

inline std::wstring DecodeZipEntryName(const char* rawUtf8) {
    if (!rawUtf8 || !rawUtf8[0]) return {};
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rawUtf8, -1, nullptr, 0);
    UINT codePage = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        codePage = CP_ACP;
        flags = 0;
        needed = MultiByteToWideChar(codePage, flags, rawUtf8, -1, nullptr, 0);
    }
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    if (MultiByteToWideChar(codePage, flags, rawUtf8, -1, out.data(), needed) <= 0) return {};
    return out;
}

// 严格防御 Zip-Slip 路径穿越：拒绝绝对路径、盘符、空段、"." / ".." 与非法 Windows 文件名字符
inline bool NormalizeSafeZipRelativePath(const std::wstring& rawEntry, std::wstring& outSafeRel) {
    outSafeRel.clear();
    if (rawEntry.empty()) return false;
    if (rawEntry[0] == L'/' || rawEntry[0] == L'\\') return false;
    if (rawEntry.find(L':') != std::wstring::npos) return false;

    std::wstring norm = rawEntry;
    for (wchar_t& ch : norm) {
        if (ch == L'/') ch = L'\\';
        if (ch < 32 || ch == L'<' || ch == L'>' || ch == L'"' || ch == L'|' || ch == L'?' || ch == L'*') {
            return false;
        }
    }
    while (!norm.empty() && norm.back() == L'\\') norm.pop_back();
    if (norm.empty()) return false;

    size_t pos = 0;
    std::wstring rebuilt;
    while (pos <= norm.size()) {
        const size_t slash = norm.find(L'\\', pos);
        const size_t end = (slash == std::wstring::npos) ? norm.size() : slash;
        if (end > pos) {
            const std::wstring seg = norm.substr(pos, end - pos);
            if (seg == L"." || seg == L"..") return false;
            if (!rebuilt.empty()) rebuilt.push_back(L'\\');
            rebuilt.append(seg);
        }
        if (slash == std::wstring::npos) break;
        pos = slash + 1;
    }
    if (rebuilt.empty()) return false;
    outSafeRel = std::move(rebuilt);
    return true;
}

using ExtractProgressCallback = std::function<void(size_t doneFiles, size_t totalFiles, const std::wstring& relName)>;

// 纯内存同步流式解压 ZIP 归档（零临时 zip 落盘、零外部子进程、抗杀软拦截、逐项 Zip-Slip 防护）
inline bool ExtractZipFromMemory(const void* zipData, size_t zipSize, const std::wstring& destDir,
                                 std::wstring& outError, const ExtractProgressCallback& onProgress = {},
                                 const std::function<bool(const std::filesystem::path&,HANDLE)>& receipt = {}) {
    outError.clear();
    if (!zipData || zipSize < 22) {
        outError = L"内置安装归档数据无效或已截断";
        return false;
    }

    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, zipData, zipSize, 0)) {
        outError = L"解析内置 ZIP 安装归档失败（归档头损坏）";
        return false;
    }
    struct ZipCloser {
        mz_zip_archive* z = nullptr;
        ~ZipCloser() {
            if (z) mz_zip_reader_end(z);
        }
    } closer{&zip};

    const mz_uint numFiles = mz_zip_reader_get_num_files(&zip);
    if (numFiles == 0) {
        outError = L"内置 ZIP 安装归档为空";
        return false;
    }

    std::error_code ec;
    const std::filesystem::path baseDir = std::filesystem::path(destDir).lexically_normal();
    std::filesystem::create_directories(baseDir, ec);
    if (ec) {
        outError = L"无法创建暂存解压目录";
        return false;
    }

    size_t regularFileTotal = 0;
    for (mz_uint i = 0; i < numFiles; ++i) {
        if (!mz_zip_reader_is_file_a_directory(&zip, i)) ++regularFileTotal;
    }

    struct StreamWriteCtx {
        HANDLE hFile = INVALID_HANDLE_VALUE;
        bool writeError = false;
    };
    auto writeCb = [](void* pOpaque, mz_uint64 /*fileOfs*/, const void* pBuf, size_t n) -> size_t {
        auto* ctx = static_cast<StreamWriteCtx*>(pOpaque);
        if (!ctx || ctx->hFile == INVALID_HANDLE_VALUE || ctx->writeError) return 0;
        if (n == 0) return 0;
        const auto* bytes = static_cast<const BYTE*>(pBuf);
        size_t remaining = n;
        while (remaining > 0) {
            const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
            DWORD written = 0;
            if (!WriteFile(ctx->hFile, bytes, chunk, &written, nullptr) || written == 0) {
                ctx->writeError = true;
                return 0;
            }
            bytes += written;
            remaining -= written;
        }
        return n;
    };

    size_t regularFilesDone = 0;
    for (mz_uint i = 0; i < numFiles; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&zip, i, &st)) {
            outError = L"读取 ZIP 条目元数据失败";
            return false;
        }

        const std::wstring decodedName = DecodeZipEntryName(st.m_filename);
        std::wstring safeRel;
        if (!NormalizeSafeZipRelativePath(decodedName, safeRel)) {
            outError = L"检测到非法归档路径，已安全拦截：" + decodedName;
            return false;
        }

        const std::filesystem::path dstPath = (baseDir / safeRel).lexically_normal();
        if (mz_zip_reader_is_file_a_directory(&zip, i)) {
            std::filesystem::create_directories(dstPath, ec);
            if (ec) {
                outError = L"创建安装子目录失败：" + safeRel;
                return false;
            }
            continue;
        }

        std::filesystem::create_directories(dstPath.parent_path(), ec);
        if (ec) {
            outError = L"创建目标父目录失败：" + safeRel;
            return false;
        }

        const std::wstring dstStr = dstPath.wstring();
        HANDLE hFile = CreateFileW(dstStr.c_str(), GENERIC_READ|GENERIC_WRITE|DELETE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            outError = L"无法创建解压文件（请检查磁盘空间或权限）：" + safeRel;
            return false;
        }

        StreamWriteCtx wctx{hFile, false};
        const mz_bool ok = mz_zip_reader_extract_to_callback(&zip, i, writeCb, &wctx, 0);
        if (!ok || wctx.writeError) {
            FILE_DISPOSITION_INFO discard{TRUE};
            SetFileInformationByHandle(hFile,FileDispositionInfo,&discard,sizeof(discard));
            CloseHandle(hFile);
            outError = L"解压文件数据校验或写入失败：" + safeRel;
            return false;
        }

        bool verified=false;
        try {
            verified=!receipt || receipt(dstPath,hFile);
        } catch (...) {
            FILE_DISPOSITION_INFO del{TRUE};
            SetFileInformationByHandle(hFile, FileDispositionInfo, &del, sizeof(del));
            CloseHandle(hFile);
            throw;
        }
        if (!verified) {
            FILE_DISPOSITION_INFO del{TRUE};
            SetFileInformationByHandle(hFile, FileDispositionInfo, &del, sizeof(del));
        }
        CloseHandle(hFile);
        if(!verified || (receipt && !receipt(dstPath,INVALID_HANDLE_VALUE))) {
            DeleteFileW(dstPath.c_str());
            outError=L"无法核实暂存文件：" + safeRel;
            return false;
        }
        ++regularFilesDone;
        if (onProgress && regularFileTotal > 0) {
            onProgress(regularFilesDone, regularFileTotal, dstPath.filename().wstring());
        }
    }

    return true;
}

}  // namespace miniz_extract
