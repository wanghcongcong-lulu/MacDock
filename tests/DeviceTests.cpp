// Offline replay. No radios, NLM, network, user data or desktop calls.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <limits>
#include <string>
#include <utility>

#include "shell/BluetoothSnapshot.h"
#include "shell/DeviceRefreshQueue.h"
#include "shell/NetworkRoute.h"
#include "shell/SystemAudio.h"

namespace {
int checks = 0;
int failures = 0;
void Check(bool ok, const char* expression, int line) {
    ++checks;
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "DeviceTests:%d: %s\n", line, expression);
}
#define CHECK(expr) Check(!!(expr), #expr, __LINE__)

using namespace bluetooth_snapshot;
Endpoint Pair(uint64_t key, bool connected = false, std::wstring container = {}) {
    return {{L"test", key, connected, true, 0}, std::move(container), {}};
}

void TestBluetooth() {
    PairCache cache;
    BluetoothStateSnapshot loading;
    CHECK(PanelText(loading) == std::wstring(L"正在读取蓝牙设备…"));
    auto failed = cache.Update({});
    CHECK(failed.devices.empty() && failed.listState == BluetoothListState::Unavailable);
    CHECK(PanelText(failed) != std::wstring(L"暂无已配对的蓝牙设备"));

    Scan all;
    all.classic = {true, {Pair(1, true, L"a"), Pair(2, false, L"b")}};
    all.ble = {true, {Pair(3, true, L"a")}};
    auto snap = cache.Update(all);
    CHECK(snap.listState == BluetoothListState::Ready && snap.devices.size() == 2);
    CHECK(snap.devices[0].connected && !snap.devices[1].connected);
    ApplyRadio(snap, true, true, true);
    CHECK(snap.connectedCount == 1 && snap.radioOn);
    auto off = snap;
    ApplyRadio(off, true, true, false);
    CHECK(!off.radioOn && off.connectedCount == 0 && off.primaryConnectedName.empty());
    CHECK(!off.devices.front().connected && !ShowDeviceList(off));
    CHECK(PanelText(off) == std::wstring(L"蓝牙已关闭 · 点击右上角开关开启"));
    ApplyRadio(snap, false, false, false);
    CHECK(snap.hasAdapter && snap.radioOn && snap.connectedCount == 1);
    CHECK(snap.primaryConnectedName == L"test");

    // Slow/failed enumeration cannot erase two known rows or reassert a stale connection.
    auto stale = cache.Update({});
    CHECK(stale.devices.size() == 2 && stale.listState == BluetoothListState::Partial);
    ApplyRadio(stale, false, false, false);
    CHECK(stale.connectedCount == 0 && !stale.radioOn && ShowDeviceList(stale));
    for (const auto& dev : stale.devices) CHECK(dev.cached && !dev.connected);
    Scan partial;
    partial.classic = {true, {Pair(2)}};
    auto some = cache.Update(partial);
    CHECK(some.devices.size() == 2 && some.listState == BluetoothListState::Partial);
    CHECK(some.devices[0].cached != some.devices[1].cached);
    Scan other;
    other.ble = {true, {Pair(2, true)}};
    auto one = cache.Update(other);
    CHECK(one.devices.size() == 1 && !one.devices[0].cached && one.devices[0].connected);

    Scan empty;
    empty.classic.complete = empty.ble.complete = true;
    auto cleared = cache.Update(empty);
    CHECK(cleared.devices.empty() && cleared.listState == BluetoothListState::Ready);
    ApplyRadio(cleared, true, true, true);
    CHECK(PanelText(cleared) == std::wstring(L"暂无已配对的蓝牙设备"));
    ApplyRadio(cleared, true, false, false);
    CHECK(PanelText(cleared) == std::wstring(L"未检测到蓝牙适配器"));
    Scan native;
    native.authenticated.push_back(Pair(1, true));
    auto fallback = cache.Update(native);
    CHECK(fallback.listState == BluetoothListState::Partial && fallback.devices.size() == 1);
    CHECK(!fallback.devices[0].connected);  // fConnected is never real-time evidence.
    native.classic = {true, {Pair(1, false)}};
    native.ble.complete = true;
    CHECK(!cache.Update(native).devices[0].connected);

    Scan unidentified = empty;
    unidentified.ble.rows = {Pair(0), Pair(0)};
    CHECK(cache.Update(unidentified).devices.size() == 2);
    unidentified.ble.rows[0].endpointId = L"same";
    unidentified.ble.rows[1].endpointId = L"same";
    CHECK(cache.Update(unidentified).devices.size() == 1);

    RefreshGate gate;
    CHECK(gate.Start(nullptr, 0));
    const auto revision = gate.revision;
    auto target = reinterpret_cast<HWND>(static_cast<uintptr_t>(1));
    CHECK(!gate.Start(target, 33));  // notify also attaches to an existing warm-up.
    CHECK(!gate.Start(nullptr, 0));
    auto callback = gate.Finish();
    CHECK(callback.hwnd == target && callback.msg == 33);
    CHECK(gate.Start(nullptr, 0));
    gate.Invalidate();
    CHECK(gate.revision != revision);
    CHECK(gate.Finish().hwnd == nullptr);

    for (int cycle = 0; cycle < 256; ++cycle) {
        auto connected = cache.Update(all);
        auto waiting = cache.Update({});
        auto unpaired = cache.Update(empty);
        CHECK(connected.devices.size() == 2 && waiting.devices.size() == 2 && unpaired.devices.empty());
        CHECK(waiting.listState == BluetoothListState::Partial);
        CHECK(unpaired.listState == BluetoothListState::Ready);
    }
}


