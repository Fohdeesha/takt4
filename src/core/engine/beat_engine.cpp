#include "core/engine/beat_engine.hpp"

#include "core/audio/rates.hpp"
#include "core/rt/thread_priority.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace takt4::engine {

namespace {

using Clock = std::chrono::steady_clock;

double microsSince(Clock::time_point start) noexcept {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

/// The chosen decoder, and nothing else built.
std::unique_ptr<tracking::BeatDecoder> makeDecoder(const tracking::StateSpaceModel& model,
                                                   const BeatEngine::Options& options) {
    switch (options.decoder) {
    case tracking::Decoder::Forward:
        return std::make_unique<tracking::ForwardFilter>(options.forward);
    case tracking::Decoder::ParticleFilter:
        break;
    }
    return std::make_unique<tracking::ParticleFilter>(model, options.filter);
}

/// The tracker's options as the decoder wants them: the window is the decoder's to apply
/// when it can, and the tracker's otherwise. See `TempoTracker::Options::foldInDecoder`.
tracking::TempoTracker::Options forDecoder(tracking::TempoTracker::Options options,
                                           const tracking::BeatDecoder& decoder) noexcept {
    options.foldInDecoder = decoder.honoursTempoWindow();
    return options;
}

/// The network's hop: one activation every 20 ms.
constexpr double kActivationPeriod =
    static_cast<double>(audio::kHopSize) / audio::kInternalSampleRate;

/// How many decoder frames one network activation is worth. A decoder at 100 Hz takes two
/// steps for each, the first on an activation interpolated between the last two.
std::size_t stepsFor(const tracking::BeatDecoder& decoder) noexcept {
    const double steps = kActivationPeriod / decoder.secondsPerFrame();
    return static_cast<std::size_t>(std::max(1.0, std::round(steps)));
}

tracking::PulseGate::Options pulseOptions() noexcept {
    tracking::PulseGate::Options options;
    options.framesPerSecond = 1.0 / kActivationPeriod;
    return options;
}

} // namespace

BeatEngine::BeatEngine(const model::ModelWeights& weights, const tracking::StateSpaceModel& model,
                       Options options)
    : model_(&model), activations_(std::make_unique<model::ActivationEngine>(weights)),
      decoderKind_(options.decoder), meters_(options.forward.meters), forward_(options.forward),
      decoder_(makeDecoder(model, options)),
      tempo_(decoder_->secondsPerFrame(), forDecoder(options.tempo, *decoder_)),
      stepsPerActivation_(stepsFor(*decoder_)),
      noSignalRms_(static_cast<float>(std::pow(10.0, options.noSignalBelowDb / 20.0))),
      noSignalFrames_(static_cast<std::uint64_t>(
          std::max(1.0, std::ceil(options.noSignalSeconds / decoder_->secondsPerFrame())))),
      noSignalSeconds_(options.noSignalSeconds), pulse_(pulseOptions()),
      waitForPulse_(options.waitForPulse),
      networkFramesPerDecoderFrame_(decoder_->secondsPerFrame() / kActivationPeriod) {
    // Sized now, so the first drain allocates nothing: `drain` swaps this buffer into the queue
    // and sizes whatever it gets back, which for a buffer that had never held anything was an
    // allocation on the inference thread.
    commands_.reserve(ControlQueue::kCapacity);
    syncDecoder();
    state_.publish(tempo_.state());
    options_.publish(tempo_.options());
}

BeatEngine::BeatEngine(const model::ModelWeights& weights, const tracking::StateSpaceModel& model)
    : BeatEngine(weights, model, Options{}) {}

bool validMeters(const std::array<std::uint8_t, 4>& meters) noexcept {
    bool ended = false;
    bool any = false;
    for (const std::uint8_t meter : meters) {
        if (meter == 0) {
            ended = true;
        } else if (ended || meter > 16) {
            return false;
        } else {
            any = true;
        }
    }
    return any;
}

bool BeatEngine::setMeters(const std::array<std::uint8_t, 4>& meters) {
    if (running() || decoderKind_ != tracking::Decoder::Forward || !validMeters(meters)) {
        return false;
    }
    if (meters == meters_) {
        return true;
    }
    tracking::ForwardFilter::Options forward = forward_;
    forward.meters = meters;
    decoder_ = std::make_unique<tracking::ForwardFilter>(forward);
    forward_ = forward;
    meters_ = meters;
    // The tracker's window, handed to the new decoder as it was to the first. Its frame rate, and
    // so every count of frames this engine keeps, is the old one's: only the bars changed.
    syncDecoder();
    return true;
}

BeatEngine::~BeatEngine() {
    stop();
}

void BeatEngine::setHostTimeSource(audio::HostTimeSource* source) noexcept {
    activations_->setHostTimeSource(source);
}

void BeatEngine::start() {
    // **The presses made while stopped go first**: a ÷2, ×2, tap, pin or DOWNBEAT from a control
    // surface between sets — the window greys its own. `stop` below takes what is queued and
    // applies it to the run that ended, and the reset after it undoes most of a press — but not a
    // tap, which moves the BPM window, a setting: a tap on a pad between sets moved the next
    // set's window. The settings posted meanwhile stay, for the run about to start. See
    // `ControlQueue::dropPresses`.
    controls_.dropPresses();
    stop();

    EngineFrame frame;
    while (frames_.tryPop(frame)) {
    }
    // **Not the beat ring.** Its one consumer is the output thread, which drains it all the
    // time; this is the UI thread, and two threads taking from a single-consumer ring race on
    // its read position. What the last run left there is stamped with that run, and the
    // consumer drops it. Its last state is taken down first, or for a moment it is the new run's:
    // locked, on a tempo the rules had been told was over.
    state_.publish(tracking::TempoState{});
    run_.fetch_add(1, std::memory_order_acq_rel);
    decoder_->reset();
    tempo_.reset();
    pulse_.reset();
    tempo_.setWaitingForPulse(waitForPulse_);
    // The tempo hold goes with the pin. `reset()` keeps a decoder's hold by design — it is a
    // setting, not tracking state — and the tracker's reset lets go of the pin, so a stop and
    // start while pinned left the window showing no pin while the decoder went on penalising
    // every tempo but the old one: the next track at a new tempo could not be acquired.
    if (decoder_->canHoldTempo()) {
        decoder_->holdTempo(0.0);
    }
    pinHoldPending_ = false;
    havePrevious_ = false;
    quietFrames_ = 0;
    noSignal_ = false;
    // What was posted while the engine was stopped has been applied already, by `stop` above,
    // to the run that ended: the reset keeps what of it is a setting — a latency offset set on a
    // settings screen survives the operator then pressing start, since a reset clears tracking
    // state and never options — and lets go of the rest, a tempo hold with the pin. Anything
    // posted since `stop` returned applies here, to the run about to start.
    applyCommands();
    state_.publish(tempo_.state());
    onsets_ = 0;
    intensity_.publish(EngineIntensity{});
    framesTracked_.store(0, std::memory_order_relaxed);
    framesDropped_.store(0, std::memory_order_relaxed);
    beatsCalled_.store(0, std::memory_order_relaxed);
    beatsDropped_.store(0, std::memory_order_relaxed);
    worstFrameMicros_.store(0.0, std::memory_order_relaxed);
    totalFrameMicros_.store(0.0, std::memory_order_relaxed);
    framesTimed_.store(0, std::memory_order_relaxed);
    workerRaised_.store(false, std::memory_order_relaxed);

    // The model worker first: it is this thread's producer, and it clears its own rings.
    activations_->start();
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { run(); });
}

