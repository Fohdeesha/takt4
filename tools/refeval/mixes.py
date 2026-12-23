"""One record after another, as a DJ's mixer sends them: what the rig is sent across the change.

    python tools/refeval/mixes.py                    # make, track, replay and report
    python tools/refeval/mixes.py --replay-only      # the traces already there, replayed again
    python tools/refeval/mixes.py --json mixes.json

Every other measure here plays one track from its start to its end. A venue's feed is records
joined together, and what a change of record does to a cue is not in any of them: a line drawn
through the last sixteen beats is drawn, for a while, through two records.

**The set**: ten tracks both references follow, joined pair by pair (`PAIRS`), 45 s of the first and
45 s of the second, each pair six ways:

  cut        the second dropped in anywhere: its beat has nothing to do with the first's.
  drop       dropped in on its own downbeat just where the first's next beat was due.
  tight      sped up or slowed down to the first's tempo and blended over 32 beats, bar on bar, the
             two beats 10 ms apart.
  loose      the same, 35 ms apart: a blend nobody nudged.
  ride       a tight blend, and then the second brought back to its own speed over 20 s.
  gap        the first faded out, a second and a half of nothing, and the second from a downbeat.

A deck's speed changes its pitch with it, as a turntable's does. `blend` pairs are of tempi a pitch
fader can bring together (`MATCHED`); the others are cut and dropped only.

**What it reports**, over the beats the rig is sent (`sched.py`'s replay of the output thread) with
and without `BeatLine`, and with lines of other lengths when asked (`--lines 4,8,16`): how late or
early the cues of the first 16 and the next 32 beats after the change land, against madmom's beats
on that record moved to where they are in the mix; the share more than 20 ms and more than 40 ms
off; and the beat F of the 20 s after the change, which counts cues missed, made up and sent twice.
Timing is against each record's own middle, so that what a reference and the tracker always differ by
is not in it.
"""
import argparse
import json
import subprocess
import sys

import mir_eval
import numpy as np
import soundfile as sf

import sched
from common import AUDIO, REFS, WORK, cli_identity, cli_path, load_beats

MIX = WORK / "mixes"
IDLE = 0x00000040  # IDLE_PRIORITY_CLASS: Windows only, ignored elsewhere
#: Tempi within a pitch fader's reach of each other, blended and cut both.
MATCHED = (("03_Wynona_s_Big_Brown_Beaver", "1_Jungle_GOOD_TIMES"),
           ("1_Jungle_GOOD_TIMES", "01_Pirates"),
           ("01_808_State_In_Yer_Face_Bicep_Remix", "03_Wynona_s_Big_Brown_Beaver"),
           ("01_Pirates", "1_Jungle_GOOD_TIMES"),
           ("03_Fake_Sweat", "01_Hell_of_A_Ride"),
           ("111_autechre_rale", "02_Jamie_Lidell_Your_Sweet_Boom"),
           ("01_Hell_of_A_Ride", "Pogo_Quantum_Field_08_Moonlake"))
#: And tempi nobody blends: cut, dropped and left a gap.
APART = (("01_808_State_In_Yer_Face_Bicep_Remix", "03_Fake_Sweat"),
         ("Pogo_Quantum_Field_08_Moonlake", "09_Squarepusher_Vic_Acid"),
         ("09_Squarepusher_Vic_Acid", "111_autechre_rale"))
HOWS = ("cut", "drop", "gap", "tight", "loose", "ride")
BEFORE, AFTER = 45.0, 45.0
BLEND_BEATS = 32
RIDE_SECONDS = 20.0


class Record:
    def __init__(self, stem):
        self.x, self.sr = sf.read(AUDIO / f"{stem}.wav", dtype="float64")
        self.x = self.x / max(np.sqrt(np.mean(self.x ** 2)), 1e-9) * 0.1  # one loudness, as a DJ sets the gains
        self.beats = load_beats(REFS / "ref_madmom" / f"{stem}.beats")[0]
        bars, labels, _ = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")
        self.downbeats = bars[labels == 1]

    def downbeat_from(self, at):
        """The madmom beat nearest the first downbeat after `at`."""
        down = self.downbeats[self.downbeats >= at][0]
        return float(self.beats[np.argmin(np.abs(self.beats - down))])

    def beat_from(self, at):
        return float(self.beats[self.beats >= at][0])

    def period(self, at, seconds=20.0):
        near = self.beats[(self.beats >= at) & (self.beats <= at + seconds)]
        return float(np.median(np.diff(near)))


