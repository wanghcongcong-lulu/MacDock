// No live clipboard, listeners or profile paths. Each run creates new synthetic data.
#include "shell/ClipboardHistory.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
namespace {
namespace fs = std::filesystem;
using namespace clipboard_history;
int assertions{}, failures{};
#define VERIFY(x) do { ++assertions; if (!(x)) { ++failures; std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); } } while (0)
std::string ReadBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}
void Run(const std::wstring& dir) {
    const auto file = dir + L"\\history.json";
    const std::string first = R"({"items":[{"id":"alpha","category":"text","pinned":true}]})";
    const std::string second = R"({"items":[{"id":"bravo","category":"text","pinned":true}]})";
    const std::string empty = R"({"items":[]})";
    Lease untrusted;
    VERIFY(!untrusted.Commit(file, first));
    VERIFY(!fs::exists(file));
    Lease author;
    author.missing = author.writable = true;
    Lease competitor = author;
    VERIFY(author.Commit(file, first));
    VERIFY(!competitor.Commit(file, second));
    VERIFY(ReadBytes(file) == first);
    JsonObject data{nullptr};
    VERIFY(config_file::Read(file, data) == config_file::ReadResult::Complete && CanRoundTrip(data));
    HANDLE busy = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (busy == INVALID_HANDLE_VALUE) throw std::runtime_error("fixture open");
    VERIFY(!author.Commit(file, empty));
    VERIFY(!author.MayStageImage(file));
    CloseHandle(busy);
    VERIFY(author.MayStageImage(file));
    author.uncommittedImage = true;
    VERIFY(!author.MayStageImage(file));
    VERIFY(ReadBytes(file) == first);
    Lease stale = author;
    VERIFY(author.Commit(file, second));
    VERIFY(author.MayStageImage(file));
    VERIFY(!stale.Commit(file, empty));
    VERIFY(!stale.MayStageImage(file));
    VERIFY(ReadBytes(file) == second);
    std::string partial = first;
    partial.resize(98407, ' ');
    VERIFY(author.Commit(file, partial));
    HANDLE lock = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) throw std::runtime_error("lock open");
    VERIFY(LockFile(lock, 65536, 0, 16384, 0));
    VERIFY(!author.Commit(file, second));
    VERIFY(UnlockFile(lock, 65536, 0, 16384, 0));
    CloseHandle(lock);
    VERIFY(ReadBytes(file) == partial);
    VERIFY(author.Commit(file, empty));
    VERIFY(ReadBytes(file) == empty);
    for (const auto* sample : {LR"({"items":[null]})", LR"({"items":[{"id":"a"},{"id":"a"}]})",
                               LR"({"items":[{"id":"a","category":"future"}]})",
                               LR"({"items":[{"id":"a","filePaths":[true]}]})",
                               LR"({"items":[{"id":"a","timestampMs":-1}]})",
                               LR"({"items":[{"id":"a","pinned":"?"}]})",
                               LR"({"items":[{"id":"a","future":"unknown"}]})",
                               LR"({"items":[],"extension":{"preserve":1}})"}) {
        VERIFY(!CanRoundTrip(JsonObject::Parse(sample)));
    }
    VERIFY(CanRoundTrip(JsonObject::Parse(LR"({"items":[{"id":"old","filePaths":["temp"],"pinned":false}]})")));
    const auto image = dir + L"\\clip_1337000000000_1x1.png";
    VERIFY(ReserveImage(image, dir));
    VERIFY(atomic_file::Write(image, "existing-fixture"));
    VERIFY(!ReserveImage(image, dir));
    VERIFY(ReadBytes(image) == "existing-fixture");
    VERIFY(!OwnedImage(dir + L"\\clip_notes.png", dir));
    VERIFY(!OwnedImage(dir + L"\\clip_1_5x6_tmp.png", dir));
    VERIFY(!OwnedImage(dir + L"\\clip_2_x1.png", dir));
    VERIFY(!OwnedImage(dir + L"\\other\\clip_1_1x1.png", dir));
    VERIFY(!OwnedImage(dir + L"\\clip_1_1x.png", dir));
    VERIFY(OwnedImage(image, dir));
    VERIFY(IndexedImage(dir + L"\\clip_shared.png", dir));
    VERIFY(!OwnedImage(dir + L"\\clip_shared.png", dir));
    VERIFY(!IndexedImage(dir + L"\\clip_shared:payload.png", dir));
    VERIFY(!IndexedImage(dir + L"\\outside\\clip_shared.png", dir));
    VERIFY(!IndexedImage(dir + L"\\original.png", dir));
    clipboard_logic::ClipboardItem reference;
    reference.filePaths = {dir + L"\\item.txt", dir + L"/sub/../CLIP_1337000000000_1x1.png"};
    VERIFY(References(reference, ImageKey(image)));
    reference.filePaths = {dir + L"\\original.png"};
    VERIFY(!References(reference, ImageKey(image)));
    reference.imageCachePath = image;
    VERIFY(References(reference, ImageKey(image)));
    for (int i = 0; i < 100; ++i) {
        stale = author;
        VERIFY(author.Commit(file, (i % 2) ? first : second));
        VERIFY(!stale.Commit(file, empty));
        VERIFY(ReadBytes(file) == ((i % 2) ? first : second));
    }
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || !fs::is_directory(argv[1]) || !SafeDirectory(argv[1])) return 2;
    const auto base = fs::path(argv[1]) / (L"history-test-" + std::to_wstring(GetCurrentProcessId()) +
                                            L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(base)) return 3;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    Run(base.wstring());
    winrt::uninit_apartment();
    std::printf("HistoryGuard checks=%d/%d synthetic-only\n", assertions - failures, assertions);
    return failures ? 1 : 0;
}
