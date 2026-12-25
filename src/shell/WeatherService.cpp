#include "pch.h"
#include "app/Config.h"
#include "core/FixtureBoundary.h"

#include <cmath>
#include <cwctype>
#include <winrt/Windows.Devices.Geolocation.h>

#include "core/StringUtil.h"
#include "shell/WeatherService.h"

namespace {

using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValueType;

struct ScopedWinRtApartment {
    bool initialized = false;
    explicit ScopedWinRtApartment(winrt::apartment_type type = winrt::apartment_type::multi_threaded) {
        try {
            winrt::init_apartment(type);
            initialized = true;
        } catch (...) {
            initialized = false;
        }
    }
    ~ScopedWinRtApartment() {
        if (initialized) {
            try {
                winrt::uninit_apartment();
            } catch (...) {
            }
        }
    }
    ScopedWinRtApartment(const ScopedWinRtApartment&) = delete;
    ScopedWinRtApartment& operator=(const ScopedWinRtApartment&) = delete;
};

struct BuiltInCityEntry {
    const wchar_t* nameZh;
    const wchar_t* aliases;  // 空格分隔的拼音/英文/旧称
    const wchar_t* province;
    double lat;
    double lon;
};

// 内置全国主要城市（直辖市/省会/计划单列市/热门地级市/港澳台）+ 全球热门城市精确坐标表：
// 彻底解决 Open-Meteo count=1 重名漂移（如朝阳/吉林/长安/南京）、中文直译英文及离线/弱网快速匹配。
constexpr BuiltInCityEntry kBuiltInCities[] = {
    {L"北京", L"beijing bj peking", L"北京", 39.9042, 116.4074},
    {L"上海", L"shanghai sh", L"上海", 31.2304, 121.4737},
    {L"天津", L"tianjin tj", L"天津", 39.0842, 117.2009},
    {L"重庆", L"chongqing cq", L"重庆", 29.5630, 106.5516},
    {L"广州", L"guangzhou gz canton", L"广东", 23.1291, 113.2644},
    {L"深圳", L"shenzhen sz", L"广东", 22.5431, 114.0579},
    {L"东莞", L"dongguan dg", L"广东", 23.0207, 113.7518},
    {L"佛山", L"foshan fs", L"广东", 23.0215, 113.1214},
    {L"珠海", L"zhuhai zh", L"广东", 22.2707, 113.5767},
    {L"惠州", L"huizhou", L"广东", 23.1118, 114.4162},
    {L"中山", L"zhongshan", L"广东", 22.5176, 113.3928},
    {L"汕头", L"shantou", L"广东", 23.3541, 116.6819},
    {L"江门", L"jiangmen", L"广东", 22.5787, 113.0819},
    {L"湛江", L"zhanjiang", L"广东", 21.2707, 110.3594},
    {L"杭州", L"hangzhou hz", L"浙江", 30.2741, 120.1551},
    {L"宁波", L"ningbo nb", L"浙江", 29.8683, 121.5440},
    {L"温州", L"wenzhou wz", L"浙江", 28.0006, 120.6721},
    {L"嘉兴", L"jiaxing", L"浙江", 30.7539, 120.7585},
    {L"绍兴", L"shaoxing", L"浙江", 30.0024, 120.5820},
    {L"金华", L"jinhua", L"浙江", 29.0789, 119.6474},
    {L"义乌", L"yiwu", L"浙江", 29.3067, 120.0750},
    {L"台州", L"taizhou", L"浙江", 28.6564, 121.4208},
    {L"湖州", L"huzhou", L"浙江", 30.8943, 120.0868},
    {L"舟山", L"zhoushan", L"浙江", 29.9853, 122.2072},
    {L"南京", L"nanjing nj", L"江苏", 32.0603, 118.7969},
    {L"苏州", L"suzhou", L"江苏", 31.2989, 120.5853},
    {L"昆山", L"kunshan", L"江苏", 31.3856, 120.9807},
    {L"无锡", L"wuxi wx", L"江苏", 31.4912, 120.3119},
    {L"常州", L"changzhou", L"江苏", 31.8112, 119.9741},
    {L"南通", L"nantong", L"江苏", 31.9802, 120.8943},
    {L"徐州", L"xuzhou", L"江苏", 34.2044, 117.2841},
    {L"扬州", L"yangzhou", L"江苏", 32.3942, 119.4129},
    {L"盐城", L"yancheng", L"江苏", 33.3474, 120.1636},
    {L"镇江", L"zhenjiang", L"江苏", 32.1878, 119.4258},
    {L"淮安", L"huaian", L"江苏", 33.6104, 119.0153},
    {L"连云港", L"lianyungang", L"江苏", 34.5967, 119.2216},
    {L"成都", L"chengdu cd", L"四川", 30.5728, 104.0668},
    {L"绵阳", L"mianyang", L"四川", 31.4675, 104.6791},
    {L"乐山", L"leshan", L"四川", 29.5521, 103.7656},
    {L"宜宾", L"yibin", L"四川", 28.7518, 104.6434},
    {L"武汉", L"wuhan wh", L"湖北", 30.5928, 114.3055},
    {L"宜昌", L"yichang", L"湖北", 30.6919, 111.2865},
    {L"襄阳", L"xiangyang", L"湖北", 32.0089, 112.1224},
    {L"西安", L"xian xi'an xa", L"陕西", 34.3416, 108.9398},
    {L"咸阳", L"xianyang", L"陕西", 34.3296, 108.7090},
    {L"长沙", L"changsha cs", L"湖南", 28.2282, 112.9388},
    {L"株洲", L"zhuzhou", L"湖南", 27.8274, 113.1338},
    {L"岳阳", L"yueyang", L"湖南", 29.3571, 113.1289},
    {L"张家界", L"zhangjiajie", L"湖南", 29.1171, 110.4792},
    {L"郑州", L"zhengzhou zz", L"河南", 34.7466, 113.6253},
    {L"洛阳", L"luoyang", L"河南", 34.6197, 112.4540},
    {L"开封", L"kaifeng", L"河南", 34.7973, 114.3076},
    {L"新乡", L"xinxiang", L"河南", 35.3030, 113.9268},
    {L"济南", L"jinan jn", L"山东", 36.6512, 117.1201},
    {L"青岛", L"qingdao qd", L"山东", 36.0671, 120.3826},
    {L"烟台", L"yantai", L"山东", 37.4638, 121.4479},
    {L"威海", L"weihai", L"山东", 37.5131, 122.1204},
    {L"潍坊", L"weifang", L"山东", 36.7069, 119.1618},
    {L"临沂", L"linyi", L"山东", 35.1047, 118.3564},
    {L"淄博", L"zibo", L"山东", 36.8135, 118.0550},
    {L"济宁", L"jining", L"山东", 35.4149, 116.5871},
    {L"合肥", L"hefei hf", L"安徽", 31.8206, 117.2272},
    {L"芜湖", L"wuhu", L"安徽", 31.3529, 118.4329},
    {L"黄山", L"huangshan", L"安徽", 29.7147, 118.3375},
    {L"福州", L"fuzhou fz", L"福建", 26.0745, 119.2965},
    {L"厦门", L"xiamen xm amoy", L"福建", 24.4798, 118.0894},
    {L"泉州", L"quanzhou", L"福建", 24.8741, 118.6757},
    {L"漳州", L"zhangzhou", L"福建", 24.5130, 117.6471},
    {L"南昌", L"nanchang nc", L"江西", 28.6829, 115.8582},
    {L"赣州", L"ganzhou", L"江西", 25.8318, 114.9336},
    {L"九江", L"jiujiang", L"江西", 29.7051, 116.0019},
    {L"沈阳", L"shenyang sy", L"辽宁", 41.8057, 123.4315},
    {L"大连", L"dalian dl", L"辽宁", 38.9140, 121.6147},
    {L"长春", L"changchun cc", L"吉林", 43.8171, 125.3235},
    {L"吉林", L"jilin", L"吉林", 43.8378, 126.5496},
    {L"哈尔滨", L"harbin haerbin heb", L"黑龙江", 45.8038, 126.5349},
    {L"大庆", L"daqing", L"黑龙江", 46.5893, 125.1046},
    {L"石家庄", L"shijiazhuang sjz", L"河北", 38.0428, 114.5149},
    {L"唐山", L"tangshan", L"河北", 39.6309, 118.1802},
    {L"保定", L"baoding", L"河北", 38.8739, 115.4646},
    {L"廊坊", L"langfang", L"河北", 39.5380, 116.6838},
    {L"秦皇岛", L"qinhuangdao", L"河北", 39.9354, 119.6005},
    {L"邯郸", L"handan", L"河北", 36.6256, 114.5390},
    {L"太原", L"taiyuan ty", L"山西", 37.8706, 112.5489},
    {L"大同", L"datong", L"山西", 40.0768, 113.3001},
    {L"呼和浩特", L"hohhot huhehaote", L"内蒙古", 40.8426, 111.7492},
    {L"包头", L"baotou", L"内蒙古", 40.6574, 109.8404},
    {L"昆明", L"kunming km", L"云南", 25.0389, 102.7183},
    {L"大理", L"dali", L"云南", 25.6065, 100.2676},
    {L"丽江", L"lijiang", L"云南", 26.8550, 100.2278},
    {L"西双版纳", L"xishuangbanna jinghong 景洪", L"云南", 22.0082, 100.7978},
    {L"贵阳", L"guiyang gy", L"贵州", 26.6470, 106.6302},
    {L"遵义", L"zunyi", L"贵州", 27.7257, 106.9274},
    {L"南宁", L"nanning nn", L"广西", 22.8170, 108.3665},
    {L"桂林", L"guilin", L"广西", 25.2736, 110.2902},
    {L"柳州", L"liuzhou", L"广西", 24.3264, 109.4281},
    {L"北海", L"beihai", L"广西", 21.4813, 109.1199},
    {L"海口", L"haikou hk", L"海南", 20.0440, 110.1999},
    {L"三亚", L"sanya", L"海南", 18.2528, 109.5120},
    {L"兰州", L"lanzhou lz", L"甘肃", 36.0611, 103.8343},
    {L"西宁", L"xining", L"青海", 36.6171, 101.7782},
    {L"银川", L"yinchuan", L"宁夏", 38.4872, 106.2309},
    {L"乌鲁木齐", L"urumqi wulumuqi", L"新疆", 43.8256, 87.6168},
    {L"拉萨", L"lhasa lasa", L"西藏", 29.6500, 91.1000},
    {L"香港", L"hongkong hong kong hk", L"香港", 22.3193, 114.1694},
    {L"澳门", L"macau macao", L"澳门", 22.1987, 113.5439},
    {L"台北", L"taipei taibei", L"台湾", 25.0330, 121.5654},
    {L"高雄", L"kaohsiung gaoxiong", L"台湾", 22.6273, 120.3014},
    {L"东京", L"tokyo dongjing", L"日本", 35.6762, 139.6503},
    {L"大阪", L"osaka daban", L"日本", 34.6937, 135.5023},
    {L"首尔", L"seoul shouer", L"韩国", 37.5665, 126.9780},
    {L"新加坡", L"singapore xinjiapo sg", L"新加坡", 1.3521, 103.8198},
    {L"曼谷", L"bangkok mangu", L"泰国", 13.7563, 100.5018},
    {L"伦敦", L"london lundun", L"英国", 51.5074, -0.1278},
    {L"巴黎", L"paris bali", L"法国", 48.8566, 2.3522},
    {L"纽约", L"new york newyork nyc niuyue", L"美国", 40.7128, -74.0060},
    {L"洛杉矶", L"los angeles la luoshanji", L"美国", 34.0522, -118.2437},
    {L"旧金山", L"san francisco sf jiujinshan", L"美国", 37.7749, -122.4194},
    {L"悉尼", L"sydney xini", L"澳大利亚", -33.8688, 151.2093},
    {L"多伦多", L"toronto duolunduo", L"加拿大", 43.6532, -79.3832},
};

std::wstring NormalizeCityToken(const std::wstring& raw) {
    std::wstring s = Str::Trim(raw);
    std::wstring low;
    low.reserve(s.size());
    for (wchar_t ch : s) {
        low.push_back(static_cast<wchar_t>(towlower(ch)));
    }
    // 仅去除「市」后缀，严禁裁掉「区/县」（防止「朝阳区」误漂成辽宁「朝阳市」）
    if (low.size() >= 3 && low.back() == L'市') {
        low.pop_back();
    }
    return low;
}

std::wstring StripAdminSuffix(std::wstring s) {
    s = Str::Trim(s);
    if (s.size() >= 3 && (s.back() == L'市' || s.back() == L'省')) {
        s.pop_back();
    }
    return s;
}

std::wstring UrlEncode(const std::wstring& s) {
    const std::string u = Str::ToUtf8(s);
    std::wstring out;
    constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    for (unsigned char c : u) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::wstring ReadJsonStr(const JsonObject& o, std::wstring_view k, const std::wstring& def = L"") {
    if (!o || !o.HasKey(k)) return def;
    const auto v = o.Lookup(k);
    return (v.ValueType() == JsonValueType::String) ? std::wstring(v.GetString()) : def;
}

double ReadJsonNum(const JsonObject& o, std::wstring_view k, double def = 0.0, bool* outOk = nullptr) {
    if (outOk) *outOk = false;
    if (!o || !o.HasKey(k)) return def;
    const auto v = o.Lookup(k);
    if (v.ValueType() == JsonValueType::Number) {
        if (outOk) *outOk = true;
        return v.GetNumber();
    }
    if (v.ValueType() == JsonValueType::String) {
        wchar_t* end = nullptr;
        const std::wstring s(v.GetString());
        const double d = wcstod(s.c_str(), &end);
        if (end != s.c_str()) {
            if (outOk) *outOk = true;
            return d;
        }
    }
    return def;
}

std::wstring FirstArrayObjValue(const JsonObject& o, std::wstring_view arrKey, std::wstring_view valKey) {
    if (!o || !o.HasKey(arrKey)) return {};
    const auto v = o.Lookup(arrKey);
    if (v.ValueType() != JsonValueType::Array) return {};
    const auto arr = v.GetArray();
    if (arr.Size() == 0 || arr.GetAt(0).ValueType() != JsonValueType::Object) return {};
    return ReadJsonStr(arr.GetAt(0).GetObject(), valKey);
}

std::string HttpGetBody(const wchar_t* host, const std::wstring& path, bool https = true,
                        DWORD connTimeoutMs = 4200, DWORD recvTimeoutMs = 5500,
                        bool directNoProxy = false) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    (void)fixture_boundary::BlockExternal();
    return {};
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    const DWORD accessType = directNoProxy ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET hSession = WinHttpOpen((std::wstring(L"MacDock/") + kMacDockVersionStr).c_str(), accessType, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return {};
    WinHttpSetTimeouts(hSession, connTimeoutMs, connTimeoutMs, connTimeoutMs, recvTimeoutMs);
    HINTERNET hConn = WinHttpConnect(
        hSession, host, https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (!hConn) {
        WinHttpCloseHandle(hSession);
        return {};
    }
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
    std::string body;
    if (hReq && WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
            constexpr size_t kMaxBodyBytes = 1024 * 1024;
            constexpr DWORD kMaxChunkBytes = 32768;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && body.size() < kMaxBodyBytes) {
                const size_t remaining = kMaxBodyBytes - body.size();
                const DWORD toRead = static_cast<DWORD>(
                    std::min<size_t>({static_cast<size_t>(avail), static_cast<size_t>(kMaxChunkBytes), remaining}));
                const size_t old = body.size();
                body.resize(old + toRead);
                DWORD read = 0;
                if (!WinHttpReadData(hReq, body.data() + old, toRead, &read) || read == 0) {
                    body.resize(old);
                    break;
                }
                body.resize(old + read);
            }
        }
    }
    if (hReq) WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);
    return body;
#endif
}

