// 第三方基础卡片提供方：清单/数据解析、限制、路径安全、坏包隔离、快照保留与卸载。
#include "pch.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "widgets/ProviderStore.h"

using namespace widget_providers;
using widget_gallery::Large;
using widget_gallery::Medium;
using widget_gallery::Small;
namespace fs = std::filesystem;

static void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

static void WriteFile(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

static void PutBE(std::string& s, unsigned long v, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

static std::string PngHeader(unsigned long w, unsigned long h) {
    std::string s("\x89PNG\r\n\x1a\n", 8);
    PutBE(s, 13, 4);
    s += "IHDR";
    PutBE(s, w, 4);
    PutBE(s, h, 4);
    s += std::string("\x08\x06\0\0\0", 5);
    s += std::string(4, '\0');
    return s;
}

static std::string JpegHeader(unsigned long w, unsigned long h) {
    std::string s("\xFF\xD8\xFF\xE0", 4);
    PutBE(s, 4, 2);
    s += std::string(2, '\0');
    s += std::string("\xFF\xC0", 2);
    PutBE(s, 17, 2);
    s.push_back('\x08');
    PutBE(s, h, 2);
    PutBE(s, w, 2);
    s += std::string(12, '\0');
    s += std::string("\xFF\xD9", 2);
    return s;
}

static void ImageHeaderTests() {
    std::uint32_t iw = 0, ih = 0;
    check(ImageHeaderSize(PngHeader(64, 48), &iw, &ih) && iw == 64 && ih == 48, "png header size");
    check(ImageHeaderSize(JpegHeader(800, 600), &iw, &ih) && iw == 800 && ih == 600, "jpeg SOF size after APP0");
    check(!ImageHeaderSize(std::string(128, '\x7f'), &iw, &ih), "garbage is not an image");
    check(!ImageHeaderSize(PngHeader(0, 10), &iw, &ih), "zero dimension refused");
    check(!ImageHeaderSize(PngHeader(64, 48).substr(0, 20), &iw, &ih), "truncated png refused");
    check(!ImageHeaderSize(std::string("\xFF\xD8\xFF\xDA\x00\x04\x00\x00", 8), &iw, &ih), "jpeg without SOF before SOS");
}

static const char* kManifest = R"({"protocol":1,"providerId":"org.example","appName":"示例应用","widgets":[
  {"id":"tasks","name":"待办","template":"list","sizes":["small","medium","huge"],"data":"data.json"},
  {"id":"tasks","name":"重复","template":"list","sizes":["small"],"data":"data.json"},
  {"id":"nosize","name":"无尺寸","template":"summary","sizes":["huge"],"data":"data.json"},
  {"id":"badtpl","name":"坏模板","template":"html","sizes":["small"],"data":"data.json"},
  {"id":"../x","name":"坏 ID","template":"summary","sizes":["small"],"data":"data.json"},
  {"id":"escape","name":"越界","template":"summary","sizes":["small"],"data":"..\\..\\secret.json"},
  {"id":"absolute","name":"绝对路径","template":"summary","sizes":["small"],"data":"C:\\Windows\\win.ini"},
  {"id":"weather","name":"摘要","template":"summary","sizes":["large","small"],"data":"sub/weather.json"}]})";

