#pragma once

#include "threadmaxx/internal/Archetype.hpp"
#include "threadmaxx/Components.hpp"
#include "threadmaxx/Handles.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace threadmaxx::internal {

/// Archetype-keyed storage for entities (§3.1 batch 6).
///
/// Entities live in @ref ArchetypeChunk instances keyed by their per-
/// entity @ref ComponentSet. Per-entity slots (sparse, indexed by
/// @ref EntityHandle::index) record which chunk and row each live
/// entity occupies; chunks own the dense component arrays.
///
/// The legacy "one flat dense array per component" view is reconstructed
/// on demand via the lazy stitched cache: a public dense accessor like
/// @ref transforms walks the chunks in creation order and concatenates
/// each chunk's per-row values into a single contiguous vector, filling
/// default values for entities whose chunk doesn't carry the component.
/// The cache is invalidated by any mutation and rebuilt the next time
/// a dense accessor is called.
///
/// This type is NOT thread-safe. It is only mutated from the simulation
/// thread during the commit phase. During system update phase it is
/// read-only and freely shared with workers.
class EntityStorage {
public:
    explicit EntityStorage(std::uint32_t initialCapacity);

    EntityHandle spawn(const Transform& t,
                       const Velocity& v,
                       const RenderTag& r,
                       const UserData& u,
                       const Acceleration& a,
                       const Parent& p,
                       const Health& hp,
                       const Faction& fac,
                       const AnimationStateRef& anim,
                       const PhysicsBodyRef& phys,
                       const NavAgentRef& nav,
                       const BoundingVolume& bv,
                       ComponentSet initialMask);

    EntityHandle reserveHandle();

    void reserveHandles(std::uint32_t count,
                        std::span<EntityHandle> out);

    bool materializeReserved(EntityHandle h,
                             const Transform& t,
                             const Velocity& v,
                             const RenderTag& r,
                             const UserData& u,
                             const Acceleration& a,
                             const Parent& p,
                             const Health& hp,
                             const Faction& fac,
                             const AnimationStateRef& anim,
                             const PhysicsBodyRef& phys,
                             const NavAgentRef& nav,
                             const BoundingVolume& bv,
                             ComponentSet initialMask);

    void discardAllReservations() noexcept;

    bool destroy(EntityHandle h) noexcept;

    bool alive(EntityHandle h) const noexcept;

    /// §3.9.6 batch 21 — upper bound for `EntityHandle::index` over
    /// every slot the storage has ever allocated. The slot vector
    /// only grows, so the returned value is a safe upper bound for
    /// sizing index-keyed scratch arrays (e.g. the sharded commit's
    /// migrating-entity bitmap).
    std::size_t slotCount() const noexcept { return slots_.size(); }

    /// Stitched-view dense index for the entity, or `UINT32_MAX` if not
    /// alive. The returned index is valid into the stitched dense
    /// vectors returned by @ref entities / @ref transforms / etc.,
    /// and changes whenever the chunk layout changes (spawn / destroy
    /// / migrate). Engine internal — game code should use
    /// `World::tryGet*` / `World::has<T>` instead.
    std::uint32_t indexOf(EntityHandle h) const noexcept;

    std::size_t size() const noexcept { return table_.totalEntities(); }

    /// @name Stitched dense views
    /// Rebuilt on first read after any mutation. Index @c i of every
    /// span refers to the same entity; for entities whose chunk does
    /// not carry a particular component, the corresponding span entry
    /// is the component's default-constructed value.
    /// @{
    std::span<const EntityHandle>      entities()        const noexcept;
    std::span<const Transform>         transforms()      const noexcept;
    std::span<const Velocity>          velocities()      const noexcept;
    std::span<const RenderTag>         renderTags()      const noexcept;
    std::span<const UserData>          userData()        const noexcept;
    std::span<const Acceleration>      accelerations()   const noexcept;
    std::span<const Parent>            parents()         const noexcept;
    std::span<const Health>            healths()         const noexcept;
    std::span<const Faction>           factions()        const noexcept;
    std::span<const AnimationStateRef> animationStates() const noexcept;
    std::span<const PhysicsBodyRef>    physicsBodies()   const noexcept;
    std::span<const NavAgentRef>       navAgents()       const noexcept;
    std::span<const BoundingVolume>    boundingVolumes() const noexcept;
    std::span<const ComponentSet>      componentMasks()  const noexcept;
    /// @}