std::wstring FromGbkOrUtf8(const std::string& bytes) {
    if (bytes.empty()) return {};
    const int utf8Len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                            static_cast<int>(bytes.size()), nullptr, 0);
    if (utf8Len > 0) {
        std::wstring out(utf8Len, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()),
                            out.data(), utf8Len);
        return out;
    }
    const int gbkLen = MultiByteToWideChar(936, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (gbkLen > 0) {
        std::wstring out(gbkLen, L'\0');
        MultiByteToWideChar(936, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), gbkLen);
        return out;
    }
    return Str::FromUtf8(bytes);
}

struct GeoLoc {
    bool valid = false;
    std::wstring city;
    std::wstring province;
    double lat = 0.0;
    double lon = 0.0;
};

// 查找离指定经纬度最近的内置城市（用于系统 Geolocator 拿到坐标后秒转准确中文城市名）
std::wstring FindNearestBuiltInCityName(double lat, double lon, double maxDegSq = 1.6) {
    double bestDistSq = maxDegSq;
    std::wstring bestName;
    for (const auto& c : kBuiltInCities) {
        const double dLat = c.lat - lat;
        const double dLon = c.lon - lon;
        const double d2 = dLat * dLat + dLon * dLon;
        if (d2 < bestDistSq) {
            bestDistSq = d2;
            bestName = c.nameZh;
        }
    }
    return bestName;
}

