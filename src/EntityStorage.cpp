/// @file EntityStorage.cpp
/// Archetype-backed entity storage (§3.1 batch 6).
///
/// Slots are sparse (indexed by @ref EntityHandle::index); each live
/// slot records the entity's (archetype, row) position in the
/// @ref ArchetypeTable. Mutations (spawn/destroy/migrate) update the
/// chunk and patch any slot whose row moved via swap-and-pop. The
/// legacy flat dense views are reconstructed lazily — `ensureStitched`
/// walks the chunks in creation order and rebuilds the cache; a single
/// mutation marks `stitchedDirty_=true` and the next public accessor
/// pays the rebuild.
///
/// Reservation lifecycle (§3.5) is unchanged:
///   reserveHandle    [workers, locked]    slot.reserved = true
///   materializeReserved [sim thread]      slot.alive    = true, dense_grows
///   discardAllReservations [sim thread]   slot.gen++, slot reused
#include "EntityStorage.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace threadmaxx::internal {

namespace {

constexpr std::uint32_t kInvalidIndex = std::numeric_limits<std::uint32_t>::max();

} // namespace

EntityStorage::EntityStorage(std::uint32_t initialCapacity) {
    // slots_ is a std::deque (growth-stable, AUDIT §1.3) — no reserve();
    // it chunk-allocates and never moves existing elements.
    table_.reserveFirstChunk(initialCapacity);
}

void EntityStorage::reserve(std::size_t n) {
    table_.reserveFirstChunk(n);
}

EntityHandle EntityStorage::spawn(const Transform& t,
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
                                  ComponentSet initialMask) {
    std::uint32_t slotIdx;
    if (!freeSlots_.empty()) {
        slotIdx = freeSlots_.back();
        freeSlots_.pop_back();
    } else {
        slotIdx = slots_.emplaceBack();
    }

    Slot& slot = slots_[slotIdx];
    const std::uint32_t gen = slot.bumpGeneration();
    slot.setAlive(true);
    const std::uint32_t archIdx = table_.getOrCreateArchetype(initialMask);
    const EntityHandle h{slotIdx, gen};
    const std::uint32_t row = table_.insert(archIdx, h, slotIdx,
        t, v, r, u, a, p, hp, fac, anim, phys, nav, bv);
    slot.archetypeIndex = archIdx;
    slot.row            = row;
    markDirty();
    return h;
}

EntityHandle EntityStorage::reserveHandle() {
    std::lock_guard<std::mutex> lk(reservationMtx_);
    std::uint32_t slotIdx;
    if (!freeSlots_.empty()) {
        slotIdx = freeSlots_.back();
        freeSlots_.pop_back();
    } else {
        slotIdx = slots_.emplaceBack();
    }
    Slot& slot = slots_[slotIdx];
    const std::uint32_t gen = slot.bumpGeneration();
    slot.reserved   = true;
    slot.setAlive(false);
    slot.archetypeIndex = kInvalidIndex;
    slot.row            = kInvalidIndex;
    const EntityHandle h{slotIdx, gen};
    reservedHandles_.push_back(h);
    return h;
}

void EntityStorage::reserveHandles(std::uint32_t count,
                                   std::span<EntityHandle> out) {
    if (count == 0) return;
    std::lock_guard<std::mutex> lk(reservationMtx_);
    const std::uint32_t limit = std::min(
        count, static_cast<std::uint32_t>(out.size()));
    for (std::uint32_t i = 0; i < limit; ++i) {
        std::uint32_t slotIdx;
        if (!freeSlots_.empty()) {
            slotIdx = freeSlots_.back();
            freeSlots_.pop_back();
        } else {
            slotIdx = slots_.emplaceBack();
        }
        Slot& slot = slots_[slotIdx];
        const std::uint32_t gen = slot.bumpGeneration();
        slot.reserved   = true;
        slot.setAlive(false);
        slot.archetypeIndex = kInvalidIndex;
        slot.row            = kInvalidIndex;
        const EntityHandle h{slotIdx, gen};
        reservedHandles_.push_back(h);
        out[i] = h;
    }
}