    /// @name Per-handle mutators (commit-phase only)
    /// Each returns a pointer to the entity's chunk-resident value, or
    /// nullptr when the chunk's mask does not carry the component (the
    /// archetype refactor makes "no slot" the source of truth for
    /// absence). Callers wanting to attach an absent component must
    /// first migrate the entity via @ref setMaskAndMigrate.
    /// @{
    Transform*         mutTransform        (EntityHandle h) noexcept;
    Velocity*          mutVelocity         (EntityHandle h) noexcept;
    RenderTag*         mutRenderTag        (EntityHandle h) noexcept;
    UserData*          mutUserData         (EntityHandle h) noexcept;
    Acceleration*      mutAcceleration     (EntityHandle h) noexcept;
    Parent*            mutParent           (EntityHandle h) noexcept;
    Health*            mutHealth           (EntityHandle h) noexcept;
    Faction*           mutFaction          (EntityHandle h) noexcept;
    AnimationStateRef* mutAnimationStateRef(EntityHandle h) noexcept;
    PhysicsBodyRef*    mutPhysicsBodyRef   (EntityHandle h) noexcept;
    NavAgentRef*       mutNavAgentRef      (EntityHandle h) noexcept;
    BoundingVolume*    mutBoundingVolume   (EntityHandle h) noexcept;
    /// @}

    /// Per-handle component-mask accessor. Returns the chunk's
    /// archetype mask (every entity in a chunk shares the chunk's
    /// mask).
    const ComponentSet* tryGetComponentMask(EntityHandle h) const noexcept;

    /// Commit-phase only. Migrates the entity to the archetype whose
    /// mask is @p newMask, preserving every component value that exists
    /// in both the source and destination archetypes. Dropped
    /// components lose their dense slot; added components land in
    /// default-initialized slots (callers should follow up with the
    /// corresponding @c mut* setter where they hold a fresh value).
    bool setMaskAndMigrate(EntityHandle h, ComponentSet newMask) noexcept;

    /// SHARDED_OPTIMISATION.md S6 — Batch-migrate every handle in
    /// @p handles to the archetype matching @p newMask. Every entity
    /// must currently share the same source archetype; the function
    /// returns @c false (without mutating state) if that precondition
    /// is violated or if any handle is stale. Equivalent to N calls
    /// of @ref setMaskAndMigrate in submission order — the final per-
    /// chunk content is bit-for-bit identical — but amortizes the
    /// archetype lookup, capacity grow, and user-column carry buffer
    /// across the batch.
    ///
    /// @pre  every handle in @p handles is alive AND shares the same
    ///       source archetype.
    /// @returns true on success; false if a precondition is violated.
    ///          On failure no slot is touched.
    bool setMaskAndMigrateBatch(std::span<const EntityHandle> handles,
                                ComponentSet newMask) noexcept;

    /// Lookup helper used by hot paths (chunk iteration, debug tools):
    /// returns (archetype index, row) for a handle, or `(UINT32_MAX,
    /// UINT32_MAX)` if not alive. The archetype/row encoding is the
    /// post-refactor replacement for the legacy single dense index.
    struct Location { std::uint32_t archetype; std::uint32_t row; };
    Location locate(EntityHandle h) const noexcept;

    /// Archetype table access for chunk iteration (@ref forEachChunk).
    const ArchetypeTable& archetypes() const noexcept { return table_; }
    ArchetypeTable&       archetypes()       noexcept { return table_; }

