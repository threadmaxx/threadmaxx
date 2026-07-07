# Migrating from v1.3 to v1.4

v1.4 is a small, focused release with **one breaking change** (the commit-hash
value) and **one API removal** (`Config::legacyCommitHash`). No source changes
are required unless you (a) recorded reference commit hashes from a v1.3 build,
or (b) set `Config::legacyCommitHash`.

## 1. The commit hash changed value (AUDIT §1.8)

`EngineStats::commitHash` is still the deterministic per-archetype state
fingerprint it was in v1.3 — same contract ("same final per-archetype state →
same hash"), same determinism guarantees across runs, threads, and commit
paths. **Only the numeric value changed**, because the per-chunk content hash
(`hashChunkContent`) switched from byte-at-a-time FNV-1a to **word-at-a-time
FNV-1a** (8 bytes folded per multiply).

Why: the byte-at-a-time hash ran at ~0.78 GB/s. On a mutate-heavy large world
it dominated the step — a 100k-row `Transform+Velocity` chunk took ~8 ms to
hash *serially* every tick (a single chunk can't be split across workers).
Word-at-a-time runs at ~6.5 GB/s; measured whole-step time on that workload
dropped **~3.5×** (100k entities: 16.2 ms → 4.5 ms; 200k: 32.9 ms → 9.4 ms).

**What you must do:** if you persist or compare commit hashes across builds —
lockstep netcode reference streams, replay checksums, golden-hash regression
files — **re-record them against a v1.4 build.** This is the same "re-record
reference hashes" playbook the v1.2 → v1.3 migration established. If you only
use `commitHash` for live A/B divergence detection between two same-version
clients (the common case), no action is needed.

The hash remains **host-endian-dependent** for multi-byte fields — unchanged
from v1.3; do not compare raw hashes across architectures of different
endianness.

## 2. `Config::legacyCommitHash` was removed

The transitional v1.x per-command byte-mix commit-hash path was removed on
schedule (it was slated for removal "one MINOR after v1.3", enforced by a
`static_assert` that fired at this version bump). If you set
`Config::legacyCommitHash = true` (or `= false`, the default), delete the line
— the field no longer exists.

If you were still relying on the v1.x hash *values* through that flag, migrate
your recorded references to the v1.4 hash as in §1. There is no longer a way to
reproduce the pre-v1.3 byte-mix hash from the engine.

## 3. Nothing else moved

No other public API changed. Component recipe, command variants, serialization
(`WorldSnapshot` version is unchanged), render contract, tuning, and the job
system are all source- and behavior-compatible with v1.3.

- One internal note for engine contributors: adding a new command variant no
  longer requires a `hashCommandImpl` arm (that function is gone). A new
  variant needs its `applyCommandImpl` arm; any chunk it mutates is marked
  `hashDirty` and rolled up by `finalizeCommitHash` automatically.
