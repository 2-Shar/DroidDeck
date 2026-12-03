#!/usr/bin/env python3
"""Compares the layer with DXVK's own frame limit and latency settings over two launches of one game.

The first launch runs without them. A dxvk.conf is then put in the game's folders for the second and removed afterwards."""
import argparse, glob, os, re, signal, sys, time

from compare import DIR, Ended, gamescope_limit, rows, set_gamescope, set_layer

MARK = "first_to_shown="
FIELDS = ("present_to_shown", "first_to_shown", "last_to_shown")


def launched(known, give_up):
    while time.monotonic() < give_up:
        for path in glob.glob(f"{DIR}/stats-*"):
            if path not in known and MARK in open(path).read():
                return path
        time.sleep(2)
    sys.exit("no game loaded the layer")


def run(path, phases, a):
    time.sleep(a.settle)
    done, before = [], None
    try:
        before = gamescope_limit()
        for _ in range(a.rounds):
            for name, scope, layer in phases:
                set_layer(layer, 1 if layer else 0)
                set_gamescope(scope)
                start = time.monotonic()
                time.sleep(a.seconds)
                done.append((name, start + 5, time.monotonic()))
                print(name, "done", flush=True)
    except Ended as e:
        print(f"stopped early: {e}", flush=True)
    finally:
        set_layer(0)
        if before is not None:
            try:
                set_gamescope(before)
            except Ended as e:
                print(f"gamescope's limit was not put back to {before}: {e}", flush=True)
    for name, _, _ in phases:
        got = [r for n, s, e in done if n == name for r in rows(path, s, e)]
        if not got:
            print(name, "no frames")
            continue
        line = f"{name:22} seconds={len(got)} fps={sum(r['fps'] for r in got) / len(got):.2f}"
        for f in FIELDS:
            v = sorted(r[f] for r in got if r.get(f, -1) >= 0)
            line += f" {f}={sum(v) / len(v):.1f} ({v[0]:.1f}-{v[-1]:.1f})" if v else f" {f}=none"
        print(line, flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder", nargs="+", help="folders the game may start in")
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--seconds", type=int, default=30)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--settle", type=int, default=45)
    ap.add_argument("--wait", type=int, default=3000)
    ap.add_argument("--second", action="store_true", help="only the launch with DXVK's settings")
    a = ap.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit("stopped"))
    confs = [os.path.join(f, "dxvk.conf") for f in a.folder]
    for c in confs:
        if os.path.exists(c):
            sys.exit(f"{c} exists already")
    os.makedirs(DIR, exist_ok=True)
    for old in glob.glob(f"{DIR}/stats-*") + glob.glob(f"{DIR}/frames-*"):
        os.remove(old)
    set_layer(0)
    known = set()
    if not a.second:
        known.add(launched(known, time.monotonic() + a.wait))
        print("launch 1: without DXVK settings", flush=True)
        run(next(iter(known)), (("gamescope", a.fps, 0), ("follow", 0, a.fps)), a)
    written = []
    try:
        for c in confs:
            with open(c, "x") as f:
                f.write(f"dxgi.maxFrameLatency = 1\ndxgi.maxFrameRate = {a.fps}\n")
            written.append(c)
        print("READY FOR LAUNCH 2", flush=True)
        second = launched(known, time.monotonic() + a.wait)
        print("launch 2: with DXVK settings", flush=True)
        run(second, (("dxvk", 0, 0), ("dxvk + gamescope", a.fps, 0), ("dxvk + follow", 0, a.fps)), a)
    finally:
        for c in written:
            os.remove(c)
        print("dxvk.conf removed", flush=True)


if __name__ == "__main__":
    main()