int main() {
    ImageHeaderTests();
    // ---- 清单解析 ----
    ProviderManifest m;
    std::wstring err;
    check(ParseManifest(L"org.example", kManifest, &m, &err), "valid manifest parses");
    check(m.providerId == L"org.example" && m.appName == L"示例应用", "manifest identity");
    check(m.widgets.size() == 2, "invalid/duplicate widgets dropped");
    check(m.widgets[0].id == L"tasks" && m.widgets[0].templateKind == L"list", "first widget kept");
    check(m.widgets[0].sizes.size() == 2 && m.widgets[0].sizes[0] == Small && m.widgets[0].sizes[1] == Medium,
          "unknown size filtered");
    check(m.widgets[1].id == L"weather" && m.widgets[1].dataFile == L"sub/weather.json", "nested relative data ok");
    check(m.widgets[1].sizes.size() == 2 && m.widgets[1].sizes[0] == Small && m.widgets[1].sizes[1] == Large,
          "sizes normalized to small→large order");

    check(!ParseManifest(L"org.example", R"({"protocol":2,"providerId":"org.example","widgets":[]})", &m, &err),
          "unknown protocol rejected");
    check(!ParseManifest(L"org.other", kManifest, &m, &err), "providerId must match folder");
    check(!ParseManifest(L"macdock", R"({"protocol":1,"providerId":"macdock","widgets":[{"id":"a","template":"summary","sizes":["small"],"data":"d.json"}]})", &m, &err),
          "builtin namespace reserved");
    check(!ParseManifest(L"org.example", R"({"protocol":1,"providerId":"org.example","widgets":[)", &m, &err),
          "half-written manifest rejected");
    check(!ParseManifest(L"org.example", R"({"protocol":1,"providerId":"org.example","widgets":[]})", &m, &err),
          "manifest without usable widgets rejected");

    // ---- 数据解析与限制 ----
    CardData d;
    const std::string longTitle(400, 'a');
    std::string items;
    for (int i = 0; i < 20; ++i) items += std::string(i ? "," : "") + R"({"label":"项","value":"1"})";
    check(ParseCardData(R"({"title":")" + longTitle + R"(","value":"42","items":[)" + items + "]}", &d, &err),
          "card data parses");
    check(d.title.size() == kMaxTextChars, "text truncated");
    check(d.items.size() == kMaxListItems, "items capped");
    check(d.value == L"42", "value kept");
    check(!ParseCardData(R"({"title":"半)", &d, &err), "half-written data rejected");

    // ---- 端到端：临时用户目录 ----
    const fs::path root = fs::temp_directory_path() / (L"macdock_provider_test_" + std::to_wstring(GetCurrentProcessId()));
    fs::remove_all(root);
    const fs::path pkg = root / L"org.example";
    WriteFile(pkg / L"manifest.json", kManifest);
    WriteFile(pkg / L"data.json", R"({"title":"今日待办","items":[{"label":"写周报","value":""}],"image":"icon.png"})");
    WriteFile(pkg / L"icon.png", PngHeader(64, 64) + std::string(64, '\0'));
    WriteFile(pkg / L"sub" / L"weather.json", R"({"title":"晴","value":"21°","image":"../../evil.png"})");
    WriteFile(root / L"broken.pkg" / L"manifest.json", "{not json");
    WriteFile(root / L"..bad" / L"manifest.json", kManifest);
    WriteFile(root / L"org.big" / L"manifest.json", std::string(kMaxManifestBytes + 1, ' '));

    ProviderStore store(root.wstring());
    const auto found = store.Scan();
    check(found.size() == 1 && found[0].providerId == L"org.example", "bad packages do not block good one");

    ProviderManifest cold;
    check(store.LoadManifest(L"org.example", &cold) && cold.widgets.size() == 2, "cold start loads by provider id");
    check(!store.LoadManifest(L"../org.example", &cold), "unsafe provider id refused");

    bool stale = true;
    check(store.ReadCard(L"org.example", L"tasks", &d, &stale) && !stale, "fresh card read");
    check(d.title == L"今日待办" && d.items.size() == 1, "card content");
    check(!d.imagePath.empty() && fs::path(d.imagePath).filename() == L"icon.png", "local image resolved");

    check(store.ReadCard(L"org.example", L"weather", &d, &stale) && d.value == L"21°", "nested data read");
    check(d.imagePath.empty(), "image path traversal refused");

    // 半写入：保留最近有效快照
    WriteFile(pkg / L"data.json", R"({"title":"半写)");
    check(store.ReadCard(L"org.example", L"tasks", &d, &stale) && stale && d.title == L"今日待办",
          "half-written data keeps last good snapshot");
    // 过大：同样保留快照
    WriteFile(pkg / L"data.json", std::string(kMaxDataBytes + 1, ' '));
    check(store.ReadCard(L"org.example", L"tasks", &d, &stale) && stale && d.title == L"今日待办",
          "oversized data keeps last good snapshot");
    // 更新数据：刷新
    WriteFile(pkg / L"data.json", R"({"title":"已更新","image":"big.png"})");
    WriteFile(pkg / L"big.png", std::string(kMaxImageBytes + 1, '\x7f'));
    check(store.ReadCard(L"org.example", L"tasks", &d, &stale) && !stale && d.title == L"已更新", "data update picked up");
    check(d.imagePath.empty(), "oversized image refused");
    // 文件小但像素巨大（高压缩比）：按文件头像素尺寸拒绝，避免 UI 线程全分辨率解码
    WriteFile(pkg / L"data.json", R"({"title":"巨图","image":"huge.png"})");
    WriteFile(pkg / L"huge.png", PngHeader(20000, 20000) + std::string(256, '\0'));
    check(store.ReadCard(L"org.example", L"tasks", &d, &stale) && d.title == L"巨图", "huge image data read");
    check(d.imagePath.empty(), "oversized pixel dimensions refused");
    WriteFile(pkg / L"data.json", R"({"title":"坏图","image":"fake.png"})");
    WriteFile(pkg / L"fake.png", std::string(128, '\x7f'));
    check(store.ReadCard(L"org.example", L"tasks", &d, &stale) && d.imagePath.empty(), "non-image bytes refused");
    check(!store.ReadCard(L"org.example", L"missing", &d, &stale), "unknown widget id");

    // 卸载：清单消失后不再可加载（宿主显示可移除的缺失占位）
    fs::remove_all(pkg);
    check(!store.LoadManifest(L"org.example", &cold), "uninstalled provider not loadable");
    check(store.Scan().empty(), "uninstalled provider not listed");

    fs::remove_all(root);
    std::cout << "Provider store tests passed\n";
    return 0;
}
