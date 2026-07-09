# threadmaxx — Full Project Audit

**Date started:** 2026-07-06
**Auditor:** Claude (Opus 4.7 session, continued)
**Scope:** Everything — core engine (`include/threadmaxx`, `src/*.cpp`), all sibling modules
(`threadmaxx_simd/physics/audio/animation/assets/navmesh/network/input/ui/editor/studio/reflect/migration`),
docs, build system, tests, benches, examples. Correctness, concurrency, API design, performance,
security, modernization opportunities, doc drift, and strategic directions.

**Status: CLOSED — 2026-07-09.** Every actionable finding was applied on
branch `audit-and-fixes` (do-now correctness, do-next process, high-value
refactors, cleanup — each with a regression test, and each perf item gated on
a benchmark). Resolution map:

| Finding(s) | Resolution commit |
|---|---|
| §1.1 [CRIT] wave-dispatch deadlock | `b3816b2` help-first `JobLatch::wait(pool)` |
| §1.2 [CRIT] batch-migrate dup-handle corruption | `7119f86` |
| §10.1/S1 [CRIT] network decoder remote-DoS | `a5ab3fc` |
| §1.3 [HIGH] `slots_` realloc UAF + field race | `4b8a4d5` segmented `SlotStore` |
| §1.4 [HIGH] scheduling default vs user bits | `5d44ce2` `allScheduling()` |
| §1.5 [HIGH] resource dtor under registry mutex | `4a952ae` |
| §5.1/S4 + §11/S2/S3 [HIGH] remaining unbounded decoders | `747896f` |
| §7.1–7.3 CI / presets / test timeouts | `c21f7cd` |
| D1 [DIR] X-macro component layer | `d495ee9` |
| §1.7 [MED] per-tick allocation churn | `10d5b26` context/buffer pooling |
| §1.11/§1.12 watchdog, gen-wrap, latch race, dead code | `d8bd8de` |
| §1.10 [MED] EventChannel drain copies | `a07c3c3` |
| §2.2 [MED] O(N²) `materializeReserved` | `d9c8130` (133× at N=256k) |
| §2.1 [MED] redundant per-row `masks` | `3af0cd0` |
| §1.8/§12 [MED] byte-at-a-time chunk hash | `d9fbf8f` **v1.4.0** (3.5× step; legacy path retired) |
| §2.4 [MED] query-helper allocs / dead grain | `4b449b2` |
| §2.3 [MED] all-or-nothing stitched cache | `c6a9b0e` lazy per-column (−31%) |
| §1.12 scripted-skip scan + noexcept doc | `2232128` |
| D3/D5 [DIR] render buffering / stitched deprecation | `629e9a8` decisions documented (deferred: async ring needs a consumer; deletion needs a MAJOR) |
| §10.3/§10.4 sibling items (audio threading, physics determinism caveat, version matrix; simd cpuid confirmed safe) | closure commit (audio/physics DESIGN_NOTES + `COMPATIBILITY.md`) |

Open follow-ups (tracked in `FUTURE_WORK.md` §12): D3 async ring when a render
thread exists, D5 stitched-view removal at the next MAJOR, and dedicated
deep-dive audits of `threadmaxx_studio` / `threadmaxx_assets` (§10.4).

---

## Severity legend

| Tag | Meaning |
|---|---|
| **[CRIT]** | Correctness / data-race / UB — can corrupt state or crash under load |
| **[HIGH]** | Real bug or contract violation, bounded blast radius |
| **[MED]** | Inefficiency, API wart, or latent hazard needing specific conditions |
| **[LOW]** | Polish, consistency, minor waste |
| **[DOC]** | Documentation drift / gap |
| **[DIR]** | Strategic direction / revamp proposal |

---

## Table of contents

