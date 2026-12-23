#include "core/dmx/color.hpp"
#include "core/dmx/dmx_engine.hpp"
#include "core/dmx/effect.hpp"
#include "core/dmx/fixture.hpp"
#include "core/dmx/liberation.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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

/// Channel `channel` of universe `universe`, 1-based as the patch spells it.
std::uint8_t at(const DmxEngine& engine, takt4::dmx::PortAddress universe, int channel) {
    const std::span<const std::uint8_t> levels = engine.levels(universe);
    REQUIRE(!levels.empty());
    return levels[static_cast<std::size_t>(channel) - 1];
}

Fixture rgb(std::string name, std::uint16_t address) {
    return takt4::dmx::fixtureFromMode(name, 1, 0, address); // RGB (3ch)
}

Fixture rgbw(std::string name, std::uint16_t address) {
    return takt4::dmx::fixtureFromMode(name, 2, 0, address); // RGBW (4ch)
}

Fixture head16(std::string name, std::uint16_t address) {
    return takt4::dmx::fixtureFromMode(name, 6, 0, address); // moving head 16-bit (12ch)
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

} // namespace

TEST_CASE("a patch lays its parked levels into the universe", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});

    // The shutter is open and the movement is at full speed, so the first rule that touches
    // the dimmer produces light. Channel 7 is Strobe in the 16-bit head map.
    CHECK(at(engine, 0, 7) == 255);
    CHECK(at(engine, 0, 6) == 0);   // dimmer, down
    CHECK(at(engine, 0, 1) == 128); // pan, centred

    SECTION("a universe nothing is patched to has no frame at all") {
        CHECK(engine.levels(9).empty());
        CHECK(engine.revision(9) == 0);
    }
}

TEST_CASE("a level lands at once with no duration, and ramps with one", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("dim", 0, 0, 5)}); // dimmer (1ch)

    SECTION("no duration is a snap, in the same round the rule fired") {
        engine.start(0b1, level(Role::Dimmer, 200), 10.0);
        CHECK(at(engine, 0, 5) == 200);
    }

    SECTION("a duration is a fade, and it holds where it lands") {
        engine.start(0b1, level(Role::Dimmer, 255, 2.0), 10.0);
        CHECK(at(engine, 0, 5) == 0);
        engine.tick(11.0);
        CHECK(at(engine, 0, 5) == 128); // half way, linear
        engine.tick(12.0);
        CHECK(at(engine, 0, 5) == 255);

        // The effect is finished and dropped, and the level *stays*. A lighting level is a
        // state: a fade that undid itself when it ended would flicker back on every rule.
        CHECK(engine.running() == 0);
        engine.tick(20.0);
        CHECK(at(engine, 0, 5) == 255);
    }

    SECTION("a fade out starts from wherever the channel actually is") {
        engine.start(0b1, level(Role::Dimmer, 100), 10.0);
        engine.start(0b1, level(Role::Dimmer, 0, 2.0), 10.0);
        engine.tick(11.0);
        CHECK(at(engine, 0, 5) == 50);
    }

    SECTION("a curve shapes the ramp without changing where it starts or ends") {
        Payload payload = level(Role::Dimmer, 255, 2.0);
        payload.curve = Curve::EaseOut;
        engine.start(0b1, payload, 10.0);
        engine.tick(11.0);
        // Ease-out is past half way at half time; linear would be exactly 128.
        CHECK(at(engine, 0, 5) > 150);
        engine.tick(12.0);
        CHECK(at(engine, 0, 5) == 255);
    }
}

TEST_CASE("the last effect to touch a channel wins it", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("dim", 0, 0, 1)});

    engine.start(0b1, level(Role::Dimmer, 255, 10.0), 0.0);
    engine.tick(5.0);
    CHECK(at(engine, 0, 1) == 128); // half way up
    CHECK(engine.running() == 1);

    // A second fade on the same channel takes it over, and the first is left with nothing to
    // drive and is dropped rather than fighting.
    engine.start(0b1, level(Role::Dimmer, 0, 2.0), 5.0);
    CHECK(engine.running() == 1);
    engine.tick(6.0);
    // Half way through the *second* fade, starting from wherever the first had got to.
    CHECK(at(engine, 0, 1) == 64);

    SECTION("an effect on a different channel is left alone") {
        engine.setPatch({rgb("par", 1)});
        engine.start(0b1, level(Role::Red, 255, 10.0), 0.0);
        engine.start(0b1, level(Role::Green, 255, 10.0), 0.0);
        CHECK(engine.running() == 2);
    }
}

TEST_CASE("a color is written to the channels the fixture actually has", "[dmx][engine]") {
    Payload payload;
    payload.kind = EffectKind::Color;
    payload.color = Color{255, 32, 64};

    SECTION("a plain RGB par takes all three") {
        DmxEngine engine;
        engine.setPatch({rgb("par", 1)});
        engine.start(0b1, payload, 0.0);
        CHECK(at(engine, 0, 1) == 255);
        CHECK(at(engine, 0, 2) == 32);
        CHECK(at(engine, 0, 3) == 64);
    }

    SECTION("an RGBW fixture has its white driven out of the way of a color") {
        DmxEngine engine;
        engine.setPatch({rgbw("par", 1)});
        engine.start(0b1, level(Role::White, 255), 0.0);
        CHECK(at(engine, 0, 4) == 255);
        engine.start(0b1, payload, 0.0);
        CHECK(at(engine, 0, 4) == 0); // or the color would be that color plus leftover white
    }

    SECTION("white on an RGBW fixture uses the white LED, which is a better white") {
        DmxEngine engine;
        engine.setPatch({rgbw("par", 1)});
        Payload white = payload;
        white.color = Color{255, 255, 255};
        engine.start(0b1, white, 0.0);
        CHECK(at(engine, 0, 1) == 0);
        CHECK(at(engine, 0, 4) == 255);
    }

    SECTION("white on a fixture with no white LED still comes out white") {
        // The regression this guards: routing the level to a channel the fixture has not got
        // and driving its three real ones to zero, so the commonest color an operator tries
        // first makes the par go dark.
        DmxEngine engine;
        engine.setPatch({rgb("par", 1)});
        Payload white = payload;
        white.color = Color{255, 255, 255};
        engine.start(0b1, white, 0.0);
        CHECK(at(engine, 0, 1) == 255);
        CHECK(at(engine, 0, 2) == 255);
        CHECK(at(engine, 0, 3) == 255);
    }

    SECTION("a color fade crosses through RGB rather than round the wheel") {
        DmxEngine engine;
        engine.setPatch({rgb("par", 1)});
        Payload red = payload;
        red.color = Color{255, 0, 0};
        engine.start(0b1, red, 0.0);

        Payload green = payload;
        green.color = Color{0, 255, 0};
        green.durationSeconds = 4.0f;
        green.curve = Curve::Linear;
        engine.start(0b1, green, 0.0);
        engine.tick(1.0);
        // A quarter of the way: both components part way, which is a dark olive. Through HSV
        // this would already be yellow, and that is the difference a hue sweep exists for.
        CHECK(at(engine, 0, 1) == 191);
        CHECK(at(engine, 0, 2) == 64);
    }
}

TEST_CASE("a 16-bit head is driven across both bytes", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});

    Payload payload;
    payload.kind = EffectKind::Position;
    payload.pan = 1.0f;
    payload.tilt = 0.0f;
    engine.start(0b1, payload, 0.0);

    // Pan is channel 1 with its fine byte at 2; full travel is 0xFFFF.
    CHECK(at(engine, 0, 1) == 255);
    CHECK(at(engine, 0, 2) == 255);
    CHECK(at(engine, 0, 3) == 0); // tilt coarse
    CHECK(at(engine, 0, 4) == 0); // tilt fine

    SECTION("a fifth of the way along is a fine byte away from a round coarse one") {
        // 0.2 of 65535 is 13107 = 0x3333: the fine byte carries a third of the coarse step,
        // which is the whole reason a 16-bit head moves smoothly and an 8-bit one steps.
        Payload part = payload;
        part.pan = 0.2f;
        engine.start(0b1, part, 0.0);
        CHECK(at(engine, 0, 1) == 0x33);
        CHECK(at(engine, 0, 2) == 0x33);
    }
}

