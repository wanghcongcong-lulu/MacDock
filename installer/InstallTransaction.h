#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <array>
#pragma comment(lib, "bcrypt.lib")
#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace install_tx {
namespace fs = std::filesystem;
namespace detail {

// A name alone is not proof that an entry still belongs to this transaction.
// Some legitimate editors preserve size and last-write time. Hash just the
// selected package files through the same non-writable handle that is checked
// before moving/deleting them. No user-profile search or content is logged.
struct Stamp {
    BY_HANDLE_FILE_INFORMATION info{};
    std::array<unsigned char,32> digest{};
    bool present{};
};
struct FileHandle {
    HANDLE value{INVALID_HANDLE_VALUE};
    ~FileHandle(){ if(value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
};

inline bool Describe(HANDLE h, Stamp& stamp) {
    if (!GetFileInformationByHandle(h,&stamp.info) || stamp.info.nNumberOfLinks!=1 ||
        GetFileType(h)!=FILE_TYPE_DISK ||
        (stamp.info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) return false;
    struct Digest {
        BCRYPT_ALG_HANDLE alg{};
        BCRYPT_HASH_HANDLE state{};
        ~Digest() {
            if(state) BCryptDestroyHash(state);
            if(alg) BCryptCloseAlgorithmProvider(alg,0);
        }
    } hash;
    if (BCryptOpenAlgorithmProvider(&hash.alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0 ||
        BCryptCreateHash(hash.alg,&hash.state,nullptr,0,nullptr,0,0)<0) return false;
    unsigned char buf[32768];
    ULONGLONG count=0;
    for (;;) {
        DWORD read=0;
        if (!ReadFile(h,buf,sizeof(buf),&read,nullptr)) return false;
        if (read==0) break;
        if (BCryptHashData(hash.state,buf,read,0)<0) return false;
        count+=read;
    }
    if (count!=((static_cast<ULONGLONG>(stamp.info.nFileSizeHigh)<<32)|stamp.info.nFileSizeLow) ||
        BCryptFinishHash(hash.state,stamp.digest.data(),static_cast<ULONG>(stamp.digest.size()),0)<0) return false;
    stamp.present=true;
    return true;
}
inline bool Same(const Stamp& a,const Stamp& b) {
    const auto& x=a.info;
    const auto& y=b.info;
    return a.present && b.present && a.digest==b.digest && x.dwVolumeSerialNumber==y.dwVolumeSerialNumber &&
           x.nFileIndexHigh==y.nFileIndexHigh && x.nFileIndexLow==y.nFileIndexLow &&
           x.nFileSizeHigh==y.nFileSizeHigh && x.nFileSizeLow==y.nFileSizeLow &&
           CompareFileTime(&x.ftLastWriteTime,&y.ftLastWriteTime)==0;
}
inline bool Missing(DWORD code) {
    return code==ERROR_FILE_NOT_FOUND || code==ERROR_PATH_NOT_FOUND;
}
inline bool PlainParents(const fs::path& file,const fs::path& root) {
    for (auto p=file.parent_path();!p.empty();) {
        const auto attr=GetFileAttributesW(p.c_str());
        if (attr==INVALID_FILE_ATTRIBUTES) {
            if (!Missing(GetLastError())) return false;
        } else if ((attr&FILE_ATTRIBUTE_REPARSE_POINT) || !(attr&FILE_ATTRIBUTE_DIRECTORY)) return false;
        if (p==root) return true;
        auto up=p.parent_path();
        if (up==p) break;
        p=std::move(up);
    }
    return false;
}
inline bool Observe(const fs::path& name,Stamp& stamp) {
    stamp={};
    FileHandle h{CreateFileW(name.c_str(),GENERIC_READ,FILE_SHARE_READ,
                            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
    if (h.value==INVALID_HANDLE_VALUE) return Missing(GetLastError());
    return Describe(h.value,stamp);
}

// Verify and modify the same open file. A later competing writer or a newly
// occupied destination must not be overwritten, even while rolling back.
inline bool MoveOwned(const fs::path& from,const Stamp& expected,const fs::path& to={}) {
    FileHandle h{CreateFileW(from.c_str(),DELETE|GENERIC_READ,FILE_SHARE_READ,
                            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
    if (h.value==INVALID_HANDLE_VALUE) return false;
    Stamp current{};
    if (!Describe(h.value,current) || !Same(expected,current)) {
        SetLastError(ERROR_REVISION_MISMATCH);
        return false;
    }
    if (to.empty()) {
        FILE_DISPOSITION_INFO remove{TRUE};
        return SetFileInformationByHandle(h.value,FileDispositionInfo,&remove,sizeof(remove))!=FALSE;
    }
    const auto& path=to.native();
    if (!to.is_absolute() || path.size()>32767) { SetLastError(ERROR_INVALID_NAME);return false; }
    const auto nameSize=static_cast<DWORD>(path.size()*sizeof(wchar_t));
    std::vector<unsigned char> storage(sizeof(FILE_RENAME_INFO)+nameSize);
    auto* rename=reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists=FALSE;
    rename->RootDirectory=nullptr;
    rename->FileNameLength=nameSize;
    std::copy(path.begin(),path.end(),rename->FileName);
    return SetFileInformationByHandle(h.value,FileRenameInfo,rename,static_cast<DWORD>(storage.size()))!=FALSE;
}
} // namespace detail

// The extraction directory may stop being exclusively ours during an update.
// Keep a closed set of exact files reported by the ZIP reader, not a fresh
// recursive list of whatever now happens to be present at that location.
class StageReceipts {
    fs::path root_;
    std::map<fs::path,detail::Stamp> records_;
    fs::path writing_;
    detail::Stamp produced_{};
public:
    explicit StageReceipts(const fs::path& root):root_(root.lexically_normal()) {}
    // First take the identity and digest on the exclusive ZIP output. After
    // close the final timestamp may change, but a different file or bytes
    // cannot become a trusted receipt in the gap.
    bool CaptureWritten(const fs::path& file,HANDLE handle) {
        if(handle==INVALID_HANDLE_VALUE) return writing_==file && Capture(file);
        if(!writing_.empty() || !root_.is_absolute() || !file.is_absolute() ||
           file!=file.lexically_normal() || !detail::PlainParents(file,root_) ||
           !SetFilePointerEx(handle,LARGE_INTEGER{},nullptr,FILE_BEGIN) ||
           !detail::Describe(handle,produced_)) return false;
        writing_=file;
        return true;
    }
    bool Capture(const fs::path& file) {
        detail::Stamp s{};
        if(!root_.is_absolute() || !file.is_absolute() || file!=file.lexically_normal() ||
           !detail::PlainParents(file,root_) || !detail::Observe(file,s) || !s.present) return false;
        if(!writing_.empty()) {
            produced_.info.ftLastWriteTime=s.info.ftLastWriteTime;
            if(writing_!=file || !detail::Same(produced_,s)) return false;
            writing_.clear();
        }
        return records_.emplace(file,s).second;
    }
    size_t size() const noexcept {return records_.size();}
    bool Matches(const fs::path& file,const detail::Stamp& actual) const {
        auto found=records_.find(file);
        return found!=records_.end() && detail::Same(found->second,actual);
    }
    bool Cleanup() const {
        bool clean=true;
        for(const auto& [file,stamp]:records_) {
            if (!detail::PlainParents(file,root_)) {clean=false;continue;}
            if (!detail::MoveOwned(file,stamp) && !detail::Missing(GetLastError())) clean=false;
            // RemoveDirectory cannot delete any individual file. Another
            // sibling may still use a directory; the last one will retry.
            for(auto dir=file.parent_path();!dir.empty() && dir!=root_;) {
                if(!detail::PlainParents(dir/L".",root_)) {clean=false;break;}
                RemoveDirectoryW(dir.c_str());
                auto parent=dir.parent_path();
                if(parent==dir) break;
                dir=std::move(parent);
            }
        }
        if (!detail::PlainParents(root_/L".",root_)) return false;
        if (!RemoveDirectoryW(root_.c_str()) && !detail::Missing(GetLastError())) clean=false;
        return clean;
    }
};

// 同卷、逐文件替换。校验完成之前旧文件始终在原处或本次新建的回滚目录。
inline bool Deploy(const fs::path& stage, const fs::path& target, const fs::path& backup,
                   std::wstring& error, const std::function<bool()>& verify,
                   const std::function<void(size_t, size_t)>& progress = {},
                   const StageReceipts* extracted = nullptr,
                   const std::map<fs::path,detail::Stamp>* priorComponents = nullptr) {
    struct File {
        fs::path from, to, saved;
        detail::Stamp candidate{},original{};
        bool backed=false,placed=false;
    };
    error.clear();
    std::vector<File> files;
    size_t priorChecked=0;
    std::error_code ec;
    if (!stage.is_absolute() || !target.is_absolute() || !backup.is_absolute() ||
        stage==target || stage==backup || target==backup) {
        error=L"安装目录与暂存目录未隔离。";
        return false;
    }
    for (fs::recursive_directory_iterator i(stage, ec), end; !ec && i != end; i.increment(ec)) {
        const auto attr=GetFileAttributesW(i->path().c_str());
        if (attr==INVALID_FILE_ATTRIBUTES || (attr&FILE_ATTRIBUTE_REPARSE_POINT)) {
            error=L"安装组件路径不可用。"; return false;
        }
        if (attr&FILE_ATTRIBUTE_DIRECTORY) continue;
        const auto rel=i->path().lexically_relative(stage);
        File f{i->path(),target/rel,backup/rel};
        if (!detail::PlainParents(f.from,stage) || !detail::PlainParents(f.to,target) ||
            !detail::Observe(f.from,f.candidate) || !f.candidate.present ||
            (extracted && !extracted->Matches(f.from,f.candidate)) || !detail::Observe(f.to,f.original)) {
            error=L"安装位置存在同名目录、重定向或不可用文件。\n"+f.to.wstring();
            return false;
        }
        // A cooperative close can take seconds. Do not adopt an intervening
        // installer, a newly created path or a replacement PE as our baseline.
        if (priorComponents) {
            auto old=priorComponents->find(f.to);
            if (old!=priorComponents->end()) {
                if (old->second.present!=f.original.present ||
                    (f.original.present && !detail::Same(old->second,f.original))) {
                    error=L"等待关闭期间程序组件发生变化，未替换程序文件。请核对版本后重试。";
                    return false;
                }
                ++priorChecked;
            }
        }
        files.push_back(std::move(f));
    }
    if (ec || files.empty() || (extracted && extracted->size()!=files.size())) { error=L"安装文件不完整，请重新获取安装包。";return false; }
    if (priorComponents && priorChecked!=priorComponents->size()) {
        error=L"安装包与已核对的程序组件路径不一致，未替换程序文件。";
        return false;
    }
    std::sort(files.begin(),files.end(),[](const File& a,const File& b){return a.to<b.to;});
    if (!fs::create_directory(backup,ec)) {
        error=L"无法建立升级备份。若有上次中断的备份，请先核对并恢复，勿直接删除。\n"+backup.wstring();
        return false;
    }
    auto removeEmptyFolders=[&]() {
        for (const auto& f:files) {
            for (auto p=f.saved.parent_path();!p.empty() && p!=backup;) {
                if(!detail::PlainParents(p/L".",backup)) break;
                RemoveDirectoryW(p.c_str()); // never deletes normal files
                auto up=p.parent_path();
                if(up==p) break;
                p=std::move(up);
            }
        }
        if(detail::PlainParents(backup/L".",backup)) RemoveDirectoryW(backup.c_str());
    };
    auto revert=[&]() {
        bool restored=true;
        for (auto i=files.rbegin();i!=files.rend();++i) {
            if (!i->placed && !i->backed) continue;
            if (!detail::PlainParents(i->to,target) ||
                (i->placed && !detail::MoveOwned(i->to,i->candidate))) {
                restored=false;
                continue;
            }
            if (i->backed && (!detail::PlainParents(i->saved,backup) ||
                !detail::MoveOwned(i->saved,i->original,i->to))) restored=false;
        }
        if (restored) {
            removeEmptyFolders();
            error+=L"\n本次文件更改已撤销。";
        } else {
            error+=L"\n部分文件已被占用或另行修改，未覆盖。请先保留并核对原备份：\n"+backup.wstring();
        }
        return false;
    };
    try {
        size_t done=0;
        for (auto& f:files) {
            if (!detail::PlainParents(f.from,stage) || !detail::PlainParents(f.to,target) || !detail::PlainParents(f.saved,backup)) {
                error=L"安装目录已变化。"; return revert();
            }
            fs::create_directories(f.to.parent_path(),ec);
            if (!ec && f.original.present) {
                fs::create_directories(f.saved.parent_path(),ec);
                if (!ec) {
                    f.backed=detail::MoveOwned(f.to,f.original,f.saved);
                    if (!f.backed) ec=std::error_code(GetLastError(),std::system_category());
                }
            }
            if (ec || !detail::MoveOwned(f.from,f.candidate,f.to)) {
                const auto code=ec?static_cast<DWORD>(ec.value()):GetLastError();
                error=L"文件已变动或无法替换，请关闭占用程序并核对权限。\n"+f.to.wstring()+
                      L"\n错误码 "+std::to_wstring(code);
                return revert();
            }
            f.placed=true;
            ++done;
            if (progress) progress(done,files.size());
        }
        if (!verify()) {error=L"新版组件校验失败。"; return revert();}
        for(const auto& f:files){
            detail::Stamp stamp{};
            if (!detail::PlainParents(f.to,target) || !detail::Observe(f.to,stamp) ||
                !detail::Same(f.candidate,stamp)) {
                error=L"已部署的组件在校验期间发生变化。";return revert();
            }
        }
    } catch (...) {
        error=L"部署组件时发生异常。";
        return revert();
    }
    // Never recursively remove a backup tree: a new or changed file might
    // belong to somebody else. Surface leftovers to the setup coordinator.
    bool tidy=true;
    for(const auto& f:files)
        if(f.backed && (!detail::PlainParents(f.saved,backup) || !detail::MoveOwned(f.saved,f.original))) tidy=false;
    removeEmptyFolders();
    if (!tidy || fs::exists(backup,ec) || ec)
        error=L"程序文件已更新，部分备份被保留，请核对后再做后续升级。\n"+backup.wstring();
    return true;
}
} // namespace install_tx
