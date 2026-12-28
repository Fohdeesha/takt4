#include "core/audio/output_tap.hpp"

#include "core/audio/callback_clock.hpp"
#include "core/audio/portaudio_session.hpp"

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

struct OutputTap::Impl {
    PaStreamCallback* callback = nullptr;
    void* user = nullptr;
    int channels = 0;
    double sampleRate = 0.0;
    double inputLatency = 0.0;
    std::vector<AudioObjectID> taps;
    AudioObjectID aggregate = kAudioObjectUnknown;
    AudioDeviceIOProcID proc = nullptr;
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
        if (queue != nullptr) {
            AudioObjectRemovePropertyListenerBlock(device, &kIsAlive, queue, onAlive);
            [onAlive release];
            dispatch_release(queue);
        }
        if (proc != nullptr) {
            AudioDeviceStop(aggregate, proc); // returns once no callback is running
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

    static OSStatus onBuffers(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* input,
                              const AudioTimeStamp*, AudioBufferList*, const AudioTimeStamp*,
                              void* self) noexcept {
        static_cast<Impl*>(self)->take(input);
        return noErr;
    }

    void take(const AudioBufferList* input) noexcept {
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
        if (found != static_cast<UInt32>(channels)) {
            return;
        }
        lastNanos.store(CallbackClock::steadyNanos(), std::memory_order_relaxed);
        const auto stride = static_cast<std::size_t>(channels);
        for (std::size_t from = 0; from < frames; from += kMaxFrames) {
            const std::size_t count = std::min(frames - from, kMaxFrames);
            const float* out = static_cast<const float*>(input->mBuffers[0].mData) + from * stride;
            if (input->mNumberBuffers > 1) {
                std::size_t at = 0;
                for (UInt32 b = 0; b < input->mNumberBuffers; ++b) {
                    const std::size_t wide = input->mBuffers[b].mNumberChannels;
                    const float* in =
                        static_cast<const float*>(input->mBuffers[b].mData) + from * wide;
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

OutputTap::OutputTap(const std::string& uid, PaStreamCallback* callback, void* user)
    : impl_(std::make_unique<Impl>()) {
    Impl& impl = *impl_;
    impl.callback = callback;
    impl.user = user;
    if (@available(macOS 14.2, *)) {
        @autoreleasepool {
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

            NSString* const deviceUid = [NSString stringWithUTF8String:uid.c_str()];
            NSMutableArray* const listed = [NSMutableArray array];
            const std::vector<int> streams = outputStreams(device);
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
                impl.taps.push_back(made);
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
                impl.channels += static_cast<int>(format.mChannelsPerFrame);
                impl.sampleRate = format.mSampleRate;
            }

            NSDictionary* const aggregate = @{
                @kAudioAggregateDeviceNameKey : @"takt4",
                @kAudioAggregateDeviceUIDKey : [[NSUUID UUID] UUIDString],
                @kAudioAggregateDeviceIsPrivateKey : @YES,
                @kAudioAggregateDeviceIsStackedKey : @NO,
                // Off, so that buffers come while nothing plays: see `active`.
                @kAudioAggregateDeviceTapAutoStartKey : @NO,
                @kAudioAggregateDeviceTapListKey : listed
            };
            if (const OSStatus status = AudioHardwareCreateAggregateDevice(
                    reinterpret_cast<CFDictionaryRef>(aggregate), &impl.aggregate);
                status != noErr) {
                refused("open that output to listen to", status);
            }
            UInt32 frames = 0;
            UInt32 size = sizeof(frames);
            const AudioObjectPropertyAddress address = global(kAudioDevicePropertyBufferFrameSize);
            if (AudioObjectGetPropertyData(impl.aggregate, &address, 0, nullptr, &size, &frames) ==
                    noErr &&
                impl.sampleRate > 0.0) {
                impl.inputLatency = static_cast<double>(frames) / impl.sampleRate;
            }
            impl.together.resize(kMaxFrames * static_cast<std::size_t>(impl.channels));
            // Where macOS asks, and waits for the answer.
            if (const OSStatus status = AudioDeviceCreateIOProcID(impl.aggregate, &Impl::onBuffers,
                                                                  &impl, &impl.proc);
                status != noErr) {
                refused("listen to that output", status);
            }
        }
        return;
    }
    throw PortAudioError(paInvalidDevice, "hearing what a Mac plays needs macOS 14.2 or later");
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
    impl_->lastNanos.store(CallbackClock::steadyNanos(), std::memory_order_relaxed);
    if (const OSStatus status = AudioDeviceStart(impl_->aggregate, impl_->proc); status != noErr) {
        refused("start listening to that output", status);
    }
    impl_->started = true;
}

void OutputTap::stop() noexcept {
    if (impl_->started) {
        AudioDeviceStop(impl_->aggregate, impl_->proc);
        impl_->started = false;
    }
}

bool OutputTap::active() const noexcept {
    return impl_->started && !impl_->gone->load(std::memory_order_relaxed) &&
           CallbackClock::steadyNanos() - impl_->lastNanos.load(std::memory_order_relaxed) <
               kGoneNanos;
}

} // namespace takt4::audio::detail
