#include "pch.h"
#include "core/FixtureBoundary.h"

#include <bcrypt.h>
#include <wincrypt.h>
#include <winhttp.h>

#include "app/Config.h"
#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/BugReportService.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "winhttp.lib")

namespace {

using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::JsonValueType;

constexpr wchar_t kBugsApiHost[] = L"macdock-bugs.macdock-cc.workers.dev";
constexpr wchar_t kAdminKeyFileName[] = L"admin_bug_token.dpapi";
constexpr wchar_t kLastSeenSeqFileName[] = L"admin_bug_seq.txt";
constexpr wchar_t kReporterIdFileName[] = L"reporter_id.txt";
constexpr wchar_t kMyBugsLedgerFileName[] = L"my_bugs_seen.json";

[[maybe_unused]] std::wstring AdminTokenPath() {
    return Str::RoamingDataDir() + L"\\" + kAdminKeyFileName;
}

std::wstring LastSeenSeqPath() {
    return Str::RoamingDataDir() + L"\\" + kLastSeenSeqFileName;
}

std::wstring ReporterIdPath() {
    return Str::RoamingDataDir() + L"\\" + kReporterIdFileName;
}

std::wstring MyBugsLedgerPath() {
    return Str::RoamingDataDir() + L"\\" + kMyBugsLedgerFileName;
}

std::wstring ComputeReporterTagFromId(const std::wstring& reporterId) {
    // 提取可读且稳定的短编号 U-XXXX（用于管理员端与反馈人本人核对一一对应）
    if (reporterId.size() >= 8) {
        std::wstring tail = reporterId.substr(reporterId.size() - 4);
        for (wchar_t& c : tail) {
            if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
        }
        return L"U-" + tail;
    }
    return L"U-0000";
}

std::wstring LoadOrCreateReporterId() {
    const std::wstring p = ReporterIdPath();
    {
        std::ifstream ifs(std::filesystem::path(p), std::ios::binary);
        if (ifs.is_open()) {
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            std::wstring existing = Str::Trim(Str::FromUtf8(raw));
            if (existing.size() >= 12 && existing.size() <= 64) {
                return existing;
            }
        }
    }
    uint8_t rnd[16]{};
    if (BCryptGenRandom(nullptr, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        uint64_t seed = GetTickCount64() ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32);
        for (size_t i = 0; i < sizeof(rnd); ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            rnd[i] = static_cast<uint8_t>((seed >> 32) & 0xFF);
        }
    }
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring id = L"rep_";
    id.reserve(36);
    for (uint8_t b : rnd) {
        id.push_back(kHex[(b >> 4) & 0xF]);
        id.push_back(kHex[b & 0xF]);
    }
    SHCreateDirectoryExW(nullptr, Str::ParentDirectory(p).c_str(), nullptr);
    std::ofstream ofs(std::filesystem::path(p), std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        const std::string u8 = Str::ToUtf8(id);
        ofs.write(u8.data(), static_cast<std::streamsize>(u8.size()));
    }
    return id;
}

struct WinRtApartmentGuard {
    bool inited = false;
    WinRtApartmentGuard() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            inited = true;
        } catch (const winrt::hresult_error& e) {
            if (e.code() != RPC_E_CHANGED_MODE) throw;
        }
    }
    ~WinRtApartmentGuard() {
        if (inited) {
            winrt::uninit_apartment();
        }
    }
    WinRtApartmentGuard(const WinRtApartmentGuard&) = delete;
    WinRtApartmentGuard& operator=(const WinRtApartmentGuard&) = delete;
};

std::wstring SanitizeHttpHeaderValue(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L'\r' || ch == L'\n' || ch < 0x20 || ch == 0x7F) continue;
        out.push_back(ch);
    }
    return Str::Trim(out);
}

bool IsValidImageId(const std::wstring& id) {
    if (id.empty() || id.size() > 120) return false;
    if (id.find(L"..") != std::wstring::npos) return false;
    for (wchar_t ch : id) {
        const bool ok = (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') ||
                        (ch >= L'a' && ch <= L'z') || ch == L'.' || ch == L'_' || ch == L'-';
        if (!ok) return false;
    }
    return true;
}

// 本地记录用户已提交的工单号与已推送过的 repliedAt，避免重复弹窗并驱动后台轻量查询
struct MyBugLedger {
    bool hasSubmittedAny = false;
    std::unordered_map<std::wstring, std::wstring> seenReplies;  // bugId -> repliedAt
};

std::mutex g_ledgerMutex;

MyBugLedger LoadMyBugLedgerUnlocked() {
    MyBugLedger out;
    std::ifstream ifs(std::filesystem::path(MyBugsLedgerPath()), std::ios::binary);
    if (!ifs.is_open()) return out;
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(raw), root)) return out;
    if (root.HasKey(L"hasSubmitted") && root.Lookup(L"hasSubmitted").ValueType() == JsonValueType::Boolean) {
        out.hasSubmittedAny = root.Lookup(L"hasSubmitted").GetBoolean();
    }
    if (root.HasKey(L"seenReplies") && root.Lookup(L"seenReplies").ValueType() == JsonValueType::Object) {
        const auto obj = root.Lookup(L"seenReplies").GetObject();
        for (const auto& kv : obj) {
            if (kv.Value().ValueType() == JsonValueType::String) {
                out.seenReplies[std::wstring(kv.Key())] = std::wstring(kv.Value().GetString());
            }
        }
    }
    return out;
}

void SaveMyBugLedgerAtomicUnlocked(const MyBugLedger& ledger) {
    JsonObject root;
    root.Insert(L"hasSubmitted", JsonValue::CreateBooleanValue(ledger.hasSubmittedAny));
    JsonObject seen;
    for (const auto& [k, v] : ledger.seenReplies) {
        seen.Insert(k, JsonValue::CreateStringValue(v));
    }
    root.Insert(L"seenReplies", seen);
    const std::wstring p = MyBugsLedgerPath();
    SHCreateDirectoryExW(nullptr, Str::ParentDirectory(p).c_str(), nullptr);
    const std::wstring tmpPath = p + L".tmp." + std::to_wstring(GetCurrentThreadId());
    bool writeOk = false;
    {
        std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) {
            const std::string u8 = Str::ToUtf8(std::wstring(root.Stringify()));
            ofs.write(u8.data(), static_cast<std::streamsize>(u8.size()));
            ofs.flush();
            writeOk = ofs.good();
        }
    }
    if (writeOk) {
        if (!MoveFileExW(tmpPath.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmpPath.c_str());
        }
    } else {
        DeleteFileW(tmpPath.c_str());
    }
}