def play(record, positions, gains):
    """The record's samples at `positions` (seconds into it, one a sample of the mix), and its beats
    in the mix's own time."""
    n = np.arange(len(positions)) / record.sr
    inside = (positions >= 0) & (positions <= (len(record.x) - 2) / record.sr)
    out = np.interp(positions * record.sr, np.arange(len(record.x)), record.x) * gains * inside
    lo, hi = positions[0], positions[-1]
    beats = record.beats[(record.beats >= lo) & (record.beats <= hi)]
    return out, np.interp(beats, positions, n)


def ramp(t, start, end):
    """0 before `start`, 1 after `end`, a raised cosine between."""
    return 0.5 - 0.5 * np.cos(np.pi * np.clip((t - start) / max(end - start, 1e-9), 0.0, 1.0))


def mix(a, b, how, rng):
    """(audio, sr, the beats of the record that leads at each moment, the change's time, when both
    have settled)."""
    sr = a.sr
    t = np.arange(int((BEFORE + AFTER + 25.0) * sr)) / sr
    a_from = a.beat_from(30.0) - 0.0
    pa = a_from + t
    period_a = a.period(a_from + BEFORE - 20.0)
    change = float(a.beat_from(a_from + BEFORE) - a_from)  # on a beat of the first
    if how in ("cut", "drop", "gap"):
        b_down = b.downbeat_from(25.0)
        if how == "cut":  # anywhere: not on a beat of either
            change += float(rng.uniform(0.25, 0.75)) * period_a
            b_at = b_down - float(rng.uniform(0.2, 0.8)) * b.period(b_down)
            starts = change
        elif how == "drop":
            b_at, starts = b_down, change
        else:
            b_at, starts = b_down, change + 3.5
        pb = b_at + (t - starts)
        ga = 1.0 - ramp(t, change - 0.002, change + 0.002) if how != "gap" else 1.0 - ramp(t, change, change + 2.0)
        gb = ramp(t, starts - 0.002, starts + 0.002)
        ya, beats_a = play(a, pa, ga)
        yb, beats_b = play(b, pb, gb * (t >= starts - 0.01))
        beats = np.concatenate([beats_a[beats_a < change - 1e-3], beats_b[beats_b >= starts - 1e-3]])
        return ya + yb, sr, beats, starts, starts
    # Blended: the second at the first's tempo, its downbeat on the first's, `apart` out.
    down_a = float(a.downbeat_from(a_from + BEFORE - 10.0) - a_from)
    b_down = b.downbeat_from(25.0)
    speed = b.period(b_down) / a.period(a_from + down_a)
    apart = 0.035 if how == "loose" else 0.010
    apart *= 1.0 if rng.uniform() < 0.5 else -1.0
    length = BLEND_BEATS * a.period(a_from + down_a)
    middle, end = down_a + length / 2.0, down_a + length
    rate = np.full(len(t), speed)
    if how == "ride":
        rate = speed + (1.0 - speed) * np.clip((t - end) / RIDE_SECONDS, 0.0, 1.0)
    pb = np.cumsum(rate) / sr
    pb += b_down - np.interp(down_a + apart, t, pb)
    ya, beats_a = play(a, pa, 1.0 - ramp(t, middle, end))
    yb, beats_b = play(b, pb, ramp(t, down_a, middle) * (t >= down_a - 0.05))
    beats = np.concatenate([beats_a[beats_a < middle], beats_b[beats_b >= middle + 0.5 * period_a * 0.5]])
    return ya + yb, sr, beats, middle, end