// 反向地理编码（针对不在内置表内的中小城镇，基于 BigDataCloud 免费中文反查）
std::wstring ReverseGeocodeCityName(double lat, double lon) {
    wchar_t pathBuf[256]{};
    swprintf_s(pathBuf, L"/data/reverse-geocode-client?latitude=%.4f&longitude=%.4f&localityLanguage=zh", lat, lon);
    const std::string raw = HttpGetBody(L"api.bigdatacloud.net", pathBuf, true, 2600, 3200, false);
    if (raw.empty()) return {};
    JsonObject obj{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(raw), obj) || !obj) return {};
    std::wstring city = ReadJsonStr(obj, L"city");
    if (city.empty()) city = ReadJsonStr(obj, L"locality");
    if (city.empty()) city = ReadJsonStr(obj, L"principalSubdivision");
    return StripAdminSuffix(city);
}

// 通过内置库 + Open-Meteo 多候选地理编码（含省份与 CN 优先级校验）将任意中英文城市解析为精准经纬度
bool GeocodeCityName(const std::wstring& cityQuery, GeoLoc& out, const std::wstring& provinceHint = L"") {
    const std::wstring cleanQuery = Str::Trim(cityQuery);
    if (cleanQuery.empty()) return false;

    // 1) 优先命中内置高精度中国+全球城市坐标表（0ms 零误差且自动规范为中文名，如 Beijing -> 北京）
    WeatherCityMatch builtIn;
    if (WeatherService::LookupBuiltInCity(cleanQuery, builtIn, provinceHint)) {
        out.valid = true;
        out.lat = builtIn.lat;
        out.lon = builtIn.lon;
        out.city = builtIn.displayName;
        out.province = builtIn.province;
        return true;
    }

    // 2) Open-Meteo Geocoding 多候选 (count=8) + 省份/中国区交叉评分筛选，保留区县名防异地漂移
    std::wstring q = cleanQuery;
    if (q.size() >= 3 && q.back() == L'市') {
        q.pop_back();
    }
    const std::wstring path = L"/v1/search?name=" + UrlEncode(q) + L"&count=8&language=zh&format=json";
    const std::string raw = HttpGetBody(L"geocoding-api.open-meteo.com", path, true, 3600, 4600, false);
    if (raw.empty()) return false;
    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(raw), root) || !root || !root.HasKey(L"results")) return false;
    const auto v = root.Lookup(L"results");
    if (v.ValueType() != JsonValueType::Array || v.GetArray().Size() == 0) return false;

    const auto arr = v.GetArray();
    const std::wstring provClean = StripAdminSuffix(provinceHint);
    bool hasCjkQuery = false;
    for (wchar_t ch : cleanQuery) {
        if (ch >= 0x4E00 && ch <= 0x9FFF) {
            hasCjkQuery = true;
            break;
        }
    }

    int bestScore = -10000;
    GeoLoc bestLoc;
    for (uint32_t i = 0; i < arr.Size(); ++i) {
        if (arr.GetAt(i).ValueType() != JsonValueType::Object) continue;
        const auto o = arr.GetAt(i).GetObject();
        bool okLat = false, okLon = false;
        const double lat = ReadJsonNum(o, L"latitude", 0.0, &okLat);
        const double lon = ReadJsonNum(o, L"longitude", 0.0, &okLon);
        if (!okLat || !okLon) continue;

        const std::wstring name = ReadJsonStr(o, L"name", cleanQuery);
        const std::wstring cc = ReadJsonStr(o, L"country_code");
        const std::wstring admin1 = ReadJsonStr(o, L"admin1");
        const double pop = ReadJsonNum(o, L"population", 0.0);

        int score = static_cast<int>(10 - i);
        if (StripAdminSuffix(name) == q || name == cleanQuery) score += 40;
        if (!provClean.empty() && admin1.find(provClean) != std::wstring::npos) score += 120;
        if (hasCjkQuery && (cc == L"CN" || cc == L"HK" || cc == L"MO" || cc == L"TW")) score += 65;
        if (pop > 500000.0) score += 25;
        else if (pop > 100000.0) score += 12;

        if (score > bestScore) {
            bestScore = score;
            bestLoc.valid = true;
            bestLoc.lat = lat;
            bestLoc.lon = lon;
            bestLoc.city = !out.city.empty() ? StripAdminSuffix(out.city) : StripAdminSuffix(name);
            bestLoc.province = admin1;
        }
    }
    if (!bestLoc.valid) return false;
    out = std::move(bestLoc);
    return true;
}

