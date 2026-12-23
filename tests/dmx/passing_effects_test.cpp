// What a TEST, an IDENTIFY and a rule's lights being handed back leave behind them: nothing. Each
// is passing through (`DmxEngine::Running::passing`), and each used to be tested on its own — so
// what went wrong was always two of them, one over the other, in the order nobody had written down.

#include "core/dmx/dmx_engine.hpp"
#include "core/dmx/effect.hpp"
#include "core/dmx/fixture.hpp"
#include "core/dmx/liberation.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using takt4::dmx::Color;
using takt4::dmx::Curve;
using takt4::dmx::DmxEngine;
using takt4::dmx::EffectKind;
using takt4::dmx::Fixture;
using takt4::dmx::Payload;
using takt4::dmx::Role;

namespace {

int at(const DmxEngine& engine, int channel) {
    const std::span<const std::uint8_t> levels = engine.levels(0);
    REQUIRE(!levels.empty());
    return levels[static_cast<std::size_t>(channel) - 1];
}

/// The first `count` channels of the universe.
std::vector<int> first(const DmxEngine& engine, int count) {
    std::vector<int> levels;
    for (int channel = 1; channel <= count; ++channel) {
        levels.push_back(at(engine, channel));
    }
    return levels;
}

Fixture made(std::string id, std::size_t mode, std::uint16_t address) {
    Fixture fixture = takt4::dmx::fixtureFromMode(id, mode, 0, address);
    fixture.id = std::move(id);
    return fixture;
}
Fixture lamp(std::string id, std::uint16_t address = 1) {
    return made(std::move(id), 0, address); // one dimmer
}
Fixture rgbPar(std::string id, std::uint16_t address = 1) {
    return made(std::move(id), 1, address); // red, green, blue and no dimmer
}
Fixture dimmerPar(std::string id, std::uint16_t address = 1) {
    return made(std::move(id), 3, address); // a dimmer, then red, green, blue
}

Payload level(Role role, std::uint8_t value, double seconds = 0.0) {
    Payload payload;
    payload.kind = EffectKind::Level;
    payload.role = role;
    payload.level = value;
    payload.durationSeconds = static_cast<float>(seconds);
    payload.curve = Curve::Linear;
    return payload;
}

/// A flash down to dark, as a rule on the beat fires one.
Payload flash(double seconds) {
    Payload payload = level(Role::Dimmer, 255, seconds);
    payload.kind = EffectKind::Flash;
    return payload;
}

Payload coloured(Color color, double seconds = 0.0) {
    Payload payload;
    payload.kind = EffectKind::Color;
    payload.color = color;
    payload.durationSeconds = static_cast<float>(seconds);
    payload.curve = Curve::Linear;
    return payload;
}

/// The patch editor's IDENTIFY, as `FixturesController::identify` posts it: a flash back to where
/// it was on every emitter the fixture has, the dimmer last whether it has one or not.
void identify(DmxEngine& engine, double now) {
    for (const Role role :
         {Role::Red, Role::Green, Role::Blue, Role::White, Role::Amber, Role::Uv, Role::Dimmer}) {
        if (role != Role::Dimmer && !takt4::dmx::has(engine.patch().front(), role)) {
            continue;
        }
        Payload payload = level(role, 255, 3.0);
        payload.kind = EffectKind::Flash;
        payload.curve = Curve::EaseIn;
        payload.baseIsCurrent = true;
        engine.start(0b1, payload, now);
    }
}

/// Ticks a frame at a time, as the output thread does, so nothing is only right at the end.
void run(DmxEngine& engine, double from, double to) {
    for (double now = from; now < to; now += 0.02) {
        engine.tick(now);
    }
    engine.tick(to);
}

auto only(std::string who) {
    return [who = std::move(who)](std::string_view id) { return id == who; };
}

} // namespace

