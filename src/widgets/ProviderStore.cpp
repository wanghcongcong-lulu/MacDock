#include "pch.h"

#include "widgets/ProviderStore.h"

#include <algorithm>
#include <cwchar>

using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValueType;

namespace widget_providers {
namespace {

bool Utf8ToWide(std::string_view utf8, std::wstring* out) {
    out->clear();
    if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xEF &&
        static_cast<unsigned char>(utf8[1]) == 0xBB && static_cast<unsigned char>(utf8[2]) == 0xBF) {
        utf8.remove_prefix(3);
    }
    if (utf8.empty()) return true;
    if (utf8.size() > static_cast<std::size_t>(INT_MAX)) return false;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                                      nullptr, 0);
    if (n <= 0) return false;
    out->resize(static_cast<std::size_t>(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                               out->data(), n) == n;
}

bool ParseRoot(std::string_view utf8, std::size_t maxBytes, JsonObject* root) {
    if (utf8.size() > maxBytes) return false;
    std::wstring wide;
    if (!Utf8ToWide(utf8, &wide)) return false;
    JsonObject parsed{nullptr};
    if (!JsonObject::TryParse(winrt::hstring(wide), parsed) || parsed == nullptr) return false;
    *root = parsed;
    return true;
}

// 控制字符替换为空格（保留换行），按 UTF-16 单元截断且不切断代理对
std::wstring CleanText(std::wstring s, std::size_t maxChars = kMaxTextChars) {
    for (auto& c : s) {
        if (c < 0x20 && c != L'\n') c = L' ';
    }
    if (s.size() > maxChars) {
        s.resize(maxChars);
        if (!s.empty() && s.back() >= 0xD800 && s.back() <= 0xDBFF) s.pop_back();
    }
    return s;
}

std::wstring GetText(const JsonObject& o, const wchar_t* key, std::size_t maxChars = kMaxTextChars) {
    if (!o.HasKey(key)) return L"";
    const auto v = o.Lookup(key);
    if (v.ValueType() == JsonValueType::String) return CleanText(std::wstring(v.GetString()), maxChars);
    if (v.ValueType() == JsonValueType::Number) {
        wchar_t buf[64] = {};
        swprintf_s(buf, L"%g", v.GetNumber());
        return buf;
    }
    return L"";
}

bool IsRegularFileNoReparse(const std::wstring& path, bool wantDirectory) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return false;
    const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return isDir == wantDirectory;
}

bool ReadFileLimited(const std::wstring& path, std::size_t maxBytes, std::string* out) {
    out->clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(h, &size) && size.QuadPart >= 0 && static_cast<unsigned long long>(size.QuadPart) <= maxBytes) {
        out->resize(static_cast<std::size_t>(size.QuadPart));
        DWORD total = 0;
        ok = true;
        while (total < out->size()) {
            DWORD got = 0;
            if (!ReadFile(h, out->data() + total, static_cast<DWORD>(out->size() - total), &got, nullptr) || got == 0) {
                ok = false;
                break;
            }
            total += got;
        }
    }
    CloseHandle(h);
    if (!ok) out->clear();
    return ok;
}