MyBugLedger LoadMyBugLedger() {
    std::lock_guard<std::mutex> lk(g_ledgerMutex);
    return LoadMyBugLedgerUnlocked();
}

void MarkMyBugLedgerSubmitted() {
    std::lock_guard<std::mutex> lk(g_ledgerMutex);
    MyBugLedger ledger = LoadMyBugLedgerUnlocked();
    ledger.hasSubmittedAny = true;
    SaveMyBugLedgerAtomicUnlocked(ledger);
}

std::vector<BugReportEntry> DiffAndUpdateMyBugLedgerReplies(const std::vector<BugReportEntry>& myItems) {
    std::lock_guard<std::mutex> lk(g_ledgerMutex);
    MyBugLedger ledger = LoadMyBugLedgerUnlocked();
    std::vector<BugReportEntry> newlyReplied;
    bool ledgerChanged = false;
    for (const auto& item : myItems) {
        if (!item.adminReply.empty()) {
            const std::wstring marker = item.adminReply + L"|" + item.repliedAt + L"|" + item.fixedVersion;
            auto itSeen = ledger.seenReplies.find(item.id);
            if (itSeen == ledger.seenReplies.end() || itSeen->second != marker) {
                ledger.seenReplies[item.id] = marker;
                ledgerChanged = true;
                newlyReplied.push_back(item);
            }
        }
    }
    if (ledgerChanged) {
        ledger.hasSubmittedAny = true;
        SaveMyBugLedgerAtomicUnlocked(ledger);
    }
    return newlyReplied;
}

std::wstring FormatIsoUtcToLocalTime(const std::wstring& iso) {
    if (iso.size() < 16) return iso;
    int yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
    if (swscanf_s(iso.c_str(), L"%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hh, &mm, &ss) >= 5) {
        SYSTEMTIME utc{};
        utc.wYear = static_cast<WORD>(yr);
        utc.wMonth = static_cast<WORD>(mo);
        utc.wDay = static_cast<WORD>(dy);
        utc.wHour = static_cast<WORD>(hh);
        utc.wMinute = static_cast<WORD>(mm);
        utc.wSecond = static_cast<WORD>(ss);
        SYSTEMTIME loc{};
        if (SystemTimeToTzSpecificLocalTime(nullptr, &utc, &loc)) {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u", loc.wYear, loc.wMonth, loc.wDay, loc.wHour, loc.wMinute);
            return buf;
        }
    }
    std::wstring s = iso.substr(0, 16);
    for (wchar_t& ch : s) {
        if (ch == L'T') ch = L' ';
    }
    return s;
}

int64_t LoadPersistedSeenSeq() {
    std::ifstream ifs(std::filesystem::path(LastSeenSeqPath()), std::ios::binary);
    if (!ifs.is_open()) return -1;
    int64_t v = -1;
    ifs >> v;
    return v;
}

void SavePersistedSeenSeq(int64_t seq) {
    if (seq < 0) return;
    const std::wstring p = LastSeenSeqPath();
    SHCreateDirectoryExW(nullptr, Str::ParentDirectory(p).c_str(), nullptr);
    std::ofstream ofs(std::filesystem::path(p), std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) ofs << seq;
}

std::wstring CollectWindowsOsSummary() {
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW rovi{};
    rovi.dwOSVersionInfoSize = sizeof(rovi);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
            fn(&rovi);
        }
    }
    const bool isWin11 = (rovi.dwBuildNumber >= 22000);
    const int mons = GetSystemMetrics(SM_CMONITORS);
    const int cx = GetSystemMetrics(SM_CXSCREEN);
    const int cy = GetSystemMetrics(SM_CYSCREEN);
    UINT dpi = 96;
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiFn = UINT(WINAPI*)();
        if (auto fn = reinterpret_cast<GetDpiFn>(GetProcAddress(u32, "GetDpiForSystem"))) {
            dpi = fn();
        }
    }
    wchar_t buf[160]{};
    swprintf_s(buf, L"%s (Build %lu) · %dx%d · %u%% DPI · %d屏",
               isWin11 ? L"Windows 11" : L"Windows 10", rovi.dwBuildNumber,
               cx, cy, (dpi * 100) / 96, std::max(1, mons));
    return buf;
}