TEST_CASE("a TEST lets go of its channel whatever is muted while it holds it",
          "[dmx][engine][passing]") {
    // The hold went into the engine under the name of whatever rule had fired last, so muting that
    // rule dropped the hold with the rule's effects — and a laser zone's arm stayed up for good.
    DmxEngine engine;
    engine.setPatch({lamp("lamp", 100), takt4::dmx::liberation::zone("laser", 0, 1)});
    engine.start(0b01, flash(0.2), 0.0, "flash");
    engine.holdChannel(0, 1, 255, 3.0, 0.1);
    REQUIRE(at(engine, 1) == 255);

    SECTION("the rule that fired last") {
        engine.release(only("flash"), 1.0);
    }
    SECTION("every rule, as a show loaded lets go of the last one's") {
        engine.release([](std::string_view) { return true; }, 1.0);
    }
    SECTION("the rule that fired last, on its fixtures") {
        engine.releaseOn([](std::string_view, std::size_t) { return true; }, 1.0);
    }
    SECTION("nothing") {}
    run(engine, 1.0, 2.9);
    CHECK(at(engine, 1) == 255); // still under test: the mute was not about it
    run(engine, 2.9, 9.0);
    CHECK(at(engine, 1) == 0);
    CHECK(engine.running() == 0);
}

TEST_CASE("IDENTIFY and TEST put a lamp back where it was, in any order and however often",
          "[dmx][engine][passing]") {
    // A second press took the level the first was passing through for where the lamp had been:
    // pressed again after a second, a dark lamp was left at 228 of 255 until something drove it.
    struct Case {
        std::string name;
        Fixture fixture;
    };
    for (const Case& one : {Case{"a dimmer", lamp("a")}, Case{"a dimmer and RGB", dimmerPar("a")},
                            Case{"RGB with no dimmer", rgbPar("a")}}) {
        for (const bool lit : {false, true}) {
            for (const double gap : {0.3, 1.0, 2.0, 2.9}) {
                INFO(one.name << (lit ? ", lit" : ", dark") << ", pressed again after " << gap
                              << " s");
                const int count = static_cast<int>(one.fixture.channels.size());
                const auto fresh = [&] {
                    DmxEngine engine;
                    engine.setPatch({one.fixture});
                    if (lit) {
                        engine.start(0b1, coloured({200, 40, 0}), 0.0, "colour");
                        engine.start(0b1, level(Role::Dimmer, 180), 0.0, "dimmer");
                    }
                    return engine;
                };
                const std::vector<int> before = first(fresh(), count);
                {
                    INFO("IDENTIFY, then IDENTIFY");
                    DmxEngine engine = fresh();
                    identify(engine, 1.0);
                    run(engine, 1.0, 1.0 + gap);
                    identify(engine, 1.0 + gap);
                    run(engine, 1.0 + gap, 9.0);
                    CHECK(first(engine, count) == before);
                }
                {
                    INFO("IDENTIFY, then TEST on its first channel, then IDENTIFY");
                    DmxEngine engine = fresh();
                    identify(engine, 1.0);
                    run(engine, 1.0, 1.0 + gap);
                    engine.holdChannel(0, 1, 90, 3.0, 1.0 + gap);
                    run(engine, 1.0 + gap, 1.5 + gap);
                    identify(engine, 1.5 + gap);
                    run(engine, 1.5 + gap, 12.0);
                    CHECK(first(engine, count) == before);
                }
                {
                    INFO("TEST, then IDENTIFY, then TEST");
                    DmxEngine engine = fresh();
                    engine.holdChannel(0, 1, 90, 3.0, 1.0);
                    run(engine, 1.0, 1.0 + gap);
                    identify(engine, 1.0 + gap);
                    run(engine, 1.0 + gap, 1.5 + gap);
                    engine.holdChannel(0, 1, 255, 3.0, 1.5 + gap);
                    run(engine, 1.5 + gap, 12.0);
                    CHECK(first(engine, count) == before);
                }
            }
        }
    }
}

TEST_CASE("PANIC or STOP part way through an IDENTIFY leaves the lamp where it was",
          "[dmx][engine][passing]") {
    const Fixture fixture = GENERATE(lamp("a"), dimmerPar("a"), rgbPar("a"));
    INFO(fixture.channels.size() << " channels");
    DmxEngine engine;
    engine.setPatch({fixture});
    const int count = static_cast<int>(fixture.channels.size());
    const std::vector<int> dark(static_cast<std::size_t>(count), 0);
    identify(engine, 0.0);
    run(engine, 0.0, 1.0);
    REQUIRE(first(engine, count) != dark);
    engine.cancelAll();
    CHECK(first(engine, count) == dark);
    CHECK(engine.running() == 0);
}