// 尝试 Windows 系统级原生地理定位（基于 Wi-Fi BSSID / 硬件位置，完全免疫 VPN/TUN 代理与跨省运营商出口漂移）
bool TryWindowsSystemGeolocation(GeoLoc& out) {
    try {
        using namespace winrt::Windows::Devices::Geolocation;
        auto accessOp = Geolocator::RequestAccessAsync();
        if (accessOp.wait_for(std::chrono::milliseconds(900)) != winrt::Windows::Foundation::AsyncStatus::Completed) {
            return false;
        }
        if (accessOp.GetResults() != GeolocationAccessStatus::Allowed) {
            return false;
        }
        Geolocator locator;
        locator.DesiredAccuracyInMeters(3000);
        auto posOp = locator.GetGeopositionAsync(std::chrono::minutes(15), std::chrono::milliseconds(2200));
        if (posOp.wait_for(std::chrono::milliseconds(2400)) != winrt::Windows::Foundation::AsyncStatus::Completed) {
            return false;
        }
        const auto pos = posOp.GetResults();
        if (!pos || !pos.Coordinate()) return false;
        const auto pt = pos.Coordinate().Point().Position();
        if (!std::isfinite(pt.Latitude) || !std::isfinite(pt.Longitude)) return false;

        out.valid = true;
        out.lat = pt.Latitude;
        out.lon = pt.Longitude;
        // 优先 0ms 匹配本地内置高精度城市表（~35km 内直出），未命中再走海外反查接口，彻底消除 5.8s 首开阻塞！
        std::wstring revCity = FindNearestBuiltInCityName(out.lat, out.lon, 0.14);
        if (revCity.empty()) revCity = ReverseGeocodeCityName(out.lat, out.lon);
        if (revCity.empty()) revCity = FindNearestBuiltInCityName(out.lat, out.lon, 2.0);
        out.city = revCity.empty() ? L"当前位置" : revCity;
        return true;
    } catch (...) {
        return false;
    }
}