bool HttpRequestJsonWithFallback(const wchar_t* method, const std::wstring& pathAndQuery,
                                 const std::string& reqBodyUtf8, const std::wstring& adminKey,
                                 DWORD& outStatus, std::string& outRespUtf8,
                                 const std::wstring& reporterId = L"") {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    (void)fixture_boundary::BlockExternal();
    return false;
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    outStatus = 0;
    outRespUtf8.clear();

    const DWORD accessTypes[3] = {
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_ACCESS_TYPE_NAMED_PROXY,
        WINHTTP_ACCESS_TYPE_NO_PROXY,
    };

    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ieCfg{};
    const bool hasIe = (WinHttpGetIEProxyConfigForCurrentUser(&ieCfg) != FALSE);
    const std::wstring ua = std::wstring(L"MacDock-Client/") + kMacDockVersionW;

    const std::wstring safeAdminKey = SanitizeHttpHeaderValue(adminKey);
    const std::wstring safeReporterId = SanitizeHttpHeaderValue(reporterId);

    for (int attempt = 0; attempt < 3; ++attempt) {
        outStatus = 0;
        outRespUtf8.clear();

        DWORD access = accessTypes[attempt];
        LPCWSTR proxyName = WINHTTP_NO_PROXY_NAME;
        LPCWSTR proxyBypass = WINHTTP_NO_PROXY_BYPASS;
        if (attempt == 1) {
            if (!hasIe || !ieCfg.lpszProxy || !ieCfg.lpszProxy[0]) continue;
            proxyName = ieCfg.lpszProxy;
            proxyBypass = ieCfg.lpszProxyBypass ? ieCfg.lpszProxyBypass : WINHTTP_NO_PROXY_BYPASS;
        }

        HINTERNET hSession = WinHttpOpen(ua.c_str(), access, proxyName, proxyBypass, 0);
        if (!hSession) continue;
        WinHttpSetTimeouts(hSession, 4000, 5000, 12000, 16000);

        HINTERNET hConn = WinHttpConnect(hSession, kBugsApiHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hConn) {
            WinHttpCloseHandle(hSession);
            continue;
        }

        HINTERNET hReq = WinHttpOpenRequest(hConn, method, pathAndQuery.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
        if (!hReq) {
            WinHttpCloseHandle(hConn);
            WinHttpCloseHandle(hSession);
            continue;
        }

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

        std::wstring hdrs = L"Content-Type: application/json; charset=utf-8\r\nAccept: */*\r\n";
        if (!safeAdminKey.empty()) {
            hdrs += L"X-Admin-Key: " + safeAdminKey + L"\r\n";
        }
        if (!safeReporterId.empty()) {
            hdrs += L"X-Reporter-Id: " + safeReporterId + L"\r\n";
        }

        LPVOID optData = reqBodyUtf8.empty() ? WINHTTP_NO_REQUEST_DATA
                                             : const_cast<char*>(reqBodyUtf8.data());
        const DWORD dataLen = static_cast<DWORD>(reqBodyUtf8.size());

        bool netOk = false;
        if (WinHttpSendRequest(hReq, hdrs.c_str(), static_cast<DWORD>(-1L), optData, dataLen, dataLen, 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0;
            DWORD statusSz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSz, WINHTTP_NO_HEADER_INDEX);
            outStatus = status;

            constexpr size_t kMaxRespBytes = 4 * 1024 * 1024;
            DWORD avail = 0;
            bool readErr = false;
            while (outRespUtf8.size() < kMaxRespBytes) {
                avail = 0;
                if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                    readErr = true;
                    break;
                }
                if (avail == 0) break;
                const DWORD toRead = static_cast<DWORD>(
                    std::min<size_t>(avail, kMaxRespBytes - outRespUtf8.size()));
                const size_t oldSz = outRespUtf8.size();
                outRespUtf8.resize(oldSz + toRead);
                DWORD read = 0;
                if (!WinHttpReadData(hReq, outRespUtf8.data() + oldSz, toRead, &read)) {
                    outRespUtf8.resize(oldSz);
                    readErr = true;
                    break;
                }
                outRespUtf8.resize(oldSz + read);
                if (read == 0) break;
            }
            if (readErr) {
                outStatus = 0;
                outRespUtf8.clear();
            } else {
                netOk = (status > 0);
            }
        }

        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        if (netOk) break;
    }

    if (ieCfg.lpszAutoConfigUrl) GlobalFree(ieCfg.lpszAutoConfigUrl);
    if (ieCfg.lpszProxy) GlobalFree(ieCfg.lpszProxy);
    if (ieCfg.lpszProxyBypass) GlobalFree(ieCfg.lpszProxyBypass);
    return outStatus > 0;
#endif
}

bool ReadJsonBool(const JsonObject& obj, const wchar_t* k, bool def = false) {
    if (!obj.HasKey(k)) return def;
    const auto v = obj.Lookup(k);
    if (v.ValueType() == JsonValueType::Boolean) return v.GetBoolean();
    return def;
}

std::wstring ReadJsonStr(const JsonObject& obj, const wchar_t* k, const std::wstring& def = L"") {
    if (!obj.HasKey(k)) return def;
    const auto v = obj.Lookup(k);
    if (v.ValueType() == JsonValueType::String) return std::wstring(v.GetString());
    return def;
}

int64_t ReadJsonInt64(const JsonObject& obj, const wchar_t* k, int64_t def = 0) {
    if (!obj.HasKey(k)) return def;
    const auto v = obj.Lookup(k);
    if (v.ValueType() == JsonValueType::Number) return static_cast<int64_t>(v.GetNumber());
    return def;
}

std::vector<BugReportEntry> ParseBugItemsArray(const JsonObject& root) {
    std::vector<BugReportEntry> out;
    if (!root.HasKey(L"items")) return out;
    const auto iv = root.Lookup(L"items");
    if (iv.ValueType() != JsonValueType::Array) return out;
    for (const auto& elem : iv.GetArray()) {
        if (elem.ValueType() != JsonValueType::Object) continue;
        const auto o = elem.GetObject();
        BugReportEntry e;
        e.id = ReadJsonStr(o, L"id");
        e.seq = ReadJsonInt64(o, L"seq", 0);
        e.reporterTag = ReadJsonStr(o, L"reporterTag");
        e.category = ReadJsonStr(o, L"category", L"综合反馈");
        e.title = ReadJsonStr(o, L"title");
        e.description = ReadJsonStr(o, L"description");
        e.contact = ReadJsonStr(o, L"contact");
        e.version = ReadJsonStr(o, L"version");
        e.osInfo = ReadJsonStr(o, L"osInfo");
        e.status = ReadJsonStr(o, L"status", L"open");
        e.adminReply = ReadJsonStr(o, L"adminReply");
        e.fixedVersion = ReadJsonStr(o, L"fixedVersion");
        e.repliedAt = FormatIsoUtcToLocalTime(ReadJsonStr(o, L"repliedAt"));
        e.createdAt = FormatIsoUtcToLocalTime(ReadJsonStr(o, L"createdAt"));
        if (o.HasKey(L"images")) {
            const auto imv = o.Lookup(L"images");
            if (imv.ValueType() == JsonValueType::Array) {
                for (const auto& ik : imv.GetArray()) {
                    if (ik.ValueType() == JsonValueType::String) {
                        std::wstring s(ik.GetString());
                        if (!s.empty()) e.images.push_back(std::move(s));
                    }
                }
            }
        }
        if (!e.id.empty()) out.push_back(std::move(e));
    }
    return out;
}