TEST_CASE("PANIC during a TEST on a par with no dimmer freezes the colour the rules gave it",
          "[dmx][engine][passing]") {
    DmxEngine engine;
    engine.setPatch({rgbPar("a")});
    engine.start(0b1, coloured({0, 0, 255}), 0.0, "blue");
    engine.holdChannel(0, 1, 255, 3.0, 0.5);
    engine.start(0b1, coloured({255, 255, 255}), 1.0, "white");
    engine.tick(1.0);
    engine.cancelAll();
    CHECK(first(engine, 3) == std::vector<int>{255, 255, 255});
}

TEST_CASE("IDENTIFY leaves a lamp its rule's, so muting the rule still gives it back",
          "[dmx][engine][passing]") {
    const Fixture fixture = GENERATE(lamp("a"), dimmerPar("a"), rgbPar("a"));
    INFO(fixture.channels.size() << " channels");
    DmxEngine engine;
    engine.setPatch({fixture});
    const int count = static_cast<int>(fixture.channels.size());
    const std::vector<int> parked = first(engine, count);

    SECTION("a fade to full, muted after it") {
        engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
        identify(engine, 1.0);
        run(engine, 1.0, 5.0);
        REQUIRE(at(engine, 1) == 255);
        engine.release(only("full"), 5.0);
        run(engine, 5.0, 6.0);
        CHECK(first(engine, count) == parked);
    }
    SECTION("a fade to full, muted during it") {
        engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
        identify(engine, 1.0);
        run(engine, 1.0, 2.0);
        engine.release(only("full"), 2.0);
        run(engine, 2.0, 9.0);
        CHECK(first(engine, count) == parked);
    }
    SECTION("a flash that rests at dark, and a colour after the mute") {
        engine.start(0b1, flash(0.3), 0.0, "flash");
        run(engine, 0.0, 1.0);
        identify(engine, 1.0);
        run(engine, 1.0, 5.0);
        engine.release(only("flash"), 5.0);
        run(engine, 5.0, 6.0);
        engine.start(0b1, coloured({255, 0, 0}), 6.0, "red");
        engine.start(0b1, level(Role::Dimmer, 255), 6.0, "up");
        run(engine, 6.0, 6.1);
        if (takt4::dmx::has(fixture, Role::Red)) {
            CHECK(at(engine, count - 2) == 255);
        }
    }
}

TEST_CASE(
    "a red rule lights a par with no dimmer after a flash rule on it was identified and muted",
    "[dmx][engine][passing]") {
    // With no dimmer rule to help it: the intensity was left at the flash's dark, owned by nobody.
    DmxEngine engine;
    engine.setPatch({rgbPar("a")});
    engine.start(0b1, flash(0.3), 0.0, "flash");
    run(engine, 0.0, 1.0);
    identify(engine, 1.0);
    run(engine, 1.0, 5.0);
    engine.release(only("flash"), 5.0);
    run(engine, 5.0, 6.0);
    engine.start(0b1, coloured({255, 0, 0}), 6.0, "red");
    CHECK(first(engine, 3) == std::vector<int>{255, 0, 0});
}