unsigned long long FileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return ~0ull;
    return (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

bool HasImageExtension(const std::wstring& path) {
    const auto dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = path.substr(dot);
    for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg";
}

bool ReadFilePrefix(const std::wstring& path, std::size_t maxBytes, std::string* out) {
    out->clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out->resize(maxBytes);
    DWORD total = 0;
    bool ok = true;
    while (total < out->size()) {
        DWORD got = 0;
        if (!ReadFile(h, out->data() + total, static_cast<DWORD>(out->size() - total), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        total += got;
    }
    CloseHandle(h);
    out->resize(ok ? total : 0);
    return ok;
}

bool ImageWithinPixelLimit(const std::wstring& path) {
    std::string head;
    if (!ReadFilePrefix(path, kMaxImageHeaderScanBytes, &head)) return false;
    std::uint32_t w = 0, h = 0;
    return ImageHeaderSize(head, &w, &h) && w <= kMaxImageSidePx && h <= kMaxImageSidePx;
}

void Fail(std::wstring* error, const wchar_t* msg) {
    if (error) *error = msg;
}

}  // namespace

bool IsSafeRelativePath(std::wstring_view relative) {
    if (relative.empty() || relative.size() > kMaxPathChars) return false;
    if (relative.front() == L'/' || relative.front() == L'\\') return false;
    std::size_t start = 0;
    while (start <= relative.size()) {
        const std::size_t end = relative.find_first_of(L"/\\", start);
        const std::wstring_view seg =
            relative.substr(start, (end == std::wstring_view::npos ? relative.size() : end) - start);
        // 每段都必须是安全令牌：天然排除空段、"."/".."、冒号/盘符、通配符与设备名
        if (!widget_gallery::SafeToken(seg)) return false;
        if (end == std::wstring_view::npos) break;
        start = end + 1;
    }
    return true;
}

bool ResolveInside(const std::wstring& baseDir, std::wstring_view relative, std::wstring* outAbs) {
    if (!IsSafeRelativePath(relative)) return false;
    if (!IsRegularFileNoReparse(baseDir, true)) return false;
    // 逐段检查：中间段必须是普通目录、末段必须是普通文件，任何一段是重解析点（链接/联接）都拒绝
    std::wstring cur = baseDir;
    std::size_t start = 0;
    while (true) {
        const std::size_t end = relative.find_first_of(L"/\\", start);
        const bool last = (end == std::wstring_view::npos);
        cur += L'\\';
        cur += relative.substr(start, (last ? relative.size() : end) - start);
        if (!IsRegularFileNoReparse(cur, !last)) return false;
        if (last) break;
        start = end + 1;
    }
    wchar_t fullBase[MAX_PATH * 2] = {};
    wchar_t fullPath[MAX_PATH * 2] = {};
    const DWORD nb = GetFullPathNameW(baseDir.c_str(), static_cast<DWORD>(std::size(fullBase)), fullBase, nullptr);
    const DWORD np = GetFullPathNameW(cur.c_str(), static_cast<DWORD>(std::size(fullPath)), fullPath, nullptr);
    if (nb == 0 || np == 0 || nb >= std::size(fullBase) || np >= std::size(fullPath)) return false;
    std::wstring base(fullBase);
    if (!base.empty() && base.back() != L'\\') base += L'\\';
    const std::wstring full(fullPath);
    if (full.size() <= base.size() || _wcsnicmp(full.c_str(), base.c_str(), base.size()) != 0) return false;
    *outAbs = full;
    return true;
}

bool ParseManifest(std::wstring_view dirName, std::string_view utf8Json, ProviderManifest* out, std::wstring* error) {
    try {
        JsonObject root{nullptr};
        if (!ParseRoot(utf8Json, kMaxManifestBytes, &root)) return Fail(error, L"清单不是有效 JSON 或超过大小限制"), false;
        if (!root.HasKey(L"protocol") || root.Lookup(L"protocol").ValueType() != JsonValueType::Number ||
            root.Lookup(L"protocol").GetNumber() != static_cast<double>(kProtocolVersion)) {
            return Fail(error, L"不支持的协议版本"), false;
        }
        ProviderManifest m;
        m.providerId = GetText(root, L"providerId", 64);
        if (!widget_gallery::SafeToken(m.providerId) || m.providerId != dirName) {
            return Fail(error, L"providerId 非法或与目录名不一致"), false;
        }
        if (_wcsicmp(m.providerId.c_str(), L"macdock") == 0) return Fail(error, L"macdock 为内置保留命名空间"), false;
        m.appName = GetText(root, L"appName", 40);
        if (m.appName.empty()) m.appName = m.providerId;

        if (root.HasKey(L"widgets") && root.Lookup(L"widgets").ValueType() == JsonValueType::Array) {
            for (const auto& elem : root.Lookup(L"widgets").GetArray()) {
                if (m.widgets.size() >= kMaxWidgetsPerProvider) break;
                if (elem.ValueType() != JsonValueType::Object) continue;
                const JsonObject w = elem.GetObject();
                ProviderWidget pw;
                pw.id = GetText(w, L"id", 64);
                if (!widget_gallery::SafeToken(pw.id)) continue;
                const bool duplicate = std::any_of(m.widgets.begin(), m.widgets.end(),
                                                   [&](const ProviderWidget& e) { return e.id == pw.id; });
                if (duplicate) continue;
                pw.templateKind = GetText(w, L"template", 16);
                if (pw.templateKind != L"summary" && pw.templateKind != L"list") continue;
                pw.dataFile = GetText(w, L"data", kMaxPathChars + 1);
                if (!IsSafeRelativePath(pw.dataFile)) continue;
                pw.name = GetText(w, L"name", 40);
                if (pw.name.empty()) pw.name = pw.id;
                if (w.HasKey(L"sizes") && w.Lookup(L"sizes").ValueType() == JsonValueType::Array) {
                    for (const auto& s : w.Lookup(L"sizes").GetArray()) {
                        if (s.ValueType() != JsonValueType::String) continue;
                        widget_gallery::WidgetSize size = widget_gallery::Small;
                        if (!widget_gallery::ParseSizeToken(std::wstring(s.GetString()), &size)) continue;
                        if (std::find(pw.sizes.begin(), pw.sizes.end(), size) == pw.sizes.end()) pw.sizes.push_back(size);
                    }
                }
                if (pw.sizes.empty()) continue;
                std::sort(pw.sizes.begin(), pw.sizes.end());
                m.widgets.push_back(std::move(pw));
            }
        }
        if (m.widgets.empty()) return Fail(error, L"清单中没有可用组件"), false;
        *out = std::move(m);
        return true;
    } catch (...) {
        return Fail(error, L"清单解析异常"), false;
    }
}

bool ParseCardData(std::string_view utf8Json, CardData* out, std::wstring* error) {
    try {
        JsonObject root{nullptr};
        if (!ParseRoot(utf8Json, kMaxDataBytes, &root)) return Fail(error, L"数据不是有效 JSON 或超过大小限制"), false;
        CardData d;
        d.title = GetText(root, L"title");
        d.subtitle = GetText(root, L"subtitle");
        d.value = GetText(root, L"value", 32);
        d.caption = GetText(root, L"caption");
        d.image = GetText(root, L"image", kMaxPathChars + 1);
        if (root.HasKey(L"items") && root.Lookup(L"items").ValueType() == JsonValueType::Array) {
            for (const auto& elem : root.Lookup(L"items").GetArray()) {
                if (d.items.size() >= kMaxListItems) break;
                if (elem.ValueType() != JsonValueType::Object) continue;
                const JsonObject it = elem.GetObject();
                CardItem item{GetText(it, L"label", 60), GetText(it, L"value", 32)};
                if (item.label.empty() && item.value.empty()) continue;
                d.items.push_back(std::move(item));
            }
        }
        *out = std::move(d);
        return true;
    } catch (...) {
        return Fail(error, L"数据解析异常"), false;
    }
}

std::wstring DefaultProvidersRoot() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    return std::wstring(buf) + L"\\MacDock\\WidgetProviders";
}

ProviderStore::ProviderStore(std::wstring root) : m_root(std::move(root)) {
    while (!m_root.empty() && (m_root.back() == L'\\' || m_root.back() == L'/')) m_root.pop_back();
}

bool ProviderStore::LoadManifest(const std::wstring& providerId, ProviderManifest* out) const {
    if (m_root.empty() || !widget_gallery::SafeToken(providerId)) return false;
    const std::wstring dir = m_root + L"\\" + providerId;
    std::wstring manifestPath;
    if (!ResolveInside(dir, L"manifest.json", &manifestPath)) return false;
    std::string bytes;
    if (!ReadFileLimited(manifestPath, kMaxManifestBytes, &bytes)) return false;
    std::wstring err;
    return ParseManifest(providerId, bytes, out, &err);
}

std::vector<ProviderManifest> ProviderStore::Scan() const {
    std::vector<ProviderManifest> found;
    if (m_root.empty()) return found;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW((m_root + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories,
                                nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return found;
    constexpr std::size_t kMaxProviders = 64;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        const std::wstring name(fd.cFileName);
        if (!widget_gallery::SafeToken(name)) continue;
        ProviderManifest m;
        if (LoadManifest(name, &m)) found.push_back(std::move(m));
    } while (found.size() < kMaxProviders && FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(found.begin(), found.end(),
              [](const ProviderManifest& a, const ProviderManifest& b) { return a.providerId < b.providerId; });
    return found;
}

bool ImageHeaderSize(std::string_view bytes, std::uint32_t* width, std::uint32_t* height) {
    const auto u8 = [&](std::size_t i) { return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])); };
    const auto be16 = [&](std::size_t i) { return (u8(i) << 8) | u8(i + 1); };
    const auto be32 = [&](std::size_t i) { return (be16(i) << 16) | be16(i + 2); };
    std::uint32_t w = 0, h = 0;
    static constexpr char kPngSig[] = "\x89PNG\r\n\x1a\n";
    if (bytes.size() >= 8 && bytes.substr(0, 8) == std::string_view(kPngSig, 8)) {
        if (bytes.size() < 24 || bytes.substr(12, 4) != "IHDR") return false;
        w = be32(16);
        h = be32(20);
    } else if (bytes.size() >= 4 && u8(0) == 0xFF && u8(1) == 0xD8) {
        std::size_t i = 2;
        bool found = false;
        while (i + 1 < bytes.size()) {
            if (u8(i) != 0xFF) return false;
            while (i < bytes.size() && u8(i) == 0xFF) ++i;  // 填充字节
            if (i >= bytes.size()) return false;
            const std::uint32_t m = u8(i++);
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) continue;  // 无长度段
            if (m == 0xD9 || m == 0xDA) return false;              // SOF 必须在 SOS/EOI 之前
            if (i + 2 > bytes.size()) return false;
            const std::uint32_t len = be16(i);
            if (len < 2 || i + len > bytes.size()) return false;
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                if (len < 7) return false;
                h = be16(i + 3);
                w = be16(i + 5);
                found = true;
                break;
            }
            i += len;
        }
        if (!found) return false;
    } else {
        return false;
    }
    if (w == 0 || h == 0) return false;
    if (width) *width = w;
    if (height) *height = h;
    return true;
}