bool EncodeWicSourceToAttachment(IWICImagingFactory* wic, IWICBitmapSource* source,
                                 const std::wstring& displayName, BugImageAttachment& out) {
    if (!wic || !source) return false;
    UINT sw = 0, sh = 0;
    if (FAILED(source->GetSize(&sw, &sh)) || sw == 0 || sh == 0) return false;

    // 1. 缩放至 <= 1280px 并编码为高质量 JPEG (80%)
    constexpr UINT kMaxSide = 1280;
    UINT tw = sw, th = sh;
    if (sw > kMaxSide || sh > kMaxSide) {
        const double sc = static_cast<double>(kMaxSide) / static_cast<double>(std::max(sw, sh));
        tw = std::max<UINT>(1, static_cast<UINT>(std::lround(sw * sc)));
        th = std::max<UINT>(1, static_cast<UINT>(std::lround(sh * sc)));
    }

    winrt::com_ptr<IWICBitmapSource> scaledSrc;
    if (tw != sw || th != sh) {
        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) ||
            FAILED(scaler->Initialize(source, tw, th, WICBitmapInterpolationModeFant))) {
            return false;
        }
        scaledSrc = scaler;
    } else {
        scaledSrc.copy_from(source);
    }

    winrt::com_ptr<IWICFormatConverter> conv24;
    if (FAILED(wic->CreateFormatConverter(conv24.put())) ||
        FAILED(conv24->Initialize(scaledSrc.get(), GUID_WICPixelFormat24bppBGR,
                                  WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    winrt::com_ptr<IStream> memStream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, memStream.put()))) return false;

    winrt::com_ptr<IWICBitmapEncoder> enc;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    winrt::com_ptr<IPropertyBag2> props;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.put())) ||
        FAILED(enc->Initialize(memStream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.put(), props.put()))) {
        return false;
    }

    if (props) {
        PROPBAG2 opt{};
        wchar_t qName[] = L"ImageQuality";
        opt.pstrName = qName;
        VARIANT v{};
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = 0.80f;
        props->Write(1, &opt, &v);
    }
    if (FAILED(frame->Initialize(props.get())) ||
        FAILED(frame->SetSize(tw, th))) {
        return false;
    }
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    frame->SetPixelFormat(&pf);
    if (FAILED(frame->WriteSource(conv24.get(), nullptr)) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit())) {
        return false;
    }

    STATSTG stat{};
    if (FAILED(memStream->Stat(&stat, STATFLAG_NONAME))) return false;
    const ULONGLONG streamLen = stat.cbSize.QuadPart;
    if (streamLen < 32 || streamLen > 640 * 1024) return false;

    HGLOBAL hMem = nullptr;
    if (FAILED(GetHGlobalFromStream(memStream.get(), &hMem)) || !hMem) return false;
    const SIZE_T allocBytes = GlobalSize(hMem);
    const SIZE_T jpegBytes = static_cast<SIZE_T>(streamLen);
    if (allocBytes < jpegBytes) return false;

    std::string b64;
    if (void* ptr = GlobalLock(hMem)) {
        DWORD b64Len = 0;
        if (CryptBinaryToStringA(static_cast<const BYTE*>(ptr), static_cast<DWORD>(jpegBytes),
                                 CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &b64Len) &&
            b64Len > 0) {
            b64.resize(b64Len);
            if (CryptBinaryToStringA(static_cast<const BYTE*>(ptr), static_cast<DWORD>(jpegBytes),
                                     CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, b64.data(), &b64Len)) {
                while (!b64.empty() && b64.back() == '\0') b64.pop_back();
            } else {
                b64.clear();
            }
        }
        GlobalUnlock(hMem);
    }
    if (b64.empty()) return false;

    // 2. 同时生成 160px 预览缩略图供偏好设置页面即时展示
    constexpr UINT kThumbSide = 160;
    const double tsc = std::min(1.0, static_cast<double>(kThumbSide) / static_cast<double>(std::max(tw, th)));
    const UINT pw = std::max<UINT>(1, static_cast<UINT>(std::lround(tw * tsc)));
    const UINT ph = std::max<UINT>(1, static_cast<UINT>(std::lround(th * tsc)));
    IconBitmap preview;
    winrt::com_ptr<IWICBitmapScaler> thumbScaler;
    winrt::com_ptr<IWICFormatConverter> thumbConv;
    if (SUCCEEDED(wic->CreateBitmapScaler(thumbScaler.put())) &&
        SUCCEEDED(thumbScaler->Initialize(scaledSrc.get(), pw, ph, WICBitmapInterpolationModeFant)) &&
        SUCCEEDED(wic->CreateFormatConverter(thumbConv.put())) &&
        SUCCEEDED(thumbConv->Initialize(thumbScaler.get(), GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        preview.width = static_cast<int>(pw);
        preview.height = static_cast<int>(ph);
        preview.bgra.resize(static_cast<size_t>(pw) * ph * 4);
        if (FAILED(thumbConv->CopyPixels(nullptr, pw * 4, static_cast<UINT>(preview.bgra.size()),
                                         preview.bgra.data()))) {
            preview = {};
        }
    }

    out.name = displayName.empty() ? L"screenshot.jpg" : displayName;
    out.mime = "image/jpeg";
    out.dataBase64 = std::move(b64);
    out.preview = std::move(preview);
    return true;
}

}  // namespace

bool BugReportService::LoadImageAttachmentFromFile(const std::wstring& filePath, BugImageAttachment& out) {
    if (filePath.empty()) return false;
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put())))) {
        return false;
    }
    winrt::com_ptr<IWICBitmapDecoder> dec;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(wic->CreateDecoderFromFilename(filePath.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, dec.put())) ||
        FAILED(dec->GetFrame(0, frame.put()))) {
        return false;
    }
    std::wstring fname = std::filesystem::path(filePath).filename().wstring();
    return EncodeWicSourceToAttachment(wic.get(), frame.get(), fname, out);
}

bool BugReportService::LoadImageAttachmentFromClipboard(BugImageAttachment& out) {
    if (!OpenClipboard(nullptr)) return false;
    HBITMAP hbm = nullptr;
    std::wstring dropImgPath;
    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        if (HANDLE h = GetClipboardData(CF_BITMAP)) {
            hbm = static_cast<HBITMAP>(CopyImage(h, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
        }
    } else if (IsClipboardFormatAvailable(CF_HDROP)) {
        if (HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
            wchar_t pathBuf[MAX_PATH * 2]{};
            if (DragQueryFileW(hDrop, 0, pathBuf, ARRAYSIZE(pathBuf)) > 0) {
                dropImgPath = pathBuf;
            }
        }
    }
    CloseClipboard();

    if (!dropImgPath.empty()) {
        return LoadImageAttachmentFromFile(dropImgPath, out);
    }
    if (!hbm) return false;

    bool ok = false;
    winrt::com_ptr<IWICImagingFactory> wic;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put())))) {
        winrt::com_ptr<IWICBitmap> wicBmp;
        if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(hbm, nullptr, WICBitmapIgnoreAlpha, wicBmp.put()))) {
            ok = EncodeWicSourceToAttachment(wic.get(), wicBmp.get(), L"剪贴板截图.jpg", out);
        }
    }
    DeleteObject(hbm);
    return ok;
}

BugReportService::BugReportService() : m_state(std::make_shared<SharedState>()) {}

BugReportService::~BugReportService() {
    Shutdown();
}

std::shared_ptr<BugReportService::SharedState> BugReportService::GetState() const {
    std::lock_guard<std::mutex> lk(m_statePtrMutex);
    return m_state;
}

