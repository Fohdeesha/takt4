"""When the tracker locks, and at what: first lock, first lock at the right tempo, and the seconds
it spends locked at a right and at a wrong tempo, from `takt4-cli track --trace` files.

    python tools/refeval/lock.py nofold fold70              # summaries per tag
    python tools/refeval/lock.py nofold --tracks            # and every track
    python tools/refeval/lock.py nofold fold70 --json lock.json

gate.py's scores say whether the beats are right; they say nothing of *when* the tracker commits
to a tempo, nor of the seconds it spends locked at a wrong one — the number the strict lock was
chosen on (2026-10-03: fewest wrong locks). Nothing fires before a lock, so a wrong lock is the
rig at a wrong tempo.

**Right**, as the 2026-10-03 lock measurements judged it: the published tempo (the trace's `bpm`)
within `--tol` (4 %, score.py's tempo accuracy) of the reference's tempo — Beat This!'s, 60 over
its median beat gap, score.py's `ref_bpm`. With the window off only that tempo is right; with a
window on (a tag run with `--bpm 70-140`) half and double it are right too, since the window
decides the octave the app publishes. `--local` judges each moment against the reference's tempo
around it instead (the median of `--around` gaps either side), for tracks that change tempo.

Reproduces those measurements on 1.2.2's traces: agreed fifteen, seconds locked right / wrong,
window off 3123 / 268, on 3243 / 189; all 23 with the window on, 429 wrong; median first lock
2.77 and 2.26 s (here 2.78 and 2.26: the frame boundary), first right lock with the window on
4.79 s (4.80).

Seconds are network frames (50 a second) counted whole; a decoder's interpolated frames are left
out, as `common.load_trace` leaves them. Summaries are over all 23, the agreed fifteen and the
hard eight, as gate.py summarises: seconds summed, first-lock times as medians — a track that
never locks, or never locks right, counted at its length, so leaving it out cannot flatter the
median.
"""
import argparse
import json
import sys

import numpy as np

from common import HARD_EIGHT, REFS, TAKT4, load_beats, load_provenance, stems
from score import score_pair, tempo_of

#: Tags run with a BPM window (run_takt4.py's CONFIGS): there the octave is the window's.
WINDOWED = ("fold70", "fwd70", "pf70", "pf100fold70", "fwdmap70", "fwdmean70")


def windowed(tag):
    return tag in WINDOWED or tag.endswith(("fold70", "f70"))


def local_tempo(ref_t, times, around=4):
    """The reference's tempo at each of `times`: 60 over the median of the `around` beat gaps
    either side of the gap the moment falls in."""
    gaps = np.diff(ref_t)
    if len(gaps) == 0:
        return np.zeros(len(times))
    k = np.clip(np.searchsorted(ref_t, times) - 1, 0, len(gaps) - 1)
    local = np.array([np.median(gaps[max(0, i - around):i + around + 1]) for i in range(len(gaps))])
    return 60.0 / local[k]


def load(stem, tag):
    """(time, bpm, locked) of the network's frames, and the seconds one frame stands for."""
    rows = np.genfromtxt(TAKT4 / f"{stem}.{tag}.trace", delimiter="\t", names=True)
    if "interp" in (rows.dtype.names or ()):
        rows = rows[rows["interp"] == 0]
    t = rows["time"]
    dt = float(np.median(np.diff(t))) if len(t) > 1 else 0.02
    return t, rows["bpm"], rows["locked"] > 0.5, dt


def measure(stem, tag, tol=0.04, local=False, around=4):
    ref_t = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")[0]
    t, bpm, locked, dt = load(stem, tag)
    ref = local_tempo(ref_t, t, around) if local else np.full(len(t), tempo_of(ref_t))
    right = np.zeros(len(t), dtype=bool)
    for k in ((1.0, 2.0, 0.5) if windowed(tag) else (1.0,)):
        right |= np.abs(bpm - ref * k) <= tol * ref * k
    on = np.flatnonzero(locked)
    good = np.flatnonzero(locked & right)
    return {
        "length": float(t[-1]) if len(t) else 0.0,
        "first_lock": float(t[on[0]]) if len(on) else None,
        "first_right": float(t[good[0]]) if len(good) else None,
        "right_s": float(np.sum(locked & right) * dt),
        "wrong_s": float(np.sum(locked & ~right) * dt),
    }


