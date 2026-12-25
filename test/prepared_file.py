#!/usr/bin/env python3
"""Exercise same-core handoff against two HTTP origins with real range requests.

Run with --libmpv PATH. Use --stress with ASan (preload its runtime into
Python), and --memory separately without sanitizer allocation overhead.
"""

import argparse
import contextlib
import pathlib
import random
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
        self.connections = set()
        self.events = []
        origin = self

        class Handler(self.server.RequestHandlerClass):
            # Count media connections, excluding curl's intentionally pooled
            # keep-alive sockets. Every response owns its socket here.
            protocol_version = "HTTP/1.0"

            def setup(self):
                super().setup()
                with origin.lock:
                    origin.connections.add(self.client_address)
                    origin.events.append(("open", time.monotonic()))

            def finish(self):
                try:
                    super().finish()
                finally:
                    with origin.lock:
                        origin.connections.remove(self.client_address)
                        origin.events.append(("close", time.monotonic()))

        self.server.RequestHandlerClass = Handler


def resident():
    status = pathlib.Path("/proc/self/status").read_text()
    return int(status.split("VmRSS:")[1].split()[0]) * 1024


def prepare(player, film, position):
    player.command("prepare-file", film.url, position)

    def ready():
        state = player.get("prepared-state")
        assert state and not state["failed"], state
        assert state["bytes"] <= 8 * 1024**2, state
        return state["seconds"] >= 4 and state["rate"] > 1

    until(ready, "four seconds at the target")
    offset = 44 + position * 192000  # RIFF header and 48 kHz stereo s16
    assert any(start <= offset < end for start, end in film.requests), (offset, film.requests)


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
            prepare(player, b, 20)
            until(lambda: player.get("prepared-state")["full"], "prepared cache full")
            state = player.get("prepared-state")
            assert 7 * 1024**2 < state["bytes"] <= 8 * 1024**2, state
            growth = resident() - baseline
            print(f"preparation RSS growth {growth / 1024**2:.2f} MiB")
            assert growth < 16 * 1024**2
            player.command("discard-prepared")
            until(lambda: not b.connections, "discard closing the new origin")
            return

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
                until(lambda: b.connections, "opening discarded origin")
                player.command("discard-prepared")
                until(lambda: not b.connections, "closing discarded origin")
                assert player.get("prepared-state") is None
            target = rng.randint(15, 65)
            b.requests.clear()
            prepare(player, b, target)
            assert player.get("path") == a.url
            player.command("commit-prepared")
            until(lambda: player.get("path") == b.url and
                  abs((player.get("time-pos") or 0) - target) < 0.5, "handoff at target")
            assert player.get("pause") == paused
            until(lambda: not a.connections, "previous origin closed")
            assert a.events[-1][0] == "close"
            a, b = b, a
        player.command("stop")
        until(lambda: not a.connections and not b.connections, "last origin closed")
        print("20 changes, all connections closed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--libmpv", required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--stress", action="store_true")
    mode.add_argument("--memory", action="store_true")
    run(parser.parse_args())
