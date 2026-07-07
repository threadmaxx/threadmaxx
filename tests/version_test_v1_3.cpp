// v1.3 — pin the v1.3 floor.
//
// Verifies the v1.3 floor:
//   1. MAJOR ≥ 1, MINOR ≥ 3 (compile-time).
//   2. Packed `THREADMAXX_VERSION` ≥ 10300.
//
// History: written for v1.3.0 as a tight v1.3.x FAMILY pin (it also
// asserted `version_string()` started with "1.3."). The family check
// was relaxed to a floor pin when v1.4.0 shipped so the test stays true
// as the floor rolls forward — mirroring the v1_2 relaxation. The
// current MINOR's tight family check lives in `version_test_v1_4.cpp`.
//
// Companion to `version_test.cpp` (loose v1.0 floor + packed-encoding
// self-consistency) and `version_test_v1_2.cpp` (relaxed v1.2 floor).

#include "Check.hpp"

#include <threadmaxx/version.hpp>

#include <cstdio>

int main() {
    using namespace threadmaxx;

    // ---- 1. Macros at or past v1.3 -------------------------------------
    static_assert(THREADMAXX_VERSION_MAJOR >= 1,
        "library has reached the v1.0 floor");
    static_assert(THREADMAXX_VERSION_MAJOR > 1 || THREADMAXX_VERSION_MINOR >= 3,
        "library has reached the v1.3 floor");
    static_assert(THREADMAXX_VERSION >= 10300,
        "packed version has the v1.3 floor");

    const char* v = version_string();
    CHECK(v != nullptr);
    std::printf("[version_v1_3_floor] %s (packed=%d)\n", v, THREADMAXX_VERSION);

    EXIT_WITH_RESULT();
}