TEST_CASE("a dimmer rule that fires while the last one's light is going out lights the par",
          "[dmx][engine][passing]") {
    // The white the last rule gave a par with no dimmer went on fading to nothing under the new
    // rule: the par at 0 while the rule held it at full, until it next fired.
    const double after = GENERATE(0.0, 0.05, 0.2, 0.4, 0.49);
    INFO(after << " s after the mute");
    DmxEngine engine;
    engine.setPatch({rgbPar("a")});
    SECTION("a level after a level") {
        engine.start(0b1, level(Role::Dimmer, 255), 0.0, "verse");
        engine.tick(1.0);
        engine.release(only("verse"), 1.0);
        run(engine, 1.0, 1.0 + after);
        engine.start(0b1, level(Role::Dimmer, 255), 1.0 + after, "chorus");
        run(engine, 1.0 + after, 3.0);
        CHECK(first(engine, 3) == std::vector<int>{255, 255, 255});
        // And it is the new rule's to give back.
        engine.release(only("chorus"), 3.0);
        run(engine, 3.0, 4.0);
        CHECK(first(engine, 3) == std::vector<int>{0, 0, 0});
    }
    SECTION("the same rule, muted and unmuted, after a flash that rests at dark") {
        engine.start(0b1, flash(0.3), 0.0, "flash");
        run(engine, 0.0, 1.0);
        engine.release(only("flash"), 1.0);
        run(engine, 1.0, 1.0 + after);
        engine.start(0b1, flash(0.5), 1.0 + after, "flash");
        CHECK(first(engine, 3) == std::vector<int>{255, 255, 255});
        engine.tick(1.0 + after + 0.1);
        CHECK(at(engine, 1) > 150); // decaying, and not cut off by the old release
        run(engine, 1.0 + after + 0.1, 4.0);
        CHECK(first(engine, 3) == std::vector<int>{0, 0, 0});
    }
    SECTION("after a colour rule's light, part way out") {
        engine.start(0b1, coloured({255, 0, 0}), 0.0, "red");
        engine.release(only("red"), 1.0);
        run(engine, 1.0, 1.0 + after);
        engine.start(0b1, level(Role::Dimmer, 255), 1.0 + after, "full");
        run(engine, 1.0 + after, 3.0);
        CHECK(first(engine, 3) == std::vector<int>{255, 255, 255});
    }
    SECTION("a fade up carries on from what the par is showing") {
        engine.start(0b1, level(Role::Dimmer, 255), 0.0, "verse");
        engine.release(only("verse"), 1.0);
        run(engine, 1.0, 1.0 + after);
        const int showing = at(engine, 1);
        engine.start(0b1, level(Role::Dimmer, 255, 2.0), 1.0 + after, "chorus");
        CHECK(at(engine, 1) == showing);
        run(engine, 1.0 + after, 4.0);
        CHECK(at(engine, 1) == 255);
    }
    SECTION("over an IDENTIFY") {
        identify(engine, 1.0);
        run(engine, 1.0, 1.0 + after);
        engine.start(0b1, level(Role::Dimmer, 255), 1.0 + after, "full");
        run(engine, 1.0 + after, 6.0);
        CHECK(first(engine, 3) == std::vector<int>{255, 255, 255});
    }
}

TEST_CASE("a flash on a par whose colour a rule is fading out is shown in that colour",
          "[dmx][engine][passing]") {
    // The other side of it: a colour a rule is taking to black is still that rule's colour.
    DmxEngine engine;
    engine.setPatch({rgbPar("a")});
    engine.start(0b1, coloured({255, 0, 0}), 0.0, "red");
    engine.start(0b1, coloured({0, 0, 0}, 8.0), 1.0, "out");
    engine.tick(3.0);
    engine.start(0b1, flash(0.5), 3.0, "flash");
    CHECK(at(engine, 1) > 150);
    CHECK(at(engine, 2) == 0);
    CHECK(at(engine, 3) == 0);
}

TEST_CASE("a light part way back to parked gets there, whatever is pressed on the way",
          "[dmx][engine][passing]") {
    // Cut short by a TEST a fifth of a second after the mute, a lamp was left at 180 for good: the
    // test put back the level the fade had been passing through.
    const Fixture fixture = GENERATE(lamp("a"), dimmerPar("a"), rgbPar("a"));
    INFO(fixture.channels.size() << " channels");
    DmxEngine engine;
    engine.setPatch({fixture});
    const int count = static_cast<int>(fixture.channels.size());
    const std::vector<int> parked = first(engine, count);
    engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
    engine.release(only("full"), 1.0);
    run(engine, 1.0, 1.2);
    REQUIRE(first(engine, count) != parked);
    SECTION("TEST") {
        engine.holdChannel(0, 1, 200, 3.0, 1.2);
    }
    SECTION("IDENTIFY") {
        identify(engine, 1.2);
    }
    SECTION("PANIC") {
        engine.cancelAll();
        CHECK(first(engine, count) == parked);
    }
    run(engine, 1.2, 9.0);
    CHECK(first(engine, count) == parked);
}

TEST_CASE("STOP part way through a head going back to its middle leaves it there",
          "[dmx][engine][passing]") {
    // The blackout does not reach a pan, so what it cut short stayed where it was.
    DmxEngine engine;
    engine.setPatch({made("head", 6, 1)}); // 16-bit: pan and its fine byte first
    engine.start(0b1, level(Role::Pan, 255), 0.0, "pan");
    REQUIRE(at(engine, 1) == 255);
    engine.release(only("pan"), 1.0);
    run(engine, 1.0, 1.2);
    REQUIRE(at(engine, 1) != 128);
    engine.blackout();
    CHECK(at(engine, 1) == 128);
}

