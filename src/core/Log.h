#pragma once

#include <string>

namespace Log {
void Init(const std::wstring& directory);
void Write(const wchar_t* format, ...);
void Shutdown();
}  // namespace Log

#define LOG(...) ::Log::Write(__VA_ARGS__)