TEST_CASE("a movement window is a safety limit and every effect stays inside it", "[dmx][engine]") {
    Fixture head = head16("head", 1);
    // The operator has aimed this head at the floor and away from the audience.
    head.panMin = 0.25;
    head.panMax = 0.75;
    head.tiltMin = 0.5;
    head.tiltMax = 0.6;

    DmxEngine engine;
    engine.setPatch({head});

    SECTION("a position is a fraction of the window, not of the head's whole travel") {
        Payload payload;
        payload.kind = EffectKind::Position;
        payload.pan = 1.0f; // "as far as I am allowed", which is 0.75 of full travel
        payload.tilt = 0.0f;
        engine.start(0b1, payload, 0.0);
        CHECK(at(engine, 0, 1) == 191); // 0.75 * 65535 = 49151 = 0xBFFF
        CHECK(at(engine, 0, 3) == 128); // 0.5 * 65535 = 32767 = 0x7FFF
    }

    SECTION("home is the middle of the window, not the middle of the travel") {
        Payload payload;
        payload.kind = EffectKind::Home;
        engine.start(0b1, payload, 0.0);
        CHECK(at(engine, 0, 1) == 128); // 0.5 of full travel, which is this window's centre
        CHECK(at(engine, 0, 3) == 140); // 0.55 of full travel
    }

    SECTION("a path at full size just touches the limits and never crosses them") {
        Payload payload;
        payload.kind = EffectKind::Path;
        payload.shape = takt4::dmx::PathShape::Circle;
        payload.size = 1.0f;
        payload.cycles = 1.0f;
        payload.durationSeconds = 4.0f;
        engine.start(0b1, payload, 0.0);

        for (int step = 0; step <= 40; ++step) {
            engine.tick(step * 0.1);
            const double pan = (at(engine, 0, 1) * 256 + at(engine, 0, 2)) / 65535.0;
            const double tilt = (at(engine, 0, 3) * 256 + at(engine, 0, 4)) / 65535.0;
            CHECK(pan >= 0.25 - 0.005);
            CHECK(pan <= 0.75 + 0.005);
            CHECK(tilt >= 0.5 - 0.005);
            CHECK(tilt <= 0.6 + 0.005);
        }
    }
}

TEST_CASE("a flash starts at the peak and decays", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("dim", 0, 0, 1)});

    Payload payload;
    payload.kind = EffectKind::Flash;
    payload.level = 255;
    payload.base = 0;
    payload.durationSeconds = 1.0f;
    payload.curve = Curve::Linear;
    engine.start(0b1, payload, 0.0);

    // The jump is the point: it is at full in the round the rule fired in, not a frame later.
    CHECK(at(engine, 0, 1) == 255);
    engine.tick(0.5);
    CHECK(at(engine, 0, 1) == 128);
    engine.tick(1.0);
    CHECK(at(engine, 0, 1) == 0);
}

TEST_CASE("a pulse breathes and a strobe does not", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("dim", 0, 0, 1)});

    SECTION("a pulse starts low, so firing one does not flash") {
        Payload payload;
        payload.kind = EffectKind::Pulse;
        payload.base = 0;
        payload.level = 255;
        payload.cycles = 1.0f;
        payload.durationSeconds = 4.0f;
        engine.start(0b1, payload, 0.0);
        CHECK(at(engine, 0, 1) == 0);
        engine.tick(1.0);
        // Half way up. Not pinned to a single byte: the quarter-cycle lands on a cosine of
        // exactly zero, which in doubles is 6e-17 rather than 0 and rounds either way.
        CHECK(at(engine, 0, 1) >= 126);
        CHECK(at(engine, 0, 1) <= 129);
        engine.tick(2.0);
        CHECK(at(engine, 0, 1) == 255);
        engine.tick(4.0);
        CHECK(at(engine, 0, 1) == 0); // one whole cycle, back where it started
    }

    SECTION("a strobe is on for its duty and off for the rest, and ends off") {
        Payload payload;
        payload.kind = EffectKind::Strobe;
        payload.base = 0;
        payload.level = 255;
        payload.cycles = 4.0f;
        payload.duty = 0.5f;
        payload.durationSeconds = 4.0f;
        engine.start(0b1, payload, 0.0);
        CHECK(at(engine, 0, 1) == 255); // first half of cycle 1
        engine.tick(0.6);
        CHECK(at(engine, 0, 1) == 0); // second half
        engine.tick(1.1);
        CHECK(at(engine, 0, 1) == 255); // cycle 2
        engine.tick(4.0);
        CHECK(at(engine, 0, 1) == 0); // and it leaves the fixture off, not mid-flash
    }
}

TEST_CASE("a hue sweep travels round the wheel", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});

    Payload payload;
    payload.kind = EffectKind::HueSweep;
    payload.color = Color{255, 0, 0}; // full saturation, full brightness
    payload.hueFrom = 0.0f;
    payload.hueTo = 240.0f;
    payload.durationSeconds = 2.0f;
    payload.curve = Curve::Linear;
    engine.start(0b1, payload, 0.0);

    CHECK(at(engine, 0, 1) == 255); // red
    engine.tick(1.0);
    CHECK(at(engine, 0, 2) == 255); // 120 degrees is green
    CHECK(at(engine, 0, 1) == 0);
    engine.tick(2.0);
    CHECK(at(engine, 0, 3) == 255); // 240 is blue

    SECTION("from the white a rule starts with, too") {
        // The sweep took its saturation from the rule's color, and a rule's
        // color is white until somebody picks one — so the default sweep was white from end to
        // end, an effect that changed nothing. A color with no saturation sweeps at full.
        DmxEngine fresh;
        fresh.setPatch({rgb("par", 1)});
        Payload white = payload;
        white.color = Color{255, 255, 255};
        fresh.start(0b1, white, 0.0);
        CHECK(at(fresh, 0, 1) == 255); // red, not white
        CHECK(at(fresh, 0, 2) == 0);
        CHECK(at(fresh, 0, 3) == 0);
        fresh.tick(1.0);
        CHECK(at(fresh, 0, 2) == 255); // green
        CHECK(at(fresh, 0, 1) == 0);
    }
}

TEST_CASE("a blackout kills the light and leaves the fixture usable", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});
    engine.start(0b1, level(Role::Dimmer, 255), 0.0);
    CHECK(at(engine, 0, 6) == 255);

    Payload payload;
    payload.kind = EffectKind::Blackout;
    engine.start(0b1, payload, 0.0);
    CHECK(at(engine, 0, 6) == 0); // dimmer
    CHECK(at(engine, 0, 8) == 0); // red

    // The shutter stays open. A blackout that closed it would leave the fixture dark when the
    // *next* rule fires, which is the one thing worse than a blackout that does not work.
    CHECK(at(engine, 0, 7) == 255);
    // And it has not been sent home either.
    CHECK(at(engine, 0, 1) == 128);
}

TEST_CASE("an effect aimed at channels a fixture has not got is counted, not an error",
          "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({rgb("par", 1), head16("head", 10)});

    Payload payload;
    payload.kind = EffectKind::Position;
    // Aimed at the par alone, which cannot move.
    engine.start(0b1, payload, 0.0);
    CHECK(engine.missed() == 1);
    CHECK(engine.running() == 0);

    SECTION("aimed at a group holding both, it drives the one that can and says nothing") {
        engine.start(0b11, payload, 0.0);
        CHECK(engine.missed() == 1); // still just the one from before
        CHECK(engine.running() == 1);
    }

    SECTION("a rule routed to no fixture at all reaches nothing") {
        engine.start(0, payload, 0.0);
        CHECK(engine.missed() == 2);
    }
}