bool ProviderStore::ReadCard(const std::wstring& providerId, const std::wstring& widgetId, CardData* out, bool* stale) {
    *stale = false;
    if (!widget_gallery::SafeToken(providerId) || !widget_gallery::SafeToken(widgetId)) return false;
    const std::wstring key = providerId + L"/" + widgetId;
    const std::wstring dir = m_root + L"\\" + providerId;

    auto fallback = [&]() {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_lastGood.find(key);
        if (it == m_lastGood.end()) return false;
        *out = it->second;
        *stale = true;
        return true;
    };

    ProviderManifest m;
    if (!LoadManifest(providerId, &m)) {
        // 目录已不存在 = 已卸载：不再提供快照，由宿主显示可移除的缺失占位；
        // 目录仍在但清单正被改写：沿用最近有效快照
        if (!IsRegularFileNoReparse(dir, true)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastGood.erase(key);
            return false;
        }
        return fallback();
    }
    const auto w = std::find_if(m.widgets.begin(), m.widgets.end(),
                                [&](const ProviderWidget& pw) { return pw.id == widgetId; });
    if (w == m.widgets.end()) return false;

    std::wstring dataPath;
    std::string bytes;
    CardData d;
    std::wstring err;
    if (!ResolveInside(dir, w->dataFile, &dataPath) || !ReadFileLimited(dataPath, kMaxDataBytes, &bytes) ||
        !ParseCardData(bytes, &d, &err)) {
        return fallback();
    }
    if (!d.image.empty()) {
        std::wstring imagePath;
        if (HasImageExtension(d.image) && ResolveInside(dir, d.image, &imagePath) &&
            FileSize(imagePath) <= kMaxImageBytes && ImageWithinPixelLimit(imagePath)) {
            d.imagePath = imagePath;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastGood[key] = d;
    }
    *out = std::move(d);
    return true;
}

}  // namespace widget_providers