void BeatEngine::stop() noexcept {
    // Stopped already, as it is when a START stops first (`LiveTracker::start`): what is waiting
    // was pressed with nothing running, and is for no run. Applied by the `step` below, three taps
    // on a pad between sets moved the next set's BPM window, before `start` could drop them.
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        controls_.dropPresses();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    // After the inference thread, so nothing is still draining what the model produces.
    activations_->stop();
    // Whatever the model worker managed before it stopped is still worth tracking.
    (void)step();
}

void BeatEngine::processHop(const float* hop, std::uint64_t hopIndex) noexcept {
    activations_->processHop(hop, hopIndex);
}

void BeatEngine::beginBuffer(double firstSample, std::int64_t steadyMicros, double lostSamples,
                             double lostFrom) noexcept {
    activations_->beginBuffer(firstSample, steadyMicros, lostSamples, lostFrom);
}

std::size_t BeatEngine::step() noexcept {
    applyCommands();
    // Both halves, in order: the model worker's queued hops through the network, then
    // the activations that produced through the filter. Only valid while stopped —
    // ActivationEngine::step() and its worker are the same consumer.
    while (activations_->step()) {
    }
    std::size_t tracked = 0;
    model::FrameActivation activation;
    while (activations_->pop(activation)) {
        track(activation);
        ++tracked;
    }
    return tracked;
}

