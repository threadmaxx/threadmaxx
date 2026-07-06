// AUDIT §1.3 — concurrent reserve-past-capacity stressor.
//
// `reserveHandle` / `reserveHandles` are worker-callable (under
// reservationMtx_) and grow the slot storage, while OTHER workers read
// the same storage LOCKLESSLY via world.alive() / world.locate() (and,
// under S8, the record-time locator hook). Before the fix:
//   (a) once live + reserved exceeded initialEntityCapacity, a std::vector
//       reallocation freed the slot array under concurrent readers — a
//       use-after-free; and
//   (b) reserveHandle's writes to a recycled slot's generation/alive
//       raced a lockless reader validating a stale handle.
// The fix makes slot storage growth-stable (std::deque) and the
// lockless-read fields atomic.
//
// This test hammers both: half the sub-jobs reserve bursts of handles
// (blowing past a deliberately tiny initialEntityCapacity every tick),
// the other half spin on alive()/locate() over live AND stale handles.
// Run it under TSAN to catch the field race; the value under the plain
// build is that it must not crash/corrupt and the CTest TIMEOUT catches
// a hang. Functional check: the originally-spawned entities stay alive
// and locatable across the whole run.

#include "Check.hpp"

#include <threadmaxx/threadmaxx.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace {

using namespace threadmaxx;

std::vector<EntityHandle> g_live;  // stable handles spawned at setup

class ReserveStormSystem : public ISystem {
public:
    const char* name() const noexcept override { return "reserveStorm"; }
    void update(SystemContext& ctx) override {
        const World& w = ctx.world();
        ctx.parallelFor(64, 1, [&ctx, &w](Range r, CommandBuffer&) {
            for (std::uint32_t i = r.begin; i < r.end; ++i) {
                if ((i & 1u) == 0u) {
                    // Reserve a burst — grows slot storage well past the
                    // tiny initial capacity, concurrently with the reads
                    // happening in the sibling sub-jobs.
                    for (int k = 0; k < 8; ++k) {
                        const EntityHandle h = ctx.reserveHandle();
                        (void)w.alive(h);  // read our own fresh reservation
                    }
                } else {
                    // Lockless reads over live handles...
                    for (const auto h : g_live) {
                        if (w.alive(h)) {
                            const auto loc = w.locate(h);
                            (void)loc;
                        }
                    }
                    // ...and fabricated (mostly stale) handles that alias
                    // slot indices being recycled by the reservers.
                    for (std::uint32_t s = 0; s < 48; ++s) {
                        const EntityHandle stale{s, 1};
                        (void)w.alive(stale);
                    }
                }
            }
        });
    }
};

struct SeedGame : IGame {
    void onSetup(Engine&, World&, CommandBuffer& cb) override {
        for (int i = 0; i < 16; ++i) cb.spawn(Transform{}, Velocity{});
    }
    void onTeardown(Engine&, World&) override {}
};

} // namespace

int main() {
    Config cfg;
    cfg.workerCount           = 4;
    cfg.sleepToPace           = false;
    cfg.initialEntityCapacity = 8;   // deliberately smaller than the seed
    Engine engine(cfg);
    SeedGame g;
    engine.initialize(g);

    // Materialize the seeded entities (spawn commands commit on step 0),
    // then snapshot their handles.
    engine.registerSystem(std::make_unique<ReserveStormSystem>());
    engine.step();  // commit the setup spawns
    g_live.assign(engine.world().entities().begin(),
                  engine.world().entities().end());
    CHECK_EQ(g_live.size(), std::size_t{16});

    for (int t = 0; t < 200; ++t) engine.step();

    // The originally-spawned entities are untouched by the reservation
    // storm — still alive and locatable.
    const World& w = engine.world();
    for (const auto h : g_live) {
        CHECK(w.alive(h));
        const auto loc = w.locate(h);
        CHECK(loc.valid());
    }
    CHECK_EQ(w.size(), std::size_t{16});

    engine.shutdown();
    EXIT_WITH_RESULT();
}