def make(cli, only):
    MIX.mkdir(parents=True, exist_ok=True)
    records, plan = {}, []
    for pairs, hows in ((MATCHED, HOWS), (APART, HOWS[:3])):
        for i, (first, second) in enumerate(pairs):
            for how in hows:
                name = f"{first[:10]}+{second[:10]}.{how}"
                if only and only not in name:
                    continue
                for stem in (first, second):
                    if stem not in records:
                        records[stem] = Record(stem)
                rng = np.random.default_rng([i, HOWS.index(how), len(first)])
                y, sr, beats, change, settled = mix(records[first], records[second], how, rng)
                keep = int((change + AFTER) * sr)
                wav = MIX / f"{name}.wav"
                sf.write(wav, y[:keep].astype(np.float32), sr, subtype="FLOAT")
                try:
                    r = subprocess.run([str(cli), "track", str(wav), "--bpm", "off", "--trace",
                                        str(MIX / f"{name}.mix.trace"), "--out", str(MIX / f"{name}.mix.beats")],
                                       capture_output=True, text=True,
                                       creationflags=IDLE if sys.platform == "win32" else 0)
                finally:
                    wav.unlink(missing_ok=True)
                if r.returncode != 0:
                    raise SystemExit(f"{name}: takt4-cli failed: {r.stderr.strip()[-200:]}")
                plan.append({"name": name, "how": how, "change": change, "settled": settled,
                             "beats": [round(float(x), 5) for x in beats[beats < change + AFTER]]})
                print(f"  {name}", flush=True)
    return plan


def offsets(cues, beats):
    """Each cue's distance from the nearest beat, the ones within 70 ms of one."""
    k = np.clip(np.searchsorted(beats, cues), 1, len(beats) - 1)
    nearest = np.where(np.abs(beats[k] - cues) < np.abs(beats[k - 1] - cues), beats[k], beats[k - 1])
    off = cues - nearest
    near = np.abs(off) <= 0.07
    return cues[near], off[near]


def measure(one, line, slack):
    fired, _, _ = sched.replay(one["name"], "mix", slack, 0.07, line=line)
    cues = np.array([f[0] for f in fired])
    beats = np.array(one["beats"])
    change = one["change"]
    out = {}
    after = beats[beats >= change]
    if len(after) < 60 or len(cues) < 10:
        return None
    at, off = offsets(cues, beats)
    # Against the second record's own middle once it is alone and long settled.
    late = off[at >= one["settled"] + 15.0]
    middle = float(np.median(late)) if len(late) >= 8 else 0.0
    for what, lo, hi in (("first", after[0], after[16]), ("next", after[16], after[48])):
        inside = (at >= lo - 0.05) & (at < hi - 0.05)
        out[what] = [round(float(x), 5) for x in (off[inside] - middle)]
    window = (change, change + 20.0)
    want = beats[(beats >= window[0]) & (beats < window[1])]
    got = cues[(cues >= window[0] - 0.05) & (cues < window[1])]
    out["F"] = float(mir_eval.beat.f_measure(want, got)) if len(got) else 0.0
    return out


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--replay-only", action="store_true", help="replay the traces the last run left")
    ap.add_argument("--only", default="", help="only the mixes whose name has this in it")
    ap.add_argument("--slack", type=float, default=0.0, help="as sched.py's")
    ap.add_argument("--lines", default="", help="also lines through this many beats, e.g. 4,8")
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    plan_file = MIX / "plan.json"
    if a.replay_only:
        plan = [p for p in json.loads(plan_file.read_text(encoding="utf-8")) if a.only in p["name"]]
    else:
        cli = cli_path()
        made = cli_identity(cli)
        print(f"{made['version'] or made['cli']} (sha256 {made['sha256'][:12]})")
        plan = make(cli, a.only)
        plan_file.write_text(json.dumps(plan), encoding="utf-8")
    sched.TAKT4 = MIX
    ways = [("no line", False), ("the line", True)]
    for n in [int(x) for x in a.lines.split(",") if x]:
        ways.append((f"{n} beats", n))
    results = {}
    print(f"slack {a.slack:+.3f} s; {len(plan)} mixes")
    for label, line in ways:
        rows = {}
        for one in plan:
            m = measure(one, line, a.slack)
            if m is not None:
                rows[one["name"]] = {"how": one["how"], **m}
        results[label] = rows
        print(label)
        for how in HOWS + ("all",):
            these = [r for r in rows.values() if how in (r["how"], "all")]
            if not these:
                continue
            say = f"  {how:<6} {len(these):>2} mixes  F after {np.mean([r['F'] for r in these]):.3f}"
            for what in ("first", "next"):
                off = np.abs(np.concatenate([np.array(r[what]) for r in these])) * 1000.0
                if len(off):
                    say += (f" | {what} {'16' if what == 'first' else '32'}: {len(off):>4} cues, mean {off.mean():4.1f} ms, "
                            f">20 {np.mean(off > 20) * 100:4.1f} %, >40 {np.mean(off > 40) * 100:4.1f} %")
            print(say)
    if a.json:
        with open(a.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump(results, f, indent=1)
            f.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