void BeatEngine::run() noexcept {
    // Ahead of the window's drawing. Not denormals-as-zero: the decoder's
    // probabilities can be legitimately tiny before they are normalised — see
    // rt/thread_priority.hpp.
    const rt::PriorityScope priority(rt::ThreadWork::Compute);
    workerRaised_.store(priority.raised(), std::memory_order_release);
    model::FrameActivation activation;
    while (running_.load(std::memory_order_acquire)) {
        // Every time round, not only when a frame is waiting: a ÷2 pressed during a
        // silence must not sit in the queue until the music starts again. The cost of an
        // uncontended mutex 500 times a second is nothing.
        applyCommands();
        if (activations_->pop(activation)) {
            track(activation);
        } else {
            std::this_thread::sleep_for(kIdleSleep);
        }
    }
}

void BeatEngine::syncDecoder() noexcept {
    const tracking::TempoTracker::Options& options = tempo_.options();
    decoder_->setTempoWindow(options.minBpm, options.maxBpm, options.octaveFold);
}

void BeatEngine::applyCommands() noexcept {
    controls_.drain(commands_);
    if (commands_.empty()) {
        return;
    }
    const bool wasLocked = tempo_.state().locked;
    for (const Command& command : commands_) {
        switch (command.kind) {
        case Command::Kind::SetTempoOptions:
            tempo_.setOptions(forDecoder(command.tempo, *decoder_));
            break;
        case Command::Kind::Halve:
            tempo_.halve();
            break;
        case Command::Kind::Redouble:
            tempo_.redouble();
            break;
        case Command::Kind::SnapDownbeat:
            tempo_.snapDownbeat();
            // A person saying there is a beat, which the pulse gate takes as one: see
            // `tracking::PulseGate::markHeard`. A tap the same.
            pulse_.markHeard();
            break;
        case Command::Kind::SeedTempo:
            tempo_.seedTempo(command.bpm);
            pulse_.markHeard();
            break;
        case Command::Kind::SetLockPinned:
            tempo_.setLockPinned(command.pinned);
            // And on a decoder that can, the pin is also the tempo hold. **In the decoder's own
            // terms** (`TempoTracker::decoderBpm`), which is the only tempo it can hold: the hold
            // picks the interval nearest the tempo it is given. It was given the *published*
            // tempo, which carries any ÷2 or ×2 — so pinning while halved held the filter at
            // half its real tempo.
            //
            // And only once a lock has been earned, as the tracker's own pin raises the flag
            // only then: holding a hunting decoder to whatever it was trying at the moment of
            // the press would be pinning noise. A pin pressed before the lock is kept, and the
            // hold taken on the frame the lock arrives — see `trackOne`.
            if (decoder_->canHoldTempo()) {
                pinHoldPending_ = false;
                if (!command.pinned) {
                    decoder_->holdTempo(0.0);
                } else if (tempo_.state().locked && tempo_.decoderBpm() > 0.0) {
                    decoder_->holdTempo(tempo_.decoderBpm());
                } else {
                    decoder_->holdTempo(0.0);
                    pinHoldPending_ = true;
                }
            }
            break;
        case Command::Kind::HoldTempo:
            decoder_->holdTempo(command.bpm);
            break;
        case Command::Kind::InputIdle:
            // As if the silence had been counted: so quiet hops after it keep it, and the first
            // loud one clears it, exactly as after counted silence.
            quietFrames_ = std::max(quietFrames_, noSignalFrames_);
            setNoSignal(true);
            break;
        }
    }
    // **A pinned lock a command took away takes the decoder's hold with it.** A fold window
    // moved out from under the pinned tempo drops the lock, as it should, and left the decoder
    // held to the old tempo — so the tracker re-locked onto it within half a second, and the
    // window move did nothing. The pin stays the operator's; the hold is taken again, at the new
    // tempo, on the frame a lock is earned (see `trackOne`).
    if (decoder_->canHoldTempo() && tempo_.lockPinned() && wasLocked && !tempo_.state().locked) {
        decoder_->holdTempo(0.0);
        pinHoldPending_ = true;
    }
    // A tap moves the window, so the decoder is told again after every batch rather than
    // after the one command that is known to move it.
    syncDecoder();
    // A command changes what the tracker is saying, and a reader of state() may not be
    // draining frames at all — so publish rather than wait for the next frame to do it.
    // The settings go with it: this is the only place they ever change, and a caller has
    // to be able to see a window a tap moved.
    state_.publish(tempo_.state());
    options_.publish(tempo_.options());
}

