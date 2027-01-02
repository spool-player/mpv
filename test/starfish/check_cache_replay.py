"""Exercise a mid-GOP stall with the clocked, finite Starfish SDK double.

Use a seekable H.264 Matroska film with an eight-second GOP, about 6 Mbit/s
and at least 32 MiB. The first 3 MiB must play for several seconds. Enable
the double's clock, finite queues, carry_debt, require_keyframe and preroll.
"""

import argparse
import contextlib
import re
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from curl_transport import Origin, Player


class StalledFilm:
    def __init__(self, film):
        self.data = film.read_bytes()
        self.resume = threading.Event()

    def __len__(self):
        return len(self.data)

    def __getitem__(self, piece):
        if piece.start <= 3 << 20 < piece.stop:
            self.resume.wait(15)
        return self.data[piece]


def wait_for(log, pattern):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        match = re.search(pattern, log.read_text(errors="replace"), re.S)
        if match:
            return float(match[1])
        time.sleep(.03)
    raise AssertionError(f"Missing {pattern}")


def check(libmpv, film, log, split_ao):
    options = {
        "vid": "auto", "vo": "starfish", "vo-starfish-window-id": "window",
        "vd": "starfish", "cache": "yes", "cache-pause": "yes", "cache-pause-initial": "no",
        "cache-pause-wait": "1", "demuxer-max-bytes": "24MiB", "demuxer-max-back-bytes": "0",
        "demuxer-readahead-secs": "60", "ao": "starfish", "audio-format": "s16",
        "vo-starfish-audio-hint": "yes", "audio-samplerate": "192000", "ao-starfish-feed-ahead": "0.4",
        "curl-parallel-requests": "1", "curl-max-request-size": "0", "curl-buffer-size": "4MiB",
        "curl-read-size": "128KiB", "log-file": str(log), "msg-level": "all=v", "http-proxy": "",
    }
    if split_ao:
        # Ask for a keyframe before the file starts. This makes replay miss
        # without modifying the demuxer or taking the network away again.
        options.update({"ao": split_ao, "ao-null-untimed": "no", "audio-delay": "0.097",
                        "vo-starfish-audio-hint": "no", "initial-audio-sync": "no",
                        "audio-buffer": "0.05", "hr-seek-demuxer-offset": "10"})
    with Origin(size=0, latency=0, per_lane=0, etag='"film"', nagle=False) as origin, \
            contextlib.closing(Player(libmpv, **options)) as player:
        origin.payload = StalledFilm(film)
        player.configure(1, max_requests=1, http_mode=2, direct_file=True, delivery_bitrate=6200000.)
        player.command("loadfile", origin.url.replace(".wav", ".mkv"))
        try:
            held = wait_for(log, r"Starfish cache hold at ([0-9.]+)")
            before = len(origin.requests) + len(origin.heads)
            time.sleep(.35)
        finally:
            origin.payload.resume.set()
        if split_ao:
            diff = wait_for(log, r"Starfish cache resume in place .*?Starfish cache audio release .*?diff=([-.0-9]+)")
            print(f"Audio minus picture after missing anchor {diff * 1000:.2f} ms")
            assert abs(diff) <= .040, diff
            assert len(origin.requests) + len(origin.heads) == before, origin.requests
            return
        moved = wait_for(log, r"Starfish cache replay all .*?Starfish first picture advance pts=([0-9.]+)")
        assert held < moved <= held + .1, (held, moved)
        # With no back allowance the replay packets share the 24 MiB
        # forward limit. Allow for the final packet crossing the limit.
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            total = player.get("demuxer-cache-state")["total-bytes"]
            if total >= 24 << 20:
                break
            time.sleep(.05)
        time.sleep(.2)
        total = player.get("demuxer-cache-state")["total-bytes"]
        extra = len(origin.requests) + len(origin.heads) - before
        print(f"Held {held}, advanced {moved}, extra requests {extra}, cached bytes {total}")
        assert extra == 0, origin.requests
        assert 24 << 20 <= total < 25 << 20, total


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libmpv", required=True)
    parser.add_argument("--split-ao", help="Test a missing anchor with a separate, clocked audio output")
    parser.add_argument("film", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        check(args.libmpv, args.film, Path(directory) / "player.log", args.split_ao)