1. [Core engine — concurrency & commit path](#1-core-engine--concurrency--commit-path)
2. [Core engine — storage & queries](#2-core-engine--storage--queries)
3. [Core engine — public API surface](#3-core-engine--public-api-surface)
4. [Render contract & frame lifetime](#4-render-contract--frame-lifetime)
5. [Serialization & versioning](#5-serialization--versioning)
6. [Telemetry, tracing, tuning](#6-telemetry-tracing-tuning)
7. [Build system & toolchain](#7-build-system--toolchain)
8. [Tests & coverage](#8-tests--coverage)
9. [Documentation drift](#9-documentation-drift)
10. [Sibling modules](#10-sibling-modules)
11. [Security review](#11-security-review)
12. [Modernization opportunities](#12-modernization-opportunities)
13. [Strategic directions](#13-strategic-directions)
14. [Summary & prioritized action list](#14-summary--prioritized-action-list)

---

## 1. Core engine — concurrency & commit path

### 1.1 [CRIT] Wave dispatch deadlocks when concurrent wave bodies ≥ worker count — **CONFIRMED BY REPRO**

`EngineImpl::step()` (src/EngineImpl.cpp:2653-2662) dispatches `wave.size() - 1` system
bodies as JobSystem jobs and runs the tail inline. Each body typically calls
`ctx.parallelFor(...)`, which submits sub-jobs and then **blocks** in `JobLatch::wait()`
without ever helping to execute queued work. A worker blocked inside a system body's latch
wait is dead weight: the sub-jobs it is waiting for sit in per-worker deques that no free
worker exists to pop.

**Repro (verified 2026-07-06):** `Config{workerCount = 1}` + two systems with disjoint
`reads()`/`writes()` (same wave), both calling `parallelFor(1000, 10, …)` → the engine
hangs on **tick 0**, permanently. `workerCount = 1` is exactly what
`hardware_concurrency() == 2` produces via the default `max(1, hw - 1)` — i.e. any 2-core
CI runner or low-end machine deadlocks the moment a game declares two parallel-schedulable
systems. More generally: deadlock whenever the number of concurrently dispatched wave
bodies that block in `parallelFor` reaches the worker count (a 9-system wave on an 8-worker
pool is equally dead). Nothing in the engine caps wave width to pool width.

The 2026-05-25 missed-wakeup fix (`wakeSeq_` / `parkedCount_` / helper notify) addressed
*parked workers failing to steal*; it cannot help here because there are no parked workers
left to wake — every thread is blocked in a `JobLatch::wait`.

**Fix direction (pick one, first is strongly recommended):**
1. **Help-first join**: teach the blocking side of `parallelFor` (and the wave latch) to
   pop-and-execute pending jobs from the JobSystem while the latch is open, parking only
   when the queues are globally empty. This is the standard TBB/Folly "work-stealing join"
   and fixes both nesting levels at once. It also removes the sim-thread-idles-during-
   parallelFor waste (see 1.6).
2. Cap concurrent wave-body jobs at `workerCount - 1` and run overflow bodies serially on
   the sim thread after the latch.
3. Detect at `rebuildWaves` time and split oversized waves.

**Pin with a test**: `wave_nested_parallelism_deadlock_test` running a 2-system wave at
`workerCount ∈ {1, 2}` under a watchdog.

### 1.2 [CRIT] `setMaskAndMigrateBatch` corrupts storage when a run contains duplicate handles — **CONFIRMED BY REPRO**

The S6 batch-migrate path (default **on**, `batchMigrateThreshold = 16`) fires whenever
`commitBuffer`/`commitBuffersSharded` detects ≥16 adjacent same-kind mask-toggle commands
(`addTag` / `removeTag` / `setHealth` / `setFaction` / `setBoundingVolume`). The handle
collection loops (src/EngineImpl.cpp:1322-1328, EntityStorage.cpp:257-262) verify aliveness
and shared source archetype but **never check for duplicates**. `ArchetypeTable::migrateBatch`
then (a) inserts the duplicated entity into the destination chunk once per occurrence, and
(b) pops its source row once per occurrence — the second pop removes whatever innocent row
was swapped in.

**Repro (verified 2026-07-06):** 20 entities in one archetype; one buffer records
`addTag(e0…e15, StaticTag)` + `addTag(e0, StaticTag)` (17-long run, e0 twice). Result:
`e0` occupies rows 0 **and** 16 of the destination chunk; its slot points at row 16 while
row 0 holds a stale duplicate. Silent corruption — no assert, no log, world.size() still
"looks" right. Game code legitimately produces duplicate targets in a run (idempotent
"ensure tagged" loops, damage systems touching the same entity twice, etc.). The per-command
path is idempotent for the same sequence, so this is also a **batch-vs-per-cmd determinism
divergence**, violating the S6 "bit-for-bit identical" contract.

**Fix:** in `EntityStorage::setMaskAndMigrateBatch`, reject the batch (return `false`,
falling back to the safe per-cmd path) when a duplicate handle is detected. A reusable
`slotSeen` bitmap sized by `slotCount()` (or sort-check of `batchSrcRowsScratch_`) makes
the check O(N). Pin with a duplicate-run case added to `tests/migration_batch_test.cpp`.

### 1.3 [HIGH] `EntityStorage::slots_` can reallocate mid-wave under concurrent readers

`reserveHandle()` / `reserveHandles()` (worker-callable, mutex-guarded) do
`slots_.emplace_back()` while workers concurrently read `slots_` **without** the mutex via
`alive()`, `locate()`, `tryGet*`, and — since S8 — the record-time locator hook on *every*
value-only `set*` call. The locator comment (src/EngineImpl.cpp:526-530) openly states the
safety condition: "As long as `slots_` has been pre-reserved enough to avoid reallocation."
Nothing enforces that. Once live entities + reservations exceed `initialEntityCapacity`
(default **1024**), a mid-wave `reserveHandle` that lands on a growth boundary frees the
array out from under every concurrently reading worker — classic UAF, extremely hard to
reproduce, catastrophic when hit.

Additionally, even without reallocation there is a field-level data race: `reserveHandle`
pops a recycled index off `freeSlots_` and writes `generation`/`reserved`/`alive` while
another worker may be reading the same `Slot` through a stale handle (`alive()` reads
`slot.alive` + `slot.generation`, plain non-atomic fields). TSAN would flag this given the
right test; none exists today.

**Fix direction:** (a) make slot storage growth-stable (segmented `std::deque`-style pages
— pointers never invalidate), and (b) pack `(generation, alive, reserved)` into a single
`std::atomic<uint64_t>` per slot, or at minimum make `generation` atomic and order the
writes so a racing reader sees either the old or new coherent state. Document a hard rule
either way.

### 1.4 [HIGH] `ComponentSet::all()` excludes user-component bits → unsound wave co-scheduling

`ComponentSet::all()` is hardwired to `0xFFFF` (bits 0–15). User components occupy bits
16+. A system that keeps the default `reads()/writes() = all()` and another that declares
`writes = {userBit17}` have **no scheduling intersection** — `rebuildWaves` happily puts
them in the same wave even though the default-all system may read or write that same user
component's data (that is what "all" is supposed to mean). The dual role of `ComponentSet`
(scheduling categories vs. per-entity presence) collides exactly here: presence-`all()`
must stay 0xFFFF (a spawn mask of ~0 would materialize every registered user column), but
scheduling-`all()` must be `~0ull`.

**Fix:** introduce `ComponentSet::allScheduling()` (= `~0ull`) and use it as the
`ISystem::reads()/writes()` default; keep `all()` for presence (or rename and deprecate).
One-line change, closes a silent race-by-misuse class. Add a `task_graph_test` case: default
system + user-bit system must NOT share a wave.

### 1.5 [HIGH] `ResourceRegistry` destroys resources while holding its mutex — re-entrancy deadlock

`removeRaw_`/`releaseRaw_` call `freeSlotLocked_`, which does `slot.value.reset()` —
running the resource's destructor **under `impl_->mtx`**. Any resource whose destructor
touches the registry (a struct holding a `ResourceHandle<T>` to a dependent resource is the
obvious composition — e.g. a Material holding a texture handle) self-deadlocks on the
non-recursive mutex. Fix: move the `shared_ptr<void>` into a local, release the lock, then
let the local die. Three-line change in both call paths.

### 1.6 [MED] `parallelFor` wastes the sim thread and allocates per sub-job

Three compounding issues in `SystemContextImpl::parallelFor` (src/EngineImpl.cpp:590-695):
- **The sim thread submits all chunks and then just blocks.** The file-header comment
  (line 7-9) claims "the tail running on the sim thread to avoid a wasted join" — that is
  true for *wave bodies* but false for `parallelFor`, which submits every chunk and waits.
  Running the last chunk inline is a free ~1/(N+1) speedup and one less wakeup.
- **`auto userFn = fn;` copies the `std::function` once per chunk**, then the submit lambda
  is converted to `JobSystem::JobFn` (another `std::function`) — with captured state well
  past SBO size, that is ~2 heap allocations per sub-job, every tick. `fn` outlives all
  sub-jobs (the latch blocks scope exit), so capturing `&fn` is safe and removes all copies.
- **`JobSystem::JobFn = std::function<void()>`** guarantees one type-erasure allocation per
  submitted job. A fixed-size inline-callable (48–64 B, non-allocating) is the standard
  replacement in job systems.

### 1.7 [MED] Per-tick allocation churn throughout `step()` — engine violates its own doctrine

The performance-patterns section of CLAUDE.md preaches "reuse allocations across ticks",
and chunk/bin scratch does — but the wave machinery does not:
- `std::vector<std::unique_ptr<SystemContextImpl>> ctxs` — heap per system per wave per tick.
- `waveSkipReason`, `updateSeconds` — two vectors per wave per tick.
- Every `SystemContextImpl` starts with empty `buffers_`/`arenas_`; all CommandBuffer
  `commands_` vectors (plus S8 `chunkBuckets_`/`globalIdx_`) regrow from zero each tick.
  At ~100k commands/tick this is the single biggest steady-state allocator load in the
  engine — and it also defeats `ScratchArena`'s "slabs survive" promise (the header itself
  now admits arenas die with the wave; CLAUDE.md still claims cross-wave survival).
- `finalizeCommitHash` allocates `dirty` + `order` vectors every step.
- `forEachWith` copies its match list into a fresh heap vector per call; `forEachChunk`
  allocates `subJobs` per call.

**Fix direction:** pool `SystemContextImpl` per system (persist across ticks; `clear()`
buffers instead of destroying), and move `finalizeCommitHash`/query scratch to engine- or
context-owned reusable members. This is the highest-leverage pure-perf refactor available
and mechanically straightforward.

### 1.8 [MED] `hashChunkContent` is byte-at-a-time FNV-1a — O(bytes) with ~1 mul/byte

The v1.3 hash contract re-hashes every dirty chunk at end of step. A 100k-row
Transform+Velocity chunk is ~6.4 MB → ~6.4M sequential multiplies *per tick* while dirty
(and a busy sim dirties it every tick). Word-at-a-time FNV is an easy 8×; switching the
*chunk-content* hash to rapidhash/XXH3 is 30×+ and is contract-legal at the next MINOR
(the v1.2→v1.3 migration already established the "re-record reference hashes" playbook).
At minimum: hash 8 bytes per iteration. Same applies to `mixHashBytes` on `CmdSpawn` in
the legacy path.

### 1.9 [MED] Legacy commit hash mixes struct padding bytes

`hashCommandImpl` does `mixHashBytes(h, c)` over whole command PODs. `CmdSpawn` has
alignment padding (e.g. after `RenderTag`'s 12 bytes before the 8-aligned `UserData`).
Padding content is unspecified after aggregate copy-construction; in practice it's zero,
which is why this hasn't bitten — but it is formally indeterminate and compiler-sensitive.
Since `legacyCommitHash` is already slated for v1.4 removal, document the hazard and let it
die with the flag; if the flag's life is extended, hash field-by-field.

### 1.10 [MED] `EventChannel` allocates per event and per drain

- `emit()` heap-allocates a `Node` per event — high-frequency channels (damage events,
  particles) turn into cross-thread allocator contention. A Treiber stack of pooled nodes
  (free-list re-using drained nodes) keeps the lock-free property and removes steady-state
  allocation.
- `drain()` snapshots **all** subscriber callbacks (copying `std::function`s under the
  mutex) *before* checking whether any events exist. Empty channels with subscribers pay
  per-tick copies. Exchange `backHead_` first; skip the snapshot when the buffer is empty.

### 1.11 [MED] Watchdog / shutdown edges

- `JobSystem::workerLoop` line 206 reads `self.hasWork()` **outside** `self.mtx` on the
  stop path — a data race if `submit()` ever races destruction (benign under today's
  strict dtor ordering, but nothing asserts it). Move the check under the lock taken at
  line 197, or take the lock again.
- `EngineImpl::shutdown()` doesn't stop the watchdog or snapshot worker's *threads* being
  respawned afterwards; a `setStallTimeout(5)` after `shutdown()` restarts a watchdog on a
  dead engine. Guard the setters on `initialized_`.

### 1.12 [LOW] Assorted

- `rebuildWaves` builds `edgeIsTagOnly` and never uses it (`(void)edgeIsTagOnly` at
  src/EngineImpl.cpp:1253) — dead per-edge work; delete it. The rebuild is also O(N²)
  virtual-call-heavy and runs on *every* `registerSystem` → O(N³) setup; fine today, worth
  a deferred-rebuild flag if registration counts grow.
- Steal-direction comment drift: `trySteal` says it steals "from the back (oldest)" but the
  owner pops the **front**, so the back is the *newest*. The scheme is owner-FIFO /
  thief-LIFO — inverted from the cache-friendly classic (owner-LIFO / thief-FIFO). Worth a
  deliberate benchmark + comment fix either way. `System.hpp` also says "LIFO within a
  priority class" where the code is FIFO.
- Paused `step()` resets stats but not `commitBreakdown_` — `lastCommitBreakdown()` shows
  stale data across pause windows.
- Generation wrap: `slot.generation + 1` can wrap to 0 after 2³² reuses of one slot,
  making the slot permanently un-alive (`alive()` requires `generation != 0`). Wrap to 1
  instead.
- `applyCommandImpl` is `noexcept` but calls allocating paths (`spawn`, `insert`) —
  `bad_alloc` becomes `std::terminate`. Acceptable for a game engine, but undocumented.
- Scripted-skip lookup is a linear scan of `scriptedSkips_` per skippable system per tick;
  fine until someone loads a long replay log — an index by tick would be O(1).

---

## 2. Core engine — storage & queries

### 2.1 [MED] Per-row `masks` vector duplicates the chunk mask for every entity

`ArchetypeChunk::masks` stores one `ComponentSet` (8 B) per row, and every row's value is
identical to `chunk.mask` by construction (`insert` pushes `c.mask`). That's 8 bytes/entity
of pure redundancy, an extra parallel array to maintain in `insert`/`removeSwapPop`/
`migrate`/`reserveChunkRows`/stitched rebuild, and one more step in the add-a-component
recipe. `tryGetComponentMask` can return `&chunk.mask`; the stitched `componentMasks()`
view can be synthesized by fill. Removing it simplifies the storage recipe and shrinks
memory ~8 B/entity.

### 2.2 [MED] `materializeReserved` is O(reservations) per call

`reservedHandles_.erase(std::remove(...))` walks the whole reservation list per
materialized spawn → O(N²) for bulk reserved spawns (the exact pattern `spawnBundleN` +
`reserveEntityHandles` encourages). Store a `consumed` flag in the slot (or an index into
`reservedHandles_`) and skip the list walk; reap ignores consumed entries.

### 2.3 [MED] Stitched cache is all-or-nothing

Any single mutation dirties the cache; the next `transforms()` call rebuilds **all 14**
component arrays even if only transforms are ever read. Per-component dirty bits (or
per-component lazy rebuild) would cut the rebuild cost proportionally for the common
"legacy view used for one or two components" case. The long-term answer is deprecating the
stitched view entirely (see §13).

### 2.4 [MED] Query-helper allocations & API warts

- `forEachWith` accepts a `grain` parameter and silently ignores it (parameter is
  commented out). Either honor it or remove it from the signature.
- `ChunkMatchList` exists to avoid allocation, then `forEachWith` copies it into a heap
  `std::vector` anyway "so the worker lambda can capture it" — capture the inline array by
  value instead (32×8 B is cheap) or hoist a per-context scratch.
- `forEachChunk` allocates `subJobs` per call.
- The `Query.hpp` file-header comment still describes the pre-archetype design ("Every
  live entity has every built-in component (parallel dense arrays)") — actively misleading
  for new users reading the primary query header.

### 2.5 [LOW] SpatialHash unbounded bucket retention

`clear()` keeps every cell's vector alive forever. In a streaming/open-world game where
positions traverse many cells over hours, `cells_` grows monotonically (empty vectors + map
nodes). Add an occasional compaction (`eraseEmptyCells()`) or generation-stamped buckets.

### 2.6 [LOW] Migration scratch details

- `ArchetypeTable::migrate` allocates a `carries` vector + per-carry blob per call.
- `migrateBatch` claims the carry buffer is "hoisted... one allocation for the whole
  batch" but `UserCarry.blob` is a fresh `std::vector<std::byte>` per column **per row** —
  the hoisting only saved the outer vector. Reuse one flat byte buffer.
- `reserveChunkRows` reserves every built-in vector but not `userColumns[i].bytes` — bulk
  migrations into user-component archetypes still pay geometric regrowth on the columns.

### 2.7 [LOW] Include hygiene

`World.hpp` uses `std::numeric_limits` without including `<limits>` (works transitively
today). `EntityHandle`'s `std::hash` does `size_t(gen) << 32` — UB on 32-bit `size_t`
platforms; guard or widen deliberately.

---

## 3. Core engine — public API surface

### 3.1 [MED] `Config::deterministic` is a dead knob

It is read nowhere. Users setting `deterministic = true` get exactly the same behavior as
`false` — the comment even admits it's "a declaration of intent". Either wire it to
something real (e.g. force `singleThreadedCommit`, forbid `Budget` skip policy, assert on
wall-clock-dependent APIs) or remove it in v1.4. A config field that does nothing actively
damages trust in the rest of the config surface.

### 3.2 [MED] The 13-step add-a-component recipe is the API's biggest liability

CLAUDE.md's own recipe ("Missing any one of these compiles cleanly but corrupts state at
runtime") lists 13 hand-synchronized touch points across 10 files. Every one of
`hashChunkContent`, `insert`, `removeSwapPop`, `migrate`, `reserveChunkRows`,
`ensureStitched`, `WorldSnapshot`, `Bundle`, `getSpan`/`getChunkSpan`/`componentBit`,
`applyCommandImpl` repeats the same 12-component switch. **One X-macro table**
(`THREADMAXX_FOR_EACH_BUILTIN_COMPONENT(X)`) collapses ~10 of the 13 steps into a single
line each and turns "forgot step 8" from a runtime corruption into a compile error. This
is the highest-value maintainability refactor in the codebase and costs no runtime
anything. (Full proposal in §13.)

### 3.3 [HIGH→§11] `Serialization.hpp::readVec` trusts an attacker-controlled length

`readVec` reads a `u64` count from the stream and immediately `resize(n)`s. A corrupt or
hostile snapshot with `n = 2⁶³` triggers an enormous allocation (OOM-kill / bad_alloc)
before any sanity check runs — the count-vs-length cross-check happens only after all 14
arrays are read. Sibling projects already ship snapshots over the network (grepolis coop
replication), making this a real remote-DoS surface, not a theoretical one. Fix: bound
each vector read by a caller-supplied max (or by `count` from the header, itself bounded),
and check `is` stream health between arrays. Also note: `ComponentSet::deserialize`
silently drops user bits ≥16 — correct by scope, but deserves a doc line since masks
round-tripped through snapshots lose user-component presence.

### 3.4 [DOC] Contract drift found in headers (fix wording, not code)

| Where | Claim | Reality |
|---|---|---|
| `Engine.hpp:74` | "Worker threads are spawned at `initialize()` time, not here" | `EngineImpl` ctor spawns the pool immediately |
| `EngineImpl.cpp:7-9` file header | parallelFor "tail running on the sim thread" | all chunks are submitted; sim thread only waits (waves do run a tail inline) |
| `World.hpp` WorldView | "Outside of `update()` the view is empty; reading it from preStep/postStep … is undefined" | `System.hpp` + `step()` explicitly rebuild it for preStep/postStep; both docs can't be right |
| CLAUDE.md ScratchArena | "Slabs survive across waves" | `ScratchArena.hpp` §15b correctly says they don't (SystemContext is per-wave) |
| CLAUDE.md HierarchySystem | "DFS-with-memoization plus a cycle-safety `onStack` guard" | rewritten 2026-05-20 to a multi-pass fixed-point resolver; no DFS, no onStack |
| `System.hpp` JobPriority | "LIFO within a priority class" | worker pop is FIFO (`pop_front`) |
| `JobSystem.hpp:98-101` | `binFor` "Public for test coverage" | declared under `private:` |

### 3.5 [LOW] API polish

- `Engine::events<T>()`'s thread-local serial-keyed cache is a genuinely good design —
  worth documenting as a pattern for the sibling modules.
- `CommandBuffer::spawn` heap-allocates one `CmdSpawn` per spawn (batch-18 tradeoff,
  documented) — a slab/pool for spawn payloads would remove the last per-command
  allocation class once §1.7 lands.
- `Bundle::with<T>` + `bundle(...)` are clean; `spawnBundleN`'s "shorter span wins"
  silent-truncation contract is easy to misuse — consider asserting equal sizes in debug.
- `HierarchySystem` rebuilds `handleToWorldIdx_` (unordered_map) per tick; a flat
  index-keyed vector (same trick as the F7 prev-transform fix) would kill its last
  hash-map cost.

---

## 4. Render contract & frame lifetime

### 4.1 [DIR] The double-buffer is only sound because `submitFrame` is synchronous

`frontIndex_.store(back, release)` + acquire load is real synchronization, but with only
two buffers the *next* tick rebuilds exactly the buffer an asynchronous renderer would
still be reading. Today's contract ("renderer must finish before `submitFrame` returns")
makes the atomic decorative. If the roadmap ever includes a render thread (every serious
consumer will ask), the fix is a 3-buffer ring + acquire/release handoff or a
frame-fence callback. Worth deciding *now* whether the atomic is a promise or a leftover,
and documenting which.

### 4.2 [MED] `submitInterpolatedFrame` mutates the published front frame

`renderFrames_[front].alpha = alpha` writes to the frame the renderer last consumed. Safe
under the synchronous contract, but it is the one place engine code writes through the
"published" pointer — an async-renderer future breaks here first. Flag it with the same
decision as 4.1.

### 4.3 [LOW] UploadRing / Visibility polish

- `UploadRing::allocate` assumes power-of-two `alignment` (mask math) and can't deliver
  alignment beyond `std::vector<uint8_t>`'s `max_align_t` base — no assert on either.
- `prevTransformByIndex_` grows to the max entity index ever seen and never shrinks —
  unbounded in high-churn long sessions (same class as SpatialHash bucket retention).
- `RenderFrameBuilder::addDebugText` arena + `finalizeDebugTextViews` fixup is a clean
  pattern — no findings; the engine-calls-finalize contract is correctly wired in `step()`.
- `user::tryGet<T>` / `chunkSpan<T>` reinterpret user-column bytes with no
  `alignof(T) <= alignof(max_align_t)` static_assert — an `alignas(32)` user component is
  silent UB. One-line static_assert fixes it.

---

## 5. Serialization & versioning

### 5.1 [HIGH] Untrusted-input hardening is absent (see §3.3, §11)

Both `WorldSnapshot::deserialize` (via `readVec`) and `TuningTrace::deserialize` (via
`resize(m)` / `resize(nameLen)` with stream-supplied u64 counts) allocate before
validating. Snapshots cross the network in downstream projects. Add a bounded-read helper
(`readVecBounded(is, v, maxElements)`) and use the header `count` (itself sanity-capped)
as the bound for all 14 arrays; for `TuningTrace`, cap entry/override/name lengths.

### 5.2 [MED] No integrity check on snapshots

The format has magic + version + per-array lengths but no checksum. A truncated or
bit-flipped save is detected only if lengths happen to disagree; silent field corruption
loads "successfully". One trailing FNV/CRC of the payload (the engine already owns an FNV
implementation) turns corrupt saves from undefined gameplay into a clean load failure.
Bump to v3 with the checksum + the bounded reads in one go.

### 5.3 [LOW/DOC] Scope gaps worth a documentation line

- `ComponentSet::deserialize` filters through the built-in bit list, silently dropping
  user-component bits — correct (user components aren't serialized) but surprising;
  `doc/serialization.md` should state that masks lose user bits across a round trip.
- Host-endianness is documented. Fine as an explicit non-goal; the doc's "cross-platform
  format is a §3.3 batch 7 concern" pointer is stale (batch 7 shipped long ago and didn't
  do this) — refresh or drop the pointer.

---

## 6. Telemetry, tracing, tuning

### 6.1 [MED] `HudTraceSink` seqlock is under-ordered for weak-memory targets

Beyond the *acknowledged* (and TSAN-suppressed) benign data race, the ordering itself is
insufficient on ARM:
- **Writer** (`onFrame`): `seq_.store(s+1, release); data_ = t; seq_.store(s+2, release)`.
  A release store only prevents *earlier* accesses from sinking below it — the `data_`
  writes are free to hoist **above** the odd store, so a reader can observe mid-write data
  while `seq_` still reads even.
- **Reader** (`tryGet`): `out = data_` may sink **below** the validating `s2` acquire load
  (acquire constrains later ops, not earlier ones), again admitting a torn read that
  validates.

x86-TSO hides both. The portable fix (Boehm, *Can Seqlocks Get Along With Programming
Language Memory Models?*): writer uses an acq_rel RMW (`seq_.fetch_add(1, acq_rel)`) for
the odd transition, reader inserts `std::atomic_thread_fence(std::memory_order_acquire)`
between the data read and the `s2` load. Cheap, and the TSAN suppression stays valid.

### 6.2 [MED] `FrameBudgetWatcher` observes the wrong tick

Its header claims postStep runs "after `EngineStats` is published, so it observes the
just-finished tick". False: `stats_` is published at the very *end* of `step()`, after all
postStep hooks. The watcher therefore always evaluates the **previous** tick's
`lastStepSeconds`, and its `BudgetExceeded::tick` lags reality by one. Consistent-but-wrong;
either fix the doc (rename the semantics "reacts one tick late") or move the check to a
trace-sink so it sees the current tick.

### 6.3 [LOW] Trace details

- `ChromeTraceWriter` lays system events back-to-back inside the step window even when
  the systems actually ran concurrently in a wave — the visualization implies serial
  execution. Encoding the wave index as the tid row (or emitting real per-system start
  offsets) would make the trace honest. At minimum, document the artifice.
- `systemTid` FNV-32 collisions merge two systems onto one trace row — vanishingly rare,
  but a disambiguating suffix costs nothing.
- `FileTraceSink::bytesCurrent_`/`rotationIndex_` are written by the async writer thread
  and read by `bytesWrittenCurrent()` from the sim thread — benign-but-real data race on
  plain fields; make them relaxed atomics.
- `FileTraceSink` ctor opens the file eagerly (doc says "opened lazily on the first
  onFrame call") — trivial doc drift.

### 6.4 [LOW] AdaptiveGrainPolicy allocation habits

`observe()` builds `decisions_` with one owning `std::string` per active system per tick
and keys `states_` by `std::string` — per-tick allocations in a component whose entire
purpose is shaving microseconds. Interning names (the `const char*` is stable by the
`ISystem::name` contract) would zero it out. The deterministic-RNG-consume-count design
note is excellent and should be promoted into `doc/performance_tuning.md`.

---

## 7. Build system & toolchain

### 7.1 [HIGH] There is no CI

No `.github/`, no GitLab config, no CI of any kind. The project's entire quality story —
three sanitizer trees, `-Werror` tree, MSAN post-mortem, 143+ tests, soak tests — runs
only when someone remembers to run it by hand. Every confirmed bug in §1 would have been
*caught earlier* by a CI matrix that includes `workerCount ∈ {1, 2}` and TSAN. Minimal
viable: one GitHub Actions workflow, jobs = {gcc Release + ctest, clang ASAN+UBSAN, clang
TSAN with `tsan.supp`, `-DTHREADMAXX_WARNINGS_AS_ERRORS=ON`}, plus a weekly long-soak.
This is the single highest-leverage process fix in the audit.

### 7.2 [MED] No CTest timeouts

Not one test sets a `TIMEOUT` property. A deadlock regression (see §1.1 — the class
exists!) hangs `ctest` forever instead of failing. Add
`set_tests_properties(... PROPERTIES TIMEOUT 120)` in the registration loop, with larger
values for the soak tests.

### 7.3 [MED] No CMakePresets.json

Eight hand-rolled build trees sit in the repo root (`build`, `build-asan`, `build-tsan`,
`build-msan`, `build-werror`, `build-imgui`, `build-jolt`, `build-bench`, …), each
reconstructed from memory or shell history. `CMakePresets.json` with configure+build+test
presets makes the sanitizer/werror trees one-command reproducible for contributors and CI
alike, and documents the sanctioned flag sets in-tree.

### 7.4 [LOW] Toolchain / packaging polish

- ImGui is FetchContent-pinned by git *tag* (`v1.91.5`), not commit hash — tags are
  movable; pin the SHA for supply-chain determinism.
- No LTO/IPO option (`CMAKE_INTERPROCEDURAL_OPTIMIZATION`) for Release consumers of a
  perf-focused library; worth an opt-in `THREADMAXX_ENABLE_LTO`.
- The strict warning set applies only to the core lib (PRIVATE); tests build with a
  reduced set (`-Wall -Wextra -Wpedantic -Wshadow`) — fine, but document the tiering.
- Install rules ship `include/threadmaxx/internal/Archetype.hpp` (necessary — Query.hpp
  includes it), which makes "internal" a soft promise; note it in the header.
- The 12 near-identical sibling install blocks (~15 lines × 12) beg for a
  `threadmaxx_install_sibling(name)` function — pure de-duplication.

## 8. Tests & coverage

### 8.1 What's good

The suite is genuinely strong for a solo project: 143+ ctest targets, per-feature pin
tests, determinism golden tests, TSAN-aware soak tests, a coverage audit doc, and the
"new behavior lands with a test" convention visibly honored. `Check.hpp` minimalism is
the right call.

### 8.2 [HIGH] Systematic blind spot: low worker counts and adversarial schedules

Both §1.1 (deadlock) and the missed-wakeup history show the pool's failure modes live at
the *extremes* of worker count, yet tests overwhelmingly run at the default (large on dev
machines). The missed-wakeup test iterates worker counts for the raw JobSystem, but no
test drives **engine waves** (multi-system, parallelFor-using) at `workerCount = 1..2`.
Add a matrix smoke: N systems × M workers × parallelFor bodies, N > M, watchdog-guarded.
Similarly §1.2 shows the batch-migrate tests never included duplicate handles — add
adversarial inputs (dups, stale handles mid-run, empty runs) to `migration_batch_test`.

### 8.3 [MED] COVERAGE_AUDIT.md is internally inconsistent

The B32 close-out section says `Bundle::with<T>` (and five other gaps) were closed, but
the per-header inventory below still marks `Bundle::with<T>` "**UNCOVERED. Load-bearing.**"
The doc contradicts itself within one screenful; refresh the inventory or drop the stale
rows. Consider generating the inventory (grep symbols × grep tests) instead of
hand-maintaining it.

### 8.4 [LOW] Missing test classes worth adding

- Fuzz/property tests for `WorldSnapshot::deserialize` and `TuningTrace::deserialize`
  (§5.1) — a 30-line random-truncation/bit-flip loop would have flagged the unbounded
  resize immediately.
- A "reserve past capacity mid-wave" stressor for §1.3 (reservations > 
  `initialEntityCapacity` while workers hammer `locate`), run under TSAN.
- An allocation-count regression test (interpose or instrument) pinning the zero-alloc
  steady-state claims the docs make.

## 9. Documentation drift

The doc corpus is unusually rich (28-page user guide, ARCHITECTURE, per-module guides) —
which raises the cost of drift. Confirmed drift, beyond the header-level items in §3.4:

1. **`doc/hierarchy.md` (lines 37, 150) + CLAUDE.md** describe "DFS-with-memoization"
   and an `onStack` cycle guard. The system was rewritten 2026-05-20 as a multi-pass
   fixed-point resolver over Parent-bearing chunks; cycles are handled by no-progress
   detection, not an onStack guard. Both docs describe code that no longer exists.
2. **CLAUDE.md**: "Pre-built SPIR-V embedded via `cmake/EmbedSpv.cmake`" — actual path is
   `examples/vulkan_renderer/cmake/EmbedSpv.cmake`.
3. **CLAUDE.md ScratchArena** ("Slabs survive across waves") vs. `ScratchArena.hpp`'s
   batch-15b correction — CLAUDE.md kept the pre-15b claim.
4. **`Query.hpp` file header** still teaches the pre-archetype mental model.
5. **`Telemetry.hpp` FrameBudgetWatcher** timing claim is wrong (§6.2);
   **FileTraceSink** "opened lazily" claim is wrong (ctor opens eagerly).
6. **Root-directory sprawl**: three early planning docs
   (`threadmaxx_sharded_commit_path_optimization_plan.md`,
   `threadmaxx_adaptive_runtime_tuning.md`, `threadmaxx_core_future_optimization_notes.md`)
   are fully superseded by `SHARDED_OPTIMISATION.md` / `ADAPTIVE_TUNING.md` /
   `OPTIMIZATION_PATH.md`; plus per-game design-note scratch files and `whats_left.txt` /
   `sibling_status.txt` / `btw_level_files.txt` sit untracked at root. Move superseded
   plans to an `archive/` folder and gitignore the scratch files — first-impression
   hygiene for a project courting users.
7. **FUTURE_WORK.md is 205 KB** — beyond grep-ability. Split per-domain or aggressively
   prune shipped batches into CLAUDE_ARCHIVE.md (the mechanism already exists).

*(Not drift, but noted: `version.hpp` ↔ `CMakeLists.txt` ↔ `version_string()` are
consistent at 1.3.0, and the v1.4 forcing `static_assert` is a genuinely good pattern.)*

---

## 10. Sibling modules

Thirteen sibling libraries (~40k LOC) share the engine's conventions (per-module
DESIGN_NOTES/FUTURE_WORK/CHANGELOG, opt-in CMake flag, `threadmaxx::X` alias, strict
warnings). Overall quality is consistent with the core. This pass is a targeted
first-layer read, not the exhaustive per-line treatment the core got — the highest-value
findings are the untrusted-input decoders, because those siblings ingest bytes from disk
and network.

### 10.1 [HIGH→§11] `threadmaxx_network` snapshot/delta decoders allocate on unchecked wire lengths — **real remote-DoS surface**

`packets.hpp::readInput` does it right (reads `sz`, checks `exhausted()`, resizes, then
verifies `got == sz`). But the two decoders that matter don't:

- **`Snapshot.cpp:122-124`**: `dataSize = br.readVarUInt(); std::vector<std::byte>
  sub(dataSize); br.readBytes(...)` — `dataSize` is an attacker-controlled varuint (up to
  2⁶⁴−1). No `exhausted()` check, no bound against remaining payload. A single crafted
  snapshot fragment allocates until `bad_alloc`/OOM-kill. `entityCount` (line 118) has the
  same problem: it drives the loop count with no bound, and each iteration allocates.
- **`Delta.cpp:111-113`**: identical pattern — `sz = readVarUInt(); std::vector bytes(sz)`
  with no bound; `changed`/`despawned` loop counts (lines 108, 127) unbounded.

`ServerSession::pumpReceive` feeds these directly from the transport. This is the exact
threat model the module exists for (untrusted clients → authoritative server). **Fix:**
add `BitReader::remainingBytes()` and reject any length/count that exceeds it *before*
allocating; cap `entityCount`/`changed`/`despawned` at a configured maximum. Add a fuzz
target. This is the most exploitable finding in the whole audit.

### 10.2 [HIGH→§11] `threadmaxx_assets` loaders — mixed validation quality

The image loaders are **mostly careful** (BMP/PNG/TGA/WAV all bounds-check declared sizes
against the buffer before `resize`/`memcpy`, and use `ErrorCode::Truncated`). Two concerns:

- **`Inflate.cpp`** (the DEFLATE decoder) `out.resize(pos + LEN)` / `out.reserve(...)`
  with no cap on total output size. A malicious "zip bomb" PNG/gzip stream inflates
  unboundedly → OOM. Decompressors ingesting untrusted data MUST cap output (a
  `maxOutputBytes` ceiling, or ratio limit). This is a well-known CVE class.
- **`Gltf.cpp`** is careful about per-element bounds (`accessorElement` checks `offset +
  elemBytes > bin.size()`), but `decodeFloatAccessor` (line 329)
  `out.resize(a.count * cc)` sizes from the JSON-declared `a.count` **before** the
  per-element loop validates anything — a glTF with `count = 2³¹` and a 1-byte bin
  allocates gigabytes before the first `accessorElement` returns nullptr. Bound `a.count`
  against `bin.size() / elemBytes` up front.

Both are the same "allocate before validate" pattern as the core's §5.1 — worth fixing as
one campaign with a shared bounded-read/bounded-resize helper.

### 10.3 [MED] `threadmaxx_audio` device backends block the caller

`pulse_device.hpp`: "`submit()` blocks the caller." A blocking audio submit on the sim or
a shared worker thread is a stall risk (Pulse/ALSA can block tens of ms on buffer full).
The `AudioMixer` itself shows no mutex/atomic in a quick scan — confirm the mix graph is
either single-thread-confined by contract or properly synchronized; document which. Audio
callbacks are a classic priority-inversion / real-time-safety trap (no locks, no
allocation in the callback) and deserve an explicit real-time-safety statement in
DESIGN_NOTES.

### 10.4 [LOW] Cross-cutting sibling observations

- **`threadmaxx_simd`** runtime CPU dispatch (`cpu.hpp`) is correctly done (cpuid /
  `__cpuidex`, cached). Good. Confirm the dispatch result is cached in a thread-safe
  one-time init (a function-local static is fine; a plain global bool set at first call
  from multiple threads is a race).
- **`threadmaxx_physics`** documents determinism as a goal; Jolt is not
  cross-platform-deterministic by default (it says so itself). The DESIGN_NOTES
  "deterministic replay hooks" claim needs a caveat that determinism holds only same-
  binary/same-platform, matching the engine's own snapshot endianness stance.
- **Version skew**: each sibling has its own `version.hpp` and semver (intentional), but
  there's no top-level compatibility matrix. When a game links core 1.3 + network 1.0 +
  studio 1.0, nothing checks the combination is tested-together. A single
  `COMPATIBILITY.md` or a compile-time `static_assert(THREADMAXX_VERSION >= …)` in each
  sibling's engine-bridge TU would catch mismatches.
- **`threadmaxx_studio` (5.9k LOC) and `threadmaxx_assets` (5.3k LOC)** are the largest
  siblings and the least covered by this pass — flag for a dedicated deep-dive if they're
  on the critical path for a shipping title.
- The sibling test suites (`tests/simd`, `tests/animation`, `tests/navmesh/`, etc.) exist
  and are wired conditionally — good. `tests/navmesh/fixtures/blob_builder.hpp` (466 LOC)
  suggests solid fixture investment there.

---

## 11. Security review

threadmaxx is a game backend, so the threat model is narrow but real: **the network and
asset modules ingest attacker-controlled bytes** (multiplayer clients, downloaded mods,
UGC maps, cloud saves). Everything else is trusted-input. Findings, ranked:

| # | Severity | Where | Issue | Verified |
|---|---|---|---|---|
| S1 | **CRIT** | `threadmaxx_network` Snapshot.cpp / Delta.cpp | `vector(sz)` / `resize(sz)` on unbounded varuint lengths + unbounded loop counts, fed directly from the transport in `pumpReceive`. Remote OOM-kill of an authoritative server from one packet. | ✅ code-confirmed (no `remainingBytes`, no caps) |
| S2 | **HIGH** | `threadmaxx_assets` Inflate.cpp | DEFLATE decompressor with no output-size ceiling → zip-bomb OOM on untrusted PNG/gzip. | ✅ code-confirmed |
| S3 | **HIGH** | `threadmaxx_assets` Gltf.cpp:329 | `out.resize(a.count * cc)` from JSON-declared count before per-element validation → multi-GB alloc from a tiny file. | ✅ code-confirmed |
| S4 | **HIGH** | core `Serialization.hpp` / `Tuning.hpp` | `readVec`/`resize` on stream-supplied u64 with cross-check only *after* reading all arrays → snapshot/trace OOM. Snapshots cross the network in downstream coop. | ✅ code-confirmed |
| S5 | MED | all of the above | No integrity/authenticity on any wire or disk format (no checksum, no signature). A flipped bit loads as silent corruption; a malicious save is fully trusted. | ✅ |

**Common root cause and fix.** Every one is "allocate/loop on an untrusted count before
validating it against bytes actually available." One shared discipline fixes the class:
a `readVecBounded(is/reader, vec, maxElements)` helper that (a) checks the count against
remaining input, (b) checks against a configured absolute ceiling, (c) reserves
incrementally rather than resizing to the declared size up front. Add `remainingBytes()`
to `BitReader`. Then add fuzz targets (`libFuzzer`/AFL harness over each decoder) — these
are 30–50 line harnesses that would have found all five automatically.

**Non-issues confirmed:** worker jobs receive `const World&` and can only mutate via
CommandBuffer (the core safety invariant holds); no `system()`/`exec`/format-string sinks;
the JSON parser is bounded-input; image loaders (BMP/PNG/TGA/WAV) correctly validate
declared dimensions against buffer size before copying. No injection surface, no path
traversal in the loaders examined (they take pre-resolved paths). The security posture is
*good* except for the one systematic allocate-before-validate pattern.

## 12. Modernization opportunities

The codebase is clean C++20. Concrete upgrades, ordered by value:

- **[MED] Adopt C++23 selectively (keep C++20 as the floor).** `std::mdspan` fits the
  chunk dense-array access model exactly; `std::flat_map`/`flat_set` replace the
  `unordered_map` hot paths (mask→chunk index, `HierarchySystem` handle map, spatial-hash
  cells) with cache-friendly sorted vectors; `std::expected<T, ErrorCode>` cleans up the
  asset loaders' bespoke `AssetResult`; `[[assume]]` and `std::unreachable()` sharpen the
  `std::visit` dispatch. Gate behind a feature check so C++20 consumers keep building.
- **[MED] Replace `std::function` in the hot job path** with a fixed-capacity inline
  callable (a 48–64 B `InplaceFunction`) — kills the per-sub-job type-erasure allocation
  (§1.6). This is the single biggest steady-state allocator win after the SystemContext
  pooling.
- **[MED] Swap the byte-at-a-time FNV** chunk-content hash for a word-at-a-time FNV or a
  vetted fast hash (rapidhash / XXH3 / wyhash — all public-domain/BSD, GPLv3-compatible,
  header-only). 8–30× on the hash rollup (§1.8). Contract-legal at the next MINOR.
- **[LOW] `std::hardware_destructive_interference_size`** for the JobSystem per-worker
  structs and the seqlock (currently hardcoded `alignas(64)`) — portable cache-line
  padding.
- **[LOW] Concepts** on the query/component templates would turn today's
  `static_assert(sizeof(T)==0, "…")` fallbacks into cleaner `requires` clauses with better
  diagnostics.
- **[LOW] `std::atomic_ref`** lets the slot-field race fix (§1.3) touch specific fields
  atomically without making the whole `Slot` atomic.
- **[LOW] Modules**: premature (ecosystem/tooling still uneven), but the clean public/
  `src` PImpl split means threadmaxx is unusually well-positioned to adopt C++20 modules
  later. Note as a future direction, not a now.
- **[LOW] `constexpr`/`consteval`** the component-bit tables and the X-macro registry
  (§3.2) so the whole component-metadata layer is compile-time.

## 13. Strategic directions (revamps worth doing)

### D1 — X-macro the built-in component layer (highest leverage, low risk)

The 13-step recipe (§3.2) is the codebase's central maintainability tax and a live
corruption risk ("miss a step, compiles clean, corrupts at runtime"). Define **one** table:

```cpp
#define THREADMAXX_BUILTIN_COMPONENTS(X) \
    X(Transform, transforms, Component::Transform) \
    X(Velocity,  velocities, Component::Velocity)  \
    /* … 10 more … */
```

and generate from it: the `ArchetypeChunk` vectors, the `insert`/`removeSwapPop`/`migrate`
parallel writes, `reserveChunkRows`, `ensureStitched` fill, `hashChunkContent` arms,
`getSpan`/`getChunkSpan`/`componentBit`, the stitched accessors, and the snapshot fields.
Steps that *can't* be macro-generated (the commit `std::visit` arms, which have per-type
migration semantics) shrink to a checklist of 2–3, and "forgot one" becomes a compile
error. This is a mechanical, test-guarded refactor (the determinism golden tests pin
behavior) that pays back on every future component and removes an entire class of the
scariest bug in the engine. **Do this first of the revamps.**

### D2 — Fix the work-stealing join model (removes the deadlock class permanently)

§1.1's deadlock, §1.6's sim-thread idle, and the entire missed-wakeup saga are three faces
of one gap: **the pool has no "help while you wait" join.** Every mature job system
(TBB `task_arena`, Folly, EnkiTS, Rust rayon) makes a thread blocked on a latch *pump the
global queue* instead of parking. Replacing `JobLatch::wait()` with a
`while (!done) { if (auto j = pool.tryPopAny()) j(); else backoff(); }` loop:
- makes nested `parallelFor` and oversized waves deadlock-*proof* by construction (§1.1),
- reclaims the idle sim thread during every `parallelFor` (§1.6),
- lets you delete the `wakeSeq_`/`parkedCount_`/helper-notify machinery that exists only
  to paper over the current park-happy design.
This is the highest-impact *engine* change. It touches one file (`JobSystem` + the two
`JobLatch` uses) and is guarded by the existing stress/soak tests plus the new
low-worker-count matrix from §8.2. **Do this second.**

### D3 — Decide the render-thread story now

The double-buffer + atomic (§4.1) is either a promise of future async rendering or dead
weight. Pick one. If async is on the roadmap (it should be for a "best threaded game
backend"), move to a 3-buffer ring with explicit acquire/release frame ownership and a
fence callback *before* a consumer builds a real render thread against the current
synchronous contract — retrofitting later is far more painful.

### D4 — Harden the untrusted-input boundary as a first-class concern

§11 is a *systematic* pattern, not five separate bugs. Establish a single
`threadmaxx::io::BoundedReader` used by every decoder (network, assets, snapshot, tuning),
add fuzz targets to CI, and make "no unbounded allocation from untrusted length" a
documented invariant with a test. A "threaded game backend" that ships multiplayer and
mod-loading can't have this be an afterthought.

### D5 — Deprecate the stitched legacy view

The stitched cache (`ensureStitched`, 14 mirrored vectors, all-or-nothing dirty, mutex,
the sharded-commit safety caveat that eats a whole `World.hpp` doc block) exists only for
the pre-archetype `world.transforms()` API. The chunk-iteration path (`forEachChunk`,
`worldView`) is strictly better and already the documented-preferred way. Mark the stitched
accessors `[[deprecated]]`, migrate the examples, and delete the cache in a future MAJOR —
it removes ~150 LOC, a mutex, a subtle concurrency hazard, and a component-recipe step.

### D6 — Process maturity to match the code

CI (§7.1), CTest timeouts (§7.2), CMakePresets (§7.3), fuzz targets (§11), and an
allocation-count regression test (§8.4). None are code-deep; together they convert the
project's already-strong-but-manual quality practices into an automated guarantee — which
is what "best available" requires when others depend on it.

## 14. Summary & prioritized action list

threadmaxx is a genuinely impressive, cohesive, well-documented C++20 game backend with a
strong test culture and a clean architecture (archetype storage, deterministic commit,
renderer-neutral render contract, thirteen coherent sibling libraries). The determinism
contract, the `events<T>()` thread-local cache, the S6–S16 commit optimization lineage,
and the v1.4 forcing `static_assert` are highlights that show real engineering maturity.

But "the best threaded game engine backend available" is a bar about **threading
correctness under adversarial conditions**, and the audit found two confirmed data-loss/
liveness bugs in exactly that area, plus a systematic remote-DoS pattern. Fixing these —
and closing the process gap that let them ship unnoticed — is what moves the project from
"impressive" to "trustworthy under load."

### Do-now (correctness — confirmed bugs)

1. **§1.1 [CRIT]** Wave-dispatch deadlock at low worker counts. *Confirmed hang on a
   2-core-equivalent config.* Fix via the D2 help-first join (preferred) or a wave-width
   cap. **Ship a `workerCount∈{1,2}` wave test.**
2. **§1.2 [CRIT]** `setMaskAndMigrateBatch` corrupts storage on duplicate handles in a run.
   *Confirmed corruption.* Reject batches with dup handles; fall back to per-cmd. **Pin in
   `migration_batch_test`.**
3. **§10.1 / S1 [CRIT]** Network snapshot/delta decoders OOM on unbounded wire lengths.
   *Confirmed remote-DoS.* Bounded reads + count caps + fuzz.
4. **§1.3 [HIGH]** `EntityStorage::slots_` reallocation + field race under concurrent
   worker reads once past `initialEntityCapacity`. Growth-stable storage + atomic slot
   state. **Run the stressor under TSAN.**
5. **§1.4 [HIGH]** `ComponentSet::all()` scheduling default excludes user bits →
   unsound wave co-scheduling. Add `allScheduling() = ~0ull`.
6. **§1.5 [HIGH]** `ResourceRegistry` runs resource dtors under its own mutex → re-entrancy
   deadlock. Release lock before destruction.
7. **§11 S2–S4 [HIGH]** Asset inflate zip-bomb, glTF count alloc, core snapshot/tuning
   unbounded reads. One bounded-reader campaign (D4).

### Do-next (process — prevents recurrence)

8. **§7.1 [HIGH]** Stand up CI (Release+ctest, ASAN/UBSAN, TSAN, `-Werror`, low-worker
   matrix, weekly soak). Would have caught #1, #2, #4.
9. **§7.2 [MED]** CTest `TIMEOUT` on every test.
10. **§8.2/§8.4 [MED]** Adversarial + low-worker + fuzz test classes.

### High-value refactors (do deliberately, test-guarded)

11. **D1** X-macro the built-in component layer — removes the scariest maintenance hazard.
12. **D2** Work-stealing "help while you wait" join — dissolves the deadlock class and the
    sim-thread-idle waste, and lets you retire the missed-wakeup machinery.
13. **§1.7** Pool `SystemContextImpl` + query scratch across ticks — biggest pure-perf win.
14. **§1.8/§12** Word-at-a-time (or XXH3) chunk hash.
15. **D3** Commit to (or delete) the async-render double-buffer contract.
16. **D5** Deprecate the stitched legacy view.

### Cleanup (low risk, do opportunistically)

17. Kill dead knobs/vars (`Config::deterministic` §3.1, `edgeIsTagOnly` §1.12).
18. Fix the documentation drift catalog (§3.4, §9) — one focused pass.
19. Root-directory hygiene: archive superseded plans, gitignore scratch files, split the
    205 KB FUTURE_WORK.md (§9).
20. Redundant per-row `masks` vector (§2.1); O(N²) `materializeReserved` (§2.2);
    per-component stitched dirty bits (§2.3) — if the stitched view survives D5.

### One-line verdict

**Strong foundation, genuinely close to its ambition — but not yet "best available" until
the confirmed threading bugs (§1.1, §1.2, §1.3), the remote-DoS decoders (§10.1, §11), and
the absent CI (§7.1) are addressed. All are fixable without architectural upheaval; the two
CRIT engine bugs even share a single elegant fix (D2).**

---

*Audit complete. Two bugs were reproduced with standalone programs during this pass
(wave-dispatch deadlock at `workerCount=1`; batch-migrate duplicate-handle corruption);
the network/asset/serialization allocate-before-validate findings were confirmed by direct
code inspection of the decode paths. Severity tags are the auditor's estimate; validate
each against your own threat model and roadmap before scheduling.*