// 多源精准自动定位：
// 1. Windows 系统级 Geolocation（免受代理/VPN 影响）
// 2. 百度企服高精度国内区县级 IP 定位（直连 NO_PROXY，比 pconline 更稳定精准）
// 3. 太平洋网络国内直连 IP 定位（带省份 admin1 联合校验）
// 4. ip-api.com（中文） / ipwho.is
GeoLoc ResolveAutoLocation() {
    GeoLoc loc;

    // 源 0：Windows 系统级定位（已授予定位权限时最高精度、完全免疫 TUN/VPN）
    if (TryWindowsSystemGeolocation(loc)) {
        return loc;
    }

    // 源 1：百度企服国内高精度区县 IP 定位（HTTPS + 尊重用户系统代理，代理失败再直连回退）
    for (bool direct : {false, true}) {
        const std::string raw =
            HttpGetBody(L"qifu-api.baidubce.com", L"/ip/local/geo/v1/district", true, 2800, 3500, direct);
        if (!raw.empty()) {
            JsonObject obj{nullptr};
            if (JsonObject::TryParse(Str::FromUtf8(raw), obj) && obj && obj.HasKey(L"data") &&
                obj.Lookup(L"data").ValueType() == JsonValueType::Object) {
                const auto data = obj.Lookup(L"data").GetObject();
                const std::wstring prov = StripAdminSuffix(ReadJsonStr(data, L"prov"));
                std::wstring city = StripAdminSuffix(ReadJsonStr(data, L"city"));
                const std::wstring dist = Str::Trim(ReadJsonStr(data, L"district"));
                if (city.empty()) city = prov;
                if (!city.empty()) {
                    loc.city = city;
                    loc.province = prov;
                    bool okLat = false, okLon = false;
                    const double lat = ReadJsonNum(data, L"lat", 0.0, &okLat);
                    const double lon = ReadJsonNum(data, L"lng", 0.0, &okLon);
                    if (okLat && okLon && std::fabs(lat) > 0.1 && std::fabs(lon) > 0.1) {
                        loc.valid = true;
                        loc.lat = lat;
                        loc.lon = lon;
                        if (!dist.empty() && dist != city && dist.size() <= 5 && city.size() <= 4) {
                            loc.city = city + L" · " + dist;
                        }
                        return loc;
                    }
                    if (GeocodeCityName(city, loc, prov)) {
                        return loc;
                    }
                }
            }
        }
    }

    // 源 2：太平洋网络国内 IP 定位（HTTPS + 尊重系统代理，省+市联合校验防同名异地）
    for (bool direct : {false, true}) {
        const std::string raw = HttpGetBody(L"whois.pconline.com.cn", L"/ipJson.jsp?json=true", true, 3000, 3600, direct);
        if (!raw.empty()) {
            std::wstring wraw = FromGbkOrUtf8(raw);
            // 防偶发 JSONP 包裹
            const size_t lb = wraw.find(L'{');
            const size_t rb = wraw.rfind(L'}');
            if (lb != std::wstring::npos && rb != std::wstring::npos && rb > lb) {
                wraw = wraw.substr(lb, rb - lb + 1);
            }
            JsonObject obj{nullptr};
            if (JsonObject::TryParse(wraw, obj) && obj) {
                const std::wstring pro = StripAdminSuffix(ReadJsonStr(obj, L"pro"));
                std::wstring city = StripAdminSuffix(ReadJsonStr(obj, L"city"));
                if (city.empty()) city = pro;
                if (!city.empty()) {
                    loc.city = city;
                    loc.province = pro;
                    if (GeocodeCityName(city, loc, pro)) {
                        return loc;
                    }
                }
            }
        }
    }

    // 源 3：ipwho.is（全链路 HTTPS，彻底移除明文 http://ip-api.com）
    {
        const std::string raw = HttpGetBody(L"ipwho.is", L"/", true, 3500, 4200, false);
        if (!raw.empty()) {
            JsonObject obj{nullptr};
            if (JsonObject::TryParse(Str::FromUtf8(raw), obj) && obj) {
                bool okLat = false, okLon = false;
                const double lat = ReadJsonNum(obj, L"latitude", 0.0, &okLat);
                const double lon = ReadJsonNum(obj, L"longitude", 0.0, &okLon);
                if (okLat && okLon) {
                    loc.valid = true;
                    loc.lat = lat;
                    loc.lon = lon;
                    std::wstring c = ReadJsonStr(obj, L"city", L"本地天气");
                    WeatherCityMatch builtIn;
                    if (WeatherService::LookupBuiltInCity(c, builtIn)) c = builtIn.displayName;
                    loc.city = c;
                    return loc;
                }
            }
        }
    }

    // 源 4：GeoJS HTTPS 兜底
    {
        const std::string raw = HttpGetBody(L"get.geojs.io", L"/v1/ip/geo.json", true, 3500, 4200, false);
        if (!raw.empty()) {
            JsonObject obj{nullptr};
            if (JsonObject::TryParse(Str::FromUtf8(raw), obj) && obj) {
                bool okLat = false, okLon = false;
                const double lat = ReadJsonNum(obj, L"latitude", 0.0, &okLat);
                const double lon = ReadJsonNum(obj, L"longitude", 0.0, &okLon);
                if (okLat && okLon) {
                    loc.valid = true;
                    loc.lat = lat;
                    loc.lon = lon;
                    std::wstring c = StripAdminSuffix(ReadJsonStr(obj, L"city", L"本地天气"));
                    WeatherCityMatch builtIn;
                    if (WeatherService::LookupBuiltInCity(c, builtIn)) c = builtIn.displayName;
                    loc.city = c;
                    return loc;
                }
            }
        }
    }

    return loc;
}