bool BugReportService::SaveAdminKeyDpapi(const std::wstring& secretKey) {
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    (void)secretKey;
    return false;
#else
    const std::string utf8 = Str::ToUtf8(secretKey);
    if (utf8.empty()) return false;

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(utf8.data()));
    inBlob.cbData = static_cast<DWORD>(utf8.size());

    DATA_BLOB outBlob{};
    if (!CryptProtectData(&inBlob, L"MacDockAdminBugToken", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return false;
    }

    const std::wstring path = AdminTokenPath();
    SHCreateDirectoryExW(nullptr, Str::ParentDirectory(path).c_str(), nullptr);
    std::ofstream ofs(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    const bool ok = ofs.is_open() &&
                    ofs.write(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData).good();
    LocalFree(outBlob.pbData);
    return ok;
#endif
}

std::wstring BugReportService::LoadAdminKeyDpapi() {
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    const std::wstring path = AdminTokenPath();
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs.is_open()) return {};
    std::vector<uint8_t> enc((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (enc.empty() || enc.size() > 16384) return {};

    DATA_BLOB inBlob{};
    inBlob.pbData = enc.data();
    inBlob.cbData = static_cast<DWORD>(enc.size());

    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return {};
    }
    std::string utf8(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    LocalFree(outBlob.pbData);
    return Str::Trim(Str::FromUtf8(utf8));
#endif
}

void BugReportService::ClearAdminKeyDpapi() {
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return;
#else
    DeleteFileW(AdminTokenPath().c_str());
#endif
}

void BugReportService::Start(NotifyCallback onStateChanged, NewBugPushCallback onNewBugPush,
                             MyBugReplyPushCallback onMyBugReplyPush) {
    Shutdown();
    auto newState = std::make_shared<SharedState>();
    {
        std::lock_guard<std::mutex> lk(newState->mutex);
        newState->onChanged = std::move(onStateChanged);
        newState->onNewBug = std::move(onNewBugPush);
        newState->onMyReply = std::move(onMyBugReplyPush);
        newState->adminKey = LoadAdminKeyDpapi();
        newState->reporterId = LoadOrCreateReporterId();
        newState->reporterTag = ComputeReporterTagFromId(newState->reporterId);
        newState->lastNotifiedSeq = LoadPersistedSeenSeq();
        newState->snap.isAdmin = !newState->adminKey.empty();
        newState->snap.reporterTag = newState->reporterTag;
        newState->snap.statusMessage = newState->snap.isAdmin ? L"管理员推送已就绪（实时监听全网用户反馈）"
                                                              : L"填写下方描述即可一键直达作者（爱运动的Cc）后台";
    }
    {
        std::lock_guard<std::mutex> lk(m_statePtrMutex);
        m_state = newState;
    }
    m_pollThread = std::thread([state = std::move(newState)]() { PollWorkerLoop(std::move(state)); });
}

void BugReportService::Shutdown() {
    auto state = GetState();
    if (state) {
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            state->alive.store(false);
            state->onChanged = nullptr;
            state->onNewBug = nullptr;
            state->onMyReply = nullptr;
        }
        state->stop.store(true);
        state->wakeFlag.store(true);
        state->wakeMyFlag.store(true);
    }
    if (m_pollThread.joinable()) {
        m_pollThread.join();
    }
}

BugServiceSnapshot BugReportService::Snapshot() const {
    auto state = GetState();
    std::lock_guard<std::mutex> lk(state->mutex);
    return state->snap;
}

bool BugReportService::IsAdminUnlocked() const {
    auto state = GetState();
    std::lock_guard<std::mutex> lk(state->mutex);
    return state->snap.isAdmin && !state->adminKey.empty();
}

std::wstring BugReportService::ReporterId() const {
    auto state = GetState();
    std::lock_guard<std::mutex> lk(state->mutex);
    return state->reporterId;
}

std::wstring BugReportService::ReporterTag() const {
    auto state = GetState();
    std::lock_guard<std::mutex> lk(state->mutex);
    return state->reporterTag;
}

void BugReportService::SubmitBugAsync(const std::wstring& category, const std::wstring& title,
                                      const std::wstring& description, const std::wstring& contact,
                                      std::function<void(bool, const std::wstring&)> onDone,
                                      std::vector<BugImageAttachment> attachments) {
    const std::wstring cleanTitle = Str::Trim(title);
    const std::wstring cleanDesc = Str::Trim(description);
    const std::wstring cleanCat = Str::Trim(category).empty() ? L"Bug 缺陷" : Str::Trim(category);
    const std::wstring cleanContact = Str::Trim(contact);

    if (cleanTitle.empty() && cleanDesc.empty() && attachments.empty()) {
        if (onDone) onDone(false, L"请先输入问题描述或添加截图后再提交");
        return;
    }

    auto state = GetState();
    std::wstring repId;
    std::wstring repTag;
    NotifyCallback notifyStart;
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        if (!state->alive.load()) return;
        if (state->reporterId.empty()) {
            state->reporterId = LoadOrCreateReporterId();
            state->reporterTag = ComputeReporterTagFromId(state->reporterId);
            state->snap.reporterTag = state->reporterTag;
        }
        repId = state->reporterId;
        repTag = state->reporterTag;
        notifyStart = state->onChanged;
        state->snap.busy = true;
        state->snap.statusMessage = attachments.empty()
                                        ? L"正在加密提交反馈至开发者云端…"
                                        : (L"正在上传 " + std::to_wstring(attachments.size()) + L" 张截图并提交反馈…");
    }
    if (notifyStart) notifyStart();

    std::thread([state, repId, repTag, cleanCat, cleanTitle, cleanDesc, cleanContact,
                 imgs = std::move(attachments), cb = std::move(onDone)]() {
        bool ok = false;
        std::wstring msg = L"网络连接失败，请检查网络或代理设置后重试";
        try {
            WinRtApartmentGuard rtGuard;

            JsonObject payload;
            payload.Insert(L"reporterId", JsonValue::CreateStringValue(repId));
            payload.Insert(L"reporterTag", JsonValue::CreateStringValue(repTag));
            payload.Insert(L"category", JsonValue::CreateStringValue(cleanCat));
            payload.Insert(L"title", JsonValue::CreateStringValue(cleanTitle));
            payload.Insert(L"description", JsonValue::CreateStringValue(cleanDesc));
            payload.Insert(L"contact", JsonValue::CreateStringValue(cleanContact));
            payload.Insert(L"version", JsonValue::CreateStringValue(kMacDockVersionStr));
            payload.Insert(L"osInfo", JsonValue::CreateStringValue(CollectWindowsOsSummary()));
            if (!imgs.empty()) {
                JsonArray imgArr;
                const size_t limit = std::min<size_t>(3, imgs.size());
                for (size_t i = 0; i < limit; ++i) {
                    if (imgs[i].dataBase64.empty()) continue;
                    JsonObject io;
                    io.Insert(L"name", JsonValue::CreateStringValue(imgs[i].name));
                    io.Insert(L"mime", JsonValue::CreateStringValue(Str::FromUtf8(imgs[i].mime)));
                    io.Insert(L"dataBase64", JsonValue::CreateStringValue(Str::FromUtf8(imgs[i].dataBase64)));
                    imgArr.Append(io);
                }
                payload.Insert(L"images", imgArr);
            }

            DWORD status = 0;
            std::string resp;
            const bool netOk = HttpRequestJsonWithFallback(L"POST", L"/api/bugs",
                                                           Str::ToUtf8(payload.Stringify()), L"", status, resp, repId);

            if (netOk) {
                JsonObject root{nullptr};
                if (JsonObject::TryParse(Str::FromUtf8(resp), root)) {
                    if (status == 200 && ReadJsonBool(root, L"ok", false)) {
                        ok = true;
                        const int64_t seq = ReadJsonInt64(root, L"seq", 0);
                        const int64_t ic = ReadJsonInt64(root, L"imageCount", 0);
                        MarkMyBugLedgerSubmitted();
                        msg = L"✅ 提交成功（工单 #" + std::to_wstring(seq) + L" · 反馈人 " + repTag +
                              (ic > 0 ? (L"，含 " + std::to_wstring(ic) + L" 张截图") : L"") +
                              L"）！修复后将一对一通知您";
                    } else {
                        const std::wstring err = ReadJsonStr(root, L"error");
                        if (!err.empty()) msg = L"❌ " + err;
                    }
                }
            }
        } catch (...) {
            ok = false;
            msg = L"❌ 提交反馈时发生异常，请稍后重试";
        }

        NotifyCallback notify;
        bool aliveNow = false;
        bool isAdminNow = false;
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            aliveNow = state->alive.load();
            if (aliveNow) {
                state->snap.busy = false;
                state->snap.statusMessage = msg;
                notify = state->onChanged;
                isAdminNow = state->snap.isAdmin;
            }
        }
        if (!aliveNow) return;
        if (ok) {
            state->wakeMyFlag.store(true);
            if (isAdminNow) state->wakeFlag.store(true);
        }
        if (notify) notify();
        if (cb) cb(ok, msg);
    }).detach();
}

