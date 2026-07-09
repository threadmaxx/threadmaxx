# Compatibility matrix

AUDIT §10.4 flagged that each sibling library carries its own semver
(`include/threadmaxx_<name>/version.hpp`) but nothing recorded which
combinations are tested together. This file is that record.

## How compatibility is actually guaranteed

The siblings live **in this repository and build from one tree**: every CI run
(release + ctest, `-Werror`, ASAN/UBSAN, TSAN) compiles the core and all
enabled siblings at the same commit and runs their test suites together.
"Tested together" therefore means **same git commit**, and the matrix below is
simply the version set at each core release tag.

There is deliberately no cross-version support claim: mixing a sibling built
from commit A with a core built from commit B is unsupported. If you vendor
the libraries separately, pin them all to the same tag.

## Tested-together sets

| Core (`threadmaxx`) | All siblings¹ | Notes |
|---|---|---|
| 1.4.0 | 1.0.0 | Commit-hash contract changed (word-at-a-time FNV; `legacyCommitHash` removed). See `doc/migration_v1_3_to_v1_4.md`. |
| 1.3.0 | 1.0.0 | Per-archetype commit-hash rollup introduced. |
| 1.2.0 | 1.0.0 | |

¹ animation, assets, audio, editor, input, migration, navmesh, network,
physics, reflect, simd, studio, ui — all currently version `1.0.0`. When a
sibling's version moves independently, give it its own column here.

## Maintenance

- When bumping the core version (the three-artifact dance in CLAUDE.md), add
  a row here in the same commit.
- When bumping a sibling's version, update the footnote (or split the column)
  in the same commit.
- A sibling whose engine-facing bridge depends on a core feature introduced in
  version X should also add `static_assert(THREADMAXX_VERSION >= X, ...)` in
  its bridge TU so a stale-core mismatch fails at compile time rather than at
  runtime.