TEST_CASE("panic stops the animation and holds the levels", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("dim", 0, 0, 1)});
    engine.start(0b1, level(Role::Dimmer, 255, 10.0), 0.0);
    engine.tick(5.0);
    const std::uint8_t held = at(engine, 0, 1);
    CHECK(held > 100);

    engine.cancelAll();
    CHECK(engine.running() == 0);
    engine.tick(6.0);
    // Frozen where it was: takt4 may be one source among several
    // and a panic that blacked out the stage would take down lights that were not its to take.
    CHECK(at(engine, 0, 1) == held);
}

TEST_CASE("a revision moves only when a level really moves", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("dim", 0, 0, 1)});
    const std::uint64_t afterPatch = engine.revision(0);

    engine.tick(1.0);
    CHECK(engine.revision(0) == afterPatch); // nothing running, nothing sent

    engine.start(0b1, level(Role::Dimmer, 128), 1.0);
    const std::uint64_t afterFire = engine.revision(0);
    CHECK(afterFire > afterPatch);

    // The same level again is not a change, and must not make the publisher send a frame.
    engine.start(0b1, level(Role::Dimmer, 128), 2.0);
    CHECK(engine.revision(0) == afterFire);
}

TEST_CASE("re-patching keeps the rig lit", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    engine.start(0b1, level(Role::Red, 200), 0.0);
    CHECK(at(engine, 0, 1) == 200);

    // Adding a fixture during a set must not reset the ones already lit — re-patching is an
    // edit to the map, not an instruction to the lights.
    engine.setPatch({rgb("par", 1), head16("head", 10)});
    CHECK(at(engine, 0, 1) == 200);
    CHECK(at(engine, 0, 16) == 255); // the new head's shutter, parked open

    SECTION("running effects carry on, re-aimed at the same fixture by name") {
        // They were all cancelled, so every fade, strobe and path froze where it was whenever a
        // name was typed in the patch editor. A fixture added *ahead* of the
        // par moves it in the list, and the fade follows it there.
        engine.setPatch({rgb("par", 1)});
        engine.start(0b1, level(Role::Red, 0, 10.0), 0.0);
        REQUIRE(engine.running() == 1);
        engine.setPatch({rgb("new", 20), rgb("par", 1)});
        CHECK(engine.running() == 1);
        engine.tick(5.0);
        CHECK(at(engine, 0, 1) == Catch::Approx(100).margin(2)); // half way from 200 to 0
        CHECK(at(engine, 0, 20) == 0);                            // and nothing on the new one

        SECTION("and moved to another address, the fade goes with it") {
            engine.setPatch({rgb("new", 20), rgb("par", 40)});
            CHECK(at(engine, 0, 1) == 0); // the old channels, released
            engine.tick(7.5);
            CHECK(at(engine, 0, 40) == Catch::Approx(50).margin(2));
        }

        SECTION("an effect on a fixture that has gone stops there") {
            engine.setPatch({rgb("new", 20)});
            CHECK(engine.running() == 0);
        }
    }
}

TEST_CASE("a re-patch re-parks what changed and releases what is gone", "[dmx][engine]") {
    // Coverage was copied forward and only ever set, so a channel that had ever
    // been patched never took a new parked level: an edited parked value, a changed mode, or a
    // fixture deleted and added again kept the old bytes until a restart — a head re-moded from
    // 8-bit to 16-bit inherited a closed shutter.
    DmxEngine engine;

    SECTION("a parked level edited is laid down") {
        Fixture head = head16("head", 1);
        engine.setPatch({head});
        REQUIRE(at(engine, 0, 7) == 255); // the shutter, parked open
        head.parked[6] = 128;
        engine.setPatch({head});
        CHECK(at(engine, 0, 7) == 128);
    }

    SECTION("a fixture re-moded takes the new mode's parked levels") {
        // Channel 7 is the 8-bit map's green, parked at zero, and the 16-bit map's shutter,
        // parked open — the example above.
        engine.setPatch({takt4::dmx::fixtureFromMode("head", 5, 0, 1)}); // 8-bit head
        REQUIRE(at(engine, 0, 7) == 0);
        engine.setPatch({head16("head", 1)});
        CHECK(at(engine, 0, 7) == 255);
    }

    SECTION("a channel that keeps its meaning keeps its level") {
        Fixture par = rgb("par", 1);
        par.id = "f-1"; // the same fixture by its id, which a rename does not move
        engine.setPatch({par});
        engine.start(0b1, level(Role::Red, 200), 0.0);
        par.name = "wash";
        engine.setPatch({par});
        CHECK(at(engine, 0, 1) == 200);
    }

    SECTION("a fixture switched off goes dark, and one deleted does too") {
        // "Switched off contributes no channels": it used to go on transmitting its last
        // levels, out of reach of every rule — Blackout included.
        Fixture par = rgb("par", 1);
        engine.setPatch({par, rgb("other", 10)});
        engine.start(0b11, level(Role::Red, 200), 0.0);
        REQUIRE(at(engine, 0, 1) == 200);
        par.enabled = false;
        engine.setPatch({par, rgb("other", 10)});
        CHECK(at(engine, 0, 1) == 0);
        CHECK(at(engine, 0, 10) == 200); // and the one still on is untouched

        engine.setPatch({rgb("other", 10)});
        CHECK(at(engine, 0, 1) == 0);
    }

    SECTION("the only fixture on a universe switched off or deleted leaves that universe dark") {
        // The section above keeps a second fixture on the universe,
        // which is why it passed: with the par alone on universe 3 — one par per node is an
        // ordinary small rig — switching it off took universe 3 out of the patch, and nothing was
        // ever sent there again. The node held the lit frame, through Stop, quit and Blackout.
        for (const bool deleted : {false, true}) {
            INFO((deleted ? "deleted" : "switched off"));
            DmxEngine rig;
            Fixture par = rgb("par", 1);
            par.universe = 3;
            const Fixture other = rgb("other", 10);
            rig.setPatch({par, other});
            rig.start(0b1, level(Role::Red, 200), 0.0);
            rig.tick(0.0);
            REQUIRE(rig.levels(3).size() == 512);
            REQUIRE(rig.levels(3)[0] == 200);

            if (deleted) {
                rig.setPatch({other});
            } else {
                par.enabled = false;
                rig.setPatch({par, other});
            }
            CHECK(rig.universes() == std::vector<takt4::dmx::PortAddress>{0});
            // Released: still there to be sent, and dark.
            REQUIRE(rig.released() == std::vector<takt4::dmx::PortAddress>{3});
            const std::span<const std::uint8_t> dark = rig.levels(3);
            REQUIRE(dark.size() == 512);
            CHECK(std::all_of(dark.begin(), dark.end(), [](std::uint8_t v) { return v == 0; }));
            // A fresh frame every round: its revision moves on each tick.
            const std::uint64_t first = rig.revision(3);
            rig.tick(10.0);
            const std::uint64_t second = rig.revision(3);
            CHECK(second > first);
            rig.tick(10.001);
            CHECK(rig.revision(3) > second);
            // For three seconds from the first round that saw it, and then left alone.
            rig.tick(10.0 + DmxEngine::kReleasedSeconds - 0.01);
            CHECK(rig.released().size() == 1);
            rig.tick(10.0 + DmxEngine::kReleasedSeconds);
            CHECK(rig.released().empty());
            CHECK(rig.levels(3).empty());

            // And put back in the patch, it is the patch's again.
            par.enabled = true;
            rig.setPatch({par, other});
            CHECK(rig.released().empty());
            CHECK(rig.levels(3).size() == 512);
        }
    }

    SECTION("a universe put back while it is being released is not released twice") {
        Fixture par = rgb("par", 1);
        par.universe = 3;
        engine.setPatch({par});
        engine.setPatch({});
        REQUIRE(engine.released().size() == 1);
        engine.setPatch({});
        CHECK(engine.released().size() == 1);
        engine.setPatch({par});
        CHECK(engine.released().empty());
        CHECK(engine.universes() == std::vector<takt4::dmx::PortAddress>{3});
    }

    SECTION("deleted and added again, it starts from its parked levels") {
        engine.setPatch({head16("head", 1)});
        engine.start(0b1, level(Role::Dimmer, 255), 0.0);
        REQUIRE(at(engine, 0, 6) == 255);
        engine.setPatch({rgb("par", 100)});
        engine.setPatch({head16("head", 1), rgb("par", 100)});
        CHECK(at(engine, 0, 6) == 0);   // dimmer, parked down
        CHECK(at(engine, 0, 7) == 255); // shutter, parked open
    }

    SECTION("a TEST held when the patch changes is let go, and its channel put back") {
        engine.setPatch({rgb("par", 1)});
        engine.start(0b1, level(Role::Green, 40), 0.0);
        engine.tick(0.0); // the snap is done and gone
        engine.holdChannel(0, 2, 255, 3.0, 0.0);
        REQUIRE(at(engine, 0, 2) == 255);
        engine.setPatch({rgb("par", 1), rgb("other", 10)});
        CHECK(at(engine, 0, 2) == 40);
        CHECK(engine.running() == 0);
    }
}

