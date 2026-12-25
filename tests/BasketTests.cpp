// #511: real Win32 files, no user desktop / shell notifications / installed client.
// CTest passes an explicit <workspace>\work\basket with clean, non-reparse parents.
#include <windows.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "ui/BasketDissolve.h"

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using desktop_file_ops::ToExtendedWin32Path;
using desktop_file_ops::PathExistsAny;

size_t checked = 0;
void Check(bool pass, int line) {
    if (!pass) throw std::runtime_error("check failed at BasketTests.cpp:" + std::to_string(line)
                                       + ", win32=" + std::to_string(GetLastError()));
    ++checked;
}
#define CHECK(expr) Check(!!(expr), __LINE__)

std::wstring Ext(const fs::path& p) { return ToExtendedWin32Path(p.wstring()); }
bool Exists(const fs::path& p) { return PathExistsAny(p.wstring()); }
void MakeDir(const fs::path& p) { CHECK(CreateDirectoryW(Ext(p).c_str(), nullptr)); }

void Put(const fs::path& p, const std::string& bytes) {
    HANDLE h = CreateFileW(Ext(p).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    DWORD wrote = 0;
    const auto ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr);
    CHECK(CloseHandle(h));
    CHECK(ok && wrote == bytes.size());
}

void Match(const fs::path& p, const std::string& bytes) {
    HANDLE h = CreateFileW(Ext(p).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    std::string got(bytes.size() + 1, '\0');
    DWORD read = 0;
    const auto ok = ReadFile(h, got.data(), static_cast<DWORD>(got.size()), &read, nullptr);
    CHECK(CloseHandle(h));
    got.resize(read);
    CHECK(ok && got == bytes);
}

struct Fixture {
    fs::path storage, desk;
    explicit Fixture(const fs::path& p) : storage(p / L"in"), desk(p / L"desk") {
        MakeDir(p);
        MakeDir(storage);
        MakeDir(desk);
    }
    basket::Roots Roots() const { return {storage.wstring(), desk.wstring()}; }
    fs::path Add(const basket::Request& r) const {
        const auto p = storage / r.title;
        MakeDir(p);
        CHECK(basket::EnsureMarker(p.wstring(), r.id));
        return p;
    }
    basket::Result Run(const basket::Request& r) const {
        return basket::Dissolve(r, Roots(), std::atomic_bool(false));
    }
};

// LOCAL-095/096. A queued "return one item" cannot trust names when the source
// was rebound while the desktop was resolving. Operate only in a synthetic tree.
void ReturnSingleItem(const fs::path& root) {
    const Fixture f(root / L"return-one");
    const basket::Request req{L"box-a", L"单项收纳"};
    const auto dir = f.Add(req);
    const auto identity = [](const fs::path& p) {
        basket::detail::File h(CreateFileW(Ext(p).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        CHECK(h.value != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h.value, &info));
        return basket::IdentityOf(info);
    };
    const auto storage = identity(dir);
    auto move = [&](const fs::path& path, basket::StorageIdentity item) {
        return basket::ReturnToDesktop(path.wstring(), dir.wstring(), req.id, storage, item,
                                       f.desk.wstring(), [] { return false; });
    };
    const auto item = dir / L"计划书.txt";
    const auto target = f.desk / item.filename();
    Put(item, "original"); Put(target, "already present");
    const auto first = identity(item);
    CHECK(basket::ReturnToDesktop(item.wstring(), dir.wstring(), req.id, storage, first,
                                  L"", [] { return false; }).empty());
    CHECK(basket::ReturnToDesktop(item.wstring(), dir.wstring(), L"other", storage, first,
                                  f.desk.wstring(), [] { return false; }).empty());
    int steps = 0;
    CHECK(basket::ReturnToDesktop(item.wstring(), dir.wstring(), req.id, storage, first,
                                  f.desk.wstring(), [&] { return ++steps > 1; }).empty());
    CHECK(move(target, identity(target)).empty());
    CHECK(move(dir / basket::kMarker, identity(dir / basket::kMarker)).empty());
    Match(item, "original"); Match(target, "already present");
    const auto parked = dir / L"保留上一份.txt";
    CHECK(MoveFileExW(Ext(item).c_str(), Ext(parked).c_str(), 0));
    Put(item, "different identity");
    CHECK(move(item, first).empty());
    Match(item, "different identity"); Match(parked, "original");
    const auto replacement = identity(item);
    {
        basket::detail::File lock(CreateFileW(Ext(item).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                               nullptr, OPEN_EXISTING, 0, nullptr));
        CHECK(lock.value != INVALID_HANDLE_VALUE);
        CHECK(move(item, replacement).empty());
    }
    const auto placed = move(item, replacement);
    CHECK(!placed.empty() && placed != target.wstring() && !Exists(item));
    Match(placed, "different identity"); Match(target, "already present"); Match(parked, "original");
    const auto folder = dir / L"目录";
    MakeDir(folder); Put(folder / L"数据", "payload");
    const auto movedDir = move(folder, identity(folder));
    CHECK(!movedDir.empty() && !Exists(folder));
    Match(fs::path(movedDir) / L"数据", "payload");
    MakeDir(folder); Put(folder / L"内层", "not direct child");
    CHECK(move(folder / L"内层", identity(folder / L"内层")).empty());
    Match(folder / L"内层", "not direct child");
    const auto movedStorage = f.storage / L"原目录";
    CHECK(MoveFileExW(Ext(dir).c_str(), Ext(movedStorage).c_str(), 0));
    CHECK(f.Add(req) == dir);
    Put(item, "same box id but new directory");
    CHECK(move(item, identity(item)).empty());
    Match(item, "same box id but new directory"); Match(target, "already present");
    std::cout << "return_one collision, replacement, busy, marker, directory, cancel and rebind checked\n";
}

void EmptyAndMetadata(const fs::path& root) {
    const Fixture f(root / L"single");
    const basket::Request empty{L"id-empty", L"空筐"};
    const auto ep = f.Add(empty);
    const auto e = f.Run(empty);
    CHECK(e.removed && e.moved == 0 && e.failed == 0 && !Exists(ep));

    const basket::Request r{L"中文-ID", L"文档"};
    const auto p = f.Add(r);
    Put(p / L"desktop.ini", "user ini");
    Put(p / L"Thumbs.db", "user db");
    Put(p / L"~$未提交.tmp", "hidden");
    CHECK(SetFileAttributesW(Ext(p / L"~$未提交.tmp").c_str(), FILE_ATTRIBUTE_HIDDEN));
    Put(p / L"周报.文档", "new");
    Put(f.desk / L"周报.文档", "existing");
    Put(f.desk / L"desktop.ini", "existing ini");
    MakeDir(p / L"目录");
    Put(p / L"目录" / L"数据", std::string("A\0B", 3));
    MakeDir(f.desk / L"目录");
    Put(f.desk / L"目录" / L"数据", "do not merge");
    auto done = f.Run(r);
    CHECK(done.removed && done.failed == 0 && done.moved == 5 && !Exists(p));
    Match(f.desk / L"周报.文档", "existing");
    Match(f.desk / L"周报 (2).文档", "new");
    Match(f.desk / L"目录" / L"数据", "do not merge");
    Match(f.desk / L"目录 (2)" / L"数据", std::string("A\0B", 3));
    Match(f.desk / L"~$未提交.tmp", "hidden");
    CHECK(GetFileAttributesW(Ext(f.desk / L"~$未提交.tmp").c_str()) & FILE_ATTRIBUTE_HIDDEN);
    Match(f.desk / L"desktop.ini", "existing ini");
    Match(f.desk / L"desktop (2).ini", "user ini");
    Match(f.desk / L"Thumbs (2).db", "user db");
    CHECK(!Exists(f.desk / L"Thumbs.db"));
    CHECK(!Exists(f.desk / L".macdock_box"));
}

void OwnershipAndErrors(const fs::path& root) {
    const Fixture f(root / L"identity");
    const basket::Request r{L"id-a", L"目录甲"};
    const auto p = f.Add(r);
    Put(p / L"a", "a");
    CHECK(!basket::EnsureMarker(p.wstring(), L"different"));
    CHECK(!basket::RemoveMarker(p.wstring(), L"different"));
    CHECK(!f.Run({L"different", r.title}).removed);
    CHECK(!f.Run({L"", r.title}).removed);
    CHECK(!f.Run({r.id, L"..\\目录甲"}).removed);
    CHECK(!f.Run({r.id, L"不存在"}).removed);
    auto roots = f.Roots();
    roots.desktop = (f.desk / L"missing").wstring();
    const std::atomic_bool no(false);
    CHECK(!basket::Dissolve(r, roots, no).removed);
    roots.desktop = p.wstring();
    CHECK(!basket::Dissolve(r, roots, no).removed);
    roots.desktop = L"";
    CHECK(!basket::Dissolve(r, roots, no).removed);
    CHECK(!basket::Dissolve(r, f.Roots(), std::atomic_bool(true)).removed);
    Match(p / L"a", "a");
    Match(p / L".macdock_box", "MacDockBox\nid=id-a\n");

    const basket::Request foreign{L"id-foreign", L"未接管"};
    const auto unowned = f.storage / foreign.title;
    MakeDir(unowned);
    Put(unowned / L"still-here", "stay");
    CHECK(!f.Run(foreign).removed);
    Put(unowned / L".macdock_box", "not a marker\nid=id-foreign\n");
    CHECK(!basket::EnsureMarker(unowned.wstring(), foreign.id));
    CHECK(!basket::RemoveMarker(unowned.wstring(), foreign.id));
    CHECK(!f.Run(foreign).removed);
    Match(unowned / L".macdock_box", "not a marker\nid=id-foreign\n");
    Match(unowned / L"still-here", "stay");
    const basket::Request old{L"id-legacy", L"旧版"};
    auto legacy = f.storage / old.title;
    MakeDir(legacy);
    Put(legacy / L".macdock_box", "MacDockBox\n");
    CHECK(basket::EnsureMarker(legacy.wstring(), old.id));
    Match(legacy / L".macdock_box", "MacDockBox\nid=id-legacy\n");
    CHECK(f.Run(old).removed && !Exists(legacy));
    CHECK(f.Run(r).removed);
    Match(f.desk / L"a", "a");
}

// LOCAL-210. A COPY handshake never transfers ownership of source data.
void RenameInterruption(const fs::path& root) {
    using R = basket::RenameOutcome;
    const Fixture f(root / L"rename");
    const basket::Request r{L"box-transaction", L"旧标题"};
    const auto p = f.Add(r);
    const std::wstring next = L"新标题";
    const auto target = f.storage / next;
    Put(p / L"文件", "do not move separately");
    const auto storage = [&] {
        basket::detail::File h(CreateFileW(Ext(p).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        CHECK(h.value != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h.value, &info));
        return basket::IdentityOf(info);
    }();
    std::wstring intent;
    int commits = 0;
    const auto prepare = [&](const auto& record) { intent = record; return true; };
    const auto commit = [&] { ++commits; return true; };
    const auto resolve = [&] { return basket::RecoverRename(f.storage.wstring(), r.id, r.title, intent); };
    const auto run = [&](const auto& start, const auto& finish) {
        return basket::RenameOwned(f.storage.wstring(), r.title, next, r.id, storage, start, finish);
    };
    CHECK(run([](const auto&) { return false; },commit) == R::Kept && commits == 0);
    CHECK(run(prepare,[] { return false; }) == R::Kept && Exists(p) && !Exists(target));
    CHECK(resolve() && resolve()->title == r.title && resolve()->identity == storage);
    Match(p / L"文件", "do not move separately");
    CHECK(!basket::RecoverRename(f.storage.wstring(), L"other", r.title, intent));
    CHECK(!basket::RecoverRename(f.storage.wstring(), r.id, r.title, L"R1:0:0:0:.."));
    CHECK(!basket::RecoverRename(f.storage.wstring(), r.id, r.title, intent + L"\\escape"));
    CHECK(run(prepare,commit) == R::Saved && commits == 1);
    CHECK(!Exists(p) && resolve() && resolve()->title == next && resolve()->identity == storage);
    Match(target / L"文件", "do not move separately");
    // Simulate the persisted first phase after a stop between rename and commit.
    // Reuse of the original name and ID must not redirect recovery.
    f.Add(r);
    Put(p / L"foreign", "another folder");
    CHECK(resolve() && resolve()->title == next && resolve()->identity == storage);
    CHECK(run(prepare,commit) == R::Kept && commits == 1);
    Match(p / L"foreign", "another folder");
    CHECK(MoveFileW(Ext(target).c_str(), Ext(f.storage/L"parked").c_str()));
    CHECK(!resolve());
    Match(f.storage/L"parked"/L"文件", "do not move separately");
}

void ImportWithoutSourceCleanup(const fs::path& root) {
    const Fixture f(root / L"import");
    const basket::Request r{L"copy-id", L"收纳"};
    const auto p = f.Add(r);
    const auto storage = [&] {
        basket::detail::File h(CreateFileW(Ext(p).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        CHECK(h.value != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h.value, &info));
        return basket::IdentityOf(info);
    }();
    const auto source = f.desk / L"同名.txt";
    Put(source, "source");
    Put(p / L"同名.txt", "original");
    auto run = [] { return false; };
    CHECK(basket::Import({source.wstring()}, p.wstring(), L"other", storage, false, run) == 0);
    CHECK(basket::Import({source.wstring()}, p.wstring(), r.id, storage, false, [] { return true; }) == 0);
    CHECK(basket::Import({source.wstring()}, p.wstring(), r.id, storage, true, run) == 1);
    Match(source, "source");
    Match(p / L"同名.txt", "original");
    Match(p / L"同名 (2).txt", "source");
    CHECK(basket::Import({source.wstring()}, p.wstring(), r.id, storage, false, run) == 1);
    CHECK(!Exists(source));
    Match(p / L"同名 (3).txt", "source");

    const auto folder = f.desk / L"资料";
    MakeDir(folder);
    MakeDir(folder / L"子目录");
    Put(folder / L"子目录" / L"测试.bin", std::string("x\0y", 3));
    const auto dest = p / L"资料";
    CHECK(basket::Import({folder.wstring()}, p.wstring(), r.id, storage, true, run) == 1);
    Match(folder / L"子目录" / L"测试.bin", std::string("x\0y", 3));
    Match(dest / L"子目录" / L"测试.bin", std::string("x\0y", 3));
    CHECK(!basket::CopyNoReplace(folder.wstring(), dest.wstring(), run));
    CHECK(!basket::CopyNoReplace(folder.wstring(), (folder / L"nested").wstring(), run));
    CHECK(basket::Import({f.storage.wstring(), p.wstring(), dest.wstring()}, p.wstring(), r.id, storage, false, run) == 0);

    const auto a = f.desk / L"first", b = f.desk / L"second";
    Put(a, "a");
    Put(b, "b");
    CHECK(basket::Import({a.wstring(), b.wstring()}, p.wstring(), r.id, storage, false,
                         [&] { return Exists(p / L"first"); }) == 1);
    Match(p / L"first", "a");
    Match(b, "b");
    CHECK(!Exists(a) && !Exists(p / L"second"));

    // A queued job must not accept a replacement folder even if sync copied
    // its ID; nor may it claim a marker that reverted to the pre-ID format.
    const auto parked = f.storage / L"parked";
    const auto other = f.storage / L"replacement";
    CHECK(MoveFileExW(Ext(p).c_str(), Ext(parked).c_str(), 0));
    f.Add(r);
    CHECK(basket::Import({b.wstring()}, p.wstring(), r.id, storage, false, run) == 0);
    Match(b, "b");
    CHECK(!Exists(p / L"second"));
    CHECK(MoveFileExW(Ext(p).c_str(), Ext(other).c_str(), 0));
    CHECK(MoveFileExW(Ext(parked).c_str(), Ext(p).c_str(), 0));
    const auto marker = p / L".macdock_box";
    const auto saved = f.storage / L"original.marker";
    CHECK(MoveFileExW(Ext(marker).c_str(), Ext(saved).c_str(), 0));
    Put(marker, "MacDockBox\n");
    CHECK(basket::Import({b.wstring()}, p.wstring(), r.id, storage, true, run) == 0);
    Match(marker, "MacDockBox\n");
    CHECK(!Exists(p / L"second"));
    CHECK(MoveFileExW(Ext(marker).c_str(), Ext(f.storage / L"legacy.marker").c_str(), 0));
    CHECK(MoveFileExW(Ext(saved).c_str(), Ext(marker).c_str(), 0));
    CHECK(f.Run(r).removed);
    Match(f.desk / L"资料 (2)" / L"子目录" / L"测试.bin", std::string("x\0y", 3));
    Match(folder / L"子目录" / L"测试.bin", std::string("x\0y", 3));
}

void PreserveUnloadedConfiguration() {
    struct Box { std::wstring id, title; int order; };
    std::vector<Box> current{{L"A",L"旧标题",1}, {L"B",L"未加载",2}, {L"C",L"同 ID-1",3}, {L"C",L"同 ID-2",4}};
    const std::vector<Box> loaded{{L"C",L"同 ID-2",9}, {L"A",L"新标题",10}, {L"D",L"新增",5}};
    basket::MergeCurrent(current, loaded, L"D");
    CHECK(current.size() == 5 && current[0].title == L"新标题" && current[0].order == 10);
    CHECK(current[1].id == L"B" && current[1].order == 2);
    CHECK(current[2].order == 3 && current[3].order == 9 && current[4].id == L"D");
    CHECK(basket::RemoveCompleted(current, {{L"A",L"新标题"}}));
    basket::MergeCurrent(current, loaded, L"");
    CHECK(current.size() == 4 && current[0].id == L"B"); // stale A did not return
    basket::MergeCurrent(current, current, L"");
    CHECK(current.size() == 4 && current[2].order == 9);
}

void LostOwnershipAndRetry(const fs::path& root) {
    const Fixture f(root / L"blocked");
    const basket::Request r{L"id-busy", L"目录被占用"};
    const auto p = f.Add(r);
    HANDLE held = CreateFileW(Ext(p).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    CHECK(held != INVALID_HANDLE_VALUE);
    Put(p / L"safe", "still safe");
    const auto blocked = f.Run(r);
    CHECK(!blocked.removed && blocked.moved == 1 && blocked.failed);
    CHECK(CloseHandle(held));
    Match(p / L".macdock_box", "MacDockBox\nid=id-busy\n");
    Match(f.desk / L"safe", "still safe");
    CHECK(f.Run(r).removed);
    CHECK(!Exists(f.desk / L"safe (2)"));

    const auto unowned = f.storage / L"普通用户目录";
    MakeDir(unowned);
    Put(unowned / L"personal", "do not claim");
    CHECK(!basket::EnsureMarker(unowned.wstring(), r.id));
    CHECK(!Exists(unowned / L".macdock_box"));
    Match(unowned / L"personal", "do not claim");

    const auto target = f.Add(r);
    const auto maxName = std::wstring(251, L'联') + L".txt";
    const auto emoji = std::wstring(246, L'字') + L"\U0001f4a1ABC.txt";
    CHECK(emoji.size() == 255);
    Put(target / emoji, "utf16");
    Put(f.desk / emoji, "keep emoji");
    Put(target / maxName, "source");
    Put(f.desk / maxName, "original");
    CHECK(f.Run(r).removed);
    Match(f.desk / emoji, "keep emoji");
    Match(f.desk / (std::wstring(246, L'字') + L" (2).txt"), "utf16");
    Match(f.desk / maxName, "original");
    Match(f.desk / (std::wstring(247, L'联') + L" (2).txt"), "source");
}

void FallbackAndBatchFailures(const fs::path& root) {
    const Fixture f(root / L"fallback");
    const basket::Request r{L"id-fallback", L"目录回退"};
    const auto p = f.Add(r);
    const auto source = p / L"目录";
    const auto destination = f.desk / L"目录";
    MakeDir(source);
    MakeDir(source / L"二级");
    Put(source / L"首项", "one");
    Put(source / L"二级" / L"占用", "locked");
    HANDLE lock = CreateFileW(Ext(source / L"二级" / L"占用").c_str(), GENERIC_READ, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    // Exercise the exact native fallback directly on the fixture volume. This is not a
    // claim that Windows has supplied a second physical device or a cross-volume error.
    CHECK(!desktop_file_ops::DirectoryTreeContainsReparsePoint(source.wstring()));
    CHECK(!desktop_file_ops::MoveDirectoryEntries(source.wstring(), destination.wstring()));
    CHECK(CloseHandle(lock));
    Match(source / L"二级" / L"占用", "locked");
    CHECK(Exists(source / L"首项") != Exists(destination / L"首项"));
    Match((Exists(source / L"首项") ? source : destination) / L"首项", "one");
    const bool split = Exists(destination);
    const auto tail = split ? f.desk / L"目录 (2)" : destination;
    CHECK(f.Run(r).removed && !Exists(p));
    Match(tail / L"二级" / L"占用", "locked");
    Match((Exists(tail / L"首项") ? tail : destination) / L"首项", "one");

    const auto claimed = f.Add(r);
    Put(claimed / L"still-here", "owned");
    lock = CreateFileW(Ext(claimed / L".macdock_box").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    const auto blocked = f.Run(r);
    CHECK(!blocked.removed && !blocked.moved && blocked.failed);
    CHECK(CloseHandle(lock));
    Match(claimed / L"still-here", "owned");

    basket::Operation op;
    auto collect = [&] {
        for (int j = 0; j < 3000 && !op.Ready(); ++j) Sleep(1);
        auto result = op.Take();
        CHECK(result);
        return result;
    };
    CHECK(op.Start({r}, []() -> basket::Roots { throw std::runtime_error("fixture lookup failed"); }));
    const auto error = collect();
    CHECK(error->results[0].error == ERROR_UNHANDLED_EXCEPTION && !error->results[0].removed);
    Match(claimed / L"still-here", "owned");
    CHECK(op.Start({{L"bad", L"..\\bad"}, r}, [paths = f.Roots()] { return paths; }));
    const auto mixed = collect();
    CHECK(mixed->results[0].failed && !mixed->results[0].removed && mixed->results[1].removed);
    Match(f.desk / L"still-here", "owned");
}

void VolumeAndLongPaths(const fs::path& root) {
    const Fixture f(root / L"volume");
    const basket::Request r{L"id-many", L"大量文档"};
    const auto p = f.Add(r);
    constexpr int many = 512;
    auto name = [](int i) { return L"文件-" + std::to_wstring(i) + L".bin"; };
    auto data = [](int i) { return std::string(1 + i, static_cast<char>(i % 251)); };
    for (int i = 0; i < many; ++i) Put(p / name(i), data(i));
    const auto d = f.Run(r);
    CHECK(d.removed && d.moved == many && !d.failed && !Exists(p));
    for (int i = 0; i < many; ++i) Match(f.desk / name(i), data(i));

    fs::path deep = root / L"long";
    MakeDir(deep);
    for (int i = 0; i < 5; ++i) {
        deep /= std::wstring(46, L'极');
        MakeDir(deep);
    }
    const Fixture longPath(deep / L"中文");
    const auto lp = longPath.Add(r);
    const auto file = std::wstring(140, L'长') + L".txt";
    CHECK((lp / file).wstring().size() > MAX_PATH);
    Put(lp / file, "long");
    Put(longPath.desk / file, "keep");
    CHECK(longPath.Run(r).removed && !Exists(lp));
    Match(longPath.desk / file, "keep");
    Match(longPath.desk / (std::wstring(140, L'长') + L" (2).txt"), "long");
}

// Pump messages while a worker is stalled. A second submission must not replace the first,
// and a callback must never see half-published results.
void AsyncAndRetry(const fs::path& root) {
    const Fixture f(root / L"batch");
    const basket::Request a{L"A", L"甲"}, b{L"B", L"乙"}, c{L"C", L"丙"};
    const auto pa = f.Add(a), pb = f.Add(b), pc = f.Add(c);
    Put(pa / L"n.txt", "first");
    Put(pb / L"n.txt", "second");
    Put(pb / L"locked", "open");
    Put(f.desk / L"n.txt", "keep");
    HANDLE lock = CreateFileW(Ext(pb / L"locked").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    basket::Operation op;
    const auto paths = f.Roots();
    MSG msg{};
    constexpr UINT pulse = WM_APP + 144;
    PeekMessageW(&msg, nullptr, pulse, pulse, PM_NOREMOVE);
    auto started = std::chrono::steady_clock::now();
    CHECK(PostThreadMessageW(GetCurrentThreadId(), pulse, 0, 0));
    static std::atomic_uint notifications{0};
    static std::atomic<DWORD> notifyingThread{0};
    CHECK(op.Start({a, b, c}, [paths] { Sleep(700); return paths; }, [](const std::wstring&) {
        ++notifications;
        notifyingThread = GetCurrentThreadId();
    }));
    const auto firstMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    CHECK(op.Busy() && op.Contains(a.id) && op.Contains(b.id) && !op.Contains(L"unrelated"));
    CHECK(!op.Start({a}, [paths] { return paths; }));
    CHECK(!op.Take());
    int responses = 0;
    while (!op.Ready() && std::chrono::steady_clock::now() - started < 15s) {
        if (PeekMessageW(&msg, nullptr, pulse, pulse, PM_REMOVE)) {
            ++responses;
            CHECK(PostThreadMessageW(GetCurrentThreadId(), pulse, 0, 0));
        }
        Sleep(10);
    }
    PeekMessageW(&msg, nullptr, pulse, pulse, PM_REMOVE);
    auto report = op.Take();
    CHECK(responses >= 2 && report && !op.Busy() && !op.Take());
    CHECK(report->targets.size() == 3 && report->results.size() == 3);
    CHECK(notifications == 1 && notifyingThread != GetCurrentThreadId());
    CHECK(report->results[0].removed && report->results[0].moved == 1 && !Exists(pa));
    CHECK(!report->results[1].removed && report->results[1].failed == 1 && report->results[1].moved == 1);
    CHECK(report->results[2].removed && !Exists(pc));
    CHECK(CloseHandle(lock));
    Match(pb / L"locked", "open");
    Match(pb / L".macdock_box", "MacDockBox\nid=B\n");
    Match(f.desk / L"n.txt", "keep");
    Match(f.desk / L"n (2).txt", "first");
    Match(f.desk / L"n (3).txt", "second");
    CHECK(!Exists(f.desk / L"locked"));
    CHECK(f.Run(b).removed && !Exists(pb));
    Match(f.desk / L"locked", "open");
    CHECK(!Exists(f.desk / L"n (4).txt"));
    std::vector<basket::Request> current{a, b, {c.id, L"更名"}, {L"new", c.title}};
    CHECK(basket::RemoveCompleted(current, {a, c}));
    CHECK(current.size() == 3 && current[0].id == b.id && current[1].id == c.id && current[2].id == L"new");
    CHECK(!basket::RemoveCompleted(current, {a, c}));
    CHECK(!op.Start({a, a}, [paths] { return paths; }));
    std::cout << "batch=3 synthetic_worker_lookup_ms=700 submit_ms=" << firstMs
              << " live_thread_messages=" << responses << " locked_retained=1 retry=1\n";
}

void StopAndRepeat(const fs::path& root) {
    const Fixture f(root / L"stop");
    const basket::Request r{L"id-stop", L"退出"};
    const auto p = f.Add(r);
    Put(p / L"safe", "safe");
    std::shared_ptr<const basket::Batch> cancelled;
    const auto paths = f.Roots();
    {
        basket::Operation op;
        CHECK(op.Start({r}, [paths] { Sleep(180); return paths; }));
        cancelled = op.Cancel();
        CHECK(!op.Busy() && cancelled);
    }
    for (int i = 0; i < 500 && !cancelled->ready.load(); ++i) Sleep(10);
    CHECK(cancelled->ready.load() && !cancelled->results[0].removed);
    CHECK(cancelled->results[0].error == ERROR_CANCELLED);
    Match(p / L"safe", "safe");
    CHECK(f.Run(r).removed);
    Match(f.desk / L"safe", "safe");

    DWORD handlesBefore = 0, handlesAfter = 0;
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &handlesBefore));
    constexpr int rounds = 100;
    for (int i = 0; i < rounds; ++i) {
        const auto item = f.Add(r);
        const auto name = L"round-" + std::to_wstring(i);
        Put(item / name, std::to_string(i));
        basket::Operation op;
        CHECK(op.Start({r}, [paths] { return paths; }));
        for (int j = 0; j < 3000 && !op.Ready(); ++j) Sleep(1);
        const auto done = op.Take();
        CHECK(done && done->results[0].removed && !Exists(item));
        Match(f.desk / name, std::to_string(i));
    }
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &handlesAfter));
    std::cout << "rounds=" << rounds << " worker_process_handles_before=" << handlesBefore
              << " after=" << handlesAfter << "\n";
}
} // namespace

int wmain(int argc, wchar_t** argv) try {
    if (argc != 2) return 90;
    const fs::path work(argv[1]);
    if (!work.is_absolute() || work.lexically_normal() != work || work.filename() != L"basket" ||
        work.parent_path().filename() != L"work") return 91;
    for (auto p = work; p != p.root_path(); p = p.parent_path()) {
        const DWORD attrs = GetFileAttributesW(Ext(p).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return 92;
    }
    const auto base = work / (L"cases-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                              std::to_wstring(GetTickCount64()));
    MakeDir(base);
    std::cout << "fixture=" << base.filename().string() << "\n";
    ReturnSingleItem(base);
    EmptyAndMetadata(base);
    OwnershipAndErrors(base);
    RenameInterruption(base);
    ImportWithoutSourceCleanup(base);
    PreserveUnloadedConfiguration();
    LostOwnershipAndRetry(base);
    FallbackAndBatchFailures(base);
    VolumeAndLongPaths(base);
    AsyncAndRetry(base);
    StopAndRepeat(base);
    std::cout << "PASS real temporary I/O, assertions=" << checked << "\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
}
