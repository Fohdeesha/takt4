"""The beats the rig fires, not the ones the tracker heard: `output::BeatScheduler` replayed over
`takt4-cli track --trace` files, and both scored against the references.

    python tools/refeval/sched.py nofold                     # slack 0: fired on predictions
    python tools/refeval/sched.py nofold --slack 0.157       # the 2026-10-07 rig: heard, waited for
    python tools/refeval/sched.py nofold fold70 --json sched.json

score.py and gate.py score the beat file — every beat the tracker heard, at the moment it heard
it. The rig fires something else: nothing before a lock has been earned (`TempoState::acquired`),
and while locked, a beat **predicted** from the one before at the earliest output's lead, the
heard beat then matched to it and not fired again (`BeatScheduler`, `kLockedGap`, `kMaxAhead`).
With the window's latency and the outputs' delays leaving positive slack, the heard beat is
waited for and the prediction stands by. Those are the beats a lighting rig and a clip launcher
get, and this is their score.

The replay is the C++ ported line for line (`BeatScheduler` and `BeatLine` below; keep them in step
with `src/core/output/beat_scheduler.cpp` and `beat_line.cpp`; `--no-line` leaves the second out).
Its inputs, per network or decoder frame of the trace: the
published state (`bpm`, `grid_bpm`, `locked`, `holding`, `meter`, `beat_in_bar`, `acquired`) and
whether a beat left the tracker there (`published`), whose moment and place in the bar are the
beat file's line. Everything a frame says reaches the output thread `--heard-after` seconds after
the frame's time (the input, the resampler and the network's centred framing: the window's
"latency" line, about 70 ms on the rig). `--slack` is the rig's latency setting plus its earliest
output's delay (`Transports::leadSeconds`): zero or less fires on predictions that far ahead,
positive waits for the heard beat and keeps the prediction `kPredictionMargin` before it is
needed. The output thread is taken to run continuously: a prediction fires at its exact time.

Scored as score.py scores (first and last 5 s trimmed, mir_eval's 70 ms), the fired beats at
their moments — the time in the music a message is about, before an output's own delay.
"""
import argparse
import json
import sys

import numpy as np

from common import HARD_EIGHT, REFS, TAKT4, load_beats, stems
from score import METRICS, score_pair, tempo_acc, tempo_of

K_MAX_AHEAD = 2
K_SAME_BEAT = 0.35
K_CORRECTION = 0.45
K_LOCKED_GAP = 0.6
K_PREDICTION_MARGIN = 0.005
K_STALE_SECONDS = 0.35


class State:
    __slots__ = ("bpm", "grid_bpm", "locked", "holding", "meter", "beat_in_bar", "beats", "bars")

    def __init__(self, bpm, grid_bpm, locked, holding, meter, beat_in_bar, beats, bars):
        self.bpm, self.grid_bpm = bpm, grid_bpm
        self.locked, self.holding = locked, holding
        self.meter, self.beat_in_bar = meter, beat_in_bar
        self.beats, self.bars = beats, bars


class Beat:
    """`ScheduledBeat`, with the event fields the scheduler reads."""
    __slots__ = ("bpm", "locked", "meter", "beat_in_bar", "downbeat", "beats", "bars", "moment",
                 "predicted", "repeats_place")

    def __init__(self, **kw):
        self.predicted = False
        self.repeats_place = False
        for k, v in kw.items():
            setattr(self, k, v)

    def copy(self):
        b = Beat()
        for k in self.__slots__:
            setattr(b, k, getattr(self, k))
        return b


def beat_seconds(state, bpm):
    """`beatSeconds`: the tracker's grid where it has one, else sixty over the tempo. (The C++
    also corrects the octave from the called rate, which a trace does not carry; with a grid
    published, as it is whenever beats are, it is never reached.)"""
    if state.grid_bpm > 0.0:
        return 60.0 / state.grid_bpm
    return 60.0 / bpm if bpm > 0.0 else 0.0


