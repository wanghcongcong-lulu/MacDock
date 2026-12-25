#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "shell/SystemControl.h"

namespace bluetooth_snapshot {

struct RadioSample {
    bool valid = false;
    bool hasAdapter = false;
    bool isOn = false;
    uint64_t updatedMs = 0;
};

// One ordered writer per radio kind. A poll started before or during a change
// must not supersede its result even if that poll returns after the writer.
struct RadioEntry {
    RadioSample current;
    uint64_t revision = 0;
    bool applying = false;
    bool Request(bool on, uint64_t now) {
        ++revision;
        current = {true, true, on, now};
        return !std::exchange(applying, true);
    }
    bool Sample(uint64_t issued, RadioSample observed) {
        if (applying || issued != revision) return false;
        current = observed;
        return true;
    }
    bool Finish(uint64_t issued, RadioSample result) {
        if (issued != revision) return false;  // a newer request still needs execution
        ++revision;
        applying = false;
        current = result;
        return true;
    }
};

struct Endpoint {
    BluetoothDeviceItem item;
    std::wstring containerId;
    std::wstring endpointId;
};

struct Source {
    bool complete = false;
    std::vector<Endpoint> rows;
};

struct Scan {
    Source classic;
    Source ble;
    std::vector<Endpoint> authenticated;
};

inline bool SameEndpoint(const Endpoint& a, const Endpoint& b) {
    // Names (including generic placeholders) are not identities. GUIDs are normalized at ingestion.
    return (a.item.address && a.item.address == b.item.address) ||
           (!a.containerId.empty() && a.containerId == b.containerId) ||
           (!a.endpointId.empty() && a.endpointId == b.endpointId);
}

class PairCache {
    std::vector<Endpoint> classic_;
    std::vector<Endpoint> ble_;

public:
    BluetoothStateSnapshot Update(const Scan& scan) {
        std::vector<Endpoint> merged;
        auto append = [&](Endpoint row, bool cached = false) {
            if (row.item.name.empty()) row.item.name = L"蓝牙设备";
            row.item.cached = cached;
            if (cached) row.item.connected = false;
            for (auto& old : merged) {
                if (!SameEndpoint(old, row)) continue;
                old.item.connected |= row.item.connected;
                old.item.cached &= cached;
                if (!old.item.address) old.item.address = row.item.address;
                if (old.item.deviceKind == 3) old.item.deviceKind = row.item.deviceKind;
                if (old.item.name == L"蓝牙设备") old.item.name = row.item.name;
                if (old.containerId.empty()) old.containerId = row.containerId;
                return;
            }
            merged.push_back(std::move(row));
        };

        // Keep the last *successful* result separately for each protocol. A successful empty
        // result must forget unpaired devices; a timeout is not evidence that a user unpaired.
        if (scan.classic.complete) classic_ = scan.classic.rows;
        if (scan.ble.complete) ble_ = scan.ble.rows;
        for (const auto& row : scan.classic.rows) append(row);
        for (const auto& row : scan.ble.rows) append(row);
        bool complete = scan.classic.complete && scan.ble.complete;
        if (!scan.classic.complete || scan.classic.rows.empty()) {
            for (auto row : scan.authenticated) {
                row.item.connected = false;  // never infer connection from native fConnected
                const auto size = merged.size();
                append(std::move(row));
                if (merged.size() != size) complete = false;
            }
        }
        if (!scan.classic.complete) for (const auto& row : classic_) append(row, true);
        if (!scan.ble.complete) for (const auto& row : ble_) append(row, true);

        BluetoothStateSnapshot snap;
        snap.listState = complete ? BluetoothListState::Ready :
                         merged.empty() ? BluetoothListState::Unavailable : BluetoothListState::Partial;
        for (auto& row : merged) snap.devices.push_back(std::move(row.item));
        std::stable_sort(snap.devices.begin(), snap.devices.end(), [](const auto& a, const auto& b) {
            if (a.connected != b.connected) return a.connected;
            if ((a.deviceKind == 1) != (b.deviceKind == 1)) return a.deviceKind == 1;
            return a.name < b.name;
        });
        return snap;
    }
};

inline void ApplyRadio(BluetoothStateSnapshot& snap, bool valid, bool hasRadio, bool on) {
    snap.hasAdapter = hasRadio || !snap.devices.empty();
    snap.radioKnown = valid && (hasRadio || snap.devices.empty());
    snap.radioOn = valid && hasRadio && on;
    snap.connectedCount = 0;
    snap.primaryConnectedName.clear();
    for (auto& dev : snap.devices) {
        if (snap.radioKnown && !snap.radioOn) dev.connected = false;
        if (dev.connected) {
            ++snap.connectedCount;
            if (snap.primaryConnectedName.empty()) snap.primaryConnectedName = dev.name;
        }
    }
    if (!snap.radioKnown && snap.connectedCount) snap.radioOn = true;
}

inline bool ShowDeviceList(const BluetoothStateSnapshot& snap) {
    return snap.radioOn || (!snap.radioKnown && !snap.devices.empty());
}

inline const wchar_t* PanelText(const BluetoothStateSnapshot& snap) {
    if (snap.radioKnown && !snap.hasAdapter) return L"未检测到蓝牙适配器";
    if (snap.radioKnown && !snap.radioOn) return L"蓝牙已关闭 · 点击右上角开关开启";
    if (snap.listState == BluetoothListState::Loading) return L"正在读取蓝牙设备…";
    if (snap.listState != BluetoothListState::Ready) return L"读取设备失败 · 请刷新重试";
    return snap.radioOn ? L"暂无已配对的蓝牙设备" : L"开关状态未知 · 请刷新重试";
}

// Serialized by the owner. An explicit refresh should attach its notification even if
// an automatic cache warm-up started first. A radio toggle invalidates in-flight results.
struct RefreshGate {
    struct Callback { HWND hwnd = nullptr; UINT msg = 0; };
    Callback notify;
    uint64_t revision = 0;
    bool busy = false;
    bool Start(HWND hwnd, UINT msg) {
        if (hwnd && msg) notify = {hwnd, msg};
        return !std::exchange(busy, true);
    }
    void Invalidate() { ++revision; }
    Callback Finish() {
        busy = false;
        return std::exchange(notify, Callback{});
    }
};

} // namespace bluetooth_snapshot