    void reserve(std::size_t n);

private:
    /// Per-slot record. The post-refactor location is (archetype, row);
    /// `generation` and `alive` keep their pre-refactor semantics so
    /// handle validation continues to work unchanged.
    ///
    /// AUDIT §1.3 — `generation` and `alive` are the only fields read
    /// LOCKLESSLY by worker threads (`alive()` / `locate()` / `tryGet*`
    /// / the S8 record-time locator hook) while a concurrent
    /// `reserveHandle` (holding `reservationMtx_`) may be recycling the
    /// same slot index behind a stale handle. Making them atomic
    /// (relaxed) removes that data race — a racing reader observes a
    /// coherent old-or-new value, and either way a stale handle
    /// correctly resolves to "not alive". `archetypeIndex` / `row` /
    /// `reserved` are only written during the single-threaded commit
    /// phase or under the reservation mutex on slots no live command
    /// references, so they stay plain.
    struct Slot {
        std::uint32_t              archetypeIndex = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t              row            = std::numeric_limits<std::uint32_t>::max();
        std::atomic<std::uint32_t> generation     {0};
        std::atomic<bool>          alive          {false};
        bool                       reserved       {false};

        Slot() noexcept = default;

        // Relaxed accessors for the lockless-read fields. Writers are
        // always serialized (single-threaded commit, or reservationMtx_),
        // so the read-modify-write in bumpGeneration races no other
        // writer; relaxed atomics only exclude the concurrent-reader race.
        std::uint32_t gen()     const noexcept { return generation.load(std::memory_order_relaxed); }
        bool          isAlive() const noexcept { return alive.load(std::memory_order_relaxed); }
        void          setAlive(bool a) noexcept { alive.store(a, std::memory_order_relaxed); }
        // Bump generation, skipping 0 so a wrapped slot never reads as
        // generation 0 (which `alive()` treats as never-valid). The
        // zero-check must run AFTER the increment: the hazard is
        // 0xFFFFFFFF + 1 wrapping to 0 on the 2^32-th reuse of one slot
        // (AUDIT §1.12); a pre-increment check would let exactly that
        // value through. The fresh-slot case (initial generation 0) is
        // covered incidentally — 0 + 1 == 1.
        std::uint32_t bumpGeneration() noexcept {
            std::uint32_t g = generation.load(std::memory_order_relaxed) + 1u;
            if (g == 0) g = 1u;
            generation.store(g, std::memory_order_relaxed);
            return g;
        }
    };

    // AUDIT §1.3 — growth-stable, lockless-read slot storage.
    //
    // `reserveHandle` / `reserveHandles` (worker-callable, under
    // `reservationMtx_`) append slots while OTHER workers read the store
    // WITHOUT the mutex (`alive` / `locate` / `tryGet*` / the S8
    // record-time locator hook). Neither `std::vector` (reallocates the
    // element array) nor `std::deque` (reallocates its node-map and
    // mutates the size iterators, both read locklessly) is safe here.
    //
    // `SlotStore` is a segmented page table: a FIXED directory of atomic
    // page pointers, each pointing at a fixed-size heap page of Slots.
    // Appending allocates a new page and publishes its pointer with
    // release; the directory itself never reallocates, and pages never
    // move, so a concurrent reader that observes `sizeAtomic() > i`
    // (acquire) can index `[i]` with no data race. Writer-side appends
    // are still serialized by the caller (commit phase or
    // `reservationMtx_`).
    class SlotStore {
    public:
        static constexpr std::size_t kPageSize = 1024;
        static constexpr std::size_t kMaxPages = 16384;  // 16.7M slot cap

        SlotStore()
            : dir_(std::make_unique<std::atomic<Slot*>[]>(kMaxPages)) {
            for (std::size_t i = 0; i < kMaxPages; ++i)
                dir_[i].store(nullptr, std::memory_order_relaxed);
        }
        ~SlotStore() {
            for (std::size_t i = 0; i < kMaxPages; ++i)
                delete[] dir_[i].load(std::memory_order_relaxed);
        }
        SlotStore(const SlotStore&)            = delete;
        SlotStore& operator=(const SlotStore&) = delete;

        // Exact count — writer context (single-threaded / mutex-held).
        std::size_t size() const noexcept { return count_; }
        // Published count for lockless readers; pair with `[]` below.
        std::size_t sizeAtomic() const noexcept {
            return countAtomic_.load(std::memory_order_acquire);
        }

        Slot& operator[](std::size_t i) noexcept {
            return dir_[i / kPageSize].load(std::memory_order_acquire)
                   [i % kPageSize];
        }
        const Slot& operator[](std::size_t i) const noexcept {
            return dir_[i / kPageSize].load(std::memory_order_acquire)
                   [i % kPageSize];
        }