void BeatEngine::setNoSignal(bool noSignal) noexcept {
    if (noSignal == noSignal_) {
        return;
    }
    noSignal_ = noSignal;
    if (noSignal) {
        decoder_->silence();
        // What comes back after it has to show its own pulse before it locks.
        pulse_.reset();
    }
    tempo_.setNoSignal(noSignal);
    // **And a pinned lock the silence took takes the decoder's hold with it**, as a window moved
    // out from under one does (`apply`): the decoder's hold is a setting and outlives the silence
    // (`ForwardFilter::silence`), so the next record was decoded at the stopped one's tempo — and
    // never passed the pulse gate, the rig dark, or an octave away locked and fired at it. The pin
    // stays the operator's; the hold is taken again, at the new tempo, on the lock that comes back.
    if (noSignal && decoder_->canHoldTempo() && tempo_.lockPinned()) {
        decoder_->holdTempo(0.0);
        pinHoldPending_ = true;
    }
}

void BeatEngine::track(const model::FrameActivation& activation) noexcept {
    const Clock::time_point started = Clock::now();

    // A decoder running faster than the network is fed the frames in between, made by
    // linear interpolation from the previous activation to this one, which is how the finer
    // grid was measured. Nothing is
    // interpolated before there is a previous activation, so the first hop yields one
    // frame and every later hop `stepsPerActivation_`; decoder frame k is at k times the
    // decoder's period, the network's activation i at decoder frame i * steps.
    if (stepsPerActivation_ > 1 && havePrevious_) {
        for (std::size_t k = 1; k < stepsPerActivation_; ++k) {
            const float t = static_cast<float>(k) / static_cast<float>(stepsPerActivation_);
            model::FrameActivation between = activation;
            between.beat = previous_.beat + (activation.beat - previous_.beat) * t;
            between.downbeat = previous_.downbeat + (activation.downbeat - previous_.downbeat) * t;
            between.nonBeat = previous_.nonBeat + (activation.nonBeat - previous_.nonBeat) * t;
            between.flux = previous_.flux + (activation.flux - previous_.flux) * t;
            // The host time of the audio the interpolated frame stands for is between the
            // two as well; an onset is a fact about one of the network's frames, not this.
            // `t` is widened explicitly: the multiplication is in double either way, and
            // GCC and Clang refuse the implicit promotion under -Wdouble-promotion -Werror.
            between.hostMicros =
                previous_.hostMicros +
                static_cast<std::int64_t>(
                    std::llround(static_cast<double>(activation.hostMicros - previous_.hostMicros) *
                                 static_cast<double>(t)));
            between.onset = false;
            trackOne(between, true);
        }
    }
    trackOne(activation, false);
    previous_ = activation;
    havePrevious_ = true;

    const double micros = microsSince(started);
    double worst = worstFrameMicros_.load(std::memory_order_relaxed);
    while (micros > worst &&
           !worstFrameMicros_.compare_exchange_weak(worst, micros, std::memory_order_relaxed)) {
    }
    // Only this thread writes these, so a plain load-add-store is enough.
    totalFrameMicros_.store(totalFrameMicros_.load(std::memory_order_relaxed) + micros,
                            std::memory_order_relaxed);
    framesTimed_.fetch_add(1, std::memory_order_relaxed);
}