class BeatScheduler:
    def __init__(self):
        self.reset()

    def reset(self):
        self.anchor = None
        self.period = 0.0
        self.have_anchor = False
        self.holding = False
        self.ahead = 0
        self.fired_moment = 0.0
        self.fired_any = False
        self.fired_predicted = False
        self.fired_downbeat = False
        self.fired_period = 0.0
        self.fired_beats = 0
        self.fired_bars = 0
        self.fired_count = 0
        self.fired_place = 0
        self.running_on = False
        self.repeats = 0
        self.bar_lag = 0
        self.predicted = self.heard_fired = self.matched = self.stale = 0

    def stepped(self, steps):
        nxt = self.anchor.copy()
        nxt.predicted = True
        nxt.beats = self.anchor.beats + steps
        meter, at = self.anchor.meter, self.anchor.beat_in_bar
        if meter > 0 and at > 0:
            bars = self.anchor.bars
            for step in range(1, steps + 1):
                if (at - 1 + step) % meter == 0:
                    bars += 1
            nxt.beat_in_bar = (at - 1 + steps) % meter + 1
            nxt.bars = bars
        nxt.downbeat = nxt.beat_in_bar == 1
        nxt.moment = self.anchor.moment + steps * self.period
        return nxt

    def passed_downbeat(self, beat):
        period = max(self.period, self.fired_period)
        if self.repeats > 0 or self.fired_place == 0 or beat.meter == 0 or not period > 0.0:
            return False
        gap = (beat.moment - self.fired_moment) / period
        if not gap >= 1.5 or gap > 1e6:
            return False
        at = self.fired_place - 1 + int(np.floor(gap + 0.5))
        return at >= beat.meter and at % beat.meter + 1 == beat.beat_in_bar

    def fire(self, beat):
        # The operator's presses (`declare`, a beat `snapped`) are not in a trace, nor here.
        beat.bars = beat.bars - self.bar_lag if beat.bars > self.bar_lag else 0
        place, meter = beat.beat_in_bar, beat.meter
        repeats_place = False
        if self.fired_any:
            beat.beats = max(beat.beats, self.fired_beats + 1)
            one_beat_bar = self.fired_downbeat and beat.downbeat and meter > 1
            unsaid = (place > 1 and self.fired_place > 0 and beat.bars > self.fired_bars and
                      not self.passed_downbeat(beat))
            if one_beat_bar or unsaid:
                if beat.bars > self.fired_bars:
                    self.bar_lag += beat.bars - self.fired_bars
                beat.bars = self.fired_bars
                self.running_on = True
                self.repeats = 0
            beat.bars = max(beat.bars, self.fired_bars)
            had = (place > 0 and beat.bars == self.fired_bars and place <= self.fired_place and
                   (self.running_on or self.fired_predicted or place == self.fired_place))
            repeats_place = one_beat_bar or (had and meter > 1 and self.repeats + 1 < meter)
        beat.repeats_place = repeats_place
        if repeats_place:
            beat.downbeat = False
            beat.beat_in_bar = 0
            self.repeats += 1
        else:
            self.fired_place = place
            self.repeats = 0
            self.running_on = self.running_on and not beat.downbeat
        self.fired_any = True
        self.fired_predicted = beat.predicted
        self.fired_downbeat = beat.downbeat
        self.fired_period = self.period
        self.fired_moment = beat.moment
        self.fired_beats = beat.beats
        self.fired_bars = beat.bars
        return beat

    def heard(self, beat, state, moment, now, stale_after):
        if state.beats < self.fired_count:
            self.reset()
        self.fired_count = state.beats
        heard = beat.copy()
        period = beat_seconds(state, beat.bpm)
        same = K_CORRECTION if self.fired_predicted else K_SAME_BEAT
        fired = self.fired_any and period > 0.0 and moment <= self.fired_moment + same * period
        if not fired and self.fired_any and state.locked and not state.holding:
            spacing = max(period, self.fired_period)
            fired = spacing > 0.0 and moment < self.fired_moment + K_LOCKED_GAP * spacing
        self.anchor = heard.copy()  # `fire` takes its beat by value in the C++: the anchor is apart
        self.period = period
        self.have_anchor = True
        self.holding = state.holding
        self.ahead = 0
        if fired:
            self.matched += 1
            return None
        if now - moment > stale_after:
            self.stale += 1
            return None
        self.heard_fired += 1
        return self.fire(heard)

    def restate(self, state):
        if not self.have_anchor or state.beats != self.anchor.beats:
            return
        a = self.anchor
        a.bpm, a.locked, a.meter, a.beat_in_bar = state.bpm, state.locked, state.meter, state.beat_in_bar
        a.downbeat = state.beat_in_bar == 1
        a.bars = state.bars
        self.holding = state.holding
        self.period = beat_seconds(state, state.bpm)

    def next_fire_time(self, lead):
        """When `due` would next fire, ignoring staleness; None if it would not."""
        if not self.have_anchor or not self.anchor.locked or self.holding or not self.period > 0.0:
            return None
        ahead = self.ahead
        while ahead < K_MAX_AHEAD:
            steps = ahead + 1
            moment = self.anchor.moment + steps * self.period
            if self.fired_any and (moment <= self.fired_moment + K_SAME_BEAT * self.period or
                                   moment < self.fired_moment + K_LOCKED_GAP * max(self.period, self.fired_period)):
                ahead = steps
                continue
            return moment + lead
        return None

    def due(self, now, lead, stale_after):
        if not self.have_anchor or not self.anchor.locked or self.holding or not self.period > 0.0:
            return None
        while self.ahead < K_MAX_AHEAD:
            steps = self.ahead + 1
            moment = self.anchor.moment + steps * self.period
            if self.fired_any and (moment <= self.fired_moment + K_SAME_BEAT * self.period or
                                   moment < self.fired_moment + K_LOCKED_GAP * max(self.period, self.fired_period)):
                self.ahead = steps
                continue
            if now < moment + lead:
                return None
            self.ahead = steps
            if now - moment > stale_after:
                continue
            self.predicted += 1
            return self.fire(self.stepped(steps))
        return None


