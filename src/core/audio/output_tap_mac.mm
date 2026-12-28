#include "core/audio/output_tap.hpp"

#include "core/audio/callback_clock.hpp"
#include "core/audio/callback_gate.hpp"
#include "core/audio/portaudio_session.hpp"
#include "core/audio/tap_health.hpp"

#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace takt4::audio::detail {
namespace {

/// The most frames handed on at once; a longer buffer goes on in pieces.
constexpr std::size_t kMaxFrames = 4096;
/// How long without a buffer is an output that has gone: a little under what `InputWatchdog` calls
/// silence, so that it is known for gone by the time it is asked about.
constexpr std::int64_t kGoneNanos = 400'000'000;
/// How often it is seen whether a capture is suspect, and how long another is compared with it: so
/// many buffers, or this long.
constexpr std::uint64_t kMendEvery = 50 * NSEC_PER_MSEC;
constexpr std::uint32_t kCompareBuffers = 8;
constexpr std::int64_t kCompareNanos = 400'000'000;

AudioObjectPropertyAddress global(AudioObjectPropertySelector selector) noexcept {
    return {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

std::string text(AudioObjectID object, AudioObjectPropertySelector selector) {
    const AudioObjectPropertyAddress address = global(selector);
    CFStringRef value = nullptr;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) != noErr ||
        value == nullptr) {
        return {};
    }
    const CFIndex most =
        CFStringGetMaximumSizeForEncoding(CFStringGetLength(value), kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<std::size_t>(most), '\0');
    const bool copied = CFStringGetCString(value, out.data(), most, kCFStringEncodingUTF8);
    out.resize(copied ? std::strlen(out.c_str()) : 0);
    CFRelease(value);
    return out;
}

/// The channels of each stream `device` plays, in order.
std::vector<int> outputStreams(AudioObjectID device) {
    const AudioObjectPropertyAddress address{kAudioDevicePropertyStreamConfiguration,
                                             kAudioObjectPropertyScopeOutput,
                                             kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr ||
        size < offsetof(AudioBufferList, mBuffers)) {
        return {};
    }
    std::vector<std::max_align_t> storage(size / sizeof(std::max_align_t) + 1);
    auto* const list = reinterpret_cast<AudioBufferList*>(storage.data());
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, list) != noErr) {
        return {};
    }
    std::vector<int> streams;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
        streams.push_back(static_cast<int>(list->mBuffers[i].mNumberChannels));
    }
    return streams;
}

double nominalRate(AudioObjectID device) noexcept {
    const AudioObjectPropertyAddress address = global(kAudioDevicePropertyNominalSampleRate);
    Float64 rate = 0.0;
    UInt32 size = sizeof(rate);
    return AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &rate) == noErr ? rate
                                                                                           : 0.0;
}

constexpr AudioObjectPropertyAddress kIsAlive{kAudioDevicePropertyDeviceIsAlive,
                                              kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain};

/// Whether `device` is still there; one that has gone is an error to ask about, too.
bool isAlive(AudioObjectID device) noexcept {
    UInt32 alive = 0;
    UInt32 size = sizeof(alive);
    return AudioObjectGetPropertyData(device, &kIsAlive, 0, nullptr, &size, &alive) == noErr &&
           alive != 0;
}

std::vector<AudioObjectID> allDevices() {
    const AudioObjectPropertyAddress address = global(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &size) !=
        noErr) {
        return {};
    }
    std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size,
                                   ids.data()) != noErr) {
        return {};
    }
    ids.resize(size / sizeof(AudioObjectID));
    return ids;
}

[[noreturn]] void refused(const char* what, OSStatus status) {
    throw PortAudioError(paUnanticipatedHostError, std::string("macOS would not ") + what +
                                                       " (error " + std::to_string(status) + ")");
}

} // namespace