        // Append one default-constructed slot; returns its index. Writer
        // context only (append serialized by the caller).
        std::uint32_t emplaceBack() {
            const std::size_t i    = count_;
            const std::size_t page = i / kPageSize;
            assert(page < kMaxPages && "SlotStore: exceeded kMaxPages slot cap");
            if (dir_[page].load(std::memory_order_relaxed) == nullptr) {
                // New page — publish AFTER construction so a reader that
                // later sees the bumped count also sees the page.
                dir_[page].store(new Slot[kPageSize], std::memory_order_release);
            }
            ++count_;
            // Release so a reader's acquire on `sizeAtomic()` synchronizes
            // with (and thus observes) the page publication above.
            countAtomic_.store(count_, std::memory_order_release);
            return static_cast<std::uint32_t>(i);
        }

    private:
        std::unique_ptr<std::atomic<Slot*>[]> dir_;
        std::size_t                           count_ = 0;
        std::atomic<std::size_t>              countAtomic_{0};
    };

    SlotStore                  slots_;
    std::vector<std::uint32_t> freeSlots_;

    // SHARDED_OPTIMISATION.md S6 — Scratch reused across calls of
    // `setMaskAndMigrateBatch`. Sim-thread serial; the commit phase
    // is the sole touch point. Held here so the steady state pays
    // zero allocations after the first batch dispatch.
    std::vector<std::uint32_t>                 batchSrcRowsScratch_;
    std::vector<std::uint32_t>                 batchDstRowsScratch_;
    std::vector<ArchetypeTable::BatchSwapEvent> batchSwapsScratch_;

    // AUDIT §1.2 — duplicate-handle detection for the batch path. Keyed
    // by source-chunk row (each live row holds exactly one entity, so a
    // repeated handle in a run shows up as a repeated source row). Epoch
    // stamped to avoid an O(rowCount) clear per batch.
    std::vector<std::uint32_t>                 batchSeenRowStamp_;
    std::uint32_t                              batchSeenEpoch_ = 0;

    std::mutex                reservationMtx_;
    std::vector<EntityHandle> reservedHandles_;

    ArchetypeTable            table_;

    // Stitched (legacy linear) view of every dense component. Rebuilt
    // lazily — every mutation marks the cache dirty; the next public
    // accessor walks the archetype chunks and rebuilds. The cache is
    // mutable so const accessors can refresh it.
    //
    // AUDIT D5 — decision: this cache (and the `World::transforms()` /
    // `velocities()` / … legacy accessors it backs) is slated for
    // deletion in a future MAJOR, superseded by chunk iteration
    // (`forEachChunk` / `worldView`), which is measured ~2.6x faster
    // (4.5 ms vs 11.6 ms/step at 100k on the integrate workload) and is
    // the documented-preferred path. It is NOT `[[deprecated]]`-marked
    // yet: that would break the `-Werror` example builds (boids / minimal
    // still consume it) before they're migrated, and the removal is a
    // breaking API change that must ride a MAJOR bump. Interim posture:
    // keep it, but it's been de-risked — §2.3 made it lazy per-column
    // (−31% for its readers), and the engine's hot internals (commit,
    // buildRenderFrame, and the preferred `forEachChunk`/`forEachWith`
    // query helpers) all walk chunks and never touch it. Remaining
    // dependents to migrate before deletion: the `World::…()` legacy
    // accessors, the legacy `forEach`/`detail::getSpan` helper path, and
    // the boids/minimal examples.
    //
    // §3.6 batch 13b — atomic so worker threads applying chunk-local
    // value-only commands (the sharded commit path) can flip the flag
    // without a data race. The store is `relaxed`: ordering across
    // chunks doesn't matter, only that the flag is observed as `true`
    // before the next `ensureStitched()` runs.
    //
    // §3.6 batch 14 fix — the cache-rebuild step itself touches ~14
    // non-atomic vectors. If two worker jobs in a wave both call a
    // legacy dense accessor (`world.transforms()` et al.) on a dirty
    // cache, both enter `ensureStitched` and race on the writes.
    // `stitchedMtx_` serializes the rebuild; the double-checked
    // pattern in `ensureStitched()` keeps the steady-state hit
    // (cache clean) lock-free via the atomic flag.
    // AUDIT §2.3 — the stitched cache is lazy PER COLUMN. `markDirty`
    // (any mutation) flips the geometry-dirty flag AND marks every
    // component column stale, but each column's dense array is only
    // refilled when its accessor is actually called. A reader of
    // `world.transforms()` + `velocities()` refills 2 columns; the old
    // all-or-nothing `ensureStitched` refilled all 12 (default-filling
    // ~10 unread arrays — a measured ~7 ms/tick at 100k entities, e.g. a
    // ~6 MB `Parent` column nobody read). `stitchedGeomDirty_` guards the
    // entity list / mask view / offset table; `stitchedColDirty_` is a
    // 12-bit mask, one bit per dense component column.
    enum StitchCol : std::uint32_t {
        kColTransform = 0, kColVelocity, kColRenderTag, kColUserData,
        kColAcceleration, kColParent, kColHealth, kColFaction,
        kColAnimationStateRef, kColPhysicsBodyRef, kColNavAgentRef,
        kColBoundingVolume, kStitchColCount
    };
    static constexpr std::uint32_t kAllColsDirty = (1u << kStitchColCount) - 1u;

