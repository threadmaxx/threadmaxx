// §3.6 batch 30 / v1.4 — per-archetype hash rollup determinism.
//
// Pins the commit-hash contract on `EngineStats::commitHash` (the sole
// path as of v1.4, after the per-command byte-mix was retired):
//
//   (1) Same input → same per-tick hashes across two runs.
//   (2) Same final per-archetype state via a different command stream
//       still produces the same hash (the C2 contract amendment —
//       command order is no longer load-bearing).
//   (3) Different observable state → different hash.
//   (4) An "empty world" (only the initial all-mask chunk, never any
//       spawned entity) still hashes deterministically, and two empty
//       steps don't drift.
//   (5) Sharded and single-threaded commit produce identical per-tick
//       hashes (same final per-archetype state).

#include "Check.hpp"

#include <threadmaxx/threadmaxx.hpp>

#include <cstdint>
#include <vector>

namespace {

using namespace threadmaxx;

// Seeds N entities in a single archetype (Transform+Velocity+Health).
class SeedGame : public IGame {
public:
    std::size_t count = 0;
    void onSetup(Engine&, World&, CommandBuffer& cb) override {
        for (std::size_t i = 0; i < count; ++i) {
            const float fi = static_cast<float>(i);
            auto b = bundle(
                Transform{ {fi, 0.0f, 0.0f}, {}, {1.0f, 1.0f, 1.0f} },
                Velocity{ {0.1f, 0.0f, 0.0f}, {} },
                Health{ 100.0f, 100.0f });
            cb.spawnBundle(b);
        }
    }
};

// Writes Transform deltas in the order [0..N) — i.e. submission order
// matches entity order.
class ForwardSystem : public ISystem {
public:
    std::vector<EntityHandle> entities;
    const char* name() const noexcept override { return "forward"; }
    ComponentSet reads() const noexcept override { return ComponentSet::all(); }
    ComponentSet writes() const noexcept override { return ComponentSet::all(); }
    void update(SystemContext& ctx) override {
        ctx.single([this](Range, CommandBuffer& cb) {
            for (std::size_t i = 0; i < entities.size(); ++i) {
                Transform t;
                t.position.x = static_cast<float>(i) + 1.0f;
                cb.setTransform(entities[i], t);
            }
        });
    }
};

// Same final state as ForwardSystem, but writes the per-entity Transform
// in REVERSE submission order. Final per-chunk state is identical, so
// the rollup hash must match the forward case under the new contract.
class ReverseSystem : public ISystem {
public:
    std::vector<EntityHandle> entities;
    const char* name() const noexcept override { return "reverse"; }
    ComponentSet reads() const noexcept override { return ComponentSet::all(); }
    ComponentSet writes() const noexcept override { return ComponentSet::all(); }
    void update(SystemContext& ctx) override {
        ctx.single([this](Range, CommandBuffer& cb) {
            for (std::size_t i = entities.size(); i-- > 0; ) {
                Transform t;
                t.position.x = static_cast<float>(i) + 1.0f;
                cb.setTransform(entities[i], t);
            }
        });
    }
};

// Run a single fixed scenario, return per-tick commitHashes.
struct RunOutput {
    std::vector<std::uint64_t> tickHashes;
    std::uint64_t              finalHash{};
};

RunOutput runForward(std::size_t entityCount, int ticks, bool sharded) {
    Config cfg;
    cfg.sleepToPace          = false;
    cfg.workerCount          = 2;
    cfg.singleThreadedCommit = !sharded;
    Engine engine(cfg);

    SeedGame g;
    g.count = entityCount;
    CHECK(engine.initialize(g));

    std::vector<EntityHandle> seeded;
    {
        const auto span = engine.world().entities();
        seeded.assign(span.begin(), span.end());
    }

    auto sys = std::make_unique<ForwardSystem>();
    sys->entities = seeded;
    engine.registerSystem(std::move(sys));

    RunOutput out;
    out.tickHashes.reserve(ticks);
    for (int t = 0; t < ticks; ++t) {
        engine.step();
        out.tickHashes.push_back(engine.stats().commitHash);
    }
    out.finalHash = out.tickHashes.back();
    engine.shutdown();
    return out;
}

RunOutput runReverse(std::size_t entityCount, int ticks, bool sharded) {
    Config cfg;
    cfg.sleepToPace          = false;
    cfg.workerCount          = 2;
    cfg.singleThreadedCommit = !sharded;
    Engine engine(cfg);

    SeedGame g;
    g.count = entityCount;
    CHECK(engine.initialize(g));

    std::vector<EntityHandle> seeded;
    {
        const auto span = engine.world().entities();
        seeded.assign(span.begin(), span.end());
    }

    auto sys = std::make_unique<ReverseSystem>();
    sys->entities = seeded;
    engine.registerSystem(std::move(sys));

    RunOutput out;
    out.tickHashes.reserve(ticks);
    for (int t = 0; t < ticks; ++t) {
        engine.step();
        out.tickHashes.push_back(engine.stats().commitHash);
    }
    out.finalHash = out.tickHashes.back();
    engine.shutdown();
    return out;
}

} // namespace