void BeatEngine::trackOne(const model::FrameActivation& activation, bool interpolated) noexcept {
    EngineFrame frame;
    frame.activation = activation;
    frame.interpolated = interpolated;
    // No signal, before the decoder sees this frame: see `Options::noSignalSeconds`.
    quietFrames_ = activation.rms < noSignalRms_ ? quietFrames_ + 1 : 0;
    setNoSignal(quietFrames_ >= noSignalFrames_);
    // And while there is none, what the network says is its own memory ringing on, not the
    // input: after "01 - Pirates" stopped dead its downbeat swelled to 0.55 every second or two
    // for as long as the silence lasted, and the decoder heard those swells as beats and set off
    // again. So the decoder hears nothing; the trace and the window still show the network.
    frame.tracked = noSignal_ ? decoder_->process(0.0f, 0.0f)
                              : decoder_->process(activation.beat, activation.downbeat);
    // Before a first lock, a pulse: see `Options::waitForPulse`. The network's own frames, and
    // none while there is no signal — the network ringing on, as above.
    if (!interpolated && !noSignal_) {
        pulse_.push(activation.beat, activation.downbeat,
                    static_cast<double>(frame.tracked.intervalFrames) *
                        networkFramesPerDecoderFrame_);
    }
    tempo_.setWaitingForPulse(waitForPulse_ && !pulse_.open());
    frame.pulseHeard = pulse_.open();
    frame.pulseSpread = pulse_.spread();
    frame.pulseRepeat = pulse_.repeat();
    frame.pulseFloor = pulse_.floor();
    frame.pulseTwice = pulse_.twice();
    frame.pulseBar = pulse_.bar();
    const std::optional<tracking::BeatEvent> event = tempo_.process(frame.tracked);
    frame.state = tempo_.state();
    frame.beat = event.has_value();
    // A pin pressed while hunting takes hold here, once there is a lock to hold — **and once its
    // own beats have settled its tempo** (`TempoState::refined`, `beatsBpm`: eight gaps of them).
    // The first lock after a silence is wrong about half the time, and the tracker puts it right
    // within seconds; held on the frame it was taken, the decoder could not, and the record ran at
    // the wrong tempo to its end.
    if (pinHoldPending_ && frame.state.locked && frame.state.refined &&
        frame.state.beatsBpm > 0.0 && tempo_.decoderBpm() > 0.0) {
        decoder_->holdTempo(tempo_.decoderBpm());
        pinHoldPending_ = false;
    }

    // The state before the rings: a consumer that reads state() rather than draining
    // should never see a frame on the ring that is newer than the state.
    state_.publish(frame.state);
    if (activation.onset) {
        ++onsets_;
    }
    intensity_.publish(EngineIntensity{activation.intensity, onsets_, activation.flux});
    if (event) {
        beatsCalled_.fetch_add(1, std::memory_order_relaxed);
        // The host time of the *beat*, not of the frame it was called on: the decoder can put
        // a beat a fraction of a frame either side of the frame's own instant
        // (`TrackedFrame::beatOffsetFrames`), and the tracker already adds that to the beat's
        // time. Left out here, every stamp Link and the output scheduler were given was off
        // by that fraction — at least a frame late under the default emission, and by a
        // different amount on every beat.
        std::int64_t hostMicros = activation.hostMicros;
        if (hostMicros != 0) {
            hostMicros += static_cast<std::int64_t>(std::llround(
                frame.tracked.beatOffsetFrames * decoder_->secondsPerFrame() * 1e6));
        }
        if (!beats_.tryPush(EngineBeat{*event, frame.state, hostMicros,
                                       run_.load(std::memory_order_relaxed)})) {
            beatsDropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (frames_.tryPush(frame)) {
        framesTracked_.fetch_add(1, std::memory_order_relaxed);
    } else {
        framesDropped_.fetch_add(1, std::memory_order_relaxed);
    }
}

double BeatEngine::meanFrameMicros() const noexcept {
    const std::uint64_t timed = framesTimed_.load(std::memory_order_relaxed);
    return timed == 0
               ? 0.0
               : totalFrameMicros_.load(std::memory_order_relaxed) / static_cast<double>(timed);
}

} // namespace takt4::engine
