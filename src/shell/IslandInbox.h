#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace island_inbox {
// The reader may post several frames before the UI wakes. A clear must stay
// between the two alerts surrounding it; separate queues can clear the newer one.
class PendingFrames {
public:
    struct Frame {
        std::string event;
        std::wstring cleared;
    };
    void Event(std::string raw) {
        if (!raw.empty()) Push({std::move(raw), {}});
    }
    void Clear(std::wstring key) {
        if (!key.empty()) Push({{}, std::move(key)});
    }
    std::deque<Frame> Take() {
        std::deque<Frame> batch;
        std::lock_guard lock(mutex_);
        batch.swap(pending_);
        return batch;
    }
private:
    void Push(Frame frame) {
        std::lock_guard lock(mutex_);
        // Preserve the aggregate limit of the previous 64 live + 32 clear slots.
        if (pending_.size() >= 96) pending_.pop_front();
        pending_.push_back(std::move(frame));
    }
    std::mutex mutex_;
    std::deque<Frame> pending_;
};

struct Alert {
    std::wstring key, name, exe, text;
    uintptr_t window = 0;
    uint64_t tick = 0;
    bool detailed = false;
    std::wstring ticket; // optional, only for the live parent IPC connection
};

// 调用方持有 HUD 锁。仅在内存保留各应用最近一次未处理提醒。
class Inbox {
public:
    bool Push(Alert entry) {
        if (entry.key.empty()) return false;
        for (auto& old : items_) {
            if (old.key != entry.key) continue;
            if (entry.tick < old.tick) return false;
            const auto age = entry.tick - old.tick;
            const bool sameTarget = old.window == entry.window && old.exe == entry.exe;
            // A different host target supersedes the old ticket. Publish its own
            // card instead of keeping details that point to a now unusable receipt.
            const bool keepDetails = old.detailed && !entry.detailed && age < 5200 &&
                                     (sameTarget || entry.ticket.empty());
            if (keepDetails || (sameTarget && old.text == entry.text && age < 1200)) {
                // Keep the visible content, but a duplicate from the same target replaces its old receipt.
                if (sameTarget && !entry.ticket.empty()) old.ticket = std::move(entry.ticket);
                return false;
            }
            break;
        }
        // 按时间倒序保存，同一毫秒到达时新消息在前。滚动只改变显示游标。
        Remove(entry.key);
        if (items_.size() == 8 && entry.tick < items_.back().tick) return false;
        auto pos = std::find_if(items_.begin(), items_.end(),
            [&](const Alert& old) { return old.tick <= entry.tick; });
        const size_t inserted = static_cast<size_t>(pos - items_.begin());
        items_.insert(pos, std::move(entry));
        if (items_.size() > 8) items_.pop_back();
        selected_ = inserted;
        return true;
    }
    void Remove(const std::wstring& key) {
        if (key.empty()) {
            items_.clear();
            selected_ = 0;
            return;
        }
        const auto it = std::find_if(items_.begin(), items_.end(),
            [&](const Alert& alert) { return alert.key == key; });
        if (it == items_.end()) return;
        if (static_cast<size_t>(it - items_.begin()) < selected_) --selected_;
        items_.erase(it);
        if (selected_ >= items_.size()) selected_ = 0;
    }
    bool Rotate(bool next) {
        if (items_.size() < 2) return false;
        selected_ = (selected_ + (next ? 1 : items_.size() - 1)) % items_.size();
        return true;
    }
    const Alert& Top() const { return items_[selected_]; }
    size_t Count() const { return items_.size(); }
private:
    std::deque<Alert> items_;
    size_t selected_ = 0;
};
}  // namespace island_inbox