TEST_CASE("an LED par keeps its color apart from its brightness", "[dmx][engine]") {
    // A dimmer effect on a fixture with no dimmer channel took its hue from the
    // channels' current levels, so once a flash had decayed to zero the fixture read as dark
    // and was taken as white: a color rule and a beat flash gave the chosen color on the first
    // flash and white on every flash after.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    Payload red;
    red.kind = EffectKind::Color;
    red.color = Color{255, 0, 0};
    Payload flash;
    flash.kind = EffectKind::Flash;
    flash.role = Role::Dimmer;
    flash.level = 255;
    flash.base = 0;
    flash.curve = Curve::Linear;
    flash.durationSeconds = 0.4f;

    engine.start(0b1, red, 0.0);
    engine.start(0b1, flash, 1.0);
    CHECK(at(engine, 0, 1) == 255);
    engine.tick(1.5); // decayed
    REQUIRE(at(engine, 0, 1) == 0);
    REQUIRE(at(engine, 0, 2) == 0);

    engine.start(0b1, flash, 2.0);
    // Red, not white.
    CHECK(at(engine, 0, 1) == 255);
    CHECK(at(engine, 0, 2) == 0);
    CHECK(at(engine, 0, 3) == 0);

    SECTION("a color change during a flash changes its hue, not where the flash is") {
        engine.tick(2.2); // half way down
        REQUIRE(at(engine, 0, 1) == Catch::Approx(128).margin(1));
        Payload blue = red;
        blue.color = Color{0, 0, 255};
        engine.start(0b1, blue, 2.2);
        CHECK(at(engine, 0, 1) == 0);
        CHECK(at(engine, 0, 3) == Catch::Approx(128).margin(1));
        engine.tick(2.3); // and the flash goes on decaying, in blue
        CHECK(at(engine, 0, 3) == Catch::Approx(64).margin(1));
        CHECK(engine.running() == 1);
    }

    SECTION("a Stop's blackout leaves it neutral, so a color rule alone lights it again") {
        engine.tick(3.0);
        engine.blackout();
        CHECK(at(engine, 0, 1) == 0);
        engine.start(0b1, red, 4.0);
        CHECK(at(engine, 0, 1) == 255);
    }
}

TEST_CASE("reset puts the rig back where it starts", "[dmx][engine]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});
    engine.start(0b1, level(Role::Dimmer, 255), 0.0);
    CHECK(at(engine, 0, 6) == 255);

    engine.reset();
    CHECK(at(engine, 0, 6) == 0);   // dimmer down
    CHECK(at(engine, 0, 7) == 255); // shutter back open
    CHECK(engine.running() == 0);
}

TEST_CASE("a dimmer aimed at a fixture that has not got one drives its color", "[dmx][engine]") {
    // **The bug that made the commonest rig in the world do nothing.**
    //
    // An RGB par has no master intensity channel: its brightness *is* its color, scaled.
    // `Role::Dimmer` has promised since it was written that "a fixture without one has its
    // color scaled instead" and nothing implemented it, so a rule with the default effect on
    // the default channel aimed at the default fixture reached no channel and the lamp stayed
    // dark.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    REQUIRE(at(engine, 0, 1) == 0);

    SECTION("a dark fixture comes up white, because there is no color to scale") {
        engine.start(0b1, level(Role::Dimmer, 255), 0.0);
        CHECK(engine.missed() == 0);
        CHECK(at(engine, 0, 1) == 255);
        CHECK(at(engine, 0, 2) == 255);
        CHECK(at(engine, 0, 3) == 255);
    }

    SECTION("and at half it is a half-bright white") {
        engine.start(0b1, level(Role::Dimmer, 128), 0.0);
        CHECK(at(engine, 0, 1) == 128);
        CHECK(at(engine, 0, 2) == 128);
        CHECK(at(engine, 0, 3) == 128);
    }

    SECTION("a lit fixture keeps its hue") {
        Payload color;
        color.kind = EffectKind::Color;
        color.color = Color{255, 64, 0}; // orange
        engine.start(0b1, color, 0.0);
        REQUIRE(at(engine, 0, 1) == 255);
        REQUIRE(at(engine, 0, 2) == 64);

        engine.start(0b1, level(Role::Dimmer, 128), 1.0);
        engine.tick(1.0);
        // Half of the orange, not half of white: the weights are the color it was showing.
        CHECK(at(engine, 0, 1) == 128);
        CHECK(at(engine, 0, 2) == 32);
        CHECK(at(engine, 0, 3) == 0);
    }

    SECTION("two fades in a row do not compound") {
        // The weights are normalised against the brightest channel, or a par already at half
        // would answer "go to full" with a quarter and walk itself down over a set.
        engine.start(0b1, level(Role::Dimmer, 128), 0.0);
        REQUIRE(at(engine, 0, 1) == 128);
        engine.start(0b1, level(Role::Dimmer, 255), 0.0);
        CHECK(at(engine, 0, 1) == 255);
        CHECK(at(engine, 0, 2) == 255);
    }

    SECTION("an RGBW par uses its white LED rather than mixing one") {
        DmxEngine rgbwEngine;
        rgbwEngine.setPatch({rgbw("par", 1)});
        rgbwEngine.start(0b1, level(Role::Dimmer, 255), 0.0);
        CHECK(at(rgbwEngine, 0, 1) == 0);
        CHECK(at(rgbwEngine, 0, 2) == 0);
        CHECK(at(rgbwEngine, 0, 3) == 0);
        CHECK(at(rgbwEngine, 0, 4) == 255);
    }

    SECTION("an amber or a UV fixture comes up on every emitter it has") {
        // Neither white nor RGB to light: it used to come up on nothing, while the rule editor
        // said the dimmer drove its colour.
        Fixture blinder = rgb("blinder", 1);
        blinder.channels = {Role::Amber, Role::Uv};
        blinder.parked.clear();
        DmxEngine blinderEngine;
        blinderEngine.setPatch({blinder});
        blinderEngine.start(0b1, level(Role::Dimmer, 255), 0.0);
        CHECK(blinderEngine.missed() == 0);
        CHECK(at(blinderEngine, 0, 1) == 255);
        CHECK(at(blinderEngine, 0, 2) == 255);
    }

    SECTION("a fixture that really has a dimmer is untouched by any of this") {
        DmxEngine dimmerEngine;
        dimmerEngine.setPatch({takt4::dmx::fixtureFromMode("par", 3, 0, 1)}); // dimmer + RGB
        dimmerEngine.start(0b1, level(Role::Dimmer, 200), 0.0);
        CHECK(at(dimmerEngine, 0, 1) == 200);
        CHECK(at(dimmerEngine, 0, 2) == 0); // the color is left alone
    }

    SECTION("a strobe on a virtual dimmer strobes the color") {
        Payload strobe;
        strobe.kind = EffectKind::Strobe;
        strobe.role = Role::Dimmer;
        strobe.base = 0;
        strobe.level = 255;
        strobe.cycles = 2.0f;
        strobe.duty = 0.5f;
        strobe.durationSeconds = 1.0f;
        engine.start(0b1, strobe, 0.0);
        CHECK(engine.missed() == 0);
        engine.tick(0.1); // first half of the first cycle: on
        CHECK(at(engine, 0, 1) == 255);
        engine.tick(0.4); // second half: off
        CHECK(at(engine, 0, 1) == 0);
    }

    SECTION("but a pan on a wash still reaches nothing") {
        Payload move;
        move.kind = EffectKind::Position;
        engine.start(0b1, move, 0.0);
        CHECK(engine.missed() == 1);
    }
}

