#include "shell/MediaSessionLogic.h"
#include "shell/VolumeIntent.h"
#include <cmath>
#include <cstdio>
#include <cstdint>
#include "shell/MediaStop.h"
#include "shell/AudioPulseWatch.h"
#include <chrono>
#include <functional>
#include <future>
#include <thread>

namespace {
int tested = 0;
int failed = 0;
#define CHECK(x) do { ++tested; if (!(x)) { ++failed; std::fprintf(stderr, "%d %s\n", __LINE__, #x); } } while (0)

void CheckVolumeIntents() {
    using volume_intent::Pending;
    for (int start = 0; start <= 100; ++start) {
        Pending op;
        float next = start * .01f;
        bool muted = false;
        for (int n = 0; n < 400; ++n) {
            if (n == 119 || n == 218) {
                next = n == 119 ? .20f : .95f;
                op.Set(next);
                muted = false;
            } else if ((n % 33) == 0) {
                muted = (n % 2) == 0;
                op.mute = muted;
            } else {
                float step = ((n / 19) % 2) ? -.05f : .05f;
                next = std::clamp(next + step, 0.0f, 1.0f);
                muted = next <= .005f;
                op.Adjust(step);
            }
            float actual = start * .01f;
            bool silent = false;
            op.Resolve(actual, silent);
            CHECK(std::abs(actual - next) < .0001f && silent == muted);
        }
    }
    Pending volume;
    CHECK(volume.Empty());
    volume.mute = false;
    CHECK(!volume.Empty() && !volume.NeedsBase());
    volume.Adjust(-.05f);
    CHECK(volume.NeedsBase() && !volume.mute.has_value());
    volume.Set(0);
    CHECK(!volume.NeedsBase());
    float scalar = .5f;
    bool silent = false;
    volume.Resolve(scalar, silent);
    CHECK(scalar == 0.f && silent);
}

struct Completion {
    std::function<void()> release;
    std::promise<void> attached;
    std::promise<void> returned;
    bool immediate = false;
    int starts = 0;
    int cancels = 0;
    int results = 0;
};

struct FakeOperation {
    Completion* completion;
    template<class F> void Completed(F notify) const {
        completion->release = [notify] { notify(0, 0); };
        if (completion->immediate) completion->release();
        completion->attached.set_value();
    }
    void Cancel() const { ++completion->cancels; }
    int GetResults() const { ++completion->results; return 17; }
};

void CheckAudioHints() {
    audio_pulse::RetryGate retry;
    int attempts=0;
    for (std::uint64_t t=0; t<10000; t+=100) {
        if (!retry.Due(t)) continue;
        ++attempts;
        retry.Unavailable(t);
    }
    CHECK(attempts==9);
    retry.Ready();
    CHECK(retry.Due(10100));
    retry.Unavailable(10100);
    CHECK(!retry.Due(10199) && retry.Due(10200));

    audio_pulse::Watch monitor;
    std::uintptr_t ticket{};
    int calls=0;
    auto notify=[&](std::uintptr_t id){ticket=id;++calls;return true;};
    CHECK(!monitor.Publish(0, [](auto){return false;}));
    CHECK(monitor.Publish(0, notify));
    for (int n=0; n<2000; ++n) CHECK(!monitor.Publish(0,notify));
    CHECK(calls==1 && !monitor.Take(ticket+1) && monitor.Take(ticket) && !monitor.Take(ticket));
    for (std::uint64_t n=0; n<100; ++n) {
        CHECK(monitor.Publish(2*n,notify));
        auto stale=ticket;
        monitor.Pause(true);
        CHECK(!monitor.Take(stale) && !monitor.Publish(2*n+1,notify));
        monitor.Pause(false);
        CHECK(!monitor.Publish(2*n,notify));
        CHECK(monitor.Publish(2*n+2,notify));
        CHECK(!monitor.Take(stale) && monitor.Take(ticket));
    }
    CHECK(monitor.Publish(200,notify));
    monitor.Close();
    monitor.Close();
    CHECK(!monitor.Take(ticket) && !monitor.Publish(200,notify));
    std::uint64_t id{};
    CHECK(!monitor.Next(id));
}

void CheckOperationStop() {
    using namespace std::chrono_literals;
    media_stop::Event stop;
    Completion done;
    done.immediate = true;
    CHECK(media_stop::Await(stop, [&] { ++done.starts; return FakeOperation{&done}; }) == 17);
    CHECK(done.starts == 1 && done.cancels == 0 && done.results == 1);

    // The provider never finishes by itself. Stop must unblock the worker
    // before we deliver a late callback, without new polling or commands.
    Completion stalled;
    bool timedOut=false;
    try {
        (void)media_stop::Await(stop,[&] { ++stalled.starts; return FakeOperation{&stalled}; },1);
    } catch (const media_stop::TimedOut&) { timedOut=true; }
    CHECK(timedOut && !stop.IsSet());
    CHECK(stalled.starts==1 && stalled.cancels==1 && stalled.results==0);
    stalled.release(); // a late callback cannot wake a different request
    Completion next;
    next.immediate=true;
    CHECK(media_stop::Await(stop,[&] { return FakeOperation{&next}; })==17);
    Completion pending;
    auto attached = pending.attached.get_future();
    auto returned = pending.returned.get_future();
    bool stopped = false;
    std::thread worker([&] {
        try { (void)media_stop::Await(stop, [&] { ++pending.starts; return FakeOperation{&pending}; }); }
        catch (const media_stop::Stopped&) { stopped = true; }
        catch (...) { stopped = false; }
        pending.returned.set_value();
    });
    const bool ready = attached.wait_for(3s) == std::future_status::ready;
    CHECK(ready);
    stop.Signal();
    const bool released = returned.wait_for(3s) == std::future_status::ready;
    CHECK(released);
    if (ready && !released) pending.release();  // release a failed test, not a production timeout
    worker.join();
    CHECK(stopped);
    CHECK(pending.starts == 1 && pending.cancels == 1 && pending.results == 0);
    if (ready && released) pending.release();
    try {
        (void)media_stop::Await(stop, [&] { ++pending.starts; return FakeOperation{&pending}; });
        CHECK(false);
    } catch (const media_stop::Stopped&) {
        CHECK(pending.starts == 1);
    }
}
}
int main() {
    CheckAudioHints();
    using namespace media_session_logic;
    for (std::uint64_t i = 1; i <= 100; ++i) {
        CheckOperationStop();
        const std::uint64_t t = 100000 * i;
        CHECK(NextEventWait(1500, t, 0, 0, false, false) == 1500);
        CHECK(NextEventWait(450, t + 65, t, t, true, true) == 135);
        CHECK(NextEventWait(450, t + 65, t, t, false, true) == 195);
        CHECK(NextEventWait(450, t + 210, t, t, false, true) == 50);
        CHECK(NextEventWait(450, t + 260, t, t, false, true) == 1);
        CHECK(NextEventWait(450, t + 260, t, t, true, false) == 1);
        CHECK(NextEventWait(10, t, t, t, true, true) == 10);
        CHECK(NextEventWait(1500, t - 1, t, t, false, true) == 1);
        CHECK(NextEventWait(1500, t, t, 0, false, true) == 200);
        int retries = 3;
        std::uint64_t due = t;
        ConsumeCoverRetry(t, retries, due);
        CHECK(retries == 2 && due == t + 620);
        ConsumeCoverRetry(t + 620, retries, due);
        CHECK(retries == 1 && due == t + 1820);
        ConsumeCoverRetry(t + 1820, retries, due);
        CHECK(retries == 0 && due == 0);
        ConsumeCoverRetry(t + 2000, retries, due);
        CHECK(retries == 0 && due == 0);
        CHECK(MayPublishLyrics(false, L"A", L"A", i, i));
        CHECK(!MayPublishLyrics(false, L"A", L"A", i, i + 1));
        CHECK(!MayPublishLyrics(false, L"A", L"B", i, i));
        CHECK(!MayPublishLyrics(true, L"A", L"A", i, i));
        CHECK(!MayPublishLyrics(false, L"", L"", i, i));
    }
    CheckVolumeIntents();
    std::printf("Media policy %d/%d\n", tested - failed, tested);
    return failed == 0 ? 0 : 1;
}
