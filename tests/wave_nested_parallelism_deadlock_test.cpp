// AUDIT §1.1 — wave-dispatch deadlock regression.
//
// Before the D2 "help-first join" fix, a thread blocked in
// `JobLatch::wait()` (the wave-body dispatch AND every `parallelFor`)
// parked on a CV instead of helping run queued jobs. When the number of
// concurrently blocked wave bodies reached the worker count, every
// thread was parked and the sub-jobs they were waiting on sat in
// per-worker deques with nobody to pop them — a permanent hang on tick 0.
//
// The pathological config is `workerCount = 1` with a two-system wave
// where both systems call `parallelFor` (that is exactly what a 2-core
// machine produces via the default `max(1, hw-1)`), plus the more
// general case of a wave WIDER than the worker pool.
//
// This test drives those shapes for several ticks. Its correctness
// assertion is simply that it TERMINATES (a regression deadlocks and is
// killed by the CTest TIMEOUT), and that every system body actually ran
// every tick.

#include "Check.hpp"

#include <threadmaxx/threadmaxx.hpp>

#include <atomic>
#include <cstdint>
#include <memory>

namespace {

using namespace threadmaxx;

std::atomic<int> g_bodiesRan{0};
std::atomic<std::uint64_t> g_sink{0};  // keeps the busy loop from being elided

// A system that fans out a parallelFor (so its body blocks in a nested
// JobLatch::wait) and touches exactly one component so callers can give
// each instance disjoint reads/writes to co-schedule them into one wave.
class FanOutSystem : public ISystem {
public:
    FanOutSystem(const char* nm, Component bit) : name_(nm), bit_(bit) {}
    const char* name() const noexcept override { return name_; }
    ComponentSet reads()  const noexcept override { return ComponentSet{bit_}; }
    ComponentSet writes() const noexcept override { return ComponentSet{bit_}; }
    void update(SystemContext& ctx) override {
        ctx.parallelFor(2000, 8, [](Range r, CommandBuffer&) {
            std::uint64_t x = 0;
            for (std::uint32_t i = r.begin; i < r.end; ++i) x += i;
            g_sink.fetch_add(x, std::memory_order_relaxed);
        });
        g_bodiesRan.fetch_add(1, std::memory_order_relaxed);
    }
private:
    const char* name_;
    Component   bit_;
};

struct EmptyGame : IGame {
    void onSetup(Engine&, World&, CommandBuffer&) override {}
    void onTeardown(Engine&, World&) override {}
};

// Run `systemCount` disjoint fan-out systems (all in one wave) at the
// given worker count for `ticks` ticks. Returns without hanging iff the
// deadlock is fixed.
void run(std::uint32_t workerCount, int systemCount, int ticks) {
    // Distinct component bits so the systems have disjoint reads/writes
    // and land in the same wave (the deadlock-triggering shape).
    static constexpr Component kBits[] = {
        Component::Transform, Component::Velocity,
        Component::Acceleration, Component::RenderTag,
        Component::UserData, Component::Parent,
    };
    Config cfg;
    cfg.workerCount  = workerCount;
    cfg.sleepToPace  = false;
    Engine engine(cfg);
    EmptyGame g;
    engine.initialize(g);
    for (int s = 0; s < systemCount; ++s) {
        engine.registerSystem(std::make_unique<FanOutSystem>(
            "fanout", kBits[s % (sizeof(kBits) / sizeof(kBits[0]))]));
    }
    const int before = g_bodiesRan.load(std::memory_order_relaxed);
    for (int t = 0; t < ticks; ++t) engine.step();
    const int ran = g_bodiesRan.load(std::memory_order_relaxed) - before;
    CHECK_EQ(ran, systemCount * ticks);
    engine.shutdown();
}

} // namespace

int main() {
    // The confirmed repro: 2 systems, 1 worker.
    run(/*workerCount=*/1, /*systemCount=*/2, /*ticks=*/20);
    // 2-core equivalent with a slightly wider wave.
    run(/*workerCount=*/2, /*systemCount=*/2, /*ticks=*/20);
    // Wave wider than the pool at both small worker counts.
    run(/*workerCount=*/1, /*systemCount=*/4, /*ticks=*/10);
    run(/*workerCount=*/2, /*systemCount=*/4, /*ticks=*/10);
    run(/*workerCount=*/3, /*systemCount=*/6, /*ticks=*/10);
    EXIT_WITH_RESULT();
}