std::vector<TappableOutput> tappableOutputs() {
    std::vector<TappableOutput> outputs;
    if (@available(macOS 14.2, *)) {
        @autoreleasepool {
            for (const AudioObjectID device : allDevices()) {
                TappableOutput output;
                for (const int channels : outputStreams(device)) {
                    output.channels += channels;
                }
                output.uid = text(device, kAudioDevicePropertyDeviceUID);
                output.name = text(device, kAudioObjectPropertyName);
                output.sampleRate = nominalRate(device);
                if (output.channels > 0 && !output.uid.empty() && !output.name.empty() &&
                    output.sampleRate > 0.0) {
                    outputs.push_back(std::move(output));
                }
            }
        }
    }
    // **No two of one name**, since an input is found again by its name: two monitors of a kind are
    // called the same, and the first was opened in place of the second after every launch.
    // Numbered by their ids, which stay as they are, not by the order Core Audio lists them in.
    std::vector<std::string> names;
    for (const TappableOutput& output : outputs) {
        names.push_back(output.name);
    }
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        std::size_t before = 0;
        for (std::size_t j = 0; j < outputs.size(); ++j) {
            before += names[j] == names[i] && outputs[j].uid < outputs[i].uid ? 1 : 0;
        }
        if (before > 0) {
            outputs[i].name += " (" + std::to_string(before + 1) + ")";
        }
    }
    return outputs;
}

namespace {

/// Whether any program is playing anything: with none, silence is only that.
bool anythingPlays() {
    if (@available(macOS 14.2, *)) {
        const AudioObjectPropertyAddress list = global(kAudioHardwarePropertyProcessObjectList);
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &list, 0, nullptr, &size) !=
            noErr) {
            return true;
        }
        std::vector<AudioObjectID> programs(size / sizeof(AudioObjectID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &list, 0, nullptr, &size,
                                       programs.data()) != noErr) {
            return true;
        }
        programs.resize(size / sizeof(AudioObjectID));
        const AudioObjectPropertyAddress running = global(kAudioProcessPropertyIsRunningOutput);
        return std::any_of(programs.begin(), programs.end(), [&](AudioObjectID program) {
            UInt32 plays = 0;
            UInt32 bytes = sizeof(plays);
            return AudioObjectGetPropertyData(program, &running, 0, nullptr, &bytes, &plays) ==
                       noErr &&
                   plays != 0;
        });
    }
    return true;
}

} // namespace

struct OutputTap::Impl {
    /// One capture: a tap for each of the output's streams, and the device they are read through.
    struct Capture {
        Impl& owner;
        std::vector<AudioObjectID> taps;
        AudioObjectID aggregate = kAudioObjectUnknown;
        AudioDeviceIOProcID proc = nullptr;
        int channels = 0;
        double sampleRate = 0.0;
        double inputLatency = 0.0;
        TapHealth health;
        CallbackGate gate;

        explicit Capture(Impl& impl) : owner(impl) { open(); }
        ~Capture() { close(); }
        Capture(const Capture&) = delete;
        Capture& operator=(const Capture&) = delete;

        void open();
        void start() {
            if (const OSStatus status = AudioDeviceStart(aggregate, proc); status != noErr) {
                refused("start listening to that output", status);
            }
        }
        void stop() noexcept { AudioDeviceStop(aggregate, proc); }
        void close() noexcept {
            if (proc != nullptr) {
                stop();
                AudioDeviceDestroyIOProcID(aggregate, proc);
            }
            if (aggregate != kAudioObjectUnknown) {
                AudioHardwareDestroyAggregateDevice(aggregate);
            }
            if (@available(macOS 14.2, *)) {
                for (const AudioObjectID tap : taps) {
                    AudioHardwareDestroyProcessTap(tap);
                }
            }
        }
    };

    PaStreamCallback* callback = nullptr;
    void* user = nullptr;
    std::string uid;
    /// What the output was opened with; `capture` may be another by now, and is one just like it.
    int channels = 0;
    double sampleRate = 0.0;
    double inputLatency = 0.0;
    std::atomic<bool> started{false};
    /// The output itself.
    AudioObjectID device = kAudioObjectUnknown;
    /// **It has gone**, unplugged or switched off: measured, macOS goes on sending buffers of
    /// silence for it, so nothing in what comes would say so. Set by `onAlive`, on a queue of its
    /// own, which may still be about to when this is destroyed: so it is shared with it.
    std::shared_ptr<std::atomic<bool>> gone = std::make_shared<std::atomic<bool>>(false);
    dispatch_queue_t queue = nullptr;
    AudioObjectPropertyListenerBlock onAlive = nil;
    /// When the last buffer that could be read came, or the start before any, on
    /// `CallbackClock::steadyNanos`: an output that has changed its channels is one to open again.
    std::atomic<std::int64_t> lastNanos{0};
    /// An output of several streams comes as a buffer for each, which are put side by side here.
    std::vector<float> together;

