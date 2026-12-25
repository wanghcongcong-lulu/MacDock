// Window identities, not live windows. No real user input or DWM operations.
#include <windows.h>
#include <array>
#include <cstdio>

namespace fake {
struct Host { DWORD pid{},tid{}; };
std::array<Host,300> windows;
HWND H(size_t index) { return reinterpret_cast<HWND>(static_cast<uintptr_t>(index)); }
DWORD WINAPI Identity(HWND hwnd, DWORD* pid) {
    const auto i = reinterpret_cast<uintptr_t>(hwnd);
    if (!i || i >= windows.size()) return 0;
    if (pid) *pid = windows[i].pid;
    return windows[i].tid;
}
int checks{},failed{};
#define REQUIRE(c) do { ++fake::checks; if (!(c)) { if (++fake::failed < 10) printf("FAIL %d: %s\n",__LINE__,#c); } } while(0)
} // namespace fake
#define GetWindowThreadProcessId fake::Identity
#include "stage/StageOwnership.h"
#undef GetWindowThreadProcessId

int main() {
    using namespace fake;
    const auto key=[](size_t i) -> activation_policy::WindowKey {
        return {i, windows[i].pid, windows[i].tid, 0};
    };
    for (int cycle = 0; cycle < 100; ++cycle) {
        for (size_t i=1; i<windows.size(); ++i) {
            windows[i] = {static_cast<DWORD>(i+10),static_cast<DWORD>(i+20)};
        }
        stage_ownership::Journal<2> compact;
        REQUIRE(compact.Track(key(1)) && compact.Track(key(2)));
        ++windows[1].pid;
        REQUIRE(compact.Track(key(3))); // missed destruction event must not exhaust the journal
        REQUIRE(compact.Owns(H(2)) && compact.Owns(H(3)) && !compact.Owns(H(1)));
        stage_ownership::Journal<256> ledger;
        REQUIRE(!ledger.Track({}) && !ledger.Owns(nullptr));
        for (size_t i=1; i<=256; ++i) {
            REQUIRE(ledger.Track(key(i)));
            REQUIRE(ledger.Track(key(i)));
            REQUIRE(ledger.Owns(H(i)));
        }
        REQUIRE(!ledger.Track(key(257))); // capacity: no operation without a rollback slot
        for (size_t i=1; i<=256; ++i) {
            switch (i % 4) {
                case 0: ++windows[i].pid; break;
                case 1: ++windows[i].tid; break;
                case 2: ledger.Forget(H(i)); break; // exact destroy, same PID and TID
                default: break;
            }
            REQUIRE(ledger.Owns(H(i)) == (i%4 == 3));
        }
        unsigned copied=0,restored=0;
        ledger.CopyTo([&](const auto& copy){ REQUIRE(copy.Current()); ++copied; });
        REQUIRE(copied == 64);
        REQUIRE(ledger.Take(H(3)) && !ledger.Take(H(3)));
        ledger.TakeAll([&](HWND hwnd){ ++restored; REQUIRE(reinterpret_cast<uintptr_t>(hwnd)%4==3); });
        ledger.TakeAll([&](HWND){ ++restored; });
        REQUIRE(restored == 63);
        REQUIRE(ledger.Track(key(257)) && ledger.Take(H(257)));
    }
    printf("StageOwnershipTests checks=%d failures=%d\n",checks,failed);
    return failed?1:0;
}