class BeatLine:
    """A heard beat's moment, by the least-squares line through the sixteen before it — begun again
    when two running are off it to one side, and never moving a beat by more than `MOST`."""
    BEATS, NEEDS, ON_LINE, JUMP, SAME_TEMPO, FAR, MOST = 16, 6, 0.15, 0.35, 0.04, 0.015, 0.0125

    def __init__(self, beats=BEATS):
        self.BEATS, self.NEEDS = beats, min(beats, self.NEEDS)
        self.points, self.far = [], None

    def fit(self):
        beat0, moment0 = self.points[-1]
        beats = np.array([p[0] - beat0 for p in self.points])
        moments = np.array([p[1] - moment0 for p in self.points])
        b, m = beats.mean(), moments.mean()
        period = float(((beats - b) * (moments - m)).sum() / ((beats - b) ** 2).sum())
        return moment0 + m - period * b, period

    def start_at(self, moment):
        self.points, self.far = [(0.0, moment)], None
        return moment

    def starts_another(self, moment, off, period):
        if not abs(off) > self.FAR:
            self.far = None
            return False
        if self.far is None or self.far[1] != (off > 0.0):
            self.far = (moment, off > 0.0)
            return False
        first = self.start_at(self.far[0])
        self.points.append((max(1.0, float(np.floor((moment - first) / period + 0.5))), moment))
        return True

    def on_line(self, moment, period):
        if not self.points:
            return self.start_at(moment)
        last = self.points[-1]
        lined = len(self.points) >= self.NEEDS
        at, by = self.fit() if lined else (last[1], period)
        if not by > 0.0:
            return self.start_at(moment)
        step = max(1.0, float(np.floor((moment - last[1]) / by + 0.5)))
        off = moment - (at + step * by)
        if abs(off) / by > (self.JUMP if lined else self.ON_LINE):
            return self.start_at(moment)
        if lined and self.starts_another(moment, off, period):
            return moment
        if abs(off) / by > self.ON_LINE:
            return moment
        self.points = self.points[-(self.BEATS - 1):] + [(last[0] + step, moment)]
        if len(self.points) < self.NEEDS:
            return moment
        at, by = self.fit()
        if not by > 0.0 or abs(period / by - 1.0) > self.SAME_TEMPO:
            return self.start_at(moment)
        return at

    def place(self, moment, period, locked):
        if not locked or not period > 0.0:
            self.points, self.far = [], None
            return moment
        return moment + min(max(self.on_line(moment, period) - moment, -self.MOST), self.MOST)


def lead_of(slack):
    """`Transports::leadSeconds` from the rig's slack (latency plus the earliest output's delay)."""
    return slack if slack <= 0.0 else max(0.0, slack - K_PREDICTION_MARGIN)