TEST_CASE("a TEST or IDENTIFY during a rule's fade leaves the lamp at the end of the fade",
          "[dmx][engine][passing]") {
    // Two seconds into a fade out of eight, the lamp came back at 191 and stayed there.
    DmxEngine engine;
    engine.setPatch({lamp("a")});
    engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
    engine.start(0b1, level(Role::Dimmer, 0, 8.0), 1.0, "out");
    run(engine, 1.0, 3.0);
    REQUIRE(at(engine, 1) > 150);
    SECTION("TEST") {
        engine.holdChannel(0, 1, 40, 3.0, 3.0);
    }
    SECTION("IDENTIFY") {
        identify(engine, 3.0);
    }
    run(engine, 3.0, 12.0);
    CHECK(at(engine, 1) == 0);
}

TEST_CASE("a TEST during a pulse, a strobe or a hue sweep puts back what it would have ended on",
          "[dmx][engine][passing]") {
    DmxEngine engine;
    engine.setPatch({dimmerPar("a")});
    SECTION("a pulse, on its low end") {
        Payload pulse = level(Role::Dimmer, 255, 4.0);
        pulse.kind = EffectKind::Pulse;
        pulse.base = 30;
        engine.start(0b1, pulse, 0.0, "pulse");
        run(engine, 0.0, 2.0);
        engine.holdChannel(0, 1, 90, 3.0, 2.0);
        run(engine, 2.0, 6.0);
        CHECK(at(engine, 1) == 30);
    }
    SECTION("a sweep from red to blue") {
        Payload sweep = coloured({255, 0, 0}, 4.0);
        sweep.kind = EffectKind::HueSweep;
        sweep.hueFrom = 0.0f;
        sweep.hueTo = 240.0f;
        engine.start(0b1, sweep, 0.0, "sweep");
        run(engine, 0.0, 1.0);
        engine.holdChannel(0, 2, 90, 3.0, 1.0); // red
        run(engine, 1.0, 6.0);
        CHECK(first(engine, 4) == std::vector<int>{0, 0, 0, 255});
    }
}

TEST_CASE("another show's fixture at the same address starts at its own parked level",
          "[dmx][engine][passing]") {
    // A show built separately has fixtures of its own at the same places. Loaded, the last show's
    // lights began to fade out and the patch arrived before they had: the fade went with the old
    // fixtures and the level stayed, on a lamp nothing in the new show had lit.
    const std::size_t mode = GENERATE(std::size_t{0}, std::size_t{1}, std::size_t{3});
    INFO("mode " << mode);
    DmxEngine engine;
    engine.setPatch({made("old", mode, 1)});
    const int count = static_cast<int>(engine.patch().front().channels.size());
    const std::vector<int> parked = first(engine, count);
    engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
    SECTION("let go of first, as a show loaded lets go of the last one's") {
        engine.release([](std::string_view) { return true; }, 1.0);
        engine.setPatch({made("new", mode, 1)});
    }
    SECTION("the patch alone") {
        engine.setPatch({made("new", mode, 1)});
    }
    run(engine, 1.0, 3.0);
    CHECK(first(engine, count) == parked);
}

TEST_CASE("a fixture edited while its light is going back goes to where it is parked now",
          "[dmx][engine][passing]") {
    DmxEngine engine;
    engine.setPatch({lamp("a")});
    engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
    engine.release(only("full"), 1.0);
    run(engine, 1.0, 1.2);
    Fixture edited = lamp("a");
    SECTION("its parked level") {
        edited.parked = {60};
        engine.setPatch({edited});
        run(engine, 1.2, 3.0);
        CHECK(at(engine, 1) == 60);
    }
    SECTION("its name") {
        edited.name = "renamed";
        engine.setPatch({edited});
        run(engine, 1.2, 3.0);
        CHECK(at(engine, 1) == 0);
    }
    SECTION("its address") {
        edited.address = 7;
        engine.setPatch({edited});
        run(engine, 1.2, 3.0);
        CHECK(at(engine, 1) == 0);
        CHECK(at(engine, 7) == 0);
    }
}