void ClassifyWmoCode(int wmo, int& outIconKind, std::wstring& outCond) {
    if (wmo == 0) {
        outIconKind = 0;
        outCond = L"晴朗";
    } else if (wmo == 1) {
        outIconKind = 0;
        outCond = L"大部晴朗";
    } else if (wmo == 2) {
        outIconKind = 1;
        outCond = L"局部多云";
    } else if (wmo == 3) {
        outIconKind = 1;
        outCond = L"阴天";
    } else if (wmo == 45 || wmo == 48) {
        outIconKind = 1;
        outCond = L"有雾";
    } else if (wmo >= 51 && wmo <= 57) {
        outIconKind = 2;
        outCond = L"细雨";
    } else if ((wmo >= 61 && wmo <= 67) || (wmo >= 80 && wmo <= 82)) {
        outIconKind = 2;
        outCond = (wmo >= 65 || wmo == 82) ? L"大雨" : ((wmo == 63 || wmo == 81) ? L"中雨" : L"小雨");
    } else if ((wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86) {
        outIconKind = 3;
        outCond = (wmo >= 75 || wmo == 86) ? L"大雪" : L"降雪";
    } else if (wmo >= 95) {
        outIconKind = 4;
        outCond = L"雷阵雨";
    } else {
        outIconKind = 1;
        outCond = L"多云";
    }
}

bool FetchOpenMeteoWeather(const GeoLoc& loc, WeatherSnapshot& parsed) {
    if (!loc.valid) return false;
    wchar_t pathBuf[512]{};
    swprintf_s(pathBuf,
               L"/v1/forecast?latitude=%.4f&longitude=%.4f"
               L"&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,weather_code,wind_speed_10m"
               L"&hourly=temperature_2m,weather_code,is_day&forecast_hours=6"
               L"&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1",
               loc.lat, loc.lon);
    const std::string raw = HttpGetBody(L"api.open-meteo.com", pathBuf, true, 4200, 5500, false);
    if (raw.empty()) return false;

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(raw), root) || !root || !root.HasKey(L"current")) return false;
    const auto curVal = root.Lookup(L"current");
    if (curVal.ValueType() != JsonValueType::Object) return false;
    const auto cur = curVal.GetObject();

    bool okTemp = false;
    const double temp = ReadJsonNum(cur, L"temperature_2m", 0.0, &okTemp);
    if (!okTemp) return false;
    const double feels = ReadJsonNum(cur, L"apparent_temperature", temp);
    const double hum = ReadJsonNum(cur, L"relative_humidity_2m", 50.0);
    const double wind = ReadJsonNum(cur, L"wind_speed_10m", 0.0);
    const int isDayNum = static_cast<int>(std::lround(ReadJsonNum(cur, L"is_day", 1.0)));
    const int wmo = static_cast<int>(std::lround(ReadJsonNum(cur, L"weather_code", 2.0)));

    parsed.isDay = (isDayNum != 0);
    parsed.tempC = std::to_wstring(static_cast<int>(std::lround(temp)));
    parsed.feelsLikeC = std::to_wstring(static_cast<int>(std::lround(feels)));
    parsed.humidity = std::to_wstring(static_cast<int>(std::lround(hum))) + L"%";
    parsed.windKmh = std::to_wstring(static_cast<int>(std::lround(wind))) + L" km/h";
    ClassifyWmoCode(wmo, parsed.iconKind, parsed.condition);
    parsed.city = loc.city.empty() ? L"本地天气" : loc.city;

    if (root.HasKey(L"daily") && root.Lookup(L"daily").ValueType() == JsonValueType::Object) {
        const auto daily = root.Lookup(L"daily").GetObject();
        auto firstArrNum = [&](std::wstring_view key, double defVal) -> int {
            if (!daily.HasKey(key) || daily.Lookup(key).ValueType() != JsonValueType::Array) {
                return static_cast<int>(std::lround(defVal));
            }
            const auto arr = daily.Lookup(key).GetArray();
            if (arr.Size() == 0 || arr.GetAt(0).ValueType() != JsonValueType::Number) {
                return static_cast<int>(std::lround(defVal));
            }
            return static_cast<int>(std::lround(arr.GetAt(0).GetNumber()));
        };
        const int hi = firstArrNum(L"temperature_2m_max", temp + 3.0);
        const int lo = firstArrNum(L"temperature_2m_min", temp - 3.0);
        parsed.tempHighC = std::to_wstring(hi);
        parsed.tempLowC = std::to_wstring(lo);
        parsed.highLow = L"最高 " + parsed.tempHighC + L"° 最低 " + parsed.tempLowC + L"°";
    }

    // 解析未来 5 小时逐时预报（首槽为「现在」）
    parsed.hourly.clear();
    if (root.HasKey(L"hourly") && root.Lookup(L"hourly").ValueType() == JsonValueType::Object) {
        const auto hObj = root.Lookup(L"hourly").GetObject();
        if (hObj.HasKey(L"time") && hObj.HasKey(L"temperature_2m") && hObj.HasKey(L"weather_code") &&
            hObj.Lookup(L"time").ValueType() == JsonValueType::Array &&
            hObj.Lookup(L"temperature_2m").ValueType() == JsonValueType::Array &&
            hObj.Lookup(L"weather_code").ValueType() == JsonValueType::Array) {
            const auto tArr = hObj.Lookup(L"time").GetArray();
            const auto tmpArr = hObj.Lookup(L"temperature_2m").GetArray();
            const auto codeArr = hObj.Lookup(L"weather_code").GetArray();
            const bool hasIsDayArr =
                hObj.HasKey(L"is_day") && hObj.Lookup(L"is_day").ValueType() == JsonValueType::Array;
            const uint32_t count = std::min<uint32_t>(
                5u, std::min<uint32_t>({tArr.Size(), tmpArr.Size(), codeArr.Size()}));
            for (uint32_t i = 0; i < count; ++i) {
                WeatherHourlySlot slot;
                if (i == 0) {
                    slot.hourLabel = L"现在";
                    slot.tempC = parsed.tempC;
                    slot.iconKind = parsed.iconKind;
                    slot.isDay = parsed.isDay;
                } else {
                    std::wstring iso =
                        (tArr.GetAt(i).ValueType() == JsonValueType::String) ? std::wstring(tArr.GetAt(i).GetString()) : L"";
                    // ISO 格式: "2026-12-02T15:00"
                    const size_t tPos = iso.find(L'T');
                    if (tPos != std::wstring::npos && tPos + 3 <= iso.size()) {
                        const int hr = _wtoi(iso.substr(tPos + 1, 2).c_str());
                        slot.hourLabel = std::to_wstring(hr) + L"时";
                    } else {
                        slot.hourLabel = L"+" + std::to_wstring(i) + L"h";
                    }
                    const double tv =
                        (tmpArr.GetAt(i).ValueType() == JsonValueType::Number) ? tmpArr.GetAt(i).GetNumber() : temp;
                    slot.tempC = std::to_wstring(static_cast<int>(std::lround(tv)));
                    const int hwmo = (codeArr.GetAt(i).ValueType() == JsonValueType::Number)
                                         ? static_cast<int>(std::lround(codeArr.GetAt(i).GetNumber()))
                                         : wmo;
                    std::wstring dummyCond;
                    ClassifyWmoCode(hwmo, slot.iconKind, dummyCond);
                    if (hasIsDayArr && i < hObj.Lookup(L"is_day").GetArray().Size() &&
                        hObj.Lookup(L"is_day").GetArray().GetAt(i).ValueType() == JsonValueType::Number) {
                        slot.isDay = (hObj.Lookup(L"is_day").GetArray().GetAt(i).GetNumber() >= 0.5);
                    } else {
                        slot.isDay = parsed.isDay;
                    }
                }
                parsed.hourly.push_back(std::move(slot));
            }
        }
    }

    parsed.loaded = true;
    return true;
}

int ClassifyWttrCode(int code) {
    if (code == 113) return 0;  // 晴
    if (code == 200 || code == 386 || code == 389 || code == 392 || code == 395) return 4;  // 雷阵雨
    if (code == 179 || code == 227 || code == 230 || (code >= 320 && code <= 338) || code == 368 ||
        code == 371) {
        return 3;  // 雪
    }
    if (code >= 176) return 2;  // 雨/雾雨
    return 1;                   // 多云/阴
}