void BugReportService::RefreshMyBugsAsync() {
    auto state = GetState();
    if (state) state->wakeMyFlag.store(true);
}

void BugReportService::VerifyAndUnlockAdminAsync(const std::wstring& secretKey,
                                                 std::function<void(bool, const std::wstring&)> onDone) {
    const std::wstring trimmed = Str::Trim(secretKey);
    if (trimmed.empty()) {
        if (onDone) onDone(false, L"请输入管理员密钥");
        return;
    }
    auto state = GetState();
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        if (!state->alive.load()) return;
    }

    std::thread([state, trimmed, cb = std::move(onDone)]() {
        bool ok = false;
        std::wstring msg = L"无法连接验证服务器";
        int64_t latestSeq = 0;
        try {
            WinRtApartmentGuard rtGuard;

            DWORD status = 0;
            std::string resp;
            const bool netOk = HttpRequestJsonWithFallback(L"GET", L"/api/bugs/verify", "", trimmed, status, resp);

            if (netOk) {
                JsonObject root{nullptr};
                if (status == 200 && JsonObject::TryParse(Str::FromUtf8(resp), root) &&
                    ReadJsonBool(root, L"ok", false)) {
                    ok = true;
                    latestSeq = ReadJsonInt64(root, L"latestSeq", 0);
                    SaveAdminKeyDpapi(trimmed);
                    msg = L"🔓 管理员身份验证通过！已开启实时新 Bug 弹窗推送与完整清单权限";
                } else if (status == 429) {
                    msg = L"❌ 验证尝试过于频繁，请稍后再试";
                } else {
                    msg = L"❌ 管理员密钥无效，仅软件作者可开启管理权限";
                }
            }
        } catch (...) {
            ok = false;
            msg = L"❌ 验证管理员密钥时发生异常，请重试";
        }

        NotifyCallback notify;
        bool aliveNow = false;
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            aliveNow = state->alive.load();
            if (aliveNow) {
                if (ok) {
                    state->adminKey = trimmed;
                    state->snap.isAdmin = true;
                    if (state->lastNotifiedSeq < 0) {
                        state->lastNotifiedSeq = latestSeq;
                        SavePersistedSeenSeq(latestSeq);
                    }
                }
                state->snap.statusMessage = msg;
                notify = state->onChanged;
            }
        }
        if (!aliveNow) return;
        if (ok) state->wakeFlag.store(true);
        if (notify) notify();
        if (cb) cb(ok, msg);
    }).detach();
}

void BugReportService::LogoutAdminState(const std::shared_ptr<SharedState>& state) {
    ClearAdminKeyDpapi();
    if (!state) return;
    NotifyCallback notify;
    bool aliveNow = false;
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        aliveNow = state->alive.load();
        state->adminKey.clear();
        state->snap.isAdmin = false;
        state->snap.items.clear();
        state->snap.openCount = 0;
        state->snap.totalCount = 0;
        state->snap.statusMessage = L"已退出本机管理员模式";
        if (aliveNow) notify = state->onChanged;
    }
    if (aliveNow && notify) notify();
}

void BugReportService::LogoutAdmin() {
    LogoutAdminState(GetState());
}

void BugReportService::RefreshAdminListAsync() {
    auto state = GetState();
    if (state) state->wakeFlag.store(true);
}