    std::unique_ptr<Capture> capture;
    /// The one whose buffers go on. Another is only ever put here once the last one's gate is shut,
    /// so no two of them call back at once.
    std::atomic<Capture*> heard{nullptr};
    /// `TapHealth` asks for another to compare with, and `mend`, on `queue`, sees to it. Only on
    /// macOS 26 and later, where a capture can go deaf.
    std::atomic<bool> suspect{false};
    dispatch_source_t mending = nullptr;

    void watch(AudioObjectID output) {
        device = output;
        queue = dispatch_queue_create("takt4.output", DISPATCH_QUEUE_SERIAL);
        const std::shared_ptr<std::atomic<bool>> flag = gone;
        onAlive = [^(UInt32, const AudioObjectPropertyAddress*) {
          flag->store(!isAlive(output), std::memory_order_relaxed);
        } copy];
        (void)AudioObjectAddPropertyListenerBlock(device, &kIsAlive, queue, onAlive);
    }

    ~Impl() {
        stop();
        capture.reset();
        if (queue != nullptr) {
            AudioObjectRemovePropertyListenerBlock(device, &kIsAlive, queue, onAlive);
            [onAlive release];
            dispatch_release(queue);
        }
    }

    void start() {
        lastNanos.store(CallbackClock::steadyNanos(), std::memory_order_relaxed);
        capture->start();
        started = true;
        if (@available(macOS 26.0, *)) {
            if (mending == nullptr) {
                mending = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
                dispatch_source_set_timer(mending, DISPATCH_TIME_NOW, kMendEvery, kMendEvery / 5);
                dispatch_source_set_event_handler(mending, ^{
                  mend();
                });
                dispatch_resume(mending);
            }
        }
    }

    void stop() noexcept {
        if (mending != nullptr) {
            dispatch_source_cancel(mending);
            dispatch_sync(queue, ^{
                          }); // what it had begun is done
            dispatch_release(mending);
            mending = nullptr;
        }
        if (started) {
            capture->stop();
            started = false;
        }
    }

    /// Opens another capture beside the one in use, and changes over to it **if it hears what that
    /// one does not**. Where they hear alike it was a pause, and the new one is let go. On `queue`.
    void mend() noexcept {
        if (!suspect.exchange(false, std::memory_order_relaxed) ||
            gone->load(std::memory_order_relaxed) ||
            (capture->health.sound() == TapHealth::Sound::Quiet && !anythingPlays())) {
            return;
        }
        try {
            auto next = std::make_unique<Capture>(*this);
            if (next->channels != channels || next->sampleRate != sampleRate) {
                return; // the output has changed, which is `active`'s to say, or the watchdog's
            }
            next->start();
            const std::int64_t from = CallbackClock::steadyNanos();
            while (next->health.buffers() < kCompareBuffers &&
                   CallbackClock::steadyNanos() - from < kCompareNanos) {
                [NSThread sleepForTimeInterval:0.005];
            }
            if (next->health.sound() != TapHealth::Sound::Whole ||
                capture->health.sound() == TapHealth::Sound::Whole) {
                return;
            }
            (void)capture->gate.close();
            heard.store(next.get(), std::memory_order_release);
            capture = std::move(next); // and the one before it stops, and goes
        } catch (const std::exception&) {
            // Not now: it goes on with the one it has, and asks again.
        }
    }

    static OSStatus onBuffers(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* input,
                              const AudioTimeStamp*, AudioBufferList*, const AudioTimeStamp*,
                              void* self) noexcept {
        auto& from = *static_cast<Capture*>(self);
        const CallbackGate::Pass pass(from.gate);
        if (pass.admitted()) {
            from.owner.take(input, from);
        }
        return noErr;
    }

