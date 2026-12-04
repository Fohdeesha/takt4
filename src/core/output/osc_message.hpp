#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace takt4::output {

/// What OSC 1.0 allows in an address pattern: it begins with '/', and holds no space, no
/// control character, nothing outside printable ASCII, and none of the reserved characters
/// `# * , ? [ ] { }`.
///
/// Out here rather than inside `OscMessage` because the rules build addresses from
/// templates and have to know whether what they built can be sent — and "what OSC allows"
/// must have exactly one statement in this codebase, or the two will drift and a rule will
/// happily assemble an address the encoder then refuses.
bool addressIsLegal(std::string_view address) noexcept;

/// One OSC 1.0 message, built into a fixed buffer.
///
/// The OSC encoder is takt4's own rather than a dependency, and this is why it
/// can be: a message is an address pattern, a type tag string and the arguments, each
/// null-terminated and padded with nulls to a multiple of four bytes, integers and
/// floats big-endian. There is nothing else to it, and no library is worth the
/// dependency.
///
/// Nothing here allocates. A message that would not fit, or that was given an address
/// OSC does not allow, goes invalid and stays that way rather than sending nonsense.
class OscMessage {
public:
    /// Enough for every address of takt4's namespace and its control input with room to spare;
    /// a Resolume clip address with both indices filled in is about 45 bytes.
    static constexpr std::size_t kCapacity = 256;
    static constexpr std::size_t kMaxArguments = 16;

    /// An address must begin with '/' and hold none of OSC 1.0's reserved characters
    /// (space, '#', '*', ',', '?', '[', ']', '{', '}') nor anything outside printable
    /// ASCII. One that does leaves the message invalid.
    ///
    /// **The address is kept as a view and copied only by `packet()`**, so it has to outlive the
    /// message: an address built in place — `OscMessage("/a/" + id)` — is gone by the time the
    /// packet is made (a test did this, and AddressSanitizer found it reading freed memory).
    explicit OscMessage(std::string_view address) noexcept;

    OscMessage& addInt(std::int32_t value) noexcept;
    OscMessage& addFloat(float value) noexcept;
    /// A string with a NUL inside it makes the message invalid: OSC ends a string at its first
    /// NUL, so a receiver would read only what came before it.
    OscMessage& addString(std::string_view value) noexcept;

    /// False if the address was rejected or anything since would not fit.
    bool valid() const noexcept { return valid_; }

    /// The finished packet. Empty when the message is invalid. Assembling is idempotent;
    /// adding another argument after this is called starts it over.
    std::span<const std::byte> packet() noexcept;

    std::string_view address() const noexcept { return address_; }
    std::size_t argumentCount() const noexcept { return tagCount_; }

private:
    void appendArgument(const void* bytes, std::size_t size, char tag) noexcept;

    std::string_view address_;
    std::array<char, kMaxArguments + 2> tags_{}; // ',' then one per argument
    std::size_t tagCount_ = 0;
    std::array<std::byte, kCapacity> arguments_{};
    std::size_t argumentBytes_ = 0;
    std::array<std::byte, kCapacity> packet_{};
    std::size_t packetBytes_ = 0;
    bool valid_ = true;
    bool assembled_ = false;
};

} // namespace takt4::output
