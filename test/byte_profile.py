#!/usr/bin/env python3
"""Compare demuxer-byte-profile with where ffprobe finds the packets.

Run: python3 test/byte_profile.py --libmpv /path/to/libmpv.so
Needs ffmpeg and ffprobe, and exits with 77 without them.
"""

import argparse
import bisect
import json
import shutil
import subprocess
import sys
import tempfile
import time
from ctypes import POINTER, Structure, c_char_p, c_int, c_uint64, c_void_p, cast
from pathlib import Path

from curl_transport import Player

PROPERTY = "demuxer-byte-profile"
SECONDS = 60
KEYFRAME_SECONDS = 1.0


class EventProperty(Structure):
    _fields_ = [("name", c_char_p), ("format", c_int), ("data", c_void_p)]


def generate(path, *options):
    # Ten seconds of noise in the middle of a simple picture: a heavy scene.
    video = f"testsrc2=s=320x180:r=24:d={SECONDS},noise=alls=80:allf=t:enable='between(t,30,40)'"
    subprocess.run(
        ["ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi", "-i", video,
         "-f", "lavfi", "-i", f"sine=d={SECONDS}", "-c:v", "mpeg4", "-q:v", "6", "-bf", "0",
         "-g", str(int(24 * KEYFRAME_SECONDS)), "-c:a", "ac3", "-shortest", *options, str(path)],
        check=True, timeout=120)


def packets(path):
    """Time and position of each video packet in the file; the first is at 0."""
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries",
         "packet=dts_time,pos", "-of", "json", str(path)],
        check=True, timeout=120, capture_output=True).stdout
    found = [(float(p["dts_time"]), int(p["pos"])) for p in json.loads(out)["packets"]]
    return [(t - found[0][0], pos) for t, pos in found]


def between(points, x):
    """The value at x on the line through the points."""
    n = min(max(bisect.bisect_right(points, (x, float("inf"))), 1), len(points) - 1)
    (x0, y0), (x1, y1) = points[n - 1], points[n]
    return y0 + (y1 - y0) * (x - x0) / (x1 - x0)


def wait(player, done, failure):
    deadline = time.monotonic() + 20
    while not done():
        assert time.monotonic() < deadline, failure
        event = player.lib.mpv_wait_event(player.handle, 0.1).contents
        if event.id == 8:
            player.loaded = True
        elif event.id == 22:
            # Without a value the format is 0.
            player.announced = cast(event.data, POINTER(EventProperty)).contents.format == 6


def load(player, path):
    player.loaded = player.announced = False
    player.command("loadfile", path)
    wait(player, lambda: player.loaded, f"{path.name} did not load")


def profile(player):
    points = player.get(PROPERTY)
    return points and [(p["time"], p["pos"]) for p in points]


def check(player, path):
    name = path.name
    wait(player, lambda: player.announced, f"{name}: no profile was announced")
    points = profile(player)
    truth = packets(path)
    assert 30 <= len(points) <= 512, f"{name}: {len(points)} points"
    assert points == sorted(points) and len(set(points)) == len(points), f"{name}: not in order"
    when = [(pos, t) for t, pos in truth]
    worst = max(abs(between(when, between(points, t)) - t) for t, _ in truth)
    assert worst <= KEYFRAME_SECONDS + 0.05, f"{name}: off by {worst:.2f} s of film"
    # Without the heavy scene a straight line would pass as well.
    line = [truth[0], truth[-1]]
    assert max(abs(between(when, between(line, t)) - t) for t, _ in truth) > 5 * KEYFRAME_SECONDS
    print(f"{name}: {len(points)} points, off by {worst:.2f} s of film at most")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--libmpv", required=True)
    args = parser.parse_args()
    if not shutil.which("ffmpeg") or not shutil.which("ffprobe"):
        print("SKIP: ffmpeg and ffprobe are needed")
        return 77
    # Selecting an audio track without a video track seeks.
    player = Player(args.libmpv, pause="yes", vid="auto", vo="null")
    player.lib.mpv_observe_property.argtypes = [c_void_p, c_uint64, c_char_p, c_int]
    player.lib.mpv_observe_property(player.handle, 0, PROPERTY.encode(), 6)
    try:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, options in {
                "plain.mp4": (),
                "faststart.mov": ("-movflags", "+faststart"),
                "plain.avi": (),
                # All fragments are looked up on opening,
                "fragments.mp4": ("-movflags", "+frag_keyframe+delay_moov"),
                "cues-first.mkv": ("-cues_to_front", "1"),
                "starts-late.mkv": ("-cues_to_front", "1", "-output_ts_offset", "20"),
            }.items():
                generate(root / name, *options)
                load(player, root / name)
                check(player, root / name)

            for name, options in {
                "no-index.ts": (),
                # unless a segment index says where they are.
                "segments.mp4": ("-movflags", "+frag_keyframe+delay_moov+global_sidx"),
            }.items():
                generate(root / name, *options)
                load(player, root / name)
                assert profile(player) is None, f"{name}: has no index to go by"
                print(f"{name}: none")

            # Cues at the end of the file wait for the first seek.
            name = "cues-last.mkv"
            generate(root / name)
            load(player, root / name)
            assert profile(player) is None, f"{name}: nothing has read the cues yet"
            player.command("seek", 45, "absolute")
            check(player, root / name)

            # Half a download ends before its cues. What was read is no index.
            whole = (root / name).read_bytes()
            name = "cut-short.mkv"
            (root / name).write_bytes(whole[:len(whole) // 2])
            load(player, root / name)
            for position in 20, 25:
                player.command("seek", position, "absolute")
                wait(player, lambda: abs((player.get("time-pos") or 0) - position) < 1,
                     f"{name}: no seek to {position}")
            assert profile(player) is None, f"{name}: has no index to go by"
            print(f"{name}: none")
    finally:
        player.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