def replay(stem, tag, slack=0.0, heard_after=0.07, tail=0.0, line=True):
    """(fired [(moment, beat in bar, predicted)], heard-and-acquired [(moment, beat in bar)],
    counts) for one track."""
    rows = np.genfromtxt(TAKT4 / f"{stem}.{tag}.trace", delimiter="\t", names=True)
    times, labels, _ = load_beats(TAKT4 / f"{stem}.{tag}.beats")
    published = np.flatnonzero(rows["published"] > 0.5)
    if len(published) != len(times):
        raise SystemExit(f"{stem}.{tag}: {len(published)} published frames, {len(times)} beats in the file")
    lead = lead_of(slack)
    stale_after = tail + K_STALE_SECONDS
    sched = BeatScheduler()
    through = BeatLine() if line is True or not line else BeatLine(line)
    fired, heard_ok = [], []
    beat_of = {int(f): k for k, f in enumerate(published)}
    beats = bars = 0
    t = rows["time"]
    for f in range(len(rows)):
        now = float(t[f]) + heard_after
        # The predictions due before this frame reaches the output thread, each at its time.
        for _ in range(4 * K_MAX_AHEAD):
            when = sched.next_fire_time(lead)
            if when is None or when > now:
                break
            b = sched.due(when, lead, stale_after)
            if b is not None:
                fired.append((b.moment, b.beat_in_bar, True))
        k = beat_of.get(f)
        if k is not None:
            beats += 1
            bars += 1 if labels[k] == 1 else 0
        state = State(float(rows["bpm"][f]), float(rows["grid_bpm"][f]), rows["locked"][f] > 0.5,
                      rows["holding"][f] > 0.5, int(rows["meter"][f]), int(rows["beat_in_bar"][f]),
                      beats, bars)
        if k is not None and rows["acquired"][f] > 0.5:
            moment = float(times[k])
            heard_ok.append((moment, int(labels[k])))
            if line:
                moment = through.place(moment, beat_seconds(state, state.bpm), state.locked)
            beat = Beat(bpm=state.bpm, locked=state.locked, meter=state.meter,
                        beat_in_bar=int(labels[k]), downbeat=int(labels[k]) == 1, beats=beats,
                        bars=bars, moment=moment)
            b = sched.heard(beat, state, moment, now, stale_after)
            if b is not None:
                fired.append((b.moment, b.beat_in_bar, False))
        sched.restate(state)
    counts = {"predicted": sched.predicted, "heard_fired": sched.heard_fired,
              "matched": sched.matched, "stale": sched.stale}
    return fired, heard_ok, counts


def score_times(stem, times, labels):
    ref_t, ref_l, _ = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")
    t = np.asarray(times, dtype=float)
    l = np.asarray(labels, dtype=int)
    if len(t) < 3:
        return {k: 0.0 for k in METRICS}
    m = score_pair(ref_t, ref_l, t, l)
    a1, a2 = tempo_acc(tempo_of(t[t >= 5.0]), tempo_of(ref_t))
    m.update({"a1": a1, "a2": a2})
    return m


def agreement(stem):
    ref_t, ref_l, _ = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")
    other = REFS / "ref_madmom" / f"{stem}.beats"
    if not other.exists():
        return None
    r2_t, r2_l, _ = load_beats(other)
    return score_pair(ref_t, ref_l, r2_t, r2_l)["F"]


def offsets_ms(stem, times):
    """Each beat's signed offset from the nearest madmom beat, on a track it is good on — the
    timing jitter.py measures, against the reference on the finer grid."""
    ref_t = load_beats(REFS / "ref_madmom" / f"{stem}.beats")[0]
    t = np.asarray(times, dtype=float)
    ref_t = ref_t[(ref_t > 5) & (ref_t < ref_t[-1] - 5)]
    t = t[(t > 5) & (t < ref_t[-1])]
    if len(t) < 3 or len(ref_t) < 3:
        return np.zeros(0)
    k = np.clip(np.searchsorted(ref_t, t), 1, len(ref_t) - 1)
    nearest = np.where(np.abs(ref_t[k] - t) < np.abs(ref_t[k - 1] - t), ref_t[k], ref_t[k - 1])
    off = (t - nearest) * 1000.0
    return off[np.abs(off) <= 70.0]


