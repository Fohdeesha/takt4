"""The tracker under the rig's conditions rather than the mastered file's: a few tracks quieter,
under noise, a loud beatless break between two halves of a track, and a beat or two cut out.

    python tools/refeval/conditions.py                  # every condition, the build under test
    python tools/refeval/conditions.py --only break     # the break kit alone (or cut, level, noise)
    python tools/refeval/conditions.py --json conditions.json

gate.py runs the 23 tracks as mastered. The rig hears them quieter (a feed 8 dB or more under
mastered level slows the first lock, and at -24 dB doubles a tempo), under a crowd, and through
breakdowns with no beat in them (a loud one re-locks a wrong tempo, and the drop lands under it).
None of that is in the gate; this is its measure, for changes aimed at it (level, breaks) and as a
check that a change aimed elsewhere did not move it.

**The set**, every run with the window off (`--bpm off`, as the app ships):

  level      five tracks — Pirates, 808 State, Fake Sweat, Moonlake, Jensen Interceptor — as
             mastered, at -12 dB and at -24 dB.
  noise      the same five with pink noise mixed in at 6 dB signal-to-noise.
  break      Pirates 0-40 s, then 30 s of beatless sound, then Pirates 40-80 s: pink noise as
             loud as the music, pink noise 20 dB under it, a held chord 12 dB under it, and a
             riser (a band of noise sweeping up) 12 dB under it.
  cut        the seven tracks it follows best, with one beat and with two beats taken out after two
             minutes: the beat carries on and the bar is somewhere else, as after a cue jump, a
             loop let go of, or a record mixed in off the bar.

**What each reports**: beat F and downbeat F against Beat This! as score.py scores them; the
first lock, the first lock at the right tempo and the seconds locked at a wrong one, as lock.py
judges them (4 % of the reference's tempo, the window off). For a break, also the seconds of the
break spent locked at a wrong tempo, the beats that reached the rig in it (nothing before a lock
has been earned: `acquired`) and their rate, and how long after the drop the tempo was locked and
right again. For a cut, how long after it the beats and the bars were right again for good: the
start of the first four bars whose beats (F 0.9), and whose downbeats (all four, one more at the
most), are the reference's.

The audio is decoded by decode_all.py; each condition's WAV is written to the work tree's
`conditions/`, tracked and deleted, and the trace and beat file kept beside it. One run at a time
per core, four at most, at idle priority: the machine may be a live rig.
"""
import argparse
import json
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

import mir_eval
import numpy as np
import soundfile as sf

from common import AUDIO, REFS, WORK, cli_identity, cli_path, load_beats
from score import score_pair, tempo_of

COND = WORK / "conditions"
TRACKS = ("01_Pirates", "01_808_State_In_Yer_Face_Bicep_Remix", "03_Fake_Sweat",
          "Pogo_Quantum_Field_08_Moonlake", "04_Jensen_Interceptor_Model_2029")
BREAK_TRACK = "01_Pirates"
BREAK_AT, BREAK_LEN, AFTER = 40.0, 30.0, 40.0
#: (name, kind, level against the music in dB)
BREAKS = (("break-pink0", "pink", 0.0), ("break-pink-20", "pink", -20.0),
          ("break-pad-12", "pad", -12.0), ("break-riser-12", "riser", -12.0))
#: Beat F 0.95 and downbeat F 0.9 or more on the tracks as mastered, when the kit was made.
CUT_TRACKS = ("01_Hell_of_A_Ride", "01_Pirates", "02_Jamie_Lidell_Your_Sweet_Boom", "03_Fake_Sweat",
              "09_Squarepusher_Vic_Acid", "111_autechre_rale", "Pogo_Quantum_Field_08_Moonlake")
CUT_AT, CUT_AFTER = 120.0, 60.0
CUTS = (("cut-1", 1), ("cut-2", 2))
TOL = 0.04
IDLE = 0x00000040  # IDLE_PRIORITY_CLASS: Windows only, ignored elsewhere


def pink(n, rng):
    """Pink noise of unit RMS: white noise with each FFT bin scaled by 1/sqrt(f)."""
    white = rng.standard_normal(n)
    f = np.fft.rfft(white)
    k = np.arange(len(f), dtype=float)
    k[0] = 1.0
    f /= np.sqrt(k)
    x = np.fft.irfft(f, n)
    return x / np.sqrt(np.mean(x ** 2))


def rms(x):
    return float(np.sqrt(np.mean(np.asarray(x, dtype=np.float64) ** 2)))