bool EntityStorage::materializeReserved(EntityHandle h,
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
                                        ComponentSet initialMask) {
    if (h.index >= slots_.sizeAtomic()) return false;
    Slot& slot = slots_[h.index];
    if (!slot.reserved || slot.gen() != h.generation || h.generation == 0) {
        return false;
    }

    slot.reserved   = false;
    slot.setAlive(true);
    const std::uint32_t archIdx = table_.getOrCreateArchetype(initialMask);
    const std::uint32_t row = table_.insert(archIdx, h, h.index,
        t, v, r, u, a, p, hp, fac, anim, phys, nav, bv);
    slot.archetypeIndex = archIdx;
    slot.row            = row;

    // AUDIT §2.2 — do NOT erase h from reservedHandles_ here. That was a
    // linear scan per materialized spawn → O(N²) for the bulk pattern
    // reserveEntityHandles + spawnBundleN encourages. The slot's
    // `reserved = false` flag (set above) already marks this handle as
    // consumed; discardAllReservations skips consumed/stale entries at
    // step end, so leaving the handle in the list is harmless.
    markDirty();
    return true;
}

void EntityStorage::discardAllReservations() noexcept {
    std::lock_guard<std::mutex> lk(reservationMtx_);
    for (auto h : reservedHandles_) {
        if (h.index >= slots_.sizeAtomic()) continue;
        Slot& slot = slots_[h.index];
        // AUDIT §2.2 — the list now also holds already-materialized and
        // superseded handles (materializeReserved stopped erasing).
        // Only reap entries that are STILL live reservations: skip a
        // consumed slot (reserved cleared by materialize) or one whose
        // generation moved on (destroyed, or re-reserved after a
        // discard). Reaping a consumed slot would wrongly kill a live
        // entity; reaping a superseded slot would double-free.
        if (!slot.reserved || slot.gen() != h.generation) continue;
        slot.bumpGeneration();
        slot.reserved   = false;
        slot.setAlive(false);
        slot.archetypeIndex = kInvalidIndex;
        slot.row            = kInvalidIndex;
        freeSlots_.push_back(h.index);
    }
    reservedHandles_.clear();
}

bool EntityStorage::destroy(EntityHandle h) noexcept {
    if (!alive(h)) return false;
    Slot& slot = slots_[h.index];
    const std::uint32_t archIdx = slot.archetypeIndex;
    const std::uint32_t row     = slot.row;
    const std::uint32_t swapped = table_.removeSwapPop(archIdx, row);
    if (swapped != kInvalidIndex) {
        slots_[swapped].row = row;
    }
    slot.setAlive(false);
    slot.archetypeIndex = kInvalidIndex;
    slot.row            = kInvalidIndex;
    freeSlots_.push_back(h.index);
    markDirty();
    return true;
}

bool EntityStorage::alive(EntityHandle h) const noexcept {
    if (h.index >= slots_.sizeAtomic()) return false;
    const Slot& slot = slots_[h.index];
    return slot.isAlive() && slot.gen() == h.generation && h.generation != 0;
}

EntityStorage::Location EntityStorage::locate(EntityHandle h) const noexcept {
    if (!alive(h)) return {kInvalidIndex, kInvalidIndex};
    const Slot& slot = slots_[h.index];
    return {slot.archetypeIndex, slot.row};
}

std::uint32_t EntityStorage::indexOf(EntityHandle h) const noexcept {
    if (!alive(h)) return kInvalidIndex;
    ensureStitched();
    const Slot& slot = slots_[h.index];
    if (slot.archetypeIndex >= archetypeStitchStart_.size()) return kInvalidIndex;
    return archetypeStitchStart_[slot.archetypeIndex] + slot.row;
}

bool EntityStorage::setMaskAndMigrate(EntityHandle h, ComponentSet newMask) noexcept {
    if (!alive(h)) return false;
    Slot& slot = slots_[h.index];
    const auto& chunks = table_.chunks();
    if (slot.archetypeIndex >= chunks.size()) return false;
    if (chunks[slot.archetypeIndex].mask == newMask) return true;

    const std::uint32_t srcArch = slot.archetypeIndex;
    const std::uint32_t srcRow  = slot.row;
    const auto res = table_.migrate(srcArch, srcRow, newMask);
    if (res.swappedSlot != kInvalidIndex) {
        slots_[res.swappedSlot].row = srcRow;
    }
    slot.archetypeIndex = res.dstArchetype;
    slot.row            = res.dstRow;
    markDirty();
    return true;
}