void BugReportService::PerformAdminActionAsync(const std::wstring& action, const std::wstring& bugId,
                                               const std::wstring& replyText, const std::wstring& fixedVersion,
                                               std::function<void(bool ok, const std::wstring& msg)> onDone) {
    auto state = GetState();
    std::wstring key;
    bool alive = false;
    bool hasAdmin = false;
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        alive = state->alive.load();
        if (alive && state->snap.isAdmin && !state->adminKey.empty()) {
            hasAdmin = true;
            key = state->adminKey;
        }
    }
    if (!alive) return;
    if (!hasAdmin) {
        if (onDone) onDone(false, L"未激活管理员权限");
        return;
    }

    std::thread([state, key, action, bugId, replyText, fixedVersion, cb = std::move(onDone)]() {
        bool ok = false;
        std::wstring resultMsg;
        std::vector<BugReportEntry> items;
        int64_t latestSeq = 0;
        int openCnt = 0;
        int totalCnt = 0;

        try {
            WinRtApartmentGuard rtGuard;

            JsonObject body;
            body.Insert(L"action", JsonValue::CreateStringValue(action));
            body.Insert(L"id", JsonValue::CreateStringValue(bugId));
            if (!replyText.empty()) {
                body.Insert(L"reply", JsonValue::CreateStringValue(replyText));
            }
            if (!fixedVersion.empty()) {
                body.Insert(L"fixedVersion", JsonValue::CreateStringValue(fixedVersion));
            }

            DWORD status = 0;
            std::string resp;
            if (!HttpRequestJsonWithFallback(L"POST", L"/api/bugs/action",
                                             Str::ToUtf8(body.Stringify()), key, status, resp) ||
                status != 200) {
                resultMsg = L"❌ 云端操作失败（HTTP " + std::to_wstring(status) + L"），请重试";
            } else {
                JsonObject root{nullptr};
                if (!JsonObject::TryParse(Str::FromUtf8(resp), root) || !ReadJsonBool(root, L"ok", false)) {
                    resultMsg = L"❌ 云端响应解析失败";
                } else {
                    items = ParseBugItemsArray(root);
                    latestSeq = ReadJsonInt64(root, L"latestSeq", 0);
                    openCnt = static_cast<int>(ReadJsonInt64(root, L"openCount", 0));
                    totalCnt = static_cast<int>(ReadJsonInt64(root, L"totalCount", 0));
                    ok = true;
                    resultMsg =
                        (action == L"reply_fixed")
                            ? (L"✅ 已向反馈人发送「" +
                               (replyText.empty() ? std::wstring(L"BUG已修复") : replyText) + L"」回复")
                            : (action == L"delete" ? L"✅ 已删除该条反馈记录" : L"✅ 已更新该条反馈状态");
                }
            }
        } catch (...) {
            ok = false;
            resultMsg = L"❌ 执行管理员操作时发生异常，请重试";
        }

        NotifyCallback notify;
        bool aliveNow = false;
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            aliveNow = state->alive.load();
            if (aliveNow) {
                if (ok) {
                    state->snap.items = std::move(items);
                    state->snap.latestSeq = latestSeq;
                    state->snap.openCount = openCnt;
                    state->snap.totalCount = totalCnt;
                }
                state->snap.statusMessage = resultMsg;
                notify = state->onChanged;
            }
        }
        if (!aliveNow) return;
        if (ok && action == L"reply_fixed") state->wakeMyFlag.store(true);
        if (notify) notify();
        if (cb) cb(ok, resultMsg);
    }).detach();
}

void BugReportService::OpenAdminImageAsync(const std::wstring& imageId,
                                           std::function<void(bool, const std::wstring&)> onDone) {
    if (!IsValidImageId(imageId)) {
        if (onDone) onDone(false, L"截图标识非法，已拒绝加载");
        return;
    }

    auto state = GetState();
    std::wstring key;
    bool alive = false;
    bool hasAdmin = false;
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        alive = state->alive.load();
        if (alive && state->snap.isAdmin && !state->adminKey.empty()) {
            hasAdmin = true;
            key = state->adminKey;
        }
    }
    if (!alive) return;
    if (!hasAdmin) {
        if (onDone) onDone(false, L"仅管理员可查看反馈截图");
        return;
    }

    std::thread([state, key, imageId, cb = std::move(onDone)]() {
        bool ok = false;
        std::wstring msg;
        try {
            const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            DWORD status = 0;
            std::string bytes;
            const std::wstring path = L"/api/bugs/image/" + imageId;
            if (!HttpRequestJsonWithFallback(L"GET", path, "", key, status, bytes) ||
                status != 200 || bytes.size() < 32) {
                msg = L"下载反馈截图失败（HTTP " + std::to_wstring(status) + L"）";
            } else {
                const auto* raw = reinterpret_cast<const uint8_t*>(bytes.data());
                const wchar_t* ext = nullptr;
                if (bytes.size() >= 3 && raw[0] == 0xFF && raw[1] == 0xD8 && raw[2] == 0xFF) {
                    ext = L".jpg";
                } else if (bytes.size() >= 8 && raw[0] == 0x89 && raw[1] == 0x50 && raw[2] == 0x4E &&
                           raw[3] == 0x47 && raw[4] == 0x0D && raw[5] == 0x0A && raw[6] == 0x1A &&
                           raw[7] == 0x0A) {
                    ext = L".png";
                } else if (bytes.size() >= 12 && raw[0] == 'R' && raw[1] == 'I' && raw[2] == 'F' &&
                           raw[3] == 'F' && raw[8] == 'W' && raw[9] == 'E' && raw[10] == 'B' &&
                           raw[11] == 'P') {
                    ext = L".webp";
                }

                if (!ext) {
                    msg = L"下载文件不是受支持的图像格式，已阻止打开";
                } else {
                    wchar_t tmpDir[MAX_PATH]{};
                    GetTempPathW(ARRAYSIZE(tmpDir), tmpDir);
                    const std::wstring folder = std::wstring(tmpDir) + L"MacDockBugImages";
                    SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
                    std::wstring safeId = imageId;
                    for (wchar_t& ch : safeId) {
                        if (!((ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') ||
                              (ch >= L'a' && ch <= L'z') || ch == L'_' || ch == L'-')) {
                            ch = L'_';
                        }
                    }
                    const std::wstring outFile = folder + L"\\" + safeId + ext;
                    std::ofstream ofs(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
                    if (!ofs.is_open() ||
                        !ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size())).good()) {
                        msg = L"保存临时截图失败";
                    } else {
                        ofs.close();
                        ShellExecuteW(nullptr, L"open", outFile.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                        ok = true;
                        msg = L"已打开反馈截图：" + safeId + ext;
                    }
                }
            }
            if (SUCCEEDED(hrCom)) CoUninitialize();
        } catch (...) {
            ok = false;
            msg = L"加载反馈截图时发生异常";
        }

        bool aliveNow = false;
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            aliveNow = state->alive.load();
        }
        if (aliveNow && cb) cb(ok, msg);
    }).detach();
}