    mutable std::atomic<bool>               stitchedGeomDirty_{true};
    mutable std::atomic<std::uint32_t>      stitchedColDirty_{kAllColsDirty};
    mutable std::size_t                     stitchedTotal_{0};
    mutable std::mutex                      stitchedMtx_;
    mutable std::vector<EntityHandle>       stitchedEntities_;
    mutable std::vector<Transform>          stitchedTransforms_;
    mutable std::vector<Velocity>           stitchedVelocities_;
    mutable std::vector<RenderTag>          stitchedRenderTags_;
    mutable std::vector<UserData>           stitchedUserData_;
    mutable std::vector<Acceleration>       stitchedAccelerations_;
    mutable std::vector<Parent>             stitchedParents_;
    mutable std::vector<Health>             stitchedHealths_;
    mutable std::vector<Faction>            stitchedFactions_;
    mutable std::vector<AnimationStateRef>  stitchedAnimationStates_;
    mutable std::vector<PhysicsBodyRef>     stitchedPhysicsBodies_;
    mutable std::vector<NavAgentRef>        stitchedNavAgents_;
    mutable std::vector<BoundingVolume>     stitchedBoundingVolumes_;
    mutable std::vector<ComponentSet>       stitchedMasks_;
    // archetype index → start offset into the stitched arrays. Used by
    // indexOf to translate a slot's (arch, row) into a stitched index.
    mutable std::vector<std::uint32_t>      archetypeStitchStart_;

    // Full dirty: a STRUCTURAL change (spawn / destroy / migrate / mask
    // change) may move entities between rows/archetypes, so the entity
    // list, mask view, offsets, AND every column are stale.
    void markDirty() noexcept {
        stitchedGeomDirty_.store(true, std::memory_order_relaxed);
        stitchedColDirty_.store(kAllColsDirty, std::memory_order_relaxed);
    }
    // AUDIT §2.3 — a VALUE-only setter (mut*) changes one column's bytes
    // for an existing entity; the entity set / masks / offsets and every
    // OTHER column stay valid. Dirty just this column, so a value-only
    // tick never rebuilds the geometry or refills unrelated columns.
    // (Any preceding mask change went through setMaskAndMigrate, which
    // calls the full markDirty() before the value write.)
    void markColumnDirty(std::uint32_t col) noexcept {
        stitchedColDirty_.fetch_or(1u << col, std::memory_order_relaxed);
    }
    // AUDIT §2.3 — rebuild the entity list / mask view / offset table if
    // the geometry is dirty (double-checked under stitchedMtx_).
    void ensureGeometry() const noexcept;
    // AUDIT §2.3 — refill one dense component column if its dirty bit is
    // set. Calls ensureGeometry() first so sizes/offsets are current.
    template <typename T>
    void ensureColumn(std::uint32_t colIdx, std::vector<T>& dst,
                      const std::vector<T> ArchetypeChunk::* member,
                      Component comp) const noexcept;
};

} // namespace threadmaxx::internal