def agreement(stem):
    ref_t, ref_l, _ = load_beats(REFS / "ref_beatthis" / f"{stem}.beats")
    other = REFS / "ref_madmom" / f"{stem}.beats"
    if not other.exists():
        return None
    r2_t, r2_l, _ = load_beats(other)
    return score_pair(ref_t, ref_l, r2_t, r2_l)["F"]


SETS = (("all 23", lambda stem, agree: True),
        ("agreed 15", lambda stem, agree: agree is not None and agree >= 0.8),
        ("hard 8", lambda stem, agree: stem in HARD_EIGHT))


def summarise(rows, agree):
    out = {}
    for label, member in SETS:
        chosen = [r for s, r in rows.items() if member(s, agree[s])]
        if not chosen:
            continue

        def at(r, key):
            return r[key] if r[key] is not None else r["length"]

        out[label] = {
            "n": len(chosen),
            "right_s": round(sum(r["right_s"] for r in chosen), 2),
            "wrong_s": round(sum(r["wrong_s"] for r in chosen), 2),
            "first_lock_median": round(float(np.median([at(r, "first_lock") for r in chosen])), 2),
            "first_right_median": round(float(np.median([at(r, "first_right") for r in chosen])), 2),
            "never_locked": sum(1 for r in chosen if r["first_lock"] is None),
            "never_right": sum(1 for r in chosen if r["first_right"] is None),
        }
    return out


def measure_tag(tag, tol=0.04, local=False, around=4, names=None, agree=None):
    """Every track's numbers for `tag` and the summaries: {"tracks", "summaries", "build"}."""
    names = names if names is not None else stems()
    agree = agree if agree is not None else {s: agreement(s) for s in names}
    rows = {s: measure(s, tag, tol, local, around) for s in names
            if (TAKT4 / f"{s}.{tag}.trace").exists()}
    if not rows:
        raise SystemExit(f"no traces for {tag} under {TAKT4}")
    made = sorted({v.get("version") for v in load_provenance(tag).values()} - {None})
    return {"build": made, "tracks": rows, "summaries": summarise(rows, agree)}


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("tags", nargs="+", help="trace tags under the work tree, e.g. nofold fold70")
    ap.add_argument("--tol", type=float, default=0.04, help="a right tempo's tolerance (0.04)")
    ap.add_argument("--local", action="store_true",
                    help="judge each moment against the reference's tempo around it")
    ap.add_argument("--around", type=int, default=4, help="with --local, gaps either side (4)")
    ap.add_argument("--tracks", action="store_true", help="every track, not only the summaries")
    ap.add_argument("--json", help="write every number to this file")
    a = ap.parse_args(argv)

    names = stems()
    agree = {s: agreement(s) for s in names}
    result = {"options": {"tol": a.tol, "local": a.local, "around": a.around}, "tags": {}}
    for tag in a.tags:
        measured = measure_tag(tag, a.tol, a.local, a.around, names, agree)
        result["tags"][tag] = measured
        made = measured["build"]
        print(f"{tag}  ({len(measured['tracks'])} tracks{'; ' + ', '.join(made) if made else ''}; "
              f"{'octaves right: windowed' if windowed(tag) else 'the reference tempo only'})")
        for label, s in measured["summaries"].items():
            print(f"  {label:<10} n={s['n']:2d}  locked right {s['right_s']:8.1f} s  wrong {s['wrong_s']:7.1f} s"
                  f"   first lock {s['first_lock_median']:5.2f} s  first right {s['first_right_median']:5.2f} s"
                  f"   never locked {s['never_locked']}  never right {s['never_right']}")
        if a.tracks:
            for stem, r in measured["tracks"].items():
                fl = "-" if r["first_lock"] is None else f"{r['first_lock']:6.2f}"
                fr = "-" if r["first_right"] is None else f"{r['first_right']:6.2f}"
                print(f"    {stem[:40]:<40} first {fl:>6}  right {fr:>6}  "
                      f"right {r['right_s']:6.1f} s  wrong {r['wrong_s']:6.1f} s")
    if a.json:
        with open(a.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump(result, f, indent=2, sort_keys=True)
            f.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
