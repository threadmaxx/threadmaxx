// v1.4 — pin the v1.4 family.
//
// Verifies the current MINOR family:
//   1. MAJOR ≥ 1, MINOR ≥ 4 (compile-time).
//   2. Packed `THREADMAXX_VERSION` ≥ 10400.
//   3. `version_string()` starts with "1.4." (the v1.4.x family).
//
// Companion to `version_test.cpp` (loose v1.0 floor + packed-encoding
// self-consistency) and the relaxed `version_test_v1_2.cpp` /
// `version_test_v1_3.cpp` floor pins. All run in the standard ctest sweep.
//
// v1.4 dropped the Config::legacyCommitHash path and switched
// hashChunkContent to word-at-a-time FNV-1a (the commit-hash VALUE
// changed; external clients re-record — see
// doc/migration_v1_3_to_v1_4.md). When v1.5 ships, drop the family-string
// assertion here (mirror the v1_3 relaxation) and add version_test_v1_5.cpp.

#include "Check.hpp"

#include <threadmaxx/version.hpp>

#include <cstdio>
#include <cstring>

int main() {
    using namespace threadmaxx;

    // ---- 1. Macros at or past v1.4 -------------------------------------
    static_assert(THREADMAXX_VERSION_MAJOR >= 1,
        "library has reached the v1.0 floor");
    static_assert(THREADMAXX_VERSION_MAJOR > 1 || THREADMAXX_VERSION_MINOR >= 4,
        "library has reached the v1.4 floor");
    static_assert(THREADMAXX_VERSION >= 10400,
        "packed version has the v1.4 floor");

    // ---- 2. version_string is in the v1.4.x family ----------------------
    const char* v = version_string();
    CHECK(v != nullptr);
    CHECK(std::strncmp(v, "1.4.", 4) == 0);
    std::printf("[version_v1_4] %s (packed=%d)\n", v, THREADMAXX_VERSION);

    EXIT_WITH_RESULT();
}