// SHARDED_OPTIMISATION.md S6 — Batch-migrate path. Captures srcRows
// from slot records (all under the same src archetype), dispatches to
// ArchetypeTable::migrateBatch, then patches slot records: swapped
// slots (non-batch entities pulled into vacated src rows) and batch
// entities (re-pointed at their new dst rows). Order between the two
// patch passes is irrelevant — the SHARDED_OPTIMISATION.md §7 S6
// proof guarantees disjoint slot sets between swap-targets and batch
// entities.
bool EntityStorage::setMaskAndMigrateBatch(
        std::span<const EntityHandle> handles,
        ComponentSet newMask) noexcept {
    if (handles.empty()) return true;
    const auto& chunks = table_.chunks();

    // Capture (srcArch, srcRow) for the first live handle to establish
    // the shared-archetype assumption. Bail out immediately if it's
    // stale — the caller has the option to fall back to the per-cmd
    // path which safely no-ops on stale handles.
    if (!alive(handles[0])) return false;
    const Slot& firstSlot = slots_[handles[0].index];
    if (firstSlot.archetypeIndex >= chunks.size()) return false;
    const std::uint32_t srcArch = firstSlot.archetypeIndex;
    if (chunks[srcArch].mask == newMask) return true;  // src == dst is a no-op

    // Walk the batch once: verify shared archetype + capture srcRows.
    // Scratch buffers are engine-owned (sim-thread serial) so the
    // steady state pays zero allocations after the first batch.
    //
    // AUDIT §1.2 — reject a run that contains a duplicate handle. The
    // batch primitive (`migrateBatch`) inserts once and pops once per
    // occurrence, so a repeated entity would be double-inserted into the
    // destination and double-popped from the source (corrupting an
    // innocent swapped-in row). Because every batched handle shares
    // `srcArch` and each live row holds exactly one entity, a duplicate
    // handle is exactly a duplicate source row. On detection we bail
    // before touching any storage; the caller's per-cmd fallback is
    // idempotent for the same sequence. Stamp vector is epoch-keyed to
    // avoid an O(rowCount) clear each batch.
    const std::size_t srcRowCount = chunks[srcArch].entities.size();
    if (batchSeenRowStamp_.size() < srcRowCount)
        batchSeenRowStamp_.resize(srcRowCount, 0);
    if (++batchSeenEpoch_ == 0) {  // wrapped after 2^32 batches
        std::fill(batchSeenRowStamp_.begin(), batchSeenRowStamp_.end(), 0);
        batchSeenEpoch_ = 1;
    }

    batchSrcRowsScratch_.clear();
    batchSrcRowsScratch_.reserve(handles.size());
    for (const auto h : handles) {
        if (!alive(h)) return false;
        const Slot& s = slots_[h.index];
        if (s.archetypeIndex != srcArch) return false;
        if (batchSeenRowStamp_[s.row] == batchSeenEpoch_) return false;  // dup handle
        batchSeenRowStamp_[s.row] = batchSeenEpoch_;
        batchSrcRowsScratch_.push_back(s.row);
    }

    batchDstRowsScratch_.assign(handles.size(),
        std::numeric_limits<std::uint32_t>::max());
    batchSwapsScratch_.assign(handles.size(), ArchetypeTable::BatchSwapEvent{});

    const std::uint32_t dstArch = table_.migrateBatch(
        srcArch, newMask, batchSrcRowsScratch_,
        batchDstRowsScratch_, batchSwapsScratch_);
    if (dstArch == kInvalidIndex) return false;

    // Apply swap-target slot updates first. Multiple events for the
    // same slot are applied in pop order, so the LAST event wins —
    // matches the per-cmd path's final state.
    for (const auto& sw : batchSwapsScratch_) {
        if (sw.swappedSlot != kInvalidIndex) {
            slots_[sw.swappedSlot].row = sw.newRow;
        }
    }
    // Apply batch-entity slot updates. The §7 S6 proof guarantees no
    // overlap with the swap-target slot set.
    for (std::size_t i = 0; i < handles.size(); ++i) {
        Slot& s = slots_[handles[i].index];
        s.archetypeIndex = dstArch;
        s.row            = batchDstRowsScratch_[i];
    }
    markDirty();
    return true;
}

// ---- per-handle mutators -------------------------------------------------