int main() {
    constexpr std::size_t kEntities = 64;
    constexpr int         kTicks    = 32;

    // ---- (1) Same input → same per-tick hashes (new path) -------------
    {
        const auto a = runForward(kEntities, kTicks, /*sharded=*/false);
        const auto b = runForward(kEntities, kTicks, /*sharded=*/false);
        for (int t = 0; t < kTicks; ++t) {
            CHECK_EQ(a.tickHashes[t], b.tickHashes[t]);
        }
    }

    // ---- (2) Different command order, same final state → same hash ----
    //
    // The contract amendment is exactly this: forward / reverse writes
    // produce the same final per-entity Transform values (because each
    // tick everyone gets t.position.x = idx+1), so the per-archetype
    // state hash must match. (Under the pre-v1.4 per-command byte-mix
    // these would have differed — different command order, different mix
    // order — which is exactly why that path was retired.)
    {
        const auto fwd = runForward(kEntities, kTicks, /*sharded=*/false);
        const auto rev = runReverse(kEntities, kTicks, /*sharded=*/false);
        for (int t = 0; t < kTicks; ++t) {
            CHECK_EQ(fwd.tickHashes[t], rev.tickHashes[t]);
        }
    }

    // ---- (3) Different observable state → different hash --------------
    {
        const auto a = runForward(kEntities,        kTicks, /*sharded=*/false);
        const auto b = runForward(kEntities + 1u,   kTicks, /*sharded=*/false);
        CHECK(a.finalHash != b.finalHash);
    }

    // ---- (4) Empty world is deterministic and stable across steps -----
    {
        Config cfg;
        cfg.sleepToPace = false;
        cfg.workerCount = 1;
        Engine engine(cfg);
        struct G : IGame { void onSetup(Engine&, World&, CommandBuffer&) override {} } g;
        CHECK(engine.initialize(g));
        engine.step();
        const std::uint64_t h1 = engine.stats().commitHash;
        engine.step();
        const std::uint64_t h2 = engine.stats().commitHash;
        engine.step();
        const std::uint64_t h3 = engine.stats().commitHash;
        CHECK_EQ(h1, h2);
        CHECK_EQ(h2, h3);
        engine.shutdown();
    }

    // ---- (5) Sharded path agrees with single-threaded under new hash --
    //
    // Both apply the same commands, ending in the same per-archetype
    // state, so the rollup must match per-tick regardless of which
    // commit path produced it.
    {
        const auto serial  = runForward(kEntities, kTicks, /*sharded=*/false);
        const auto shardd  = runForward(kEntities, kTicks, /*sharded=*/true);
        for (int t = 0; t < kTicks; ++t) {
            CHECK_EQ(serial.tickHashes[t], shardd.tickHashes[t]);
        }
    }

    EXIT_WITH_RESULT();
}