TEST_CASE("colours parked up come back after a blackout and after a STOP and START",
          "[dmx][engine][passing]") {
    // Parked white so that a dimmer rule alone lights it. A STOP or a Blackout zeroed the colours,
    // nothing put them back, and the rule then sent full on the dimmer to a lamp with no colour.
    Fixture par = dimmerPar("a");
    par.parked = {0, 255, 200, 100};
    DmxEngine engine;
    engine.setPatch({par});
    const std::vector<int> lit{255, 255, 200, 100};
    engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
    REQUIRE(first(engine, 4) == lit);

    SECTION("STOP is dark on every channel, and START puts the colours back") {
        engine.blackout();
        CHECK(first(engine, 4) == std::vector<int>{0, 0, 0, 0});
        engine.parkUnowned();
        CHECK(first(engine, 4) == std::vector<int>{0, 255, 200, 100});
        engine.start(0b1, level(Role::Dimmer, 255), 2.0, "full");
        CHECK(first(engine, 4) == lit);
    }
    SECTION("a Blackout rule, at once") {
        Payload out;
        out.kind = EffectKind::Blackout;
        engine.start(0b1, out, 1.0, "blackout");
        CHECK(at(engine, 1) == 0);
        engine.start(0b1, level(Role::Dimmer, 255), 2.0, "full");
        CHECK(first(engine, 4) == lit);
    }
    SECTION("a Blackout rule over two seconds keeps the colour on its way down") {
        engine.start(0b1, coloured({0, 0, 255}), 0.5, "blue");
        Payload out;
        out.kind = EffectKind::Blackout;
        out.durationSeconds = 2.0f;
        engine.start(0b1, out, 1.0, "blackout");
        for (double now = 1.0; now < 2.95; now += 0.05) {
            engine.tick(now);
            CHECK(first(engine, 4) == std::vector<int>{at(engine, 1), 0, 0, 255});
        }
        engine.tick(3.0);
        CHECK(first(engine, 4) == std::vector<int>{0, 255, 200, 100});
    }
}

TEST_CASE("START parks what no rule holds and leaves what one does", "[dmx][engine][passing]") {
    SECTION("a par with no dimmer, parked in a colour") {
        Fixture par = rgbPar("a");
        par.parked = {10, 20, 30};
        DmxEngine engine;
        engine.setPatch({par});
        engine.start(0b1, coloured({255, 0, 0}), 0.0, "red");
        engine.blackout();
        REQUIRE(first(engine, 3) == std::vector<int>{0, 0, 0});
        engine.parkUnowned();
        CHECK(first(engine, 3) == std::vector<int>{10, 20, 30});
    }
    SECTION("a rule's look, and a TEST under way") {
        DmxEngine engine;
        engine.setPatch({dimmerPar("a"), lamp("b", 10), lamp("c", 11)});
        engine.start(0b01, level(Role::Dimmer, 180), 0.0, "mine");
        engine.start(0b100, level(Role::Dimmer, 70), 0.0); // by hand, and so nobody's
        engine.holdChannel(0, 10, 99, 3.0, 0.0);
        engine.tick(0.0);
        engine.parkUnowned();
        CHECK(at(engine, 1) == 180);
        CHECK(at(engine, 10) == 99);
        CHECK(at(engine, 11) == 0);
        run(engine, 0.0, 4.0);
        CHECK(at(engine, 10) == 0);
    }
}