Transform* EntityStorage::mutTransform(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::Transform)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.transforms[slot.row];
}
Velocity* EntityStorage::mutVelocity(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::Velocity)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.velocities[slot.row];
}
RenderTag* EntityStorage::mutRenderTag(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::RenderTag)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.renderTags[slot.row];
}
UserData* EntityStorage::mutUserData(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::UserData)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.userData[slot.row];
}
Acceleration* EntityStorage::mutAcceleration(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::Acceleration)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.accelerations[slot.row];
}
Parent* EntityStorage::mutParent(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::Parent)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.parents[slot.row];
}
Health* EntityStorage::mutHealth(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::Health)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.healths[slot.row];
}
Faction* EntityStorage::mutFaction(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::Faction)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.factions[slot.row];
}
AnimationStateRef* EntityStorage::mutAnimationStateRef(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::AnimationStateRef)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.animationStates[slot.row];
}
PhysicsBodyRef* EntityStorage::mutPhysicsBodyRef(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::PhysicsBodyRef)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.physicsBodies[slot.row];
}
NavAgentRef* EntityStorage::mutNavAgentRef(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::NavAgentRef)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.navAgents[slot.row];
}
BoundingVolume* EntityStorage::mutBoundingVolume(EntityHandle h) noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    auto& c = table_.chunks()[slot.archetypeIndex];
    if (!c.mask.has(Component::BoundingVolume)) return nullptr;
    markDirty();
    c.hashDirty.store(true, std::memory_order_relaxed);
    return &c.boundingVolumes[slot.row];
}

const ComponentSet* EntityStorage::tryGetComponentMask(EntityHandle h) const noexcept {
    if (!alive(h)) return nullptr;
    const Slot& slot = slots_[h.index];
    const auto& c = table_.chunks()[slot.archetypeIndex];
    // AUDIT §2.1 — every row shares the chunk's single mask, so return
    // it directly instead of indexing a redundant per-row vector.
    return &c.mask;
}

// ---- stitched views ------------------------------------------------------

void EntityStorage::ensureStitched() const noexcept {
    // Fast path: cache clean → no synchronization. The release in
    // the publish-side store below ensures every cache update is
    // visible by the time `stitchedDirty_` is observed as `false`.
    if (!stitchedDirty_.load(std::memory_order_acquire)) return;

    // Slow path: serialize the rebuild so two workers hitting a
    // dirty cache simultaneously don't both write into the
    // stitched vectors. Double-checked under the mutex.
    std::lock_guard<std::mutex> lk(stitchedMtx_);
    if (!stitchedDirty_.load(std::memory_order_acquire)) return;

    const auto& chunks = table_.chunks();
    archetypeStitchStart_.assign(chunks.size(), 0);
    std::size_t total = 0;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        archetypeStitchStart_[i] = static_cast<std::uint32_t>(total);
        total += chunks[i].entities.size();
    }

    stitchedEntities_.resize(total);
    stitchedTransforms_.resize(total);
    stitchedVelocities_.resize(total);
    stitchedRenderTags_.resize(total);
    stitchedUserData_.resize(total);
    stitchedAccelerations_.resize(total);
    stitchedParents_.resize(total);
    stitchedHealths_.resize(total);
    stitchedFactions_.resize(total);
    stitchedAnimationStates_.resize(total);
    stitchedPhysicsBodies_.resize(total);
    stitchedNavAgents_.resize(total);
    stitchedBoundingVolumes_.resize(total);
    stitchedMasks_.resize(total);

    std::size_t cursor = 0;
    for (const auto& c : chunks) {
        const std::size_t n = c.entities.size();
        if (n == 0) continue;
        std::copy(c.entities.begin(), c.entities.end(),
                  stitchedEntities_.begin() + static_cast<std::ptrdiff_t>(cursor));
        // AUDIT §2.1 — synthesize the per-entity mask view by filling the
        // chunk's single mask across its rows (no per-row storage to copy).
        std::fill_n(stitchedMasks_.begin() + static_cast<std::ptrdiff_t>(cursor),
                    n, c.mask);
        // Per-component: if chunk carries it, copy values; otherwise
        // default-initialize the stitched slots so the legacy "parallel
        // arrays of size world.size()" contract still holds.
        auto fill = [&](auto& dst, auto src, bool present, auto defaultVal) {
            using V = typename std::decay_t<decltype(defaultVal)>;
            if (present) {
                std::copy(src.begin(), src.end(),
                          dst.begin() + static_cast<std::ptrdiff_t>(cursor));
            } else {
                std::fill(dst.begin() + static_cast<std::ptrdiff_t>(cursor),
                          dst.begin() + static_cast<std::ptrdiff_t>(cursor + n),
                          V{});
            }
        };
        fill(stitchedTransforms_,      std::span<const Transform>(c.transforms),         c.mask.has(Component::Transform),         Transform{});
        fill(stitchedVelocities_,      std::span<const Velocity>(c.velocities),          c.mask.has(Component::Velocity),          Velocity{});
        fill(stitchedRenderTags_,      std::span<const RenderTag>(c.renderTags),         c.mask.has(Component::RenderTag),         RenderTag{});
        fill(stitchedUserData_,        std::span<const UserData>(c.userData),            c.mask.has(Component::UserData),          UserData{});
        fill(stitchedAccelerations_,   std::span<const Acceleration>(c.accelerations),   c.mask.has(Component::Acceleration),      Acceleration{});
        fill(stitchedParents_,         std::span<const Parent>(c.parents),               c.mask.has(Component::Parent),            Parent{});
        fill(stitchedHealths_,         std::span<const Health>(c.healths),               c.mask.has(Component::Health),            Health{});
        fill(stitchedFactions_,        std::span<const Faction>(c.factions),             c.mask.has(Component::Faction),           Faction{});
        fill(stitchedAnimationStates_, std::span<const AnimationStateRef>(c.animationStates), c.mask.has(Component::AnimationStateRef), AnimationStateRef{});
        fill(stitchedPhysicsBodies_,   std::span<const PhysicsBodyRef>(c.physicsBodies), c.mask.has(Component::PhysicsBodyRef),    PhysicsBodyRef{});
        fill(stitchedNavAgents_,       std::span<const NavAgentRef>(c.navAgents),        c.mask.has(Component::NavAgentRef),       NavAgentRef{});
        fill(stitchedBoundingVolumes_, std::span<const BoundingVolume>(c.boundingVolumes), c.mask.has(Component::BoundingVolume),  BoundingVolume{});
        cursor += n;
    }
    stitchedDirty_.store(false, std::memory_order_release);
}

