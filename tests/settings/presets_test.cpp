#include "core/io/utf8.hpp"
#include "core/settings/presets.hpp"
#include "core/settings/settings.hpp"

#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using takt4::settings::findPreset;
using takt4::settings::listPresets;
using takt4::settings::presetNameProblem;

namespace {

/// A file of `text` at `path`, as something other than takt4 would leave one.
void writeFile(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

} // namespace

TEST_CASE("a preset's name is one a file can have on every system takt4 runs on", "[settings]") {
    for (const char* good : {"Friday late set", "v1.2", "Caf\xC3\xA9 \xE2\x80\x94 lasers", "COM10",
                             "CONSOLE", "a.CON", "1"}) {
        INFO(good);
        CHECK(presetNameProblem(good).empty());
    }
    CHECK(presetNameProblem(std::string(64, 'x')).empty());
    for (const std::string& bad : {std::string(),
                                   std::string(65, 'x'),
                                   std::string("a/b"),
                                   std::string("a\\b"),
                                   std::string("a:b"),
                                   std::string("why?"),
                                   std::string("\"quoted\""),
                                   std::string("a*"),
                                   std::string("<b>"),
                                   std::string("a|b"),
                                   std::string(".hidden"),
                                   std::string("end."),
                                   std::string("end "),
                                   std::string("CON"),
                                   std::string("con"),
                                   std::string("Nul"),
                                   std::string("COM1"),
                                   std::string("lpt9.show"),
                                   std::string("tab\there"),
                                   std::string("\xFF\xFE")}) {
        INFO(takt4::io::validUtf8(bad));
        CHECK_FALSE(presetNameProblem(bad).empty());
    }
    CHECK(takt4::settings::trimmedPresetName("  Friday late set \t") == "Friday late set");
}

TEST_CASE("a preset holds the show and not the machine, is listed by its name, and loads as it "
          "was saved",
          "[settings]") {
    const takt4::test::TempDir temp;
    const std::filesystem::path folder = temp.path() / "presets"; // made by the first save
    takt4::settings::Settings show;
    show.preset.phraseBars = 12;
    show.preset.oscPrefix = "/show";
    show.preset.externalBeatsPerBar = 3;
    show.machine.oscControlPort = 9123; // this desk's, and no preset's
    show.machine.deviceName = "MOTU Pro Audio";
    // As a show is when it has been loaded once: with the Link output every loaded one is given.
    show = takt4::settings::fromJson(takt4::settings::toJson(show));
    const std::string name = "Caf\xC3\xA9 \xE2\x80\x94 lasers";

    std::string problem;
    REQUIRE(takt4::settings::savePreset(show.preset, folder, name, problem));
    CHECK(problem.empty());
    const std::filesystem::path file = takt4::settings::presetFile(folder, name);
    REQUIRE(std::filesystem::exists(file));
    // Named as typed, on disk and in the list, accents and dash and all.
    CHECK(takt4::io::pathText(file.filename()) == name + ".json");
    CHECK(listPresets(folder) == std::vector<std::string>{name});

    std::string text;
    {
        std::ifstream in(file, std::ios::binary); // closed again before the file is replaced
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    CHECK(text.find("\"machine\"") == std::string::npos);
    CHECK(text.find("9123") == std::string::npos);
    CHECK(text.find("MOTU") == std::string::npos);

    const takt4::settings::Loaded loaded = takt4::settings::loadChecked(file);
    REQUIRE(loaded.status == takt4::settings::LoadStatus::Loaded);
    CHECK_FALSE(loaded.settings.machine.inFile);
    CHECK(loaded.settings.preset.phraseBars == 12);
    CHECK(loaded.settings.preset.oscPrefix == "/show");
    CHECK(loaded.settings.preset.externalBeatsPerBar == 3);
    CHECK(takt4::settings::presetJson(loaded.settings.preset) ==
          takt4::settings::presetJson(show.preset));

    // Saved again under the same name, it is the same one, replaced.
    show.preset.phraseBars = 16;
    REQUIRE(takt4::settings::savePreset(show.preset, folder, name, problem));
    CHECK(listPresets(folder).size() == 1);
    CHECK(takt4::settings::loadChecked(file).settings.preset.phraseBars == 16);
}

TEST_CASE("the presets are the folder's settings files by name, sorted, and nothing else",
          "[settings]") {
    const takt4::test::TempDir temp;
    const std::filesystem::path folder = temp.path();
    const takt4::settings::Preset preset;
    std::string problem;
    for (const char* name : {"beta", "Alpha", "gamma"}) {
        REQUIRE(takt4::settings::savePreset(preset, folder, name, problem));
    }
    writeFile(folder / "delta.JSON", takt4::settings::presetJson(preset)); // a shouted extension
    writeFile(folder / "notes.txt", "not a preset");
    writeFile(folder / ".hidden.json", "{}");
    std::filesystem::create_directories(folder / "folder.json");
    CHECK(listPresets(folder) == std::vector<std::string>{"Alpha", "beta", "delta", "gamma"});
    CHECK(listPresets(temp.path() / "not there").empty());
    CHECK(listPresets({}).empty());

    // A bad name is refused before anything is written.
    CHECK_FALSE(takt4::settings::savePreset(preset, folder, "a/b", problem));
    CHECK_FALSE(problem.empty());
    CHECK_FALSE(takt4::settings::savePreset(preset, {}, "fine", problem));
    CHECK(listPresets(folder).size() == 4);
}

TEST_CASE("a preset is found by its name, or by its name in another case when only one has it",
          "[settings]") {
    const std::vector<std::string> names{"Alpha", "beta", "Show", "show"};
    CHECK(findPreset(names, "Alpha") == "Alpha");
    CHECK(findPreset(names, "alpha") == "Alpha");
    CHECK(findPreset(names, "BETA") == "beta");
    CHECK(findPreset(names, "  beta ") == "beta"); // as typed, spaces and all
    CHECK(findPreset(names, "Show") == "Show");    // spelled exactly: that one
    CHECK(findPreset(names, "show") == "show");
    CHECK_FALSE(findPreset(names, "SHOW")); // two in another case: neither is meant more
    CHECK_FALSE(findPreset(names, "gamma"));
    CHECK_FALSE(findPreset(names, ""));
    CHECK_FALSE(findPreset({}, "Alpha"));
}

TEST_CASE("presets kept in another folder are brought to one that is not there yet, all or none",
          "[settings]") {
    // A Mac app that was moved kept its settings and lost its presets, which stayed behind.
    const takt4::test::TempDir dir;
    const std::filesystem::path from = dir.path() / "library" / "presets";
    const std::filesystem::path to = dir.path() / "applications" / "presets";
    CHECK_FALSE(takt4::settings::bringPresets(from, to)); // none to bring
    CHECK_FALSE(std::filesystem::exists(to));
    std::string problem;
    takt4::settings::Preset preset;
    REQUIRE(takt4::settings::savePreset(preset, from, "Friday", problem));
    REQUIRE(takt4::settings::savePreset(preset, from, "Saturday", problem));
    // What an earlier try left when it stopped part-way is no preset of anybody's.
    std::filesystem::create_directories(dir.path() / "applications" / "presets.copying");
    std::ofstream(dir.path() / "applications" / "presets.copying" / "Half.json") << "{";
    CHECK(takt4::settings::bringPresets(from, to));
    CHECK(takt4::settings::listPresets(to) == std::vector<std::string>{"Friday", "Saturday"});
    CHECK(takt4::settings::listPresets(from).size() == 2); // left where they were
    CHECK_FALSE(std::filesystem::exists(dir.path() / "applications" / "presets.copying"));

    // Once only: one deleted since does not come back, and one saved since is not written over.
    REQUIRE(takt4::settings::deletePreset(to, "Friday", problem));
    CHECK_FALSE(takt4::settings::bringPresets(from, to));
    CHECK(takt4::settings::listPresets(to) == std::vector<std::string>{"Saturday"});
    CHECK_FALSE(takt4::settings::bringPresets(to, to));
}

TEST_CASE("deleting a preset deletes its file and no other", "[settings]") {
    const takt4::test::TempDir temp;
    const std::filesystem::path folder = temp.path() / "presets";
    const takt4::settings::Preset preset;
    std::string problem;
    REQUIRE(takt4::settings::savePreset(preset, folder, "keep", problem));
    REQUIRE(takt4::settings::savePreset(preset, folder, "gone", problem));
    writeFile(temp.path() / "settings.json", "{}"); // beside the folder, as the real one is

    REQUIRE(takt4::settings::deletePreset(folder, "gone", problem));
    CHECK(listPresets(folder) == std::vector<std::string>{"keep"});
    CHECK_FALSE(takt4::settings::deletePreset(folder, "gone", problem));
    CHECK(problem == "no preset \"gone\"");
    // A name that is not one never reaches outside the folder.
    CHECK_FALSE(takt4::settings::deletePreset(folder, "../settings", problem));
    CHECK_FALSE(problem.empty());
    CHECK(std::filesystem::exists(temp.path() / "settings.json"));
    CHECK(listPresets(folder) == std::vector<std::string>{"keep"});
}

TEST_CASE("the presets asked for and not waited for are the ones listed", "[settings][presets]") {
    const takt4::test::TempDir dir;
    takt4::settings::PresetLook look;
    CHECK_FALSE(look.take());
    const auto found = [&look] {
        std::optional<std::vector<std::string>> names;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!names && std::chrono::steady_clock::now() < until) {
            names = look.take();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(names);
        return *names;
    };
    look.ask(dir.path());
    CHECK(found().empty());
    CHECK_FALSE(look.take()); // once
    std::ofstream(dir.path() / "Friday.json") << "{}";
    look.ask(dir.path());
    look.ask(dir.path()); // one at a time
    CHECK(found() == std::vector<std::string>{"Friday"});
    look.ask(dir.path() / "no such folder");
    CHECK(found().empty());
    // One asked for before the folder was listed again is not the news it looks like.
    look.ask(dir.path());
    look.forget();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_FALSE(look.take());
    look.ask(dir.path());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    look.forget(); // nor one that had come back already
    CHECK_FALSE(look.take());
    look.ask(dir.path());
    CHECK(found() == std::vector<std::string>{"Friday"});
    look.ask(dir.path()); // and gone while it looks
}