def beatless(kind, n, sr, level_rms, rng):
    """`n` samples of beatless sound at `level_rms`: pink noise, a held chord with a slow vibrato
    and no attack, or a riser — pink noise through a band sweeping up an octave every 6 s, swelling
    from 0.3 to full."""
    t = np.arange(n) / sr
    if kind == "pink":
        out = pink(n, rng)
    elif kind == "pad":
        out = sum(np.sin(2 * np.pi * f * t * (1 + 0.002 * np.sin(2 * np.pi * 5 * t)))
                  for f in (220.0, 261.6, 329.6, 440.0))
    elif kind == "riser":
        from scipy import signal
        p = pink(n, rng)
        out = np.zeros(n)
        seconds = int(np.ceil(n / sr))
        for k in range(seconds):
            lo = 200.0 * 2 ** (k / 6)
            sos = signal.butter(2, [lo, min(lo * 1.6, sr / 2 - 100)], "band", fs=sr, output="sos")
            seg = slice(k * sr, min((k + 1) * sr, n))
            out[seg] = signal.sosfilt(sos, p[seg])
        # Set to the level and then swelled, so it ends at the level and starts under it.
        return out / rms(out) * level_rms * np.linspace(0.3, 1.0, n)
    else:
        raise ValueError(kind)
    return out / rms(out) * level_rms


def jobs(only):
    """(name, stem, build) — build makes (audio, reference beat times, reference labels, the
    break's span or None) — for every condition asked for."""
    out = []
    if only in (None, "level", "noise"):
        for stem in TRACKS:
            conds = []
            if only in (None, "level"):
                conds += [("g0", 0.0, None), ("g-12", -12.0, None), ("g-24", -24.0, None)]
            if only in (None, "noise"):
                conds += [("pink6", 0.0, 6.0)]
            for name, gain_db, snr in conds:
                def build(stem=stem, gain_db=gain_db, snr=snr):
                    x, sr = sf.read(AUDIO / f"{stem}.wav", dtype="float64")
                    y = x * 10 ** (gain_db / 20)
                    if snr is not None:
                        y = y + pink(len(x), np.random.default_rng(3)) * rms(x) / 10 ** (snr / 20)
                    ref_t, ref_l, _ = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")
                    return y, sr, ref_t, ref_l, None
                out.append((name, stem, build))
    if only in (None, "break"):
        for name, kind, level in BREAKS:
            def build(kind=kind, level=level):
                x, sr = sf.read(AUDIO / f"{BREAK_TRACK}.wav", dtype="float64")
                a = x[: int(BREAK_AT * sr)]
                b = x[int(BREAK_AT * sr): int((BREAK_AT + AFTER) * sr)]
                gap = beatless(kind, int(BREAK_LEN * sr), sr, rms(a) * 10 ** (level / 20),
                               np.random.default_rng(3))
                y = np.concatenate([a, gap, b])
                ref_t, ref_l, _ = load_beats(REFS / "ref_beatthis" / f"{BREAK_TRACK}.beats")
                keep = ref_t < BREAK_AT + AFTER
                ref_t, ref_l = ref_t[keep], ref_l[keep]
                ref_t = np.where(ref_t >= BREAK_AT, ref_t + BREAK_LEN, ref_t)
                return y, sr, ref_t, ref_l, (BREAK_AT, BREAK_AT + BREAK_LEN)
            out.append((name, BREAK_TRACK, build))
    if only in (None, "cut"):
        for stem in CUT_TRACKS:
            for name, beats in CUTS:
                def build(stem=stem, beats=beats):
                    x, sr = sf.read(AUDIO / f"{stem}.wav", dtype="float64")
                    ref_t, ref_l, _ = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")
                    out = beats * float(np.median(np.diff(ref_t)))
                    a, b = int(CUT_AT * sr), int((CUT_AT + out) * sr)
                    fade = int(0.005 * sr)
                    ramp = np.linspace(0.0, 1.0, fade)
                    joint = x[a: a + fade] * (1.0 - ramp) + x[b: b + fade] * ramp
                    y = np.concatenate([x[:a], joint, x[b + fade: b + int(CUT_AFTER * sr)]])
                    late = ref_t >= CUT_AT + out
                    keep = (ref_t < CUT_AT) | (late & (ref_t < CUT_AT + out + CUT_AFTER))
                    ref_t = np.where(late, ref_t - out, ref_t)[keep]
                    return y, sr, ref_t, ref_l[keep], CUT_AT
                out.append((name, stem, build))
    return out


def right_again(ref, heard, since, width, need):
    """Seconds from `since` to the first `width` of `ref` that `heard` agrees with, or None."""
    after = ref[ref >= since]
    for k in range(len(after) - width + 1):
        want = after[k: k + width]
        got = heard[(heard >= want[0] - 0.1) & (heard <= want[-1] + 0.1)]
        if len(got) and mir_eval.beat.f_measure(want, got) >= need:
            return round(float(want[0] - since), 2)
    return None


def track_one(cli, job, extra=()):
    name, stem, build = job
    COND.mkdir(parents=True, exist_ok=True)
    y, sr, ref_t, ref_l, gap = build()
    wav = COND / f"{stem}.{name}.wav"
    trace = COND / f"{stem}.{name}.trace"
    beats = COND / f"{stem}.{name}.beats"
    for p in (trace, beats):
        p.unlink(missing_ok=True)
    sf.write(wav, y.astype(np.float32), sr, subtype="FLOAT")
    try:
        r = subprocess.run([str(cli), "track", str(wav), "--bpm", "off", "--trace", str(trace),
                            "--out", str(beats)] + list(extra), capture_output=True, text=True,
                           creationflags=IDLE if sys.platform == "win32" else 0)
    finally:
        wav.unlink(missing_ok=True)
    if r.returncode != 0 or not beats.is_file():
        raise SystemExit(f"{stem} {name}: takt4-cli failed ({r.returncode}): {r.stderr.strip()[-200:]}")
    return name, stem, measure(trace, beats, ref_t, ref_l, gap)


