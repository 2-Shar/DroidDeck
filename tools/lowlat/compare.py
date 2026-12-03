#!/usr/bin/env python3
"""Alternates gamescope's frame limiter and the low latency layer in a running game and compares the layer's numbers."""
import argparse, glob, json, os, re, subprocess, sys, time

DIR = "/tmp/droiddeck-lowlat"
ATOM = "GAMESCOPE_FPS_LIMIT"


class Ended(Exception):
    pass


def guest(command):
    for _ in range(3):
        out = subprocess.run(["droiddeckctl", "guest", "--", "sh", "-c", command], capture_output=True, text=True, timeout=30).stdout
        answer = json.loads(out[out.index("{"):])
        if "stdout" in answer:
            return answer["stdout"]["text"]
        error = answer.get("error", {})
        if error.get("code") == "NO_ACTIVE_SESSION":
            break
        time.sleep(1)
    raise Ended(f"guest command failed: {error}")


def gamescope_limit():
    m = re.search(r"= (\d+)", guest(f"DISPLAY=:0 xprop -root {ATOM}"))
    return int(m.group(1)) if m else 0


def set_gamescope(fps):
    guest(f"DISPLAY=:0 xprop -root -f {ATOM} 32c -set {ATOM} {fps}")
    if gamescope_limit() != fps:
        raise Ended(f"could not set gamescope's limit to {fps}")


def set_layer(fps, follow=0):
    with open(f"{DIR}/control.new", "w") as f:
        f.write(f"fps={fps} frames=1 follow={follow}\n")
    os.rename(f"{DIR}/control.new", f"{DIR}/control")


def rows(path, start, end):
    for line in open(path):
        row = {k: float(v) for k, v in re.findall(r"(\w+)=(-?[\d.]+)", line)}
        if start <= row.get("t", 0) <= end:
            yield row


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--seconds", type=int, default=30)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--settle", type=int, default=45, help="seconds from the game's first frame to the first phase")
    ap.add_argument("--wait", type=int, default=2400)
    a = ap.parse_args()
    os.makedirs(DIR, exist_ok=True)
    for old in glob.glob(f"{DIR}/stats-*") + glob.glob(f"{DIR}/frames-*"):
        os.remove(old)
    set_layer(0)
    give_up = time.monotonic() + a.wait
    # A game still running with an older build of the layer writes lines without "slipped".
    while not any("slipped=" in open(p).read() for p in glob.glob(f"{DIR}/stats-*")):
        if time.monotonic() > give_up:
            sys.exit("no game loaded the layer")
        time.sleep(2)
    print("layer loaded", flush=True)
    time.sleep(a.settle)
    try:
        before = gamescope_limit()
    except Ended as e:
        sys.exit(f"the session ended before the first phase: {e}")
    phases = []
    try:
        for _ in range(a.rounds):
            for name, scope, layer, follow in (("gamescope", a.fps, 0, 0), ("timer", 0, a.fps, 0), ("follow", 0, a.fps, 1)):
                set_layer(layer, follow)
                set_gamescope(scope)
                start = time.monotonic()
                time.sleep(a.seconds)
                phases.append((name, start + 4, time.monotonic()))
                print(name, "done", flush=True)
    except Ended as e:
        print(f"stopped early: {e}")
    finally:
        set_layer(0)
        try:
            set_gamescope(before)
        except Ended as e:
            print(f"gamescope's limit was not put back to {before}: {e}")
    path = max((p for p in glob.glob(f"{DIR}/stats-*") if "slipped=" in open(p).read()), key=os.path.getsize)
    print(f"{path}, cap {a.fps}, gamescope's limit was {before}")
    for name in ("gamescope", "timer", "follow"):
        got = [r for n, s, e in phases if n == name for r in rows(path, s, e)]
        if not got:
            print(name, "no frames")
            continue
        def mean(k, ok=lambda v: v >= 0):
            v = [r[k] for r in got if ok(r[k])]
            return f"{sum(v) / len(v):.2f}" if v else "none"
        print(f"{name:13} seconds={len(got)} fps={mean('fps')} worst_interval={max(r['interval_max'] for r in got):.1f} "
              f"typical_worst={sorted(r['interval_max'] for r in got)[len(got) // 2]:.1f} acquire={mean('acquire')} "
              f"gpu_wait={mean('gpu_wait')} slept={mean('slept')} present_to_shown={mean('present_to_shown')} "
              f"lowest={min(shown):.1f} highest={max(shown):.1f}" if (shown := [r['present_to_shown'] for r in got if r['present_to_shown'] >= 0]) else f"{name} no shown times")


if __name__ == "__main__":
    main()
