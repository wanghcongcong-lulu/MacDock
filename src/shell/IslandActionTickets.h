#pragma once
#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace island_ipc {
// The child returns a single-use ticket, not an application name or path. The parent
// owns all destinations. Registration is memory-only and scoped to the live process.
class ActionTickets {
    struct Entry {
        std::wstring ticket, key, hint;
        uint64_t created;
    };
    std::mutex mutex_;
    std::deque<Entry> active_;
public:
    static constexpr uint64_t kLifetimeMs = 15 * 60 * 1000ULL;
    std::wstring Issue(const std::wstring& key, const std::wstring& hint, uint64_t now) {
        if (key.empty() || key.find(L'|') != key.npos || hint.find(L'|') != hint.npos) return {};
        GUID id{};
        wchar_t ticket[40]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, ticket, ARRAYSIZE(ticket))) return {};
        std::lock_guard guard(mutex_);
        std::erase_if(active_, [&](const Entry& e) { return e.key == key; });
        active_.push_front({ticket, key, hint, now});
        if (active_.size() > 32) active_.pop_back();
        return ticket;
    }
    bool Take(const std::wstring& value, uint64_t now, std::wstring& key, std::wstring& hint) {
        key.clear();
        hint.clear();
        if (value.empty()) return false;
        std::lock_guard guard(mutex_);
        const auto sep = value.find(L'|');
        for (auto it = active_.begin(); it != active_.end(); ++it) {
            // Old island builds send key|hint. Accept only the complete matching pair, never a prefix,
            // file-only match or arbitrary path. Both formats consume the same parent-side entry.
            const bool match = sep == value.npos ? value == it->ticket
                : sep == it->key.size() && value.compare(0, sep, it->key) == 0 &&
                  value.compare(sep + 1, value.npos, it->hint) == 0;
            if (!match) continue;
            const bool fresh = now >= it->created && now - it->created < kLifetimeMs;
            if (fresh) {
                key = std::move(it->key);
                hint = std::move(it->hint);
            }
            active_.erase(it);
            return fresh;
        }
        return false;
    }
    void Forget(const std::wstring& key) {
        std::lock_guard guard(mutex_);
        std::erase_if(active_, [&](const Entry& e) { return key.empty() || e.key == key || e.hint == key; });
    }
};
} // namespace island_ipc