def measure(trace, beats_path, ref_t, ref_l, gap):
    rows = np.genfromtxt(trace, delimiter="\t", names=True)
    if "interp" in (rows.dtype.names or ()):
        rows = rows[rows["interp"] == 0]
    t = rows["time"]
    dt = float(np.median(np.diff(t)))
    locked = rows["locked"] > 0.5
    ref_bpm = tempo_of(ref_t)
    right = np.abs(rows["bpm"] - ref_bpm) <= TOL * ref_bpm
    sys_t, sys_l, _ = load_beats(beats_path)
    m = score_pair(ref_t, ref_l, sys_t, sys_l) if len(sys_t) >= 3 else {"F": 0.0, "dF": 0.0}
    on = np.flatnonzero(locked)
    good = np.flatnonzero(locked & right)
    out = {"F": round(m["F"], 4), "dF": round(m["dF"], 4),
           "first_lock": round(float(t[on[0]]), 2) if len(on) else None,
           "first_right": round(float(t[good[0]]), 2) if len(good) else None,
           "wrong_s": round(float(np.sum(locked & ~right) * dt), 2)}
    if isinstance(gap, float):
        out["beats_after_s"] = right_again(ref_t, sys_t, gap, 16, 0.9)
        out["bars_after_s"] = right_again(ref_t[ref_l == 1], sys_t[sys_l == 1], gap, 4, 0.85)
    elif gap is not None:
        lo, hi = gap
        inside = (t >= lo) & (t < hi)
        out["break_wrong_s"] = round(float(np.sum(inside & locked & ~right) * dt), 2)
        # The beats that reached the rig in the break: those after a lock had been earned.
        acquired = rows["acquired"] > 0.5
        pub = rows["published"] > 0.5
        reached = np.flatnonzero(pub & acquired & inside)
        out["break_beats"] = int(len(reached))
        out["break_beat_bpm"] = (round(60.0 / float(np.median(np.diff(t[reached]))), 1)
                                 if len(reached) > 2 else None)
        back = np.flatnonzero((t >= hi) & locked & right)
        out["recovered_after_s"] = round(float(t[back[0]] - hi), 2) if len(back) else None
    return out


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--only", choices=("level", "noise", "break", "cut"))
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--extra", default="", help="more takt4-cli options, for an experiment")
    ap.add_argument("--json")
    a = ap.parse_args(argv)

    cli = cli_path()
    made = cli_identity(cli)
    todo = jobs(a.only)
    print(f"{len(todo)} runs with {made['version'] or made['cli']} (sha256 {made['sha256'][:12]})"
          f"{' ' + a.extra if a.extra else ''}")
    results = {}
    with ThreadPoolExecutor(max(1, min(4, a.workers))) as pool:
        extra = a.extra.split() if a.extra else []
        for name, stem, m in pool.map(lambda j: track_one(cli, j, extra), todo):
            results.setdefault(stem, {})[name] = m
    for stem, conds in results.items():
        print(stem)
        for name, m in conds.items():
            line = (f"  {name:<15} F {m['F']:.3f}  dF {m['dF']:.3f}  first lock "
                    f"{m['first_lock'] if m['first_lock'] is not None else '-':>6}  right "
                    f"{m['first_right'] if m['first_right'] is not None else '-':>6}  wrong {m['wrong_s']:6.1f} s")
            if "break_wrong_s" in m:
                line += (f"  | in the break: wrong {m['break_wrong_s']:5.1f} s, {m['break_beats']} beats out"
                         f"{' at ' + str(m['break_beat_bpm']) + ' BPM' if m['break_beat_bpm'] else ''}; "
                         f"right again {m['recovered_after_s'] if m['recovered_after_s'] is not None else 'never'}"
                         f"{' s' if m['recovered_after_s'] is not None else ''} after the drop")
            if "bars_after_s" in m:
                said = ["never" if m[k] is None else f"{m[k]:.1f} s" for k in ("beats_after_s", "bars_after_s")]
                line += f"  | after the cut: beats right in {said[0]}, bars in {said[1]}"
            print(line)
    for name, _ in CUTS:
        took = [conds[name]["bars_after_s"] for conds in results.values() if name in conds]
        if took:
            known = sorted(t if t is not None else np.inf for t in took)
            print(f"{name}: bars right again after {np.median(known):.1f} s (median of {len(took)}), "
                  f"never on {sum(t is None for t in took)}")
    if a.json:
        with open(a.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump({"cli": made, "results": results}, f, indent=2, sort_keys=True)
            f.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
