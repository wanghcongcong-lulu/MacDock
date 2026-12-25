#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

namespace config_save_receipt {

// Memory-only. Keep no more than two undelivered draft copies. An untracked
// failure must still be reported; a later unrelated successful save is not
// proof that the failed draft was accepted.
template<class Snapshot> class Warnings {
public:
    struct Ticket { uint64_t number=0, previousCommit=0; };
    using Posted = std::uintptr_t;
    struct Notice { bool resolved=false; std::optional<uint64_t> commit; };
private:
    // Odd message payloads identify one snapshot slot. Even payloads carry
    // the actual failure epoch even when a snapshot cannot be retained.
    static constexpr Posted kPayloadLimit=std::numeric_limits<Posted>::max()>>1;
    static Posted Thin(Ticket t) noexcept {
        return static_cast<Posted>(std::min<uint64_t>(t.previousCommit,kPayloadLimit))<<1;
    }
    struct Entry {
        Ticket id;
        std::shared_ptr<const Snapshot> draft;
        bool resolved=false;
    };
    std::mutex mutex_;
    std::array<Entry, 2> pending_{};
    uint64_t serial_=0, commit_=0;

public:
    Ticket Begin() {
        std::lock_guard lock(mutex_);
        return {serial_<kPayloadLimit ? ++serial_ : 0,commit_};
    }

    Posted Failed(Ticket ticket,const Snapshot& draft) {
        const auto thin=Thin(ticket);
        if (!ticket.number) return thin;
        const auto tracked=(static_cast<Posted>(ticket.number)<<1)|1;
        {
            std::lock_guard lock(mutex_);
            const auto empty=std::find_if(pending_.begin(),pending_.end(),[](const Entry& e){return !e.id.number;});
            if (empty==pending_.end()) return thin;
            empty->id=ticket;
        }
        std::shared_ptr<const Snapshot> copy;
        try {
            copy=std::make_shared<const Snapshot>(draft);
        } catch (const std::bad_alloc&) {
            Consume(tracked);
            return thin;
        }
        std::lock_guard lock(mutex_);
        for (auto& e:pending_) if (e.id.number==ticket.number) {
            e.draft=std::move(copy);
            return tracked;
        }
        return thin;
    }

    void Saved(Ticket ticket,const Snapshot& committed) {
        std::array<Entry,2> candidates;
        {
            std::lock_guard lock(mutex_);
            candidates=pending_; // copy only small references under the mutex
        }
        for (const auto& e:candidates) {
            if (!e.draft || e.id.number>=ticket.number || e.id.previousCommit!=ticket.previousCommit ||
                !(*e.draft==committed)) continue;
            std::shared_ptr<const Snapshot> retire;
            {
                std::lock_guard lock(mutex_);
                for (auto& live:pending_) if (e.id.number==live.id.number) {
                    live.resolved=true;
                    retire=std::move(live.draft);
                    break;
                }
            }
        }
        std::lock_guard lock(mutex_);
        ++commit_;
    }

    Notice Consume(Posted value) {
        const uint64_t number=value>>1;
        if (!(value&1)) return {false,number<kPayloadLimit ? std::optional<uint64_t>{number} : std::nullopt};
        Entry retired;
        {
            std::lock_guard lock(mutex_);
            for (auto& live:pending_) if (number==live.id.number) {
                retired=std::exchange(live,{});
                break;
            }
        }
        if (!retired.id.number) return {};
        return {retired.resolved,retired.id.previousCommit};
    }

    void Clear() {
        std::array<Entry,2> retired;
        {
            std::lock_guard lock(mutex_);
            retired.swap(pending_);
        }
    }
};

class Throttle {
    struct Seen { unsigned long error=0;uint64_t time=0,commit=0; };
    std::array<Seen,8> seen_{};
public:
    bool Accept(unsigned long error,uint64_t time,uint64_t failureCommit) noexcept {
        const auto hit=std::find_if(seen_.begin(),seen_.end(),[&](const Seen& e){
            return e.time && e.error==error && e.commit==failureCommit;
        });
        if(hit!=seen_.end() && time>=hit->time && time-hit->time<30000) return false;
        const auto dest=hit==seen_.end() ? std::min_element(seen_.begin(),seen_.end(),
            [](const Seen& a,const Seen& b){return a.time<b.time;}) : hit;
        *dest={error,time,failureCommit};
        return true;
    }
};
} // namespace config_save_receipt
