#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>

namespace takt4::ui {

/// **What the window's one status line says, and who may change it.**
///
/// Two kinds of thing are said there. **News** has happened: a show saved, an output that will not
/// open, a remote command carried out. **Trouble** is so for as long as it lasts: no audio, a
/// driver that has stopped answering, settings that are not being kept. They shared one string and
/// the last written won, so "changes are not being kept" went at the next START and an outage's
/// line went for up to half a minute whenever a show controller asked anything.
///
/// So trouble is raised and cleared by name, and what the line says is worked out: the newest news
/// for `kNewsSeconds`, and then whatever trouble there is, the most pressing first. With no trouble
/// the last news stays, as it always did.
///
/// **What the window met starting** is held for a while (`start`): what the window then finds out
/// on its own joins it rather than writing it away before anybody could have read it, and anything
/// the operator does replaces it.
///
/// Pure: times in, words out.
class StatusLine {
public:
    /// The troubles there are, the most pressing first.
    enum class Trouble : std::uint8_t {
        Driver,   ///< the audio driver has stopped answering
        Input,    ///< no audio, or an input left as it is
        Stereo,   ///< a pair that cancels, or half of one
        Autosave, ///< changes are not being kept
        Outputs,  ///< an output that will not open, or reaches nothing
    };
    static constexpr std::size_t kTroubles = 5;

    /// How long news stands in front of a trouble there is: long enough to read what a press did.
    static constexpr double kNewsSeconds = 8.0;
    /// How many lines `recent` keeps.
    static constexpr std::size_t kKept = 12;

    struct Line {
        std::string text;
        bool error = false;
        friend bool operator==(const Line&, const Line&) = default;
    };
    struct Said {
        double at = 0.0;
        Line line;
        /// Which trouble it was, or `kTroubles` for news.
        std::size_t trouble = kTroubles;
    };

    /// News. Lets go of what the window met starting.
    void say(const std::string& text, bool error, double now);
    /// News the window found out by itself, which joins what it met starting while that is held.
    void report(const std::string& text, bool error, double now);
    /// News that is over in `seconds`, whatever else there is: the line then goes back to what it
    /// said before.
    void sayFor(const std::string& text, double seconds, double now);
    /// What the window met starting, held for `seconds`. In front of any already held.
    void start(const std::string& text, double seconds, double now);

    /// There is this trouble, in these words: news when it starts and when the words change.
    void raise(Trouble which, const std::string& text, double now);
    /// It is over. Whether there was any.
    bool clear(Trouble which) noexcept;
    bool raised(Trouble which) const noexcept { return !troubles_[index(which)].empty(); }
    const std::string& troubleText(Trouble which) const noexcept { return troubles_[index(which)]; }

    /// What the line says now.
    Line shown(double now) const;
    /// Whether the last news was bad: an error that stays until something else is said.
    bool lastWasError() const noexcept { return news_.error; }
    /// The last lines said, news and trouble, the newest first. A trouble whose words change is one
    /// line, the latest: an outage says how long it has been at every try, and an hour of them
    /// wrote everything before it out of the list.
    const std::deque<Said>& recent() const noexcept { return recent_; }

private:
    static constexpr std::size_t index(Trouble which) noexcept {
        return static_cast<std::size_t>(which);
    }
    void keep(const std::string& text, bool error, double now, std::size_t trouble = kTroubles);

    Line news_;
    double newsAt_ = 0.0;
    std::string passing_;
    double passingUntil_ = 0.0;
    std::string started_;
    double startedUntil_ = 0.0;
    std::array<std::string, kTroubles> troubles_;
    /// When a trouble was last raised or its words changed: then it is the news.
    double troubleAt_ = 0.0;
    std::size_t troubleNew_ = 0;
    std::deque<Said> recent_;
};

} // namespace takt4::ui