    void take(const AudioBufferList* input, Capture& from) noexcept {
        if (gone->load(std::memory_order_relaxed) || input == nullptr ||
            input->mNumberBuffers == 0) {
            return;
        }
        UInt32 found = 0;
        std::size_t frames = SIZE_MAX;
        for (UInt32 b = 0; b < input->mNumberBuffers; ++b) {
            const AudioBuffer& buffer = input->mBuffers[b];
            if (buffer.mNumberChannels == 0 || buffer.mData == nullptr) {
                return;
            }
            found += buffer.mNumberChannels;
            frames = std::min(frames, static_cast<std::size_t>(buffer.mDataByteSize) /
                                          (sizeof(float) * buffer.mNumberChannels));
        }
        // Another layout than the one opened: not to be read as this one.
        if (found != static_cast<UInt32>(channels) || frames == 0) {
            return;
        }
        const std::int64_t now = CallbackClock::steadyNanos();
        TapHealth::Extent sounds;
        for (UInt32 b = 0; b < input->mNumberBuffers; ++b) {
            sounds.add(static_cast<const float*>(input->mBuffers[b].mData), frames,
                       input->mBuffers[b].mNumberChannels);
        }
        const bool ask = from.health.onBuffer(sounds, frames, now);
        if (heard.load(std::memory_order_acquire) != &from) {
            return; // the other of two, while they are compared
        }
        if (ask) {
            suspect.store(true, std::memory_order_relaxed);
        }
        lastNanos.store(now, std::memory_order_relaxed);
        const auto stride = static_cast<std::size_t>(channels);
        for (std::size_t first = 0; first < frames; first += kMaxFrames) {
            const std::size_t count = std::min(frames - first, kMaxFrames);
            const float* out = static_cast<const float*>(input->mBuffers[0].mData) + first * stride;
            if (input->mNumberBuffers > 1) {
                std::size_t at = 0;
                for (UInt32 b = 0; b < input->mNumberBuffers; ++b) {
                    const std::size_t wide = input->mBuffers[b].mNumberChannels;
                    const float* in =
                        static_cast<const float*>(input->mBuffers[b].mData) + first * wide;
                    for (std::size_t i = 0; i < count; ++i) {
                        std::copy_n(in + i * wide, wide, together.data() + i * stride + at);
                    }
                    at += wide;
                }
                out = together.data();
            }
            (void)callback(out, nullptr, static_cast<unsigned long>(count), nullptr, 0, user);
        }
    }
};

