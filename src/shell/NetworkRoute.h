#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace network_route {

enum class Medium { None, Wifi, Ethernet, Other };
enum class Access { Unknown, LocalOnly, Limited, Internet };

inline bool SameInterface(uint64_t lhsLuid, uint32_t lhsIndex, uint64_t rhsLuid, uint32_t rhsIndex) {
    if (lhsLuid && rhsLuid) return lhsLuid == rhsLuid;
    return lhsIndex && lhsIndex == rhsIndex;
}

// Caller holds the cache mutex only to reserve or publish, never while querying Windows.
struct SampleOrder {
    uint64_t issued = 0;
    uint64_t published = 0;
    uint64_t Begin() { return ++issued; }
    bool Publish(uint64_t ticket) {
        if (ticket <= published) return false;
        published = ticket;
        return true;
    }
};

struct Cost {
    static constexpr uint64_t missing = (std::numeric_limits<uint64_t>::max)();
    uint64_t v4 = missing, v6 = missing;
    void Add(bool ipv6, uint32_t routeMetric, uint32_t interfaceMetric) {
        auto& best = ipv6 ? v6 : v4;
        best = (std::min)(best, uint64_t{routeMetric} + interfaceMetric);
    }
};

struct Routes {
    Cost wired, wifi;
    Medium profile = Medium::None;

    Medium Select(bool wifiUp, bool wiredUp, bool anyConnected) const {
        if (!wifiUp && !wiredUp) return anyConnected ? Medium::Other : Medium::None;
        if (!wifiUp) return Medium::Ethernet;
        if (!wiredUp) return Medium::Wifi;

        // Do not compare an IPv4 route cost with an IPv6 cost. Only use a verified
        // Internet profile to break an ambiguity between families or tied routes.
        auto prefer = [](uint64_t wireless, uint64_t ethernet) {
            if (wireless == ethernet) return Medium::None;
            return wireless < ethernet ? Medium::Wifi : Medium::Ethernet;
        };
        const auto v4 = prefer(wifi.v4, wired.v4);
        const auto v6 = prefer(wifi.v6, wired.v6);
        if (v4 != Medium::None && (v6 == Medium::None || v6 == v4)) return v4;
        if (v6 != Medium::None && v4 == Medium::None) return v6;
        if (profile == Medium::Ethernet || profile == Medium::Wifi) return profile;
        if (v4 != Medium::None) return v4;
        return Medium::Wifi;  // Preserve R3 on ties and where routes are unavailable.
    }
};

inline const wchar_t* WiredStatus(Access status) {
    switch (status) {
        case Access::Internet: return L"已联网";
        case Access::LocalOnly: return L"仅本地网络";
        case Access::Limited: return L"互联网受限";
        default: return L"已连接";
    }
}

} // namespace network_route