TEST_CASE("every channel of a role a fixture has is driven, past the 256th", "[dmx][engine]") {
    // A track counted its channel among the role's with a byte, and the loop stopped there: the
    // 257th dimmer of a long strip on a universe of its own, and every one after, stayed dark.
    Fixture strip = rgb("strip", 1);
    strip.channels.assign(400, Role::Dimmer);
    strip.parked.clear();
    DmxEngine engine;
    engine.setPatch({strip});
    engine.start(0b1, level(Role::Dimmer, 200), 0.0);
    CHECK(engine.missed() == 0);
    for (const int channel : {1, 256, 257, 400}) {
        INFO("channel " << channel);
        CHECK(at(engine, 0, channel) == 200);
    }
}

TEST_CASE("a channel test holds one channel and puts it back", "[dmx][engine]") {
    // The patch editor's per-channel TEST — `DmxEngine::holdChannel`. Addressed by channel
    // rather than by role, which is the whole point: what an operator is checking is that
    // channel 3 is this fixture's blue, and a role cannot name a channel nothing aims at.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    engine.holdChannel(0, 2, 200, 3.0, 0.0);
    CHECK(at(engine, 0, 2) == 200);
    CHECK(at(engine, 0, 1) == 0); // and nothing else on the fixture moved
    CHECK(at(engine, 0, 3) == 0);

    engine.tick(1.5);
    CHECK(at(engine, 0, 2) == 200); // still held half way through

    engine.tick(3.0);
    CHECK(at(engine, 0, 2) == 0); // and back where it was when it is over
    CHECK(engine.running() == 0);

    SECTION("it goes back to the level that was there, not to zero") {
        engine.start(0b1, level(Role::Red, 90), 0.0);
        REQUIRE(at(engine, 0, 1) == 90);
        engine.holdChannel(0, 1, 255, 2.0, 10.0);
        CHECK(at(engine, 0, 1) == 255);
        engine.tick(12.0);
        CHECK(at(engine, 0, 1) == 90);
    }

    SECTION("a channel outside the universe is refused rather than written past the frame") {
        engine.holdChannel(0, 0, 255, 1.0, 0.0);
        engine.holdChannel(0, 513, 255, 1.0, 0.0);
        engine.holdChannel(7, 1, 255, 1.0, 0.0); // a universe the patch does not use
        CHECK(engine.running() == 0);
    }
}

TEST_CASE("a fixture with a role on several channels drives every one of them", "[dmx][engine]") {
    // `channelOf` answered with the first channel carrying a role, so a bar of
    // RGB cells lit its first cell only, and a Blackout left the others lit.
    DmxEngine engine;

    SECTION("a bar of two RGB cells, with no dimmer") {
        Fixture bar = rgb("bar", 1);
        bar.channels = {Role::Red, Role::Green, Role::Blue, Role::Red, Role::Green, Role::Blue};
        bar.parked.assign(bar.channels.size(), 0);
        engine.setPatch({bar});
        Payload red;
        red.kind = EffectKind::Color;
        red.color = Color{255, 0, 0};
        engine.start(0b1, red, 0.0);
        engine.tick(0.0);
        CHECK(at(engine, 0, 1) == 255);
        CHECK(at(engine, 0, 4) == 255); // the second cell too
        CHECK(at(engine, 0, 5) == 0);

        engine.start(0b1, level(Role::Dimmer, 128), 1.0); // its brightness, on both cells
        engine.tick(1.0);
        CHECK(at(engine, 0, 1) == 128);
        CHECK(at(engine, 0, 4) == 128);

        engine.blackout();
        engine.tick(2.0);
        for (int channel = 1; channel <= 6; ++channel) {
            INFO("channel " << channel);
            CHECK(at(engine, 0, channel) == 0);
        }
    }

    SECTION("with a dimmer per cell, and a fade that follows the bar when it is re-patched") {
        Fixture bar = rgb("bar", 1);
        bar.channels = {Role::Dimmer, Role::Red, Role::Green, Role::Blue,
                        Role::Dimmer, Role::Red, Role::Green, Role::Blue};
        bar.parked.assign(bar.channels.size(), 0);
        engine.setPatch({bar});
        engine.start(0b1, level(Role::Dimmer, 200, 2.0), 0.0);
        engine.tick(1.0);
        CHECK(at(engine, 0, 1) == 100);
        CHECK(at(engine, 0, 5) == 100);

        bar.address = 11; // moved while the fade runs: both cells follow it
        engine.setPatch({bar});
        engine.tick(2.0);
        CHECK(at(engine, 0, 11) == 200);
        CHECK(at(engine, 0, 15) == 200);
        CHECK(engine.running() == 0);
    }
}

TEST_CASE("a blackout reaches every fixture, past the 64 a rule can name", "[dmx][engine]") {
    // `blackout` went through the mask a rule uses, which names 64 fixtures,
    // on the word of a comment saying the patch was capped there. It is not — the editor only
    // warns — so a 65th fixture stayed lit through Stop and quit.
    std::vector<Fixture> patch;
    for (int i = 0; i < 66; ++i) {
        Fixture fixture = takt4::dmx::fixtureFromMode("f" + std::to_string(i), 3, 0,
                                                      static_cast<std::uint16_t>(1 + i * 4));
        fixture.parked = {255, 255, 0, 0}; // dimmer + RGB, patched lit red
        patch.push_back(fixture);
    }
    DmxEngine engine;
    engine.setPatch(patch);
    const int last = 1 + 65 * 4; // the 66th fixture's dimmer
    REQUIRE(at(engine, 0, 1) == 255);
    REQUIRE(at(engine, 0, last) == 255);
    REQUIRE(at(engine, 0, last + 1) == 255);

    engine.blackout();
    CHECK(at(engine, 0, 1) == 0);
    CHECK(at(engine, 0, last) == 0);
    CHECK(at(engine, 0, last + 1) == 0);
}

TEST_CASE("PANIC and Stop let a channel test go, back to the level it found", "[dmx][engine]") {
    // PANIC (`cancelAll`) and Stop (`blackout`) dropped every running effect,
    // and a TEST hold is one, so the channel stayed at the test level for good — where a patch
    // change had always put it back.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    engine.start(0b1, level(Role::Red, 90), 0.0);
    REQUIRE(at(engine, 0, 1) == 90);

    SECTION("PANIC freezes the look, and lets the test go") {
        engine.holdChannel(0, 1, 255, 3.0, 1.0);
        REQUIRE(at(engine, 0, 1) == 255);
        engine.cancelAll();
        CHECK(at(engine, 0, 1) == 90);
        engine.tick(10.0);
        CHECK(at(engine, 0, 1) == 90);
    }

    SECTION("Stop puts back a channel the blackout does not reach") {
        engine.holdChannel(0, 7, 180, 3.0, 1.0); // on no fixture, so no blackout reaches it
        REQUIRE(at(engine, 0, 7) == 180);
        engine.blackout();
        CHECK(at(engine, 0, 7) == 0); // where it was before the test
        CHECK(at(engine, 0, 1) == 0); // and the fixture went dark
        engine.tick(10.0);
        CHECK(at(engine, 0, 7) == 0);
    }
}

