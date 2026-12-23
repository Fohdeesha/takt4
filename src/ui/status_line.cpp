#include "ui/status_line.hpp"

#include <algorithm>

namespace takt4::ui {

namespace {
constexpr const char* kJoint = "  \xC2\xB7  ";
} // namespace

void StatusLine::keep(const std::string& text, bool error, double now, std::size_t trouble) {
    if (text.empty() || (!recent_.empty() && recent_.front().line.text == text)) {
        return;
    }
    if (trouble != kTroubles && !recent_.empty() && recent_.front().trouble == trouble) {
        recent_.pop_front();
    }
    recent_.push_front(Said{now, Line{text, error}, trouble});
    if (recent_.size() > kKept) {
        recent_.pop_back();
    }
}

void StatusLine::say(const std::string& text, bool error, double now) {
    started_.clear();
    passing_.clear();
    news_ = Line{text, error};
    newsAt_ = now;
    keep(text, error, now);
}

void StatusLine::report(const std::string& text, bool error, double now) {
    if (started_.empty() || now >= startedUntil_) {
        say(text, error, now);
        return;
    }
    if (started_.find(text) == std::string::npos) {
        started_ += kJoint + text;
        keep(text, error, now);
    }
}

void StatusLine::sayFor(const std::string& text, double seconds, double now) {
    passing_ = text;
    passingUntil_ = now + seconds;
    keep(text, false, now);
}

void StatusLine::start(const std::string& text, double seconds, double now) {
    if (text.empty()) {
        return;
    }
    started_ = started_.empty() ? text : text + kJoint + started_;
    startedUntil_ = now + seconds;
    keep(text, true, now);
}

void StatusLine::raise(Trouble which, const std::string& text, double now) {
    std::string& trouble = troubles_[index(which)];
    if (trouble == text) {
        return;
    }
    trouble = text;
    if (text.empty()) {
        return;
    }
    troubleAt_ = now;
    troubleNew_ = index(which);
    passing_.clear();
    keep(text, true, now, index(which));
}

bool StatusLine::clear(Trouble which) noexcept {
    const bool was = raised(which);
    troubles_[index(which)].clear();
    return was;
}

StatusLine::Line StatusLine::shown(double now) const {
    // What it met starting, until that has been up long enough, with whatever trouble has begun
    // since: the two are both about the moment the operator is looking at.
    if (!started_.empty() && now < startedUntil_) {
        std::string all = started_;
        for (const std::string& trouble : troubles_) {
            if (!trouble.empty() && all.find(trouble) == std::string::npos) {
                all += kJoint + trouble;
            }
        }
        return Line{std::move(all), true};
    }
    if (!passing_.empty() && now < passingUntil_) {
        return Line{passing_, false};
    }
    const auto worst = std::find_if(troubles_.begin(), troubles_.end(),
                                    [](const std::string& text) { return !text.empty(); });
    if (worst == troubles_.end()) {
        return started_.empty() ? news_ : Line{started_, true};
    }
    // The newest thing said, while it is new: a trouble that has just begun, or what a press did.
    if (troubleAt_ >= newsAt_) {
        if (now - troubleAt_ < kNewsSeconds && !troubles_[troubleNew_].empty()) {
            return Line{troubles_[troubleNew_], true};
        }
    } else if (now - newsAt_ < kNewsSeconds) {
        return news_;
    }
    return Line{*worst, true};
}

} // namespace takt4::ui