void TestRadioReordering() {
    RadioEntry radio;
    const auto original = radio.revision;
    CHECK(radio.Sample(original, {true, true, false, 1}));
    CHECK(radio.Request(true, 2));
    const auto first = radio.revision;
    CHECK(!radio.Sample(original, {true, true, false, 3}));
    CHECK(radio.current.isOn);
    CHECK(!radio.Request(false, 4));  // coalesce, don't start an unordered second worker
    auto latest = radio.revision;
    CHECK(!radio.Finish(first, {true, true, true, 5}));
    CHECK(!radio.current.isOn);
    CHECK(radio.Finish(latest, {true, true, false, 6}));
    CHECK(!radio.Sample(latest, {true, true, true, 7}));
    CHECK(!radio.current.isOn);
    CHECK(radio.Request(true, 8));
    CHECK(radio.Finish(radio.revision, {}));  // denied / timeout invalidates the optimistic cache
    CHECK(!radio.current.valid);
    CHECK(radio.Sample(radio.revision, {true, true, false, 9}));
    CHECK(!radio.current.isOn);
}


void TestDeviceQueue() {
    using namespace std::chrono_literals;
    DeviceRefreshQueue<std::vector<int>> queue;
    std::atomic<int> reads = 0, posts = 0;
    std::promise<void> started, release, posted;
    auto wait = release.get_future();
    auto read = [&](bool) {
        if (++reads == 1) {
            started.set_value();
            wait.wait();  // hold the old "attached" answer until after removal
            return std::vector<int>{1};
        }
        return std::vector<int>{};
    };
    auto notify = [&]() { if (++posts == 1) posted.set_value(); };
    queue.Request(true, read, notify);
    CHECK(started.get_future().wait_for(5s) == std::future_status::ready);
    for (int i = 0; i < 256; ++i) queue.Request(true, read, notify);
    CHECK(reads == 1);
    release.set_value();
    CHECK(posted.get_future().wait_for(5s) == std::future_status::ready);
    const auto removed = queue.Take();
    CHECK(reads == 2 && posts == 1);
    CHECK(removed && removed->empty());
    CHECK(!queue.Take());

    // A delayed callback to a destroyed window is unsafe even when it carries no pointer.
    std::promise<void> blocked, unblock, drained;
    auto signal = unblock.get_future();
    auto lifetime = std::shared_ptr<int>(new int(0), [&](int* p) {
        delete p;
        drained.set_value();
    });
    queue.Request(true, [&](bool) {
        blocked.set_value();
        signal.wait();
        return std::vector<int>{1};
    }, [&, lifetime]() { ++posts; });
    lifetime.reset();
    CHECK(blocked.get_future().wait_for(5s) == std::future_status::ready);
    queue.Request(true, read, notify);
    queue.Stop();
    unblock.set_value();
    CHECK(drained.get_future().wait_for(5s) == std::future_status::ready);
    CHECK(!queue.Take() && posts == 1 && reads == 2);

    DeviceRefreshQueue<int> recovered;
    std::atomic<int> tries = 0;
    std::promise<void> ready;
    recovered.Request(false, [&](bool) {
        if (++tries == 1) throw std::runtime_error("synthetic provider failure");
        return 42;
    }, [&] { ready.set_value(); });
    CHECK(ready.get_future().wait_for(5s) == std::future_status::ready);
    CHECK(recovered.Take() == 42 && tries == 2);
    recovered.Stop();
}

