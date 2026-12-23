#include "ui/armed.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>

using takt4::ui::Armed;

TEST_CASE("a press that has to be meant is meant by a second one, in time and not at once",
          "[armed]") {
    Armed armed;
    CHECK_FALSE(armed.press("load A", 10.0));
    CHECK(armed.is("load A"));
    CHECK_FALSE(armed.is("load B"));
    CHECK(armed.press("load A", 12.0));
    CHECK_FALSE(armed.any()); // carried out, and nothing left to press again

    // The second click of a double-click is the same press; the one after it is another.
    CHECK_FALSE(armed.press("load A", 20.0));
    CHECK_FALSE(armed.press("load A", 20.1));
    CHECK(armed.is("load A"));
    CHECK(armed.press("load A", 22.0));
    // And so is the third of a hand that clicks three times: it was a press of its own.
    const double quick = std::chrono::duration<double>(takt4::ui::DeleteGuard::interval()).count();
    CHECK_FALSE(armed.press("load A", 24.0));
    CHECK_FALSE(armed.press("load A", 24.0 + 0.6 * quick));
    CHECK_FALSE(armed.press("load A", 24.0 + 1.2 * quick));
    CHECK(armed.press("load A", 24.0 + 2.5 * quick));

    // On another thing it is that one's first.
    CHECK_FALSE(armed.press("load A", 30.0));
    CHECK_FALSE(armed.press("load B", 32.0));
    CHECK_FALSE(armed.press("load A", 34.0));

    // Too late is a first press again, and it is let go of by itself.
    CHECK_FALSE(armed.press("load A", 50.0));
    CHECK_FALSE(armed.lapse(50.0 + Armed::kSeconds - 0.1));
    CHECK(armed.lapse(50.0 + Armed::kSeconds));
    CHECK_FALSE(armed.lapse(100.0));
    CHECK_FALSE(armed.any());
    CHECK_FALSE(armed.press("load A", 200.0));
    CHECK_FALSE(armed.press("load A", 200.0 + Armed::kSeconds + 1.0));

    // And by anything else that is done.
    armed.clear();
    CHECK_FALSE(armed.press("load A", 208.0));
}