bool BugReportService::FetchAdminBugsSync(const std::wstring& adminKey, int64_t sinceSeq,
                                          std::vector<BugReportEntry>& outItems, int64_t& outLatestSeq,
                                          int& outOpenCount, int& outTotalCount, std::wstring& outErr) {
    std::wstring pq = L"/api/bugs";
    if (sinceSeq > 0) pq += L"?sinceSeq=" + std::to_wstring(sinceSeq);

    DWORD status = 0;
    std::string resp;
    if (!HttpRequestJsonWithFallback(L"GET", pq, "", adminKey, status, resp)) {
        outErr = L"网络请求超时";
        return false;
    }
    if (status == 401 || status == 403) {
        outErr = L"AUTH_INVALID";
        return false;
    }
    if (status != 200) {
        outErr = L"HTTP " + std::to_wstring(status);
        return false;
    }
    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(resp), root)) {
        outErr = L"JSON 解析失败";
        return false;
    }
    outItems = ParseBugItemsArray(root);
    outLatestSeq = ReadJsonInt64(root, L"latestSeq", 0);
    outOpenCount = static_cast<int>(ReadJsonInt64(root, L"openCount", 0));
    outTotalCount = static_cast<int>(ReadJsonInt64(root, L"totalCount", 0));
    return true;
}

bool BugReportService::FetchMyBugsSync(const std::wstring& reporterId, std::vector<BugReportEntry>& outMyItems,
                                       std::wstring& outErr) {
    if (reporterId.empty()) return false;
    DWORD status = 0;
    std::string resp;
    if (!HttpRequestJsonWithFallback(L"GET", L"/api/bugs/mine", "", L"", status, resp, reporterId)) {
        outErr = L"网络请求超时";
        return false;
    }
    if (status != 200) {
        outErr = L"HTTP " + std::to_wstring(status);
        return false;
    }
    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(resp), root)) {
        outErr = L"JSON 解析失败";
        return false;
    }
    outMyItems = ParseBugItemsArray(root);
    return true;
}

void BugReportService::PollWorkerLoop(std::shared_ptr<SharedState> state) {
    if (!state) return;
    try {
        WinRtApartmentGuard rtGuard;

        uint64_t lastAdminPollTick = 0;
        uint64_t lastMyPollTick = 0;
        while (!state->stop.load()) {
            const uint64_t now = GetTickCount64();
            const bool forcedAdmin = state->wakeFlag.exchange(false);
            const bool forcedMy = state->wakeMyFlag.exchange(false);

            std::wstring key;
            std::wstring repId;
            {
                std::lock_guard<std::mutex> lk(state->mutex);
                if (!state->alive.load()) break;
                if (state->snap.isAdmin) key = state->adminKey;
                repId = state->reporterId;
            }

            // 1) 管理员视角轮询：实时同步全量用户反馈并推送新提交
            if (!key.empty() && (forcedAdmin || lastAdminPollTick == 0 || (now - lastAdminPollTick >= 22000ULL))) {
                lastAdminPollTick = now;
                std::vector<BugReportEntry> fullItems;
                int64_t latestSeq = 0;
                int openCnt = 0;
                int totalCnt = 0;
                std::wstring err;

                if (FetchAdminBugsSync(key, 0, fullItems, latestSeq, openCnt, totalCnt, err)) {
                    std::vector<BugReportEntry> newlyArrived;
                    NotifyCallback notify;
                    NewBugPushCallback pushCb;
                    bool listChanged = false;
                    bool aliveNow = false;
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        aliveNow = state->alive.load();
                        if (aliveNow) {
                            pushCb = state->onNewBug;
                            notify = state->onChanged;
                            if (state->lastNotifiedSeq < 0) {
                                state->lastNotifiedSeq = latestSeq;
                                SavePersistedSeenSeq(latestSeq);
                            } else if (latestSeq > state->lastNotifiedSeq) {
                                for (auto it = fullItems.rbegin(); it != fullItems.rend(); ++it) {
                                    if (it->seq > state->lastNotifiedSeq) {
                                        newlyArrived.push_back(*it);
                                    }
                                }
                                state->lastNotifiedSeq = latestSeq;
                                SavePersistedSeenSeq(latestSeq);
                            }
                            if (state->snap.latestSeq != latestSeq || state->snap.openCount != openCnt ||
                                state->snap.totalCount != totalCnt || state->snap.items.size() != fullItems.size() ||
                                forcedAdmin) {
                                listChanged = true;
                            }
                            state->snap.items = std::move(fullItems);
                            state->snap.latestSeq = latestSeq;
                            state->snap.openCount = openCnt;
                            state->snap.totalCount = totalCnt;
                            state->snap.statusMessage = L"管理员实时连接中 · 待处理 " + std::to_wstring(openCnt) +
                                                        L" 条 / 共 " + std::to_wstring(totalCnt) + L" 条";
                        }
                    }
                    if (aliveNow) {
                        if (pushCb) {
                            for (const auto& nb : newlyArrived) {
                                pushCb(nb);
                            }
                        }
                        if (listChanged && notify) notify();
                    }
                } else if (err == L"AUTH_INVALID") {
                    LogoutAdminState(state);
                }
            }

            // 2) 反馈人视角轮询：若本机提交过反馈（或手动刷新），按 X-Reporter-Id 拉取本人回复并推送「BUG已修复」
            const MyBugLedger ledger = LoadMyBugLedger();
            if (!repId.empty() &&
                (forcedMy || (ledger.hasSubmittedAny && (lastMyPollTick == 0 || (now - lastMyPollTick >= 45000ULL))))) {
                lastMyPollTick = now;
                std::vector<BugReportEntry> myItems;
                std::wstring err;
                if (FetchMyBugsSync(repId, myItems, err)) {
                    const auto newlyReplied = DiffAndUpdateMyBugLedgerReplies(myItems);

                    NotifyCallback notify;
                    MyBugReplyPushCallback replyCb;
                    bool myChanged = forcedMy || !newlyReplied.empty();
                    bool aliveNow = false;
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        aliveNow = state->alive.load();
                        if (aliveNow) {
                            notify = state->onChanged;
                            replyCb = state->onMyReply;
                            if (state->snap.myItems.size() != myItems.size()) myChanged = true;
                            state->snap.myItems = std::move(myItems);
                        }
                    }
                    if (aliveNow) {
                        if (replyCb) {
                            for (const auto& rep : newlyReplied) {
                                replyCb(rep);
                            }
                        }
                        if (myChanged && notify) notify();
                    }
                }
            }

            for (int i = 0; i < 25 && !state->stop.load() && !state->wakeFlag.load() && !state->wakeMyFlag.load();
                 ++i) {
                Sleep(200);
            }
        }
    } catch (...) {
        Log::Write(L"BugReportService PollWorkerLoop caught unexpected exception");
    }
}