void TestRouteSelection() {
    using namespace network_route;
    SampleOrder order;
    const auto slow = order.Begin();
    const auto fast = order.Begin();
    CHECK(order.Publish(fast));
    CHECK(!order.Publish(slow));
    CHECK(order.Publish(order.Begin()));
    Routes routes;
    CHECK(routes.Select(false, false, false) == Medium::None);
    CHECK(routes.Select(false, false, true) == Medium::Other);
    CHECK(routes.Select(true, false, false) == Medium::Wifi);
    CHECK(routes.Select(false, true, false) == Medium::Ethernet);
    routes.wired.Add(false, 5, 1);
    routes.wifi.Add(false, 40, 1);
    CHECK(routes.Select(true, true, true) == Medium::Ethernet);
    routes.wifi.Add(false, 1, 4);
    CHECK(routes.Select(true, true, true) == Medium::Wifi);
    routes.wifi.Add(false, 1, 48);
    CHECK(routes.Select(true, true, true) == Medium::Wifi);
    routes.wired.Add(true, 1, 1);
    routes.profile = Medium::Ethernet;
    CHECK(routes.Select(true, true, true) == Medium::Ethernet);
    routes.profile = Medium::Wifi;
    CHECK(routes.Select(true, true, true) == Medium::Wifi);
    routes.profile = Medium::Other;  // VPN is not a physical default.
    CHECK(routes.Select(false, true, true) == Medium::Ethernet);
    CHECK(routes.Select(false, false, true) == Medium::Other);

    Routes ipv6;
    ipv6.wired.Add(true, 2, 9);
    ipv6.wifi.Add(true, 3, 12);
    CHECK(ipv6.Select(true, true, true) == Medium::Ethernet);
    Routes large;
    large.wifi.Add(false, UINT32_MAX, UINT32_MAX);
    large.wired.Add(false, 200, 1);
    CHECK(large.Select(true, true, true) == Medium::Ethernet);
    CHECK(SameInterface(7, 2, 7, 4));
    CHECK(!SameInterface(7, 2, 6, 2)); // interface index was reused
    CHECK(!SameInterface(0, 0, 0, 0));
    CHECK(SameInterface(0, 5, 6, 5));

    NetworkStatusInfo info;
    CHECK(BarIcon(info).disconnected);
    info.hasWifiAdapter = true;
    info.wifiConnected = info.ethernetConnected = info.connected = true;
    info.medium = Medium::Ethernet;
    info.access = Access::LocalOnly;
    CHECK(BarIcon(info).kind == NetworkIconKind::WiredNetwork && !BarIcon(info).disconnected);
    CHECK(WiredStatus(info.access) == std::wstring(L"仅本地网络"));
    info.medium = Medium::Wifi;
    info.wifiSignal = 52;
    CHECK(BarIcon(info).kind == NetworkIconKind::Wifi && BarIcon(info).bars == 2);
    info.medium = Medium::Other;
    info.wifiConnected = info.ethernetConnected = false;
    CHECK(BarIcon(info).kind == NetworkIconKind::WiredNetwork && BarIcon(info).bars == 0);
    info.medium = Medium::None;
    info.connected = false;
    CHECK(BarIcon(info).kind == NetworkIconKind::Wifi && BarIcon(info).disconnected);
    CHECK(WiredStatus(Access::Internet) == std::wstring(L"已联网"));
    CHECK(WiredStatus(Access::Unknown) != std::wstring(L"已联网"));
    CHECK(WiredStatus(Access::Limited) != std::wstring(L"已联网"));

    for (int i = 0; i < 256; ++i) {
        Routes changed;
        changed.wifi.Add(false, (i % 2 == 0) ? 10 : 35, 4);
        changed.wired.Add(false, 24, 1);
        info.medium = changed.Select(true, true, true);
        info.connected = info.wifiConnected = info.ethernetConnected = true;
        CHECK((BarIcon(info).kind == NetworkIconKind::Wifi) == (i % 2 == 0));
    }
}
} // namespace

int main() {
    TestBluetooth();
    TestRadioReordering();
    TestDeviceQueue();
    TestRouteSelection();
    std::printf("DeviceTests: %d checks, %d failed (offline synthetic inputs)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