std::span<const EntityHandle> EntityStorage::entities() const noexcept {
    ensureStitched();
    return {stitchedEntities_.data(), stitchedEntities_.size()};
}
std::span<const Transform> EntityStorage::transforms() const noexcept {
    ensureStitched();
    return {stitchedTransforms_.data(), stitchedTransforms_.size()};
}
std::span<const Velocity> EntityStorage::velocities() const noexcept {
    ensureStitched();
    return {stitchedVelocities_.data(), stitchedVelocities_.size()};
}
std::span<const RenderTag> EntityStorage::renderTags() const noexcept {
    ensureStitched();
    return {stitchedRenderTags_.data(), stitchedRenderTags_.size()};
}
std::span<const UserData> EntityStorage::userData() const noexcept {
    ensureStitched();
    return {stitchedUserData_.data(), stitchedUserData_.size()};
}
std::span<const Acceleration> EntityStorage::accelerations() const noexcept {
    ensureStitched();
    return {stitchedAccelerations_.data(), stitchedAccelerations_.size()};
}
std::span<const Parent> EntityStorage::parents() const noexcept {
    ensureStitched();
    return {stitchedParents_.data(), stitchedParents_.size()};
}
std::span<const Health> EntityStorage::healths() const noexcept {
    ensureStitched();
    return {stitchedHealths_.data(), stitchedHealths_.size()};
}
std::span<const Faction> EntityStorage::factions() const noexcept {
    ensureStitched();
    return {stitchedFactions_.data(), stitchedFactions_.size()};
}
std::span<const AnimationStateRef> EntityStorage::animationStates() const noexcept {
    ensureStitched();
    return {stitchedAnimationStates_.data(), stitchedAnimationStates_.size()};
}
std::span<const PhysicsBodyRef> EntityStorage::physicsBodies() const noexcept {
    ensureStitched();
    return {stitchedPhysicsBodies_.data(), stitchedPhysicsBodies_.size()};
}
std::span<const NavAgentRef> EntityStorage::navAgents() const noexcept {
    ensureStitched();
    return {stitchedNavAgents_.data(), stitchedNavAgents_.size()};
}
std::span<const BoundingVolume> EntityStorage::boundingVolumes() const noexcept {
    ensureStitched();
    return {stitchedBoundingVolumes_.data(), stitchedBoundingVolumes_.size()};
}
std::span<const ComponentSet> EntityStorage::componentMasks() const noexcept {
    ensureStitched();
    return {stitchedMasks_.data(), stitchedMasks_.size()};
}

} // namespace threadmaxx::internal