int ParseWttrHour24(const std::wstring& localObsDateTime) {
    // 示例: "2026-12-09 03:15 PM" 或 "2026-12-09 15:15"
    const size_t sp = localObsDateTime.find(L' ');
    if (sp == std::wstring::npos || sp + 1 >= localObsDateTime.size()) return -1;
    int hr = _wtoi(localObsDateTime.c_str() + sp + 1);
    const bool isPm = (localObsDateTime.find(L"PM") != std::wstring::npos ||
                       localObsDateTime.find(L"pm") != std::wstring::npos);
    const bool isAm = (localObsDateTime.find(L"AM") != std::wstring::npos ||
                       localObsDateTime.find(L"am") != std::wstring::npos);
    if (isPm && hr < 12) hr += 12;
    else if (isAm && hr == 12) hr = 0;
    return (hr >= 0 && hr <= 23) ? hr : -1;
}

bool FetchWttrFallback(const std::wstring& cityQuery, const std::wstring& displayCity, WeatherSnapshot& parsed) {
    const std::wstring path = L"/" + (cityQuery.empty() ? L"" : UrlEncode(cityQuery)) + L"?format=j1&lang=zh-cn";
    const std::string raw = HttpGetBody(L"wttr.in", path, true, 4500, 6000, false);
    if (raw.empty()) return false;

    SYSTEMTIME lt{};
    GetLocalTime(&lt);
    int targetHour = static_cast<int>(lt.wHour);
    parsed.isDay = (targetHour >= 6 && targetHour < 19);

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(raw), root) || !root) return false;
    if (root.HasKey(L"current_condition") &&
        root.Lookup(L"current_condition").ValueType() == JsonValueType::Array) {
        const auto ccArr = root.Lookup(L"current_condition").GetArray();
        if (ccArr.Size() > 0 && ccArr.GetAt(0).ValueType() == JsonValueType::Object) {
            const auto cc = ccArr.GetAt(0).GetObject();
            parsed.tempC = ReadJsonStr(cc, L"temp_C", L"--");
            parsed.feelsLikeC = ReadJsonStr(cc, L"FeelsLikeC", parsed.tempC);
            parsed.humidity = ReadJsonStr(cc, L"humidity", L"--") + L"%";
            const std::wstring wind = ReadJsonStr(cc, L"windspeedKmph", L"");
            if (!wind.empty()) parsed.windKmh = wind + L" km/h";
            const int code = _wtoi(ReadJsonStr(cc, L"weatherCode", L"116").c_str());
            parsed.iconKind = ClassifyWttrCode(code);
            std::wstring desc = FirstArrayObjValue(cc, L"lang_zh-cn", L"value");
            if (desc.empty()) desc = FirstArrayObjValue(cc, L"weatherDesc", L"value");
            if (!desc.empty()) parsed.condition = desc;
            const int obsHr = ParseWttrHour24(ReadJsonStr(cc, L"localObsDateTime"));
            if (obsHr >= 0) {
                targetHour = obsHr;
                parsed.isDay = (obsHr >= 6 && obsHr < 19);
            }
            parsed.loaded = true;
        }
    }
    if (!displayCity.empty()) {
        parsed.city = displayCity;
    } else if (root.HasKey(L"nearest_area") &&
               root.Lookup(L"nearest_area").ValueType() == JsonValueType::Array) {
        const auto naArr = root.Lookup(L"nearest_area").GetArray();
        if (naArr.Size() > 0 && naArr.GetAt(0).ValueType() == JsonValueType::Object) {
            const std::wstring area =
                FirstArrayObjValue(naArr.GetAt(0).GetObject(), L"areaName", L"value");
            if (!area.empty()) parsed.city = area;
        }
    }
    if (root.HasKey(L"weather") && root.Lookup(L"weather").ValueType() == JsonValueType::Array) {
        const auto wArr = root.Lookup(L"weather").GetArray();
        if (wArr.Size() > 0 && wArr.GetAt(0).ValueType() == JsonValueType::Object) {
            const auto day0 = wArr.GetAt(0).GetObject();
            const std::wstring hi = ReadJsonStr(day0, L"maxtempC", L"--");
            const std::wstring lo = ReadJsonStr(day0, L"mintempC", L"--");
            parsed.tempHighC = hi;
            parsed.tempLowC = lo;
            parsed.highLow = L"最高 " + hi + L"° 最低 " + lo + L"°";

            // 解析逐时槽位（补齐 wttr.in 兜底时的未来预报条，按目标城市本地时间判定昼夜）
            if (day0.HasKey(L"hourly") && day0.Lookup(L"hourly").ValueType() == JsonValueType::Array) {
                const auto hArr = day0.Lookup(L"hourly").GetArray();
                parsed.hourly.clear();
                WeatherHourlySlot nowSlot;
                nowSlot.hourLabel = L"现在";
                nowSlot.tempC = parsed.tempC;
                nowSlot.iconKind = parsed.iconKind;
                nowSlot.isDay = parsed.isDay;
                parsed.hourly.push_back(std::move(nowSlot));
                for (uint32_t hiIdx = 0; hiIdx < hArr.Size() && parsed.hourly.size() < 5; ++hiIdx) {
                    if (hArr.GetAt(hiIdx).ValueType() != JsonValueType::Object) continue;
                    const auto ho = hArr.GetAt(hiIdx).GetObject();
                    const int slotHr = _wtoi(ReadJsonStr(ho, L"time", L"0").c_str()) / 100;
                    if (slotHr <= targetHour) continue;
                    WeatherHourlySlot sl;
                    sl.hourLabel = std::to_wstring(slotHr) + L"时";
                    sl.tempC = ReadJsonStr(ho, L"tempC", parsed.tempC);
                    sl.iconKind = ClassifyWttrCode(_wtoi(ReadJsonStr(ho, L"weatherCode", L"116").c_str()));
                    sl.isDay = (slotHr >= 6 && slotHr < 19);
                    parsed.hourly.push_back(std::move(sl));
                }
            }
        }
    }
    return parsed.loaded;
}

}  // namespace

bool WeatherService::LookupBuiltInCity(const std::wstring& query, WeatherCityMatch& outMatch,
                                       const std::wstring& provinceHint) {
    const std::wstring norm = NormalizeCityToken(query);
    if (norm.empty()) return false;
    const std::wstring provClean = StripAdminSuffix(provinceHint);

    int bestScore = 0;
    const BuiltInCityEntry* best = nullptr;
    for (const auto& c : kBuiltInCities) {
        const std::wstring zh = c.nameZh;
        const std::wstring aliases = c.aliases;
        int score = 0;
        if (zh == norm || zh == Str::Trim(query)) {
            score = 100;
        } else {
            // 精确匹配别名中的单词（如 "beijing", "sh", "xian"）
            std::wstring tok;
            for (size_t i = 0; i <= aliases.size(); ++i) {
                if (i == aliases.size() || aliases[i] == L' ') {
                    if (!tok.empty() && tok == norm) {
                        score = 92;
                        break;
                    }
                    tok.clear();
                } else {
                    tok.push_back(aliases[i]);
                }
            }
        }
        if (score == 0) continue;
        if (!provClean.empty() && std::wstring(c.province).find(provClean) != std::wstring::npos) {
            score += 40;
        }
        if (score > bestScore) {
            bestScore = score;
            best = &c;
        }
    }
    if (!best) return false;
    outMatch.displayName = best->nameZh;
    outMatch.province = best->province;
    outMatch.lat = best->lat;
    outMatch.lon = best->lon;
    return true;
}

