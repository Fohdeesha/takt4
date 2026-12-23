#include "ui/status_line.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

using takt4::ui::StatusLine;
using Trouble = takt4::ui::StatusLine::Trouble;

// What the window's one status line says, worked out from what has been said and what is wrong.

TEST_CASE("news is in front of a trouble for a moment, and the trouble is said again after it",
          "[status]") {
    // They shared one string and the last written won: "changes are not being kept" went at the
    // next START, and an outage's line at anything a show controller asked, for up to half a
    // minute.
    StatusLine line;
    line.raise(Trouble::Autosave, "Changes are not being kept", 10.0);
    CHECK(line.shown(10.0) == StatusLine::Line{"Changes are not being kept", true});
    line.say("Exported to rig.json", false, 20.0);
    CHECK(line.shown(20.0) == StatusLine::Line{"Exported to rig.json", false});
    CHECK(line.shown(20.0 + StatusLine::kNewsSeconds - 0.1).text == "Exported to rig.json");
    CHECK(line.shown(20.0 + StatusLine::kNewsSeconds + 0.1) ==
          StatusLine::Line{"Changes are not being kept", true});
    // Over: the last news is what stands, as it does with nothing wrong.
    CHECK(line.clear(Trouble::Autosave));
    CHECK_FALSE(line.clear(Trouble::Autosave));
    CHECK(line.shown(60.0) == StatusLine::Line{"Exported to rig.json", false});
    CHECK(line.shown(6000.0) == StatusLine::Line{"Exported to rig.json", false});
}

TEST_CASE("the worst of several troubles is the one that stands", "[status]") {
    StatusLine line;
    line.raise(Trouble::Outputs, "Two outputs will not open", 1.0);
    line.raise(Trouble::Input, "No audio", 2.0);
    CHECK(line.shown(2.0).text == "No audio");
    // A lesser one that begins later is news, and then gives way.
    line.raise(Trouble::Autosave, "Changes are not being kept", 30.0);
    CHECK(line.shown(31.0).text == "Changes are not being kept");
    CHECK(line.shown(39.0).text == "No audio");
    // One whose words change is news again; one said again in the same words is not.
    line.raise(Trouble::Outputs, "Three outputs will not open", 50.0);
    CHECK(line.shown(51.0).text == "Three outputs will not open");
    line.raise(Trouble::Outputs, "Three outputs will not open", 57.0);
    CHECK(line.shown(58.5).text == "No audio");
    // The worst over, the next stands.
    (void)line.clear(Trouble::Input);
    CHECK(line.shown(70.0).text == "Changes are not being kept");
    // One cleared while it is the news leaves nothing of itself.
    line.raise(Trouble::Driver, "The driver has stopped answering", 80.0);
    (void)line.clear(Trouble::Driver);
    CHECK(line.shown(80.5).text == "Changes are not being kept");
}

TEST_CASE("what the window met starting is held, joined, and gives way to the operator",
          "[status]") {
    StatusLine line;
    line.start("settings.json is damaged", 10.0, 0.0);
    line.start("The MIDI port is not there", 10.0, 0.0); // in front of the one before
    line.report("An output cannot be reached", true, 3.0);
    const std::string held = line.shown(4.0).text;
    CHECK(held.find("The MIDI port") < held.find("settings.json is damaged"));
    CHECK(held.find("settings.json is damaged") < held.find("An output cannot be reached"));
    CHECK(line.shown(4.0).error);
    // A trouble that begins meanwhile joins it rather than waiting behind it.
    line.raise(Trouble::Input, "No audio", 5.0);
    CHECK(line.shown(5.0).text.find("No audio") != std::string::npos);
    CHECK(line.shown(5.0).text.find("settings.json is damaged") != std::string::npos);
    (void)line.clear(Trouble::Input);
    // Past its time it still stands, until something is said.
    CHECK(line.shown(60.0).text == held);
    line.report("The output is back", false, 61.0);
    CHECK(line.shown(61.0).text == "The output is back");

    // And whatever the operator does is said at once, held or not.
    StatusLine other;
    other.start("settings.json is damaged", 10.0, 0.0);
    other.say("Saved", false, 1.0);
    CHECK(other.shown(1.0) == StatusLine::Line{"Saved", false});
}

TEST_CASE("news for a while gives the line back to what it said before", "[status]") {
    StatusLine line;
    line.say("Saved", false, 0.0);
    line.sayFor("In 1 and In 2 are fine again", 10.0, 5.0);
    CHECK(line.shown(14.9).text == "In 1 and In 2 are fine again");
    CHECK(line.shown(15.1).text == "Saved");
    // Something said meanwhile is not taken away when its time is up.
    line.sayFor("In 1 and In 2 are fine again", 10.0, 20.0);
    line.say("Exported", false, 22.0);
    CHECK(line.shown(23.0).text == "Exported");
    CHECK(line.shown(40.0).text == "Exported");
}

TEST_CASE("the last lines said are kept, one for a trouble however often it is said", "[status]") {
    StatusLine line;
    line.say("Saved", false, 0.0);
    for (int i = 0; i < 100; ++i) {
        line.raise(Trouble::Input, "No audio for " + std::to_string(i) + " s", i);
    }
    REQUIRE(line.recent().size() == 2);
    CHECK(line.recent()[0].line.text == "No audio for 99 s");
    CHECK(line.recent()[0].at == 99.0);
    CHECK(line.recent()[1].line.text == "Saved");
    // News between two of them leaves both.
    line.say("Exported", false, 100.0);
    line.raise(Trouble::Input, "No audio for 101 s", 101.0);
    REQUIRE(line.recent().size() == 4);
    CHECK(line.recent()[1].line.text == "Exported");
    CHECK(line.recent()[2].line.text == "No audio for 99 s");
    for (int i = 0; i < 50; ++i) {
        line.say("line " + std::to_string(i), false, 200.0 + i);
    }
    CHECK(line.recent().size() == StatusLine::kKept);
    CHECK(line.recent().front().line.text == "line 49");
}