TEST_CASE("a channel test that ends on a par a colour rule moved leaves the rule's colour",
          "[dmx]") {
    // A par with no dimmer is written from its colour and an intensity of its own. A channel
    // TEST holds one channel and puts back what it had when it was taken — and a colour a rule
    // set on the par meanwhile was overwritten with it: left the wrong colour until the next rule.
    takt4::dmx::DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("par", 1, 0, 1)}); // RGB at 1-3, no dimmer
    takt4::dmx::Payload red;
    red.kind = takt4::dmx::EffectKind::Color;
    red.color = takt4::dmx::Color{255, 0, 0};
    engine.start(0b1, red, 0.0);
    engine.tick(0.1);
    REQUIRE(engine.levels(0)[0] == 255);
    engine.holdChannel(0, 1, 40, 0.5, 1.0); // red held at 40 for half a second
    engine.tick(1.1);
    REQUIRE(engine.levels(0)[0] == 40);
    takt4::dmx::Payload blue = red;
    blue.color = takt4::dmx::Color{0, 0, 255};
    engine.start(0b1, blue, 1.2);
    engine.tick(1.2);
    engine.tick(1.6); // the test has let go
    CHECK(engine.levels(0)[0] == 0);
    CHECK(engine.levels(0)[2] == 255);
}

namespace {

Payload position(float pan, float tilt, double seconds = 0.0) {
    Payload payload;
    payload.kind = EffectKind::Position;
    payload.pan = pan;
    payload.tilt = tilt;
    payload.durationSeconds = static_cast<float>(seconds);
    payload.curve = Curve::Linear;
    return payload;
}

/// The rule `who`, and no other.
auto only(std::string who) {
    return [who = std::move(who)](std::string_view id) { return id == who; };
}

} // namespace

TEST_CASE("a released rule's channels go back to their parked levels", "[dmx][engine][release]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});
    engine.start(0b1, position(1.0f, 0.0f), 0.0, "spots");
    engine.start(0b1, level(Role::Dimmer, 200), 0.0, "dim");
    engine.tick(0.5);
    REQUIRE(at(engine, 0, 1) == 255); // pan at the end of its travel
    REQUIRE(at(engine, 0, 2) == 255);
    REQUIRE(at(engine, 0, 3) == 0);
    REQUIRE(at(engine, 0, 6) == 200);

    engine.release(only("spots"), 1.0);

    SECTION("its position glides back, the fine bytes with it") {
        engine.tick(1.0 + DmxEngine::kReleaseSeconds / 2.0);
        CHECK(at(engine, 0, 1) > 128);
        CHECK(at(engine, 0, 1) < 255);
        engine.tick(1.0 + DmxEngine::kReleaseSeconds);
        CHECK(at(engine, 0, 1) == 128);
        CHECK(at(engine, 0, 2) == 0);
        CHECK(at(engine, 0, 3) == 128);
        CHECK(at(engine, 0, 4) == 0);
    }

    SECTION("and nothing another rule drove moves") {
        engine.tick(2.0);
        CHECK(at(engine, 0, 6) == 200);
        CHECK(at(engine, 0, 7) == 255); // the parked shutter, nobody's
    }

    SECTION("released twice, the second finds nothing of its") {
        engine.tick(2.0);
        engine.start(0b1, level(Role::Dimmer, 90), 2.0, "dim");
        engine.release(only("spots"), 2.5);
        engine.tick(4.0);
        CHECK(at(engine, 0, 1) == 128);
        CHECK(at(engine, 0, 6) == 90);
    }
}

TEST_CASE("a rule aimed off a fixture lets go of that fixture and goes on driving the rest",
          "[dmx][engine][release]") {
    // Re-aimed from "front" to "back", a fade to full left the front at full, still owned by a
    // live rule, until STOP or another rule moved it.
    DmxEngine engine;
    engine.setPatch({head16("front", 1), head16("back", 13)});
    engine.start(0b11, level(Role::Dimmer, 200), 0.0, "dim");
    engine.start(0b11, position(1.0f, 0.0f, 4.0), 0.0, "spots"); // still on its way
    engine.tick(0.5);
    REQUIRE(at(engine, 0, 6) == 200);
    REQUIRE(at(engine, 0, 18) == 200);
    const std::uint8_t backPan = at(engine, 0, 13);
    REQUIRE(backPan > 128);
    REQUIRE(at(engine, 0, 1) == backPan);

    engine.releaseOn([](std::string_view, std::size_t fixture) { return fixture == 0; }, 0.5);
    engine.tick(0.5 + DmxEngine::kReleaseSeconds);
    // The front, back where it is parked: dark, and centred.
    CHECK(at(engine, 0, 6) == 0);
    CHECK(at(engine, 0, 1) == 128);
    CHECK(at(engine, 0, 3) == 128);
    // The back, still the rules': lit, and its move going on without the front.
    CHECK(at(engine, 0, 18) == 200);
    engine.tick(3.0);
    CHECK(at(engine, 0, 13) > backPan);
    CHECK(at(engine, 0, 1) == 128);
    engine.tick(5.0);
    CHECK(at(engine, 0, 13) == 255);
    CHECK(at(engine, 0, 1) == 128);

    SECTION("only the owner named lets go") {
        engine.releaseOn(
            [](std::string_view owner, std::size_t fixture) {
                return owner == "spots" && fixture == 1;
            },
            5.0);
        engine.tick(6.0);
        CHECK(at(engine, 0, 13) == 128); // the move's
        CHECK(at(engine, 0, 18) == 200); // the dimmer's, still
    }
}

TEST_CASE("a channel another rule has driven since stays where that rule put it",
          "[dmx][engine][release]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});
    engine.start(0b1, position(1.0f, 1.0f), 0.0, "a");
    engine.start(0b1, position(0.0f, 0.0f), 0.1, "b");
    engine.release(only("a"), 0.2);
    engine.tick(2.0);
    CHECK(at(engine, 0, 1) == 0);
    CHECK(at(engine, 0, 3) == 0);
}

TEST_CASE("a released rule's running effect stops, and its channels still go back",
          "[dmx][engine][release]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});
    engine.start(0b1, position(1.0f, 1.0f, 2.0), 0.0, "slow");
    engine.tick(0.5);
    REQUIRE(at(engine, 0, 1) > 128);
    engine.release(only("slow"), 0.5);
    engine.tick(3.0);
    CHECK(at(engine, 0, 1) == 128);
    CHECK(at(engine, 0, 3) == 128);
    CHECK(engine.running() == 0);
}

TEST_CASE("an effect nobody's rule started is never released", "[dmx][engine][release]") {
    DmxEngine engine;
    engine.setPatch({head16("head", 1)});
    engine.start(0b1, position(1.0f, 1.0f), 0.0); // fired by hand
    engine.release([](std::string_view) { return true; }, 1.0);
    engine.tick(2.0);
    CHECK(at(engine, 0, 1) == 255);
    CHECK(at(engine, 0, 3) == 255);
}

TEST_CASE("a laser zone's movement released leaves it armed and centred, and its clip released "
          "disarms it at once",
          "[dmx][engine][release][liberation]") {
    namespace liberation = takt4::dmx::liberation;
    DmxEngine engine;
    engine.setPatch({liberation::zone("laser 1", 0, 1)});
    Payload clip;
    clip.kind = EffectKind::Clip;
    clip.clip = static_cast<std::uint16_t>(1 + liberation::indexOf({3, 1}));
    clip.level = 255;
    engine.start(0b1, clip, 0.0, "clips");
    engine.start(0b1, position(0.9f, 0.2f), 0.0, "spots");
    engine.tick(0.1);
    REQUIRE(at(engine, 0, 1) == 255); // armed
    REQUIRE(at(engine, 0, 12) != 128);

    engine.release(only("spots"), 1.0);
    engine.tick(1.0 + DmxEngine::kReleaseSeconds);
    CHECK(at(engine, 0, 1) == 255);  // still armed
    CHECK(at(engine, 0, 2) == 255);  // still lit
    CHECK(at(engine, 0, 4) != 0);    // its clip still selected
    CHECK(at(engine, 0, 12) == 128); // Position X, centred
    CHECK(at(engine, 0, 13) == 0);
    CHECK(at(engine, 0, 14) == 128); // Position Y, centred
    CHECK(at(engine, 0, 15) == 0);

    engine.release(only("clips"), 2.0);
    // A switch, at once: a clip number faded would play every clip between.
    CHECK(at(engine, 0, 1) == 0);
    CHECK(at(engine, 0, 3) == 0);
    CHECK(at(engine, 0, 4) == 0);
    // The intensity fades.
    engine.tick(2.0 + DmxEngine::kReleaseSeconds / 2.0);
    CHECK(at(engine, 0, 2) > 0);
    CHECK(at(engine, 0, 2) < 255);
    engine.tick(2.0 + DmxEngine::kReleaseSeconds);
    CHECK(at(engine, 0, 2) == 0);
}