def self_test():
    """The C++ scheduler's own tests (tests/output/beat_scheduler_test.cpp), the ones with no
    random jitter in them, run against this port the way they run there: 1 ms rounds, beats heard
    a pipeline after their moment. A list of what failed; empty when the port agrees."""
    failures = []

    def check(ok, what):
        if not ok:
            failures.append(what)

    def tracked(n, bpm):
        at = (n - 1) % 4 + 1
        beat = Beat(bpm=bpm, locked=True, meter=4, beat_in_bar=at, downbeat=at == 1, beats=n,
                    bars=(n - 1) // 4 + 1, moment=0.0)
        return beat, State(bpm, 0.0, True, False, 4, at, n, (n - 1) // 4 + 1)

    def run_at(moments, bpms, lead, pipeline, missed=()):
        sched = BeatScheduler()
        fires = []
        nxt = called = 0
        end = moments[-1] + 0.5
        rnd = 0
        while True:
            now = rnd * 0.001
            rnd += 1
            if now > end:
                break
            while nxt < len(moments) and moments[nxt] + pipeline <= now:
                if nxt not in missed:
                    called += 1
                    beat, state = tracked(called, bpms[nxt])
                    beat.moment = moments[nxt]
                    b = sched.heard(beat, state, moments[nxt], now, 0.35)
                    if b is not None:
                        fires.append((b, now))
                nxt += 1
            while True:
                b = sched.due(now, lead, 0.35)
                if b is None:
                    break
                fires.append((b, now))
        return fires

    def nearest(fires, moment):
        return min(abs(b.moment - moment) for b, _ in fires)

    period = 60.0 / 128.0
    grid = [1.0 + k * period for k in range(64)]

    # "a locked beat is fired ahead of its moment by the lead, and only once" (no jitter)
    fires = run_at(grid, [128.0] * 64, -0.200, 0.060)
    check(len(fires) == 65, "ahead: 65 fires")
    check(not fires[0][0].predicted, "ahead: the first is heard")
    for i in range(1, len(fires)):
        b, sent = fires[i]
        check(b.predicted, f"ahead: fire {i} predicted")
        check(abs(sent - (b.moment - 0.200)) <= 0.0011, f"ahead: fire {i} sent the lead ahead")
        check(b.beats == fires[i - 1][0].beats + 1, f"ahead: fire {i} counted on")
        check(b.beat_in_bar == fires[i - 1][0].beat_in_bar % 4 + 1, f"ahead: fire {i} place in the bar")
    check(fires[-1][0].bars == 17, "ahead: 17 bars")

    # "with no lead a locked beat is fired on its moment, not a pipeline late"
    fires = run_at(grid[:32], [128.0] * 32, 0.0, 0.060)
    check(len(fires) == 33, "no lead: 33 fires")
    for i in range(1, len(fires)):
        check(fires[i][0].predicted and abs(fires[i][1] - fires[i][0].moment) <= 0.0011,
              f"no lead: fire {i} on its moment")

    # "a missed beat is carried over, and the prediction stops after two"
    fires = run_at(grid[:24], [128.0] * 24, -0.05, 0.060, missed=(10,))
    check(len(fires) == 25, "missed: 25 fires")
    for i in range(1, len(fires)):
        check(fires[i][0].beats == fires[i - 1][0].beats + 1, f"missed: fire {i} counted on")
        check(abs(fires[i][0].moment - fires[i - 1][0].moment - period) <= 1e-6, f"missed: fire {i} spaced")
    sched = BeatScheduler()
    beat, state = tracked(1, 128.0)
    beat.moment = 1.0
    sched.heard(beat, state, 1.0, 1.06, 0.35)
    predicted = 0
    for rnd in range(5000):
        while sched.due(1.06 + 0.001 * rnd, 0.0, 0.35) is not None:
            predicted += 1
    check(predicted == 2, "quiet: predictions stop after two")

    # "a bar is never one beat long: a downbeat on the beat after one has no place in the bar"
    called = [3, 4, 1, 1, 2, 3, 4, 1, 2]
    tracker_bars = [4, 4, 5, 6, 6, 6, 6, 7, 7]

    def placed(n, at, bars, locked=False):
        beat = Beat(bpm=128.0, locked=locked, meter=4, beat_in_bar=at, downbeat=at == 1, beats=n,
                    bars=bars, moment=0.0)
        return beat, State(128.0, 0.0, locked, False, 4, at, n, bars)

    sched = BeatScheduler()
    got = []
    for i, (at, bars) in enumerate(zip(called, tracker_bars)):
        moment = 1.0 + i * period
        beat, state = placed(i + 1, at, bars)
        beat.moment = moment
        b = sched.heard(beat, state, moment, moment + 0.06, 0.35)
        check(b is not None, f"one-beat bar: beat {i} fired")
        if b is not None:
            got.append((b.beat_in_bar, b.downbeat, b.bars, b.repeats_place))
    check([g[0] for g in got] == [3, 4, 1, 0, 2, 3, 4, 1, 2], "one-beat bar: places")
    check([g[1] for g in got] == [False, False, True, False, False, False, False, True, False],
          "one-beat bar: downbeats")
    check([g[2] for g in got] == [4, 4, 5, 5, 5, 5, 5, 6, 6], "one-beat bar: bars run on")
    check([g[3] for g in got] == [False, False, False, True, False, False, False, False, False],
          "one-beat bar: the repeat marked")
    check(sched.bar_lag == 1, "one-beat bar: one bar of lag")
    # "a predicted beat the heard one corrects is not fired again"
    sched = BeatScheduler()
    beat, state = tracked(1, 128.0)
    beat.moment = 1.0
    check(sched.heard(beat, state, 1.0, 1.06, 0.35) is not None, "corrected: the first fired")
    b = sched.due(1.0 + period, 0.0, 0.35)
    check(b is not None and b.beats == 2, "corrected: the second predicted")
    corrected = 1.0 + period + 0.4 * period
    beat, state = tracked(2, 128.0)
    beat.moment = corrected
    check(sched.heard(beat, state, corrected, corrected + 0.06, 0.35) is None,
          "corrected: heard 0.4 of a beat late, not fired again")
    check(sched.due(corrected + 0.06, 0.0, 0.35) is None, "corrected: nothing due at once")
    b = sched.due(corrected + period, 0.0, 0.35)
    check(b is not None and b.beats == 3 and abs(b.moment - (corrected + period)) < 1e-9,
          "corrected: the next predicted from the corrected beat, the third")

    # The same with the lock lost as the beat is corrected: the locked gap no longer applies, and
    # `kCorrection` alone says it is the beat predicted (heard 0.4 of a beat late: inside 0.45).
    sched = BeatScheduler()
    beat, state = tracked(1, 128.0)
    beat.moment = 1.0
    sched.heard(beat, state, 1.0, 1.06, 0.35)
    sched.due(1.0 + period, 0.0, 0.35)
    beat, state = tracked(2, 128.0)
    beat.locked = state.locked = False
    beat.moment = corrected
    check(sched.heard(beat, state, corrected, corrected + 0.06, 0.35) is None,
          "corrected, lock lost: still the beat predicted")
    # And a hunting tracker's beat heard a fifth of a beat after the last one fired as heard is
    # that beat again (`kSameBeat`), not another.
    sched = BeatScheduler()
    for n, moment in ((1, 1.0), (2, 1.0 + 0.2 * period)):
        beat, state = tracked(n, 128.0)
        beat.locked = state.locked = False
        beat.moment = moment
        fired = sched.heard(beat, state, moment, moment + 0.06, 0.35)
        check((fired is not None) == (n == 1), f"hunting: beat {n} {'fired' if n == 1 else 'the same beat'}")

    # "a tracker that starts again starts the counts again"
    sched = BeatScheduler()
    for n in range(1, 9):
        beat, state = tracked(n, 128.0)
        beat.locked = state.locked = False
        beat.moment = float(n)
        sched.heard(beat, state, float(n), float(n), 0.35)
    beat, state = tracked(1, 128.0)
    beat.locked = state.locked = False
    beat.moment = 20.0
    b = sched.heard(beat, state, 20.0, 20.0, 0.35)
    check(b is not None and b.beats == 1, "restart: the counts start again")

    # And locked, the beat predicted after the downbeat taken off counts on from the tracker's place
    # in the bar: the anchor is the beat as heard, not as fired (`fire` takes it by value).
    sched = BeatScheduler()
    for i, (at, bars) in enumerate(zip(called[:4], tracker_bars[:4])):
        moment = 1.0 + i * period
        beat, state = placed(i + 1, at, bars, locked=True)
        beat.moment = moment
        sched.heard(beat, state, moment, moment + 0.06, 0.35)
    b = sched.due(1.0 + 4 * period, 0.0, 0.35)
    check(b is not None and b.beat_in_bar == 2, "one-beat bar: the next predicted is beat 2")

    # "the bar runs on to the tracker's next downbeat, place by place" (tests/output/moved_bar_test.cpp)
    def said(places, lead):
        sched = BeatScheduler()
        now, bars, out = 0.5, 0, []

        def rounds(now, until):
            while now < until:
                while (b := sched.due(now, lead, 0.35)) is not None:
                    out.append(b)
                now += 0.001
            return now

        for k, at in enumerate(places):
            moment = 1.0 + k * period
            now = rounds(now, moment + 0.060)
            bars += at == 1
            beat = Beat(bpm=128.0, locked=True, meter=4, beat_in_bar=at, downbeat=at == 1, beats=k + 1,
                        bars=bars, moment=moment)
            b = sched.heard(beat, State(128.0, 128.0, True, False, 4, at, k + 1, bars), moment,
                            moment + 0.060, 0.35)
            if b is not None:
                out.append(b)
        rounds(now, 1.0 + (len(places) - 0.5) * period)
        return " ".join(f"{b.bars}.{b.beat_in_bar or '-'}" for b in out)

    for what, places, lead, want in (
            ("one", (3, 4, 1, 1, 2, 3, 4, 1, 2), 0.0, "0.3 0.4 1.1 1.2 1.- 1.3 1.4 2.1 2.2"),
            ("two", (3, 4, 1, 2, 1, 2, 3, 4, 1, 2), 0.0, "0.3 0.4 1.1 1.2 1.3 1.- 1.- 1.4 2.1 2.2"),
            ("two, fired as heard", (3, 4, 1, 2, 1, 2, 3, 4, 1, 2), 0.2,
             "0.3 0.4 1.1 1.2 2.1 2.2 2.3 2.4 3.1 3.2")):
        got = said(places, lead)
        check(got == want, f"a bar of {what}: {got}")

    # "beats a frame off are put on the line through the ones before them" and "a line is only
    # through beats that make one" (tests/output/beat_line_test.cpp)
    line, worst = BeatLine(), 0.0
    for k in range(64):
        beat = 100.0 + k * period
        put = line.place(np.floor(beat / 0.02) * 0.02 + (0.02 if k % 7 == 3 else 0.0), period, True)
        if k >= 16:
            worst = max(worst, abs(put - (beat - 0.01 + 0.02 / 7.0)))
    check(worst < 0.007, f"line: a beat put {worst * 1000:.1f} ms off")
    line = BeatLine()  # "the next record's beats are believed at once"
    for k in range(20):
        line.place(50.0 + 0.5 * k, 0.5, True)
    first = line.place(60.045, 0.5, True)
    check(abs(first - 60.045) <= BeatLine.MOST + 1e-9, f"line: the next record's first beat dragged to {first}")
    for k in range(1, 30):
        got = line.place(60.045 + 0.5 * k, 0.5, True)
        check(abs(got - (60.045 + 0.5 * k)) < 1e-9, f"line: its beat {k + 1} put at {got}")
    for what, at, by, want in (("half a beat on", 60.25, 0.5, 60.25), ("a stray", 60.1, 0.5, 60.1),
                               ("one let pass", 60.5, 0.5, 60.5), ("another tempo", 60.01, 0.46, 60.01)):
        line = BeatLine()
        for k in range(20):
            line.place(50.0 + 0.5 * k, 0.5, True)
        got = line.place(at, by, True)
        check(abs(got - want) < 1e-9, f"line: {what}: {got}")

    # "the grid moved by less than a third of a beat while locked is not a second beat"
    moved = [1.0 + k * period + (0.2 * period if k >= 16 else 0.0) for k in range(32)]
    fires = run_at(moved, [128.0] * 32, -0.200, 0.060)
    check(len(fires) == 33, "a fifth: 33 fires")
    for k in range(17, 32):
        check(nearest(fires, moved[k]) < 1e-6, f"a fifth: beat {k} on the new grid")

    # "the grid moved by half a beat while locked fires no beat twice, and the counts go on"
    for lead in (-0.050, -0.200):
        moved = [1.0 + k * period + (0.5 * period if k >= 16 else 0.0) for k in range(32)]
        fires = run_at(moved, [128.0] * 32, lead, 0.060)
        for i in range(1, len(fires)):
            check(fires[i][0].beats == fires[i - 1][0].beats + 1, f"half ({lead}): fire {i} counted on")
            check(fires[i][0].moment - fires[i - 1][0].moment >= K_LOCKED_GAP * period - 1e-9,
                  f"half ({lead}): fire {i} no closer than the locked gap")
        check(len(fires) == 33, f"half ({lead}): 33 fires")
        check(abs(nearest(fires, moved[16]) - 0.5 * period) <= 1e-6, f"half ({lead}): the jump not fired")
        first = 17 if lead > -0.1 else 18
        if lead < -0.1:
            check(abs(nearest(fires, moved[17]) - 0.5 * period) <= 1e-6, f"half ({lead}): beat 17 the old grid's")
        for k in range(first, 32):
            check(nearest(fires, moved[k]) < 1e-6, f"half ({lead}): beat {k} on the new grid")
    return failures


def main(argv):
    if "--self-test" in argv:
        failures = self_test()
        for line in failures[:20]:
            print("FAILED:", line)
        print("self-test:", "passed" if not failures else f"{len(failures)} checks failed")
        return 1 if failures else 0
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("tags", nargs="+")
    ap.add_argument("--slack", type=float, default=0.0,
                    help="latency plus the earliest output's delay, s (0: fired on predictions)")
    ap.add_argument("--no-line", action="store_true", help="each beat where it was heard (`BeatLine` left out)")
    ap.add_argument("--heard-after", type=float, default=0.07,
                    help="a frame's time to the output thread, s (0.07)")
    ap.add_argument("--tracks", action="store_true")
    ap.add_argument("--json")
    a = ap.parse_args(argv)

    names = stems()
    agree = {s: agreement(s) for s in names}
    sets = (("all 23", lambda s: True), ("agreed 15", lambda s: agree[s] is not None and agree[s] >= 0.8),
            ("hard 8", lambda s: s in HARD_EIGHT))
    out = {"options": {"slack": a.slack, "heard_after": a.heard_after}, "tags": {}}
    for tag in a.tags:
        per = {}
        kept = {}
        for s in names:
            if not (TAKT4 / f"{s}.{tag}.trace").exists():
                continue
            fired, heard, counts = replay(s, tag, a.slack, a.heard_after, line=not a.no_line)
            kept[s] = (fired, heard)
            h = score_times(s, [x[0] for x in heard], [x[1] for x in heard])
            fz = score_times(s, [x[0] for x in fired], [x[1] for x in fired])
            per[s] = {"heard": h, "fired": fz, "counts": counts,
                      "beats_heard": len(heard), "beats_fired": len(fired)}
            if a.tracks:
                print(f"    {s[:40]:<40} heard F {h['F']:.3f} dF {h['dF']:.3f}   fired F {fz['F']:.3f} "
                      f"dF {fz['dF']:.3f}   predicted {counts['predicted']:4d} heard {counts['heard_fired']:4d} "
                      f"matched {counts['matched']:4d} stale {counts['stale']}")
        summary = {}
        for label, member in sets:
            chosen = [s for s in per if member(s)]
            if not chosen:
                continue
            summary[label] = {"n": len(chosen)}
            for which in ("heard", "fired"):
                summary[label][which] = {k: round(float(np.mean([per[s][which][k] for s in chosen])), 4)
                                         for k in METRICS}
        # Timing, on the tracks where the fired beats are good (F >= 0.9), against madmom.
        good = [s for s in per if per[s]["fired"]["F"] >= 0.9]
        timing = {}
        for which in ("heard", "fired"):
            offs = []
            for s in good:
                fired, heard = kept[s]
                offs.append(offsets_ms(s, [x[0] for x in (fired if which == "fired" else heard)]))
            allo = np.concatenate(offs) if offs else np.zeros(0)
            if len(allo):
                timing[which] = {"tracks": len(good), "median_ms": round(float(np.median(allo)), 2),
                                 "spread_ms": round(float(np.percentile(allo, 90) - np.percentile(allo, 10)), 2),
                                 "over_20ms": round(float(np.mean(np.abs(allo) > 20)), 4)}
        out["tags"][tag] = {"tracks": per, "summaries": summary, "timing": timing}
        print(f"{tag}  (slack {a.slack:+.3f} s, lead {lead_of(a.slack):+.3f} s, heard after {a.heard_after:.3f} s)")
        for label, s in summary.items():
            h, fz = s["heard"], s["fired"]
            print(f"  {label:<10} n={s['n']:2d}  heard F {h['F']:.4f} CMLt {h['CMLt']:.4f} dF {h['dF']:.4f}"
                  f"   fired F {fz['F']:.4f} CMLt {fz['CMLt']:.4f} dF {fz['dF']:.4f}")
        for which, tm in timing.items():
            print(f"  timing {which:<5} on {tm['tracks']} tracks: median {tm['median_ms']:+.1f} ms, "
                  f"10-90 % spread {tm['spread_ms']:.1f} ms, beyond 20 ms {tm['over_20ms'] * 100:.1f} %")
        tot = {k: sum(per[s]["counts"][k] for s in per) for k in ("predicted", "heard_fired", "matched", "stale")}
        print(f"  fired: {tot['predicted']} on predictions, {tot['heard_fired']} as heard; "
              f"{tot['matched']} heard beats matched to a fire, {tot['stale']} stale")
    if a.json:
        with open(a.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump(out, f, indent=2, sort_keys=True)
            f.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