TEST_CASE("how far a head may move holds every effect aimed at it", "[dmx][engine][passing]") {
    // The window is what keeps a beam off the audience, and it held movements only: a level of 255
    // on pan sent the head to the end of its travel.
    Fixture head = made("head", 6, 1); // 16-bit pan at 1-2, tilt at 3-4
    head.panMin = 0.2;
    head.panMax = 0.6;
    head.tiltMin = 0.7; // set the wrong way round, which the editor allows
    head.tiltMax = 0.3;
    DmxEngine engine;
    engine.setPatch({head});
    const auto pan = [&] { return (at(engine, 1) * 256 + at(engine, 2)) / 65535.0; };
    const auto tilt = [&] { return (at(engine, 3) * 256 + at(engine, 4)) / 65535.0; };
    const auto near = [](double value, double wanted) { return std::abs(value - wanted) < 0.001; };

    SECTION("a level past either end stops at the edge") {
        engine.start(0b1, level(Role::Pan, 255), 0.0, "a");
        CHECK(near(pan(), 0.6));
        engine.start(0b1, level(Role::Pan, 0), 0.0, "a");
        CHECK(near(pan(), 0.2));
        engine.start(0b1, level(Role::Tilt, 255), 0.0, "a");
        CHECK(near(tilt(), 0.7));
        engine.start(0b1, level(Role::Tilt, 0), 0.0, "a");
        CHECK(near(tilt(), 0.3));
    }
    SECTION("one inside is left as it is, not stretched to fit") {
        engine.start(0b1, level(Role::Pan, 102), 0.0, "a"); // 0.4
        CHECK(near(pan(), 0.4));
    }
    SECTION("a flash, a pulse and a strobe, all the way through") {
        for (const EffectKind kind : {EffectKind::Flash, EffectKind::Pulse, EffectKind::Strobe}) {
            Payload payload = level(Role::Pan, 255, 1.0);
            payload.kind = kind;
            payload.base = 0;
            payload.cycles = 3.0f;
            engine.start(0b1, payload, 0.0, "a");
            for (double now = 0.0; now <= 1.2; now += 0.01) {
                engine.tick(now);
                CHECK(pan() > 0.199);
                CHECK(pan() < 0.601);
            }
        }
    }
    SECTION("a window tightened under a running fade") {
        engine.start(0b1, level(Role::Pan, 255, 2.0), 0.0, "a");
        engine.tick(0.5);
        head.panMax = 0.52;
        engine.setPatch({head});
        run(engine, 0.5, 3.0);
        CHECK(near(pan(), 0.52));
    }
    SECTION("muted, it goes back to where it is parked, inside the window or not") {
        head.panMin = 0.55;
        engine.setPatch({head});
        engine.start(0b1, level(Role::Pan, 255), 0.0, "a");
        engine.release(only("a"), 1.0);
        run(engine, 1.0, 2.0);
        CHECK(at(engine, 1) == 128);
    }
}

TEST_CASE("a dimmer's white under another rule's colour goes out with the dimmer",
          "[dmx][engine][passing]") {
    // One colour chosen on a par a dimmer had lit white left the other two nobody's: lit, and with
    // nothing that would ever put them out.
    DmxEngine engine;
    engine.setPatch({rgbPar("a")});
    engine.start(0b1, level(Role::Dimmer, 255), 0.0, "full");
    REQUIRE(first(engine, 3) == std::vector<int>{255, 255, 255});
    engine.start(0b1, level(Role::Red, 128), 1.0, "red");
    REQUIRE(first(engine, 3) == std::vector<int>{128, 255, 255});
    SECTION("the dimmer rule muted, and then the other") {
        engine.release(only("full"), 2.0);
        run(engine, 2.0, 4.0);
        CHECK(first(engine, 3) == std::vector<int>{128, 0, 0});
        engine.release(only("red"), 4.0);
        run(engine, 4.0, 6.0);
        CHECK(first(engine, 3) == std::vector<int>{0, 0, 0});
    }
    SECTION("the other way round") {
        engine.release(only("red"), 2.0);
        run(engine, 2.0, 4.0);
        engine.release(only("full"), 4.0);
        run(engine, 4.0, 6.0);
        CHECK(first(engine, 3) == std::vector<int>{0, 0, 0});
    }
    SECTION("both at once") {
        engine.release([](std::string_view) { return true; }, 2.0);
        run(engine, 2.0, 4.0);
        CHECK(first(engine, 3) == std::vector<int>{0, 0, 0});
    }
}

TEST_CASE("a parked colour edited on a par with no dimmer shows at once",
          "[dmx][engine][passing]") {
    // Its colour is kept apart from its channels, and was carried across the edit: nothing changed
    // on the lamp until a STOP and a START.
    Fixture par = rgbPar("a");
    par.parked = {10, 20, 30};
    Fixture edited = par;
    edited.parked = {40, 50, 60};
    const std::vector<int> now{40, 50, 60};
    DmxEngine engine;
    engine.setPatch({par});
    REQUIRE(first(engine, 3) == std::vector<int>{10, 20, 30});
    SECTION("with nothing on it") {
        engine.setPatch({edited});
        engine.tick(1.0);
        CHECK(first(engine, 3) == now);
    }
    SECTION("under a rule's colour, once that is let go of") {
        engine.start(0b1, coloured({255, 0, 0}), 0.0, "red");
        engine.setPatch({edited});
        engine.tick(1.0);
        CHECK(first(engine, 3) == std::vector<int>{255, 0, 0});
        engine.release(only("red"), 1.0);
        run(engine, 1.0, 3.0);
        CHECK(first(engine, 3) == now);
    }
    SECTION("while a rule's colour is on its way back") {
        engine.start(0b1, coloured({255, 0, 0}), 0.0, "red");
        engine.release(only("red"), 1.0);
        run(engine, 1.0, 1.2);
        engine.setPatch({edited});
        run(engine, 1.2, 3.0);
        CHECK(first(engine, 3) == now);
    }
    SECTION("at a rule's brightness, which stays the rule's") {
        engine.start(0b1, level(Role::Dimmer, 128), 0.0, "half");
        engine.setPatch({edited});
        engine.tick(1.0);
        CHECK(first(engine, 3) == std::vector<int>{20, 25, 30});
    }
}

