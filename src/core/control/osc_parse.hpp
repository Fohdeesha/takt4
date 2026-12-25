#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

namespace takt4::control {

/// The control input's half of OSC: reading it.
///
/// `output::OscMessage` builds messages and this reads them, and they deliberately share
/// no code — building is "append and pad", reading is "check everything the sender might
/// have got wrong", and the two have almost nothing in common but the format.
///
/// **Everything arriving here came off a socket**, which is to say from anywhere on the
/// network. A malformed datagram, a truncated one, a hostile one: the only acceptable
/// answer is `std::nullopt`. Nothing here throws, allocates, or reads outside the span it
/// was given.

/// One argument, as the type tag said it was. No conversions are invented: a receiver
/// asking for an int from a string gets nothing.
struct OscArgument {
    enum class Type : char {
        Int32 = 'i',
        Float32 = 'f',
        String = 's',
        True = 'T',
        False = 'F',
    };

    Type type = Type::Int32;
    std::int32_t asInt = 0;
    float asFloat = 0.0f;
    /// Borrowed from the datagram, valid only while it is.
    std::string_view asString;
};

/// A parsed OSC 1.0 message. Borrows the buffer it was parsed from: the address and any
/// string arguments point into the datagram, which has to outlive this.
class OscView {
public:
    /// As many as `output::OscMessage` will build. A message with more is refused rather
    /// than truncated — silently dropping arguments is how a control surface ends up
    /// doing something other than what it said.
    static constexpr std::size_t kMaxArguments = 16;

    std::string_view address() const noexcept { return address_; }
    std::size_t argumentCount() const noexcept { return count_; }
    const OscArgument& argument(std::size_t index) const noexcept { return arguments_[index]; }

    /// The argument at `index` as a number, when it is one. `T` and `F` count: a Stream
    /// Deck sending a boolean means the same as one sending 1 or 0, and refusing it would
    /// be pedantry the operator pays for.
    std::optional<double> number(std::size_t index) const noexcept;

private:
    friend std::optional<OscView> parseOsc(std::span<const std::byte> packet) noexcept;

    std::string_view address_;
    OscArgument arguments_[kMaxArguments];
    std::size_t count_ = 0;
};

/// Parses one datagram, or returns nothing.
///
/// Refused: anything not a multiple of four bytes, an address that does not start with
/// '/' or is not terminated inside the packet, a type tag string that does not start with
/// ',', a tag this does not know (the argument's width would have to be guessed), an
/// argument that runs past the end, and more than `kMaxArguments`.
///
/// A message with nothing after its address is accepted as one with no arguments. OSC 1.0
/// requires the type tag string, but enough senders omit it for an address-only message
/// that refusing them would mean refusing real control surfaces.
///
/// A bundle is not a message, and returns nothing: `forEachOscMessage` opens one.
std::optional<OscView> parseOsc(std::span<const std::byte> packet) noexcept;

/// The address of a message `parseOsc` returns nothing for because of what comes after it — a type
/// it does not know, an argument cut short — so that its sender can be told. Empty when the address
/// is no good either.
std::string_view addressOf(std::span<const std::byte> packet) noexcept;

/// Bundles inside bundles opened this deep, and no deeper.
inline constexpr int kMaxBundleDepth = 4;

/// Whether `packet` is an OSC bundle: "#bundle", its terminator and a time tag, then elements.
bool isOscBundle(std::span<const std::byte> packet) noexcept;

/// Every message in `packet`, handed to `visit` in order: the packet itself when it is not a
/// bundle, or each message a bundle holds — bundles inside it opened in turn, `kMaxBundleDepth`
/// deep. **A bundle's time tag is not waited for**: what it holds is acted on as it arrives, which
/// is what a controller that bundles its messages out of habit means by them. An element that
/// runs past its bundle ends the walk there, after those before it. How many were handed over.
/// A controller that wrapped its messages in bundles used to do nothing at all, counted as
/// ignored with no word of why.
std::size_t forEachOscMessage(std::span<const std::byte> packet,
                              const std::function<void(std::span<const std::byte>)>& visit);

} // namespace takt4::control
