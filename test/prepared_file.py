#!/usr/bin/env python3
"""Exercise same-core handoff against two HTTP origins with real range requests.

Run with --libmpv PATH. Use --stress with ASan (preload its runtime into
Python), and --memory separately without sanitizer allocation overhead.
"""

import argparse
import contextlib
import pathlib
import random
import subprocess
import tempfile
import time

from curl_transport import Origin, Player


def until(predicate, description):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.01)
    raise AssertionError(f"timeout waiting for {description}")


class Film(Origin):
    def __init__(self):
        super().__init__(size=16 << 20, latency=0.003, per_lane=16 << 20)
        self.open_connections = set()
        self.events = []
        origin = self

        class Handler(self.server.RequestHandlerClass):
            # Count media connections, excluding curl's intentionally pooled
            # keep-alive sockets. Every response owns its socket here.
            protocol_version = "HTTP/1.0"

            def setup(self):
                super().setup()
                with origin.lock:
                    origin.open_connections.add(self.client_address)
                    origin.events.append(("open", time.monotonic()))

            def finish(self):
                try:
                    super().finish()
                finally:
                    with origin.lock:
                        origin.open_connections.remove(self.client_address)
                        origin.events.append(("close", time.monotonic()))

        self.server.RequestHandlerClass = Handler


def resident():
    status = pathlib.Path("/proc/self/status").read_text()
    return int(status.split("VmRSS:")[1].split()[0]) * 1024


def prepare(player, film, position, *, memory=False):
    player.command("prepare-file", film.url, position)

    def ready():
        state = player.get("prepared-state")
        assert state and not state["failed"], state
        assert state["bytes"] <= 8 * 1024**2, state
        return (memory or state["covered"]) and state["seconds"] >= 4 and state["rate"] > 192000

    until(ready, "four seconds at the target")
    offset = 44 + int(position * 192000)  # RIFF header and 48 kHz stereo s16
    assert any(start <= offset < end for start, end in film.requests), (offset, film.requests)


def tracks(library):
    # The second audio track must already be cached. Selecting it only at
    # handoff used to trigger a refresh seek that discarded the whole range.
    with tempfile.TemporaryDirectory() as work:
        film = pathlib.Path(work) / "tracks.mkv"
        subprocess.run([
            "ffmpeg", "-nostdin", "-loglevel", "error", "-f", "lavfi", "-i",
            "testsrc2=s=480x270:r=25", "-f", "lavfi", "-i", "sine=f=440",
            "-f", "lavfi", "-i", "sine=f=800", "-map", "0", "-map", "1",
            "-map", "2", "-c:v", "libx264", "-preset", "ultrafast", "-threads",
            "2", "-g", "50", "-c:a", "aac", "-t", "18", str(film),
        ], check=True)
        with contextlib.closing(Player(library, **{
            "vid": "auto", "vo": "null", "pause": "yes", "ao-null-untimed": "no",
            "demuxer-max-bytes": "16MiB",
        })) as player:
            player.command("loadfile", film, "replace", -1, "start=4.5,demuxer=lavf")
            until(lambda: player.get("video-params") and player.get("time-pos"), "paused film")
            position = player.get("time-pos")
            player.command("prepare-file", film, 4.2, "aid=2", 0)
            until(lambda: player.get("prepared-state")["covered"], "cached position")
            player.command("commit-prepared")
            until(lambda: str(player.get("aid")) == "2" and player.get("video-params")
                  and player.get("time-pos"), "second track")
            assert player.get("current-demuxer") == "mkv"
            assert abs(player.get("time-pos") - position) < 0.05
            assert player.get("demuxer-cache-state")["debug-low-level-seeks"] == 1
            print("second audio selected, cached seek at the playing clock")


def run(args):
    rng = random.Random(132)
    with Film() as a, Film() as b, contextlib.closing(Player(args.libmpv, **{
        "ao-null-untimed": "no", "demuxer-max-bytes": "12MiB",
        "curl-buffer-size": "8MiB", "curl-max-request-size": "4MiB",
        "curl-read-size": "256KiB", "curl-parallel-requests": 8,
        "cache-pause": "no",
    })) as player:
        player.command("loadfile", a.url)
        until(lambda: (player.get("time-pos") or 0) > 0, "playing")
        until(lambda: player.get("demuxer-cache-idle"), "initial cache full")

        if args.memory:
            baseline = resident()
            prepare(player, b, 20, memory=True)
            until(lambda: player.get("prepared-state")["full"], "prepared cache full")
            state = player.get("prepared-state")
            assert 7 * 1024**2 < state["bytes"] <= 8 * 1024**2, state
            growth = resident() - baseline
            print(f"preparation RSS growth {growth / 1024**2:.2f} MiB")
            assert growth < 16 * 1024**2
            player.command("discard-prepared")
            until(lambda: not b.open_connections, "discard closing the new origin")
            return

        # The demuxer must follow live core settings after promotion.
        player.set("demuxer-max-bytes", "8MiB")
        prepare(player, b, 0)
        player.command("commit-prepared")
        until(lambda: player.get("path") == b.url and player.get("demuxer-cache-idle"), "promoted cache")
        assert player.get("demuxer-cache-state")["fw-bytes"] < 9 << 20
        player.set("demuxer-max-bytes", "12MiB")
        until(lambda: player.get("demuxer-cache-state")["fw-bytes"] > 10 << 20, "larger promoted cache")
        a, b = b, a

        for status in (404, 410):
            b.reject = lambda path, start: (status, None)
            player.command("prepare-file", b.url, 10)
            until(lambda: player.get("prepared-state")["failed"], f"HTTP {status}")
            player.command("discard-prepared")
            assert player.get("path") == a.url
        b.reject = None

        player.command("prepare-file", "/missing/quality-fixture", 10)
        until(lambda: player.get("prepared-state")["failed"], "open failure")
        player.command("discard-prepared")
        assert player.get("path") == a.url
        for i in range(20):
            time.sleep(rng.uniform(0.01, 0.15))
            if rng.choice([True, False]):
                player.command("seek", rng.randint(1, 60), "absolute+exact")
            paused = rng.choice([True, False])
            player.set("pause", "yes" if paused else "no")
            if i % 3 == 0:
                player.command("prepare-file", b.url, 10)
                until(lambda: b.open_connections, "opening discarded origin")
                player.command("discard-prepared")
                until(lambda: not b.open_connections, "closing discarded origin")
                assert player.get("prepared-state") is None
            until(lambda: not player.get("seeking") and
                  (player.get("demuxer-cache-duration") or 0) >= 3, "playing reserve")
            target = player.get("time-pos")
            b.requests.clear()
            prepare(player, b, max(0, target - 0.1))
            target = player.get("time-pos")
            assert player.get("path") == a.url
            player.command("commit-prepared")
            until(lambda: player.get("path") == b.url and
                  abs((player.get("time-pos") or 0) - target) < 0.5, "handoff at target")
            assert player.get("pause") == paused
            assert player.get("demuxer-cache-state")["debug-low-level-seeks"] <= 1
            until(lambda: not a.open_connections, "previous origin closed")
            assert a.events[-1][0] == "close"
            a, b = b, a
        player.command("stop")
        until(lambda: not a.open_connections and not b.open_connections, "last origin closed")
        print("20 changes, all connections closed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--libmpv", required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--stress", action="store_true")
    mode.add_argument("--memory", action="store_true")
    mode.add_argument("--tracks", action="store_true", help="requires ffmpeg with libx264")
    args = parser.parse_args()
    if args.tracks:
        tracks(args.libmpv)
    else:
        run(args)
