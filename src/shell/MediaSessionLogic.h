#pragma once
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace media_session_logic {
inline constexpr std::uint64_t kPollGapMs = 200;
inline constexpr std::uint64_t kPropsGapMs = 260;

// Dirty bits are consumed only by an actual poll. Ignore metadata throttling when
// a session or playback change needs to be handled earlier than a metadata query.
inline std::uint32_t NextEventWait(std::uint32_t normal, std::uint64_t now, std::uint64_t lastPoll,
                                   std::uint64_t lastProps, bool otherPending, bool propsPending) {
    if (!otherPending && !propsPending) return normal;
    const auto remains = [now](std::uint64_t last, std::uint64_t gap) -> std::uint64_t {
        if (last == 0 || now < last || now - last >= gap) return 0;
        return gap - (now - last);
    };
    auto remaining = remains(lastPoll, kPollGapMs);
    if (!otherPending) remaining = std::max(remaining, remains(lastProps, kPropsGapMs));
    return std::min(normal, static_cast<std::uint32_t>(std::max<std::uint64_t>(1, remaining)));
}

// A missing/null property object still consumed an attempt. Never drive an
// unbounded retry loop just because a provider stopped answering.
inline void ConsumeCoverRetry(std::uint64_t now, int& count, std::uint64_t& due) {
    if (count > 0) --count;
    due = count > 0 ? now + (count == 2 ? 620ULL : 1200ULL) : 0;
}

inline bool MayPublishLyrics(bool stopped, std::wstring_view current, std::wstring_view result,
                             std::uint64_t currentRevision, std::uint64_t resultRevision) {
    return !stopped && !current.empty() && current == result && currentRevision == resultRevision;
}
}  // namespace media_session_logic
