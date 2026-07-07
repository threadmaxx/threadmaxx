// AUDIT §1.11 / §1.12 cleanup regressions.
//
//   - A paused step() commits nothing, so lastCommitBreakdown() must read
//     "did nothing" rather than the pre-pause numbers (§1.12).
//   - setStallTimeout(>0) after shutdown() must NOT spawn a watchdog thread
//     against dead engine state; the engine must destruct cleanly (§1.11).

#include "Check.hpp"

#include <threadmaxx/threadmaxx.hpp>

namespace {

// A system that records a command each step so the commit breakdown has a
// non-zero totalCommands to (later) verify gets cleared while paused.
class Scribbler : public threadmaxx::ISystem {
public:
    const char* name() const noexcept override { return "scribbler"; }
    void update(threadmaxx::SystemContext& ctx) override {
        ctx.single([](threadmaxx::Range, threadmaxx::CommandBuffer& cb) {
            cb.spawn(threadmaxx::Transform{});
        });
    }
    // EntityStructural: this system spawns, so it touches the live-entity
    // set (keeps it in its own wave, deterministic commit).
    threadmaxx::ComponentSet reads()  const noexcept override {
        return threadmaxx::ComponentSet::none();
    }
    threadmaxx::ComponentSet writes() const noexcept override {
        return threadmaxx::Component::EntityStructural;
    }
};

} // namespace

int main() {
    using namespace threadmaxx;

    // --- §1.12: paused step clears the commit breakdown ------------------
    {
        // The commit breakdown is populated by the sharded commit path
        // (before its early-out), so exercise that path.
        Config cfg; cfg.sleepToPace = false; cfg.workerCount = 1;
        cfg.singleThreadedCommit = false;
        Engine e(cfg);
        struct G : IGame {
            void onSetup(Engine& eng, World&, CommandBuffer&) override {
                eng.registerSystem(std::make_unique<Scribbler>());
            }
        } g;
        CHECK(e.initialize(g));

        // A live step commits at least one command → non-empty breakdown.
        e.step();
        const CommitBreakdown live = e.lastCommitBreakdown();
        CHECK(live.totalCommands >= 1);

        // Now pause and step: nothing commits, so the breakdown must be
        // zeroed, not the stale live numbers.
        e.setPaused(true);
        e.step();
        const CommitBreakdown paused = e.lastCommitBreakdown();
        CHECK_EQ(paused.totalCommands, std::uint64_t{0});
        CHECK_EQ(paused.batchedMigrations, std::uint64_t{0});

        e.shutdown();
    }

    // --- §1.11: setStallTimeout after shutdown is a safe no-op -----------
    {
        Config cfg; cfg.sleepToPace = false; cfg.workerCount = 1;
        Engine e(cfg);
        struct G : IGame {
            void onSetup(Engine&, World&, CommandBuffer&) override {}
        } g;
        CHECK(e.initialize(g));
        e.step();
        e.shutdown();

        // Arming the watchdog on a shut-down engine must not spawn a
        // thread against dead state. If it did, destruction below would
        // race / crash / hang (caught by the CTest TIMEOUT). Reaching the
        // end of scope cleanly is the assertion.
        e.setStallTimeout(5.0);
    }

    // --- §1.11: stall timeout armed BEFORE initialize still works --------
    {
        Config cfg; cfg.sleepToPace = false; cfg.workerCount = 1;
        Engine e(cfg);
        e.setStallTimeout(5.0);   // armed pre-init; startWatchdog_ refuses
        CHECK(e.stallTimeout() == 5.0);
        struct G : IGame {
            void onSetup(Engine&, World&, CommandBuffer&) override {}
        } g;
        CHECK(e.initialize(g));   // initialize() starts the pre-armed watchdog
        e.step();
        e.setStallTimeout(0.0);   // clean stop
        e.shutdown();
    }

    EXIT_WITH_RESULT();
}
