#pragma once
#include <cstdint>
namespace paste_guard {
enum class Focus { Transition, Original, Other };
enum class Decision { Cancel, Wait, Paste };
struct Observation {
    bool sameWindow;
    bool sameClipboard;
    bool timedOut;
    Focus focus;
    bool keysHeld;
};
constexpr Decision Check(Observation state) noexcept {
    if(!state.sameWindow || !state.sameClipboard || state.timedOut || state.focus==Focus::Other)
        return Decision::Cancel;
    if(state.focus==Focus::Transition || state.keysHeld) return Decision::Wait;
    return Decision::Paste;
}
} // namespace paste_guard

namespace search_activation {
// A background raw-input client may show a panel while Windows keeps
// keyboard focus with the current application. Never simulate activation.
enum class Action { Ready, Prompt, Dismiss };
inline constexpr uint32_t kPromptMs=8000;
// WM_INPUT timestamps use the low 32 bits of the system tick count.
// Ignore old input queued before a newly opened panel, including across wrap.
constexpr bool CurrentInput(uint32_t opened, uint32_t message) noexcept {
    return message-opened<kPromptMs;
}
constexpr Action Observe(bool ownsForeground, bool originChanged, bool outsidePress, bool escape, uint64_t elapsed) noexcept {
    if (ownsForeground) return Action::Ready;
    if (originChanged || outsidePress || escape || elapsed>=kPromptMs) return Action::Dismiss;
    return Action::Prompt;
}
} // namespace search_activation
