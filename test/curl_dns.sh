#!/usr/bin/env bash
# Run with the path to libmpv.so. Keep the silent resolver private to this test.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
echo 'nameserver 127.0.0.9' > "$tmp/resolv.conf"
echo 'hosts: files dns' > "$tmp/nsswitch.conf"
export no_proxy="*" PYTHONPATH="$(dirname "$0")"
unshare -rmn bash -ec '
    ip link set lo up
    mount --bind "$1/resolv.conf" "$(readlink -f /etc/resolv.conf)"
    mount --bind "$1/nsswitch.conf" "$(readlink -f /etc/nsswitch.conf)"
    if test -d /run/nscd; then mount -t tmpfs none /run/nscd; fi
    shift
    exec "$@"
' bash "$tmp" python3 -c '
import contextlib, socket, sys, time
from curl_transport import Origin, Player

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as dns:
    dns.bind(("127.0.0.9", 53))
    dns.settimeout(3)
    # Terminate fresh cores while their resolver threads are still pending.
    # Use distinct names so a late query cannot satisfy the next iteration.
    for attempt in range(10):
        name = f"lookup-{attempt}-silent"
        with contextlib.closing(Player(sys.argv[1])) as player:
            player.command("loadfile", f"http://{name}.example/fixture.wav")
            while name.encode() not in dns.recv(1024):
                pass
            start = time.monotonic()
        assert time.monotonic() - start < 3, attempt

    for mode in ("auto", "http1"):
        player = Player(sys.argv[1], **{"curl-http-mode": mode})
        try:
            player.command("loadfile", f"http://silent-{mode}.example/fixture.wav")
            # A/AAAA queries from the previous lookup can still be queued.
            while f"silent-{mode}".encode() not in dns.recv(1024):
                pass
            start = time.monotonic()
            if mode == "http1":
                # Retiring the isolated pool must leave the worker free
                # to open and seek another stream on the same player.
                player.command("stop")
                while player.lib.mpv_wait_event(player.handle, .1).contents.id != 7:
                    assert time.monotonic() - start < 3
                with Origin(size=1 << 20, latency=.002, per_lane=0) as media:
                    player.play(media.url, loaded=lambda p: p.command("seek", 2, "absolute"), timeout=3)
        finally:
            player.close()
        elapsed = time.monotonic() - start
        assert elapsed < 3, (mode, elapsed)
' "$1"