TEST_CASE("an LED par's colour and brightness go back as parked", "[dmx][engine][release]") {
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    Payload red;
    red.kind = EffectKind::Color;
    red.color = Color{255, 0, 0};
    red.curve = Curve::Linear;
    engine.start(0b1, red, 0.0, "red");
    engine.start(0b1, level(Role::Dimmer, 0), 0.1, "dim");
    engine.tick(0.2);
    REQUIRE(at(engine, 0, 1) == 0); // red, dimmed out

    SECTION("the dimmer's rule released: its brightness is back, in the red rule's colour") {
        engine.release(only("dim"), 1.0);
        engine.tick(1.0 + DmxEngine::kReleaseSeconds);
        CHECK(at(engine, 0, 1) == 255);
        CHECK(at(engine, 0, 2) == 0);
    }

    SECTION("the colour's rule released: dark, as parked, and a colour rule lights it again") {
        engine.release(only("red"), 1.0);
        engine.release(only("dim"), 1.0);
        engine.tick(1.0 + DmxEngine::kReleaseSeconds);
        CHECK(at(engine, 0, 1) == 0);
        engine.start(0b1, red, 2.0, "red");
        CHECK(at(engine, 0, 1) == 255);
    }
}

namespace {

/// A flash of the dimmer from full to nothing over `seconds`, as the editor's default flash is.
Payload dimmerFlash(double seconds = 0.4) {
    Payload flash;
    flash.kind = EffectKind::Flash;
    flash.role = Role::Dimmer;
    flash.level = 255;
    flash.base = 0;
    flash.curve = Curve::Linear;
    flash.durationSeconds = static_cast<float>(seconds);
    return flash;
}

/// IDENTIFY's flashes, as the patch editor posts them: every emitter the fixture has and then
/// the dimmer, each from full back to wherever it was. Nobody's.
void identify(DmxEngine& engine, double now) {
    for (const Role role : {Role::Red, Role::Green, Role::Blue, Role::Dimmer}) {
        Payload flash;
        flash.kind = EffectKind::Flash;
        flash.role = role;
        flash.level = 255;
        flash.baseIsCurrent = true;
        flash.curve = Curve::EaseIn;
        flash.durationSeconds = 1.0f;
        engine.start(0b1, flash, now);
    }
}

/// The highest of a par's three colour channels at 1-3.
int brightest(const DmxEngine& engine) {
    return std::max({at(engine, 0, 1), at(engine, 0, 2), at(engine, 0, 3)});
}

} // namespace

TEST_CASE("a par with no dimmer goes back to dark when the dimmer rule that lit it lets go",
          "[dmx][engine][release]") {
    // A dimmer aimed at a par with no colour lights it white — and that white was nobody's. Muted,
    // switched off or deleted, the rule gave back its intensity, which is parked at full, and left
    // the white: the par faded up to 255,255,255 and stayed there until STOP. The default rig — an
    // RGB par and a flash on the dimmer — did it at every mute.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});

    SECTION("dark between flashes, muted: dark, and never lit on the way") {
        engine.start(0b1, dimmerFlash(), 0.0, "flash");
        REQUIRE(brightest(engine) == 255);
        engine.tick(0.5);
        REQUIRE(brightest(engine) == 0);
        engine.release(only("flash"), 1.0);
        for (double t = 1.0; t <= 1.0 + 2.0 * DmxEngine::kReleaseSeconds; t += 0.025) {
            engine.tick(t);
            INFO("t = " << t);
            REQUIRE(brightest(engine) == 0);
        }
        engine.tick(60.0);
        CHECK(brightest(engine) == 0);
        CHECK(engine.running() == 0);
    }

    SECTION("lit when muted: it fades straight down to dark, never brighter on the way") {
        engine.start(0b1, level(Role::Dimmer, 255), 0.0, "dim");
        engine.tick(0.1);
        REQUIRE(brightest(engine) == 255);
        engine.release(only("dim"), 1.0);
        int was = 255;
        for (double t = 1.0; t <= 1.0 + 2.0 * DmxEngine::kReleaseSeconds; t += 0.025) {
            engine.tick(t);
            INFO("t = " << t);
            REQUIRE(brightest(engine) <= was);
            was = brightest(engine);
        }
        CHECK(was == 0);
    }

    SECTION("half way down a flash when muted: from there to dark, with no glow") {
        engine.start(0b1, dimmerFlash(1.0), 0.0, "flash");
        engine.tick(0.5);
        REQUIRE(brightest(engine) == Catch::Approx(128).margin(1));
        engine.release(only("flash"), 0.5);
        int was = brightest(engine);
        for (double t = 0.5; t <= 0.5 + 2.0 * DmxEngine::kReleaseSeconds; t += 0.025) {
            engine.tick(t);
            INFO("t = " << t);
            REQUIRE(brightest(engine) <= was);
            was = brightest(engine);
        }
        CHECK(was == 0);
    }

    SECTION("two dimmer rules: the white is the one driving it now's") {
        engine.start(0b1, dimmerFlash(), 0.0, "a"); // lit it from dark
        engine.tick(0.5);
        engine.start(0b1, level(Role::Dimmer, 200), 1.0, "b");
        engine.tick(1.1);
        REQUIRE(brightest(engine) == 200);
        engine.release(only("a"), 2.0); // has nothing any more
        engine.tick(3.0);
        CHECK(brightest(engine) == 200);
        engine.release(only("b"), 4.0);
        engine.tick(5.0);
        CHECK(brightest(engine) == 0);
    }

    SECTION("an IDENTIFY in between does not make the white anybody's to keep") {
        engine.start(0b1, dimmerFlash(), 0.0, "flash");
        engine.tick(0.5);
        identify(engine, 1.0);
        engine.tick(2.5);
        REQUIRE(brightest(engine) == 0); // back where IDENTIFY found it
        engine.start(0b1, dimmerFlash(), 3.0, "flash"); // the rule's next beat
        REQUIRE(brightest(engine) == 255);
        engine.tick(3.5);
        engine.release(only("flash"), 4.0);
        engine.tick(5.0);
        CHECK(brightest(engine) == 0);
    }

    SECTION("and a colour rule's colour stays, as a par with a dimmer keeps its colour channels") {
        engine.start(0b1, dimmerFlash(), 0.0, "flash");
        engine.tick(0.5);
        Payload red;
        red.kind = EffectKind::Color;
        red.color = Color{255, 0, 0};
        engine.start(0b1, red, 1.0, "red");
        engine.release(only("flash"), 2.0);
        engine.tick(3.0);
        CHECK(at(engine, 0, 1) == 255); // the red rule's red, at the intensity it is parked at
        CHECK(at(engine, 0, 2) == 0);
        CHECK(at(engine, 0, 3) == 0);
    }
}

