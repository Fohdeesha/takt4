#pragma once

// Whether this process is a child a test has started to open a real window (refused_frame_test.cpp)
// rather than one that draws nothing on a screen, which is every other run of these tests.

#include <cstdlib>
#include <string_view>

namespace takt4::tests {

inline constexpr const char* kRealWindowVariable = "TAKT4_TEST_REAL_WINDOW";

inline bool wantsRealWindow() {
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t size = 0;
    const bool set = _dupenv_s(&value, &size, kRealWindowVariable) == 0 && value != nullptr;
    std::free(value);
    return set;
#else
    return std::getenv(kRealWindowVariable) != nullptr;
#endif
}

} // namespace takt4::tests