TEST_CASE("a TEST of a head's pan while it is on its way leaves it where it was going",
          "[dmx][engine][passing]") {
    // It put the pan back where the TEST had caught it, half way there, and stopped the tilt with
    // it: a head left pointing between two positions until something moved it again.
    DmxEngine engine;
    engine.setPatch({made("head", 6, 1), lamp("b", 40)}); // pan 1 and 2, tilt 3 and 4
    Payload move;
    move.kind = EffectKind::Position;
    move.pan = 1.0f;
    move.tilt = 1.0f;
    move.durationSeconds = 4.0f;
    move.curve = Curve::Linear;
    SECTION("a move to a position") {
        engine.start(0b1, move, 0.0, "aim");
        run(engine, 0.0, 1.0);
        const int panned = at(engine, 1);
        const int tilted = at(engine, 3);
        REQUIRE(panned > 130);
        REQUIRE(panned < 200);
        engine.holdChannel(0, 1, 10, 1.0, 1.0);
        run(engine, 1.0, 1.5);
        CHECK(at(engine, 1) == 10);
        CHECK(at(engine, 3) > tilted); // still on its way
        SECTION("left alone") {}
        SECTION("with the patch edited meanwhile") {
            engine.setPatch({made("head", 6, 1), lamp("b", 41)});
        }
        run(engine, 1.5, 6.0);
        CHECK(at(engine, 1) == 255);
        CHECK(at(engine, 3) == 255);
    }
    SECTION("a move whose pan another rule takes, which keeps it through an edit of the patch") {
        engine.start(0b1, move, 0.0, "aim");
        run(engine, 0.0, 1.0);
        engine.start(0b1, level(Role::Pan, 40), 1.0, "pan");
        run(engine, 1.0, 1.5);
        engine.setPatch({made("head", 6, 1), lamp("b", 41)});
        run(engine, 1.5, 6.0);
        CHECK(at(engine, 1) == 40);
        CHECK(at(engine, 3) == 255);
    }
    SECTION("a circle") {
        move.kind = EffectKind::Path;
        move.shape = takt4::dmx::PathShape::Circle;
        move.size = 1.0f;
        move.cycles = 1.0f;
        DmxEngine alone;
        alone.setPatch(engine.patch());
        alone.start(0b1, move, 0.0, "round");
        run(alone, 0.0, 6.0);
        engine.start(0b1, move, 0.0, "round");
        run(engine, 0.0, 1.0);
        engine.holdChannel(0, 1, 10, 1.0, 1.0);
        run(engine, 1.0, 6.0);
        CHECK(at(engine, 1) == at(alone, 1));
        CHECK(at(engine, 3) == at(alone, 3));
    }
    SECTION("a square, whenever it was started") {
        // Its end was worked out as (start + length) - start, which now and then comes a hair short
        // of the length: another corner, the far end of the tilt. As it does at these starts.
        move.kind = EffectKind::Path;
        move.shape = takt4::dmx::PathShape::Square;
        move.size = 1.0f;
        move.cycles = 1.0f;
        move.durationSeconds = 0.7f;
        int wrong = 0;
        for (const int ms : {27301, 27306, 27313, 27318, 27325}) {
            const double start = 100.0 + ms * 0.001;
            DmxEngine one;
            one.setPatch(engine.patch());
            one.start(0b1, move, start, "round");
            one.tick(start + 0.1);
            one.holdChannel(0, 3, 10, 0.1, start + 0.1);
            run(one, start + 0.1, start + 1.0);
            DmxEngine alone;
            alone.setPatch(engine.patch());
            alone.start(0b1, move, start, "round");
            alone.tick(start + 0.1);
            alone.tick(start + 1.0);
            wrong += at(one, 3) == at(alone, 3) ? 0 : 1;
        }
        CHECK(wrong == 0);
    }
}