TEST_CASE("a fade on the dimmer of a dark par with none starts from dark", "[dmx][engine]") {
    // A dark par with no dimmer is colour 0 at intensity 1 — how it starts, and what STOP puts it
    // back to. The white a dimmer effect gives it was taken at that intensity: a fade in was at
    // full from its first frame, and a fade out flashed full white before it fell.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});

    const auto fadeIn = [&](double from) {
        engine.start(0b1, level(Role::Dimmer, 255, 1.0), from);
        CHECK(brightest(engine) == 0);
        engine.tick(from + 0.25);
        CHECK(brightest(engine) == Catch::Approx(64).margin(1));
        engine.tick(from + 0.5);
        CHECK(brightest(engine) == Catch::Approx(128).margin(1));
        engine.tick(from + 1.0);
        CHECK(brightest(engine) == 255);
    };

    SECTION("a fade in rises from nothing") {
        fadeIn(0.0);
    }

    SECTION("and so it does after a STOP") {
        fadeIn(0.0);
        engine.blackout();
        REQUIRE(brightest(engine) == 0);
        fadeIn(3.0);
    }

    SECTION("a fade out on a dark par stays dark") {
        engine.start(0b1, level(Role::Dimmer, 0, 1.0), 0.0);
        for (double t = 0.0; t <= 1.0; t += 0.05) {
            engine.tick(t);
            INFO("t = " << t);
            REQUIRE(brightest(engine) == 0);
        }
    }

    SECTION("a pulse from wherever it is starts from dark") {
        Payload pulse;
        pulse.kind = EffectKind::Pulse;
        pulse.role = Role::Dimmer;
        pulse.level = 255;
        pulse.baseIsCurrent = true;
        pulse.cycles = 1.0f;
        pulse.durationSeconds = 1.0f;
        engine.start(0b1, pulse, 0.0);
        CHECK(brightest(engine) == 0);
        engine.tick(0.5);
        CHECK(brightest(engine) == 255);
        engine.tick(1.0);
        CHECK(brightest(engine) == 0);
    }
}

TEST_CASE("a second TEST, or IDENTIFY, over a TEST puts back where the channel was before it",
          "[dmx][engine]") {
    // A hold puts back what the channel had when it was taken — and a second TEST within the first
    // one's three seconds took the first test's level for that, as did IDENTIFY's flashes back to
    // "wherever it is". The dimmer was left at full when both had let go.
    DmxEngine engine;
    engine.setPatch({takt4::dmx::fixtureFromMode("par", 3, 0, 1)}); // dimmer + RGB
    REQUIRE(at(engine, 0, 1) == 0);

    SECTION("TEST, then TEST again") {
        engine.holdChannel(0, 1, 255, 3.0, 0.0);
        engine.tick(1.0);
        engine.holdChannel(0, 1, 255, 3.0, 1.0);
        engine.tick(3.5);
        CHECK(at(engine, 0, 1) == 255); // the second is still holding
        engine.tick(5.0);
        CHECK(at(engine, 0, 1) == 0);
        CHECK(engine.running() == 0);
    }

    SECTION("TEST, then IDENTIFY") {
        engine.holdChannel(0, 1, 200, 3.0, 0.0);
        engine.tick(0.5);
        Payload flash;
        flash.kind = EffectKind::Flash;
        flash.role = Role::Dimmer;
        flash.level = 255;
        flash.baseIsCurrent = true;
        flash.curve = Curve::EaseIn;
        flash.durationSeconds = 1.0f;
        engine.start(0b1, flash, 1.0);
        engine.tick(5.0);
        CHECK(at(engine, 0, 1) == 0);
    }
}

TEST_CASE("a TEST on a laser zone's arm or clip lasts three seconds at most, and no press keeps it "
          "up longer",
          "[dmx][engine][liberation]") {
    namespace liberation = takt4::dmx::liberation;
    DmxEngine engine;
    engine.setPatch({liberation::zone("laser 1", 0, 1)});
    REQUIRE(at(engine, 0, 1) == 0); // Arm, parked disarmed

    SECTION("a hold asked for longer is cut to three seconds") {
        engine.holdChannel(0, 1, 255, 10.0, 0.0);
        engine.tick(DmxEngine::kZoneTestSeconds - 0.01);
        CHECK(at(engine, 0, 1) == 255);
        engine.tick(DmxEngine::kZoneTestSeconds);
        CHECK(at(engine, 0, 1) == 0);
    }

    SECTION("pressed again before it lets go, it still lets go when the first would have") {
        engine.holdChannel(0, 1, 255, 3.0, 0.0);
        engine.tick(2.0);
        engine.holdChannel(0, 1, 255, 3.0, 2.0);
        engine.tick(2.9);
        CHECK(at(engine, 0, 1) == 255);
        engine.tick(3.0);
        CHECK(at(engine, 0, 1) == 0);
        engine.holdChannel(0, 4, 255, 3.0, 3.5); // the clip select
        engine.holdChannel(0, 4, 255, 3.0, 6.0);
        engine.tick(6.5);
        CHECK(at(engine, 0, 4) == 0);
    }

    SECTION("pressed again after it let go, it holds again") {
        engine.holdChannel(0, 1, 255, 3.0, 0.0);
        engine.tick(3.0);
        engine.holdChannel(0, 1, 255, 3.0, 4.0);
        engine.tick(6.9);
        CHECK(at(engine, 0, 1) == 255);
        engine.tick(7.0);
        CHECK(at(engine, 0, 1) == 0);
    }

    SECTION("a zone's intensity is a level like any other, and holds as long as asked") {
        engine.holdChannel(0, 2, 255, 10.0, 0.0);
        engine.tick(9.0);
        CHECK(at(engine, 0, 2) == 255);
    }
}

TEST_CASE("a TEST on a par with no dimmer shows while a rule animates the par", "[dmx][engine]") {
    // Such a par is written from its colour and intensity every round either moves, all of its
    // channels — the one under TEST too, which showed the animation rather than the test level
    // and read as the wrong channel.
    DmxEngine engine;
    engine.setPatch({rgb("par", 1)});
    Payload red;
    red.kind = EffectKind::Color;
    red.color = Color{255, 0, 0};
    engine.start(0b1, red, 0.0, "red");
    Payload pulse;
    pulse.kind = EffectKind::Pulse;
    pulse.role = Role::Dimmer;
    pulse.level = 255;
    pulse.base = 0;
    pulse.cycles = 4.0f;
    pulse.durationSeconds = 4.0f;
    engine.start(0b1, pulse, 0.0, "pulse");
    engine.holdChannel(0, 2, 200, 1.0, 0.1); // green, which the red par shows at nothing
    for (const double t : {0.2, 0.35, 0.6, 0.85, 1.05}) {
        engine.tick(t);
        INFO("t = " << t);
        CHECK(at(engine, 0, 2) == 200);
    }
    engine.tick(1.2); // let go: the par's own green again, which is none
    CHECK(at(engine, 0, 2) == 0);
    CHECK(at(engine, 0, 1) > 0); // and the red still pulsing
}

TEST_CASE("what the rule editor says an effect reaches is what the engine starts",
          "[dmx][engine]") {
    // `dmx::effectReaches` is the editor's word for whether a color or a movement does anything on
    // a fixture; the engine's is `missed()`, an effect that wrote no channel at all. For every
    // built-in mode and three drawn by hand, the two agree for a fixed color, a hue sweep and the
    // three movements.
    std::vector<Fixture> fixtures;
    for (std::size_t m = 0; m < takt4::dmx::builtinModes().size(); ++m) {
        fixtures.push_back(
            takt4::dmx::fixtureFromMode(std::string(takt4::dmx::builtinModes()[m].name), m, 0, 1));
    }
    const auto drawn = [](std::string name, std::vector<Role> channels) {
        Fixture fixture;
        fixture.name = std::move(name);
        fixture.address = 1;
        fixture.channels = std::move(channels);
        fixture.parked.assign(fixture.channels.size(), 0);
        return fixture;
    };
    fixtures.push_back(drawn("CMY head", {Role::Dimmer, Role::Cyan, Role::Magenta, Role::Yellow}));
    fixtures.push_back(drawn("pan only", {Role::Pan}));
    fixtures.push_back(drawn("tilting bar", {Role::Dimmer, Role::Tilt}));
    takt4::dmx::FixtureSet all;
    all.set();
    for (const EffectKind kind : {EffectKind::Color, EffectKind::HueSweep, EffectKind::Position,
                                  EffectKind::Path, EffectKind::Home}) {
        for (const Fixture& fixture : fixtures) {
            DmxEngine engine;
            engine.setPatch({fixture});
            const std::uint64_t before = engine.missed();
            Payload payload;
            payload.kind = kind;
            payload.color = Color{255, 128, 0};
            payload.durationSeconds = 1.0f;
            engine.start(all, payload, 0.0, "");
            INFO(fixture.name << ", effect " << static_cast<int>(kind));
            CHECK((engine.missed() == before) == takt4::dmx::effectReaches(fixture, kind));
        }
    }
}