std::vector<WeatherCityMatch> WeatherService::SearchBuiltInCities(const std::wstring& query, size_t maxCount) {
    std::vector<WeatherCityMatch> out;
    if (maxCount == 0) return out;
    const std::wstring norm = NormalizeCityToken(query);
    if (norm.empty()) {
        for (size_t i = 0; i < ARRAYSIZE(kBuiltInCities) && out.size() < maxCount; ++i) {
            out.push_back({kBuiltInCities[i].nameZh, kBuiltInCities[i].province, kBuiltInCities[i].lat,
                           kBuiltInCities[i].lon});
        }
        return out;
    }

    struct Scored {
        int score;
        const BuiltInCityEntry* e;
    };
    std::vector<Scored> hits;
    for (const auto& c : kBuiltInCities) {
        const std::wstring zh = c.nameZh;
        const std::wstring al = c.aliases;
        const std::wstring pr = c.province;
        int sc = 0;
        if (zh == norm) sc = 120;
        else if (zh.rfind(norm, 0) == 0) sc = 95;
        else if (zh.find(norm) != std::wstring::npos) sc = 80;
        else if (al.find(norm) != std::wstring::npos) sc = 72;
        else if (pr.find(norm) != std::wstring::npos) sc = 50;
        if (sc > 0) hits.push_back({sc, &c});
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Scored& a, const Scored& b) { return a.score > b.score; });
    for (const auto& h : hits) {
        out.push_back({h.e->nameZh, h.e->province, h.e->lat, h.e->lon});
        if (out.size() >= maxCount) break;
    }
    return out;
}

WeatherService::WeatherService() : m_state(std::make_shared<SharedState>()) {}

WeatherService::~WeatherService() {
    if (m_state) m_state->shuttingDown.store(true);
}

void WeatherService::RequestRefresh(const std::wstring& city, bool force) {
    if (!m_state) return;
    const std::wstring cleanCity = Str::Trim(city);
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        const auto now = std::chrono::steady_clock::now();
        const bool sameCity = (cleanCity == m_state->lastCity);
        const auto elapsedSec =
            std::chrono::duration_cast<std::chrono::seconds>(now - m_state->lastFetch).count();
        const bool freshEnough = m_state->snap.loaded && elapsedSec < 25 * 60;
        const bool backoffFail = !m_state->snap.loaded && (m_state->lastFetch.time_since_epoch().count() > 0) &&
                                 elapsedSec < 12;
        if (!force && sameCity && (freshEnough || backoffFail)) return;

        m_state->snap.loading = true;
        // 严格在持锁区间原子检查并占领 fetching，彻底消灭并发切城时的 Lost Wakeup！
        if (m_state->fetching.load(std::memory_order_acquire)) {
            m_state->hasPending = true;
            m_state->pendingCity = cleanCity;
            m_state->pendingForce = force || !sameCity;
            return;
        }
        m_state->fetching.store(true, std::memory_order_release);
    }

    auto state = m_state;
    std::thread([state, cleanCity]() {
        ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
        std::wstring curCity = cleanCity;
        for (;;) {
            try {
                FetchWorker(state, curCity);
            } catch (...) {
            }
            if (state->shuttingDown.load()) break;

            bool runNext = false;
            {
                std::lock_guard<std::mutex> lk(state->mutex);
                if (state->hasPending) {
                    curCity = state->pendingCity;
                    state->hasPending = false;
                    state->pendingForce = false;
                    state->snap.loading = true;
                    runNext = true;
                } else {
                    state->snap.loading = false;
                    state->fetching.store(false, std::memory_order_release);
                }
            }
            if (!runNext) break;
        }
        if (state->shuttingDown.load()) {
            std::lock_guard<std::mutex> lk(state->mutex);
            state->snap.loading = false;
            state->fetching.store(false, std::memory_order_release);
        }
    }).detach();
}

void WeatherService::FetchWorker(const std::shared_ptr<SharedState>& state, std::wstring city) {
    WeatherSnapshot parsed;
    parsed.loading = false;
    parsed.isAutoLocation = city.empty();

    GeoLoc loc;
    if (city.empty()) {
        loc = ResolveAutoLocation();
    } else {
        GeocodeCityName(city, loc);
    }

    bool ok = false;
    if (loc.valid) {
        ok = FetchOpenMeteoWeather(loc, parsed);
    }
    if (!ok) {
        const std::wstring displayCity = !loc.city.empty() ? loc.city : city;
        const std::wstring wttrQuery = !city.empty() ? city : loc.city;
        ok = FetchWttrFallback(wttrQuery, displayCity, parsed);
    }

    if (state->shuttingDown.load()) return;
    std::lock_guard<std::mutex> lock(state->mutex);
    const bool citySwitched = (city != state->lastCity);
    state->lastCity = city;
    state->lastFetch = std::chrono::steady_clock::now();
    if (ok && parsed.loaded) {
        parsed.isAutoLocation = city.empty();
        state->snap = std::move(parsed);
    } else {
        if (citySwitched) {
            // 切换新城市拉取失败时彻底清空上一城旧温度/逐时数据，杜绝张冠李戴且进入 12s 快速重试而非 25 分钟锁死
            state->snap = WeatherSnapshot{};
            state->snap.loaded = false;
            state->snap.loading = false;
            state->snap.isAutoLocation = city.empty();
            state->snap.city = city.empty() ? L"定位中…" : city;
            state->snap.condition = L"获取失败（点击重试）";
        } else {
            state->snap.loading = false;
            if (!state->snap.loaded) {
                state->snap.condition = L"离线（点击刷新）";
            }
        }
    }
}

WeatherSnapshot WeatherService::Snapshot() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->snap;
}