void OutputTap::Impl::Capture::open() {
    if (@available(macOS 14.2, *)) {
        @autoreleasepool {
            try {
                NSString* const deviceUid = [NSString stringWithUTF8String:owner.uid.c_str()];
                NSMutableArray* const listed = [NSMutableArray array];
                const std::vector<int> streams = outputStreams(owner.device);
                for (std::size_t i = 0; i < streams.size(); ++i) {
                    // By name, so that a Mac without the class still starts takt4.
                    CATapDescription* const blank = [NSClassFromString(@"CATapDescription") alloc];
                    CATapDescription* const tap =
                        [[blank initExcludingProcesses:@[]
                                          andDeviceUID:deviceUid
                                            withStream:static_cast<NSInteger>(i)] autorelease];
                    tap.name = @"takt4";
                    tap.privateTap = YES;
                    tap.muteBehavior = CATapUnmuted;
                    AudioObjectID made = kAudioObjectUnknown;
                    if (const OSStatus status = AudioHardwareCreateProcessTap(tap, &made);
                        status != noErr) {
                        refused("let takt4 hear that output", status);
                    }
                    taps.push_back(made);
                    [listed addObject:@{
                        @kAudioSubTapUIDKey : tap.UUID.UUIDString,
                        @kAudioSubTapDriftCompensationKey : @(i > 0)
                    }];

                    AudioStreamBasicDescription format{};
                    const AudioObjectPropertyAddress address = global(kAudioTapPropertyFormat);
                    UInt32 size = sizeof(format);
                    if (const OSStatus status =
                            AudioObjectGetPropertyData(made, &address, 0, nullptr, &size, &format);
                        status != noErr) {
                        refused("say what that output plays", status);
                    }
                    if (format.mFormatID != kAudioFormatLinearPCM || format.mBitsPerChannel != 32 ||
                        (format.mFormatFlags & kAudioFormatFlagIsFloat) == 0) {
                        throw PortAudioError(paSampleFormatNotSupported,
                                             "that output plays in a format takt4 does not read");
                    }
                    channels += static_cast<int>(format.mChannelsPerFrame);
                    sampleRate = format.mSampleRate;
                }

                NSDictionary* const described = @{
                    @kAudioAggregateDeviceNameKey : @"takt4",
                    @kAudioAggregateDeviceUIDKey : [[NSUUID UUID] UUIDString],
                    @kAudioAggregateDeviceIsPrivateKey : @YES,
                    @kAudioAggregateDeviceIsStackedKey : @NO,
                    // Off, so that buffers come while nothing plays: see `active`.
                    @kAudioAggregateDeviceTapAutoStartKey : @NO,
                    @kAudioAggregateDeviceTapListKey : listed
                };
                if (const OSStatus status = AudioHardwareCreateAggregateDevice(
                        reinterpret_cast<CFDictionaryRef>(described), &aggregate);
                    status != noErr) {
                    refused("open that output to listen to", status);
                }
                UInt32 frames = 0;
                UInt32 size = sizeof(frames);
                const AudioObjectPropertyAddress address =
                    global(kAudioDevicePropertyBufferFrameSize);
                if (AudioObjectGetPropertyData(aggregate, &address, 0, nullptr, &size, &frames) ==
                        noErr &&
                    sampleRate > 0.0) {
                    inputLatency = static_cast<double>(frames) / sampleRate;
                }
                // Where macOS asks, and waits for the answer.
                if (const OSStatus status =
                        AudioDeviceCreateIOProcID(aggregate, &Impl::onBuffers, this, &proc);
                    status != noErr) {
                    refused("listen to that output", status);
                }
            } catch (...) {
                close(); // no destructor runs for what was never made
                throw;
            }
        }
        return;
    }
    throw PortAudioError(paInvalidDevice, "hearing what a Mac plays needs macOS 14.2 or later");
}

OutputTap::OutputTap(const std::string& uid, PaStreamCallback* callback, void* user)
    : impl_(std::make_unique<Impl>()) {
    Impl& impl = *impl_;
    impl.callback = callback;
    impl.user = user;
    impl.uid = uid;
    AudioObjectID device = kAudioObjectUnknown;
    for (const AudioObjectID candidate : allDevices()) {
        if (text(candidate, kAudioDevicePropertyDeviceUID) == uid) {
            device = candidate;
        }
    }
    if (device == kAudioObjectUnknown) {
        throw PortAudioError(paInvalidDevice, "that output is not on this Mac any more");
    }
    impl.watch(device);
    impl.capture = std::make_unique<Impl::Capture>(impl);
    impl.channels = impl.capture->channels;
    impl.sampleRate = impl.capture->sampleRate;
    impl.inputLatency = impl.capture->inputLatency;
    impl.together.resize(kMaxFrames * static_cast<std::size_t>(impl.channels));
    impl.heard = impl.capture.get();
}

OutputTap::~OutputTap() = default;

int OutputTap::channels() const noexcept {
    return impl_->channels;
}

double OutputTap::sampleRate() const noexcept {
    return impl_->sampleRate;
}

double OutputTap::inputLatency() const noexcept {
    return impl_->inputLatency;
}

void OutputTap::start() {
    impl_->start();
}

void OutputTap::stop() noexcept {
    impl_->stop();
}

bool OutputTap::active() const noexcept {
    return impl_->started && !impl_->gone->load(std::memory_order_relaxed) &&
           CallbackClock::steadyNanos() - impl_->lastNanos.load(std::memory_order_relaxed) <
               kGoneNanos;
}

} // namespace takt4::audio::detail
