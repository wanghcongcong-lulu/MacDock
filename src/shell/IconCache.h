#pragma once

#include <string>

#include "shell/IconExtractor.h"

namespace IconCache {

// A background extractor can outlive the UI owner. Bind its directory snapshot
// only for this scope; never change the cache selected on the UI thread.
std::wstring CaptureDirectory();
class ScopedDirectory {
public:
    explicit ScopedDirectory(const std::wstring& dir);
    ScopedDirectory(std::wstring&&) = delete;
    ScopedDirectory(const ScopedDirectory&) = delete;
    ScopedDirectory& operator=(const ScopedDirectory&) = delete;
    ~ScopedDirectory();
private:
    const std::wstring* previous_;
};

// 初始化磁盘缓存目录（通常为 %LOCALAPPDATA%\MacDock\cache）。
void Init(const std::wstring& cacheDir);

// 按键查询磁盘 PNG 缓存（返回预乘 BGRA IconBitmap；未命中返回空）。
IconBitmap Load(const std::wstring& cacheKey);

// 将预乘 BGRA IconBitmap 编码为透明 PNG 写入本地缓存。
void Save(const std::wstring& cacheKey, const IconBitmap& bmp);

// 基于规范化路径、文件最后修改时间（如适用）与尺寸生成稳定缓存键。
std::wstring MakeKey(const std::wstring& target, int desiredSizePx);

}  // namespace IconCache
