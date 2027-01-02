#!/usr/bin/env python3
"""Exercise the installed libmpv HTTP transport; no network access or display.

Run: python3 test/curl_transport.py --libmpv /path/to/libmpv.so
Add --benchmark for latency/per-lane/shared-cap/serialized-origin measurements.
The fixture is the real HTTP boundary. It does not mock scheduling or metrics.
"""

import argparse
import array
import base64
import contextlib
import ctypes
import gzip
import hashlib
import http.server
import itertools
import json
import math
import os
import pathlib
import platform
import random
import re
import shutil
import signal
import socket
import ssl
import statistics
import struct
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
import unittest
from unittest.mock import patch
import urllib.parse
from typing import Any


SOCKET_PROBES = sys.platform.startswith("linux") or sys.platform in ("darwin", "win32")


class Node(ctypes.Structure):
    pass


class NodeList(ctypes.Structure):
    _fields_ = [("num", ctypes.c_int), ("values", ctypes.POINTER(Node)),
                ("keys", ctypes.POINTER(ctypes.c_char_p))]


class NodeValue(ctypes.Union):
    _fields_ = [("string", ctypes.c_char_p), ("flag", ctypes.c_int),
                ("int64", ctypes.c_int64), ("double", ctypes.c_double),
                ("list", ctypes.POINTER(NodeList)), ("pointer", ctypes.c_void_p)]


Node._fields_ = [("u", NodeValue), ("format", ctypes.c_int)]


class Event(ctypes.Structure):
    _fields_ = [("id", ctypes.c_int), ("error", ctypes.c_int),
                ("userdata", ctypes.c_uint64), ("data", ctypes.c_void_p)]


class EndFile(ctypes.Structure):
    _fields_ = [("reason", ctypes.c_int), ("error", ctypes.c_int)]


def decode(node):
    if node.format == 1:
        return node.u.string.decode()
    if node.format == 3:
        return bool(node.u.flag)
    if node.format == 4:
        return node.u.int64
    if node.format == 5:
        return node.u.double
    if node.format in (7, 8):
        values = node.u.list.contents
        result = [decode(values.values[i]) for i in range(values.num)]
        return (
            dict(zip((values.keys[i].decode() for i in range(values.num)), result))
            if node.format == 8
            else result
        )
    return None


def encode(value, keep):
    node = Node()
    if isinstance(value, str):
        encoded = value.encode()
        keep.append(encoded)
        node.format, node.u.string = 1, encoded
    elif isinstance(value, bool):
        node.format, node.u.flag = 3, value
    elif isinstance(value, int):
        node.format, node.u.int64 = 4, value
    elif isinstance(value, float):
        node.format, node.u.double = 5, value
    elif isinstance(value, list):
        values = (Node * len(value))(*(encode(v, keep) for v in value))
        entries = NodeList(len(value), values, None)
        keep.extend((values, entries))
        node.format, node.u.list = 7, ctypes.pointer(entries)
    elif isinstance(value, dict):
        values = (Node * len(value))(*(encode(v, keep) for v in value.values()))
        keys = (ctypes.c_char_p * len(value))(*(k.encode() for k in value))
        entries = NodeList(len(value), values, keys)
        keep.extend((values, keys, entries))
        node.format, node.u.list = 8, ctypes.pointer(entries)
    else:
        raise TypeError(value)
    return node


class Player:
    folders = []

    def __init__(self, library, **options):
        self.initial_requests = int(options.pop("initial_requests", 0))
        self.delivery_bitrate = float(options.pop("delivery_bitrate", 0))
        self.prior_ttfb_ms = float(options.pop("prior_ttfb_ms", 0))
        self.maximum_requests = int(options.get("curl-parallel-requests", 4))
        if sys.platform == "win32" and not self.folders:
            # Python does not look along PATH for what the library itself needs.
            for folder in os.environ["PATH"].split(os.pathsep):
                if os.path.isdir(folder):
                    self.folders.append(os.add_dll_directory(os.path.abspath(folder)))
        self.lib = ctypes.CDLL(library)
        self.lib.mpv_create.restype = ctypes.c_void_p
        signatures = {
            "mpv_set_option_string": (
                [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p],
                ctypes.c_int,
            ),
            "mpv_initialize": ([ctypes.c_void_p], ctypes.c_int),
            "mpv_command": ([ctypes.c_void_p, ctypes.POINTER(ctypes.c_char_p)], ctypes.c_int),
            "mpv_command_node_async": (
                [ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(Node)], ctypes.c_int,
            ),
            "mpv_get_property": (
                [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p],
                ctypes.c_int,
            ),
            "mpv_set_property": (
                [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p],
                ctypes.c_int,
            ),
            "mpv_set_property_string": (
                [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p],
                ctypes.c_int,
            ),
            "mpv_free_node_contents": ([ctypes.POINTER(Node)], None),
            "mpv_wait_event": ([ctypes.c_void_p, ctypes.c_double], ctypes.POINTER(Event)),
            "mpv_terminate_destroy": ([ctypes.c_void_p], None),
        }
        for name, (args, result) in signatures.items():
            fn = getattr(self.lib, name)
            fn.argtypes, fn.restype = args, result
        self.handle = self.lib.mpv_create()
        if not self.handle:
            raise RuntimeError("mpv_create failed")
        defaults = {"config": "no", "terminal": "no", "vid": "no", "ao": "null",
                    "ytdl": "no",
                    "ao-null-untimed": "yes", "idle": "yes", "cache": "yes",
                    "demuxer-max-bytes": "64KiB", "demuxer-readahead-secs": "0.1",
                    "curl-enabled": "yes", "curl-max-request-size": "256KiB",
                    "curl-buffer-size": "8MiB", "curl-parallel-requests": "4"}
        defaults.update(options)
        try:
            for key, value in defaults.items():
                result = self.lib.mpv_set_option_string(self.handle, key.encode(), str(value).encode())
                # Refused loads must not launch an external downloader. Builds
                # without Lua have no ytdl option (MPV_ERROR_OPTION_NOT_FOUND).
                if key == "ytdl" and result == -5:
                    continue
                self.check(result, key)
            self.check(self.lib.mpv_initialize(self.handle), "initialize")
        except BaseException:
            self.close()
            raise

    @staticmethod
    def check(result, operation):
        if result < 0:
            raise RuntimeError(f"{operation}: libmpv error {result}")

    def close(self):
        if self.handle:
            self.lib.mpv_terminate_destroy(self.handle)
            self.handle = None

    def command(self, *args):
        encoded = (ctypes.c_char_p * (len(args) + 1))(*(str(arg).encode() for arg in args), None)
        self.check(self.lib.mpv_command(self.handle, encoded), args[0])

    def command_async(self, ident, *args):
        keep: list[object] = []
        self.check(self.lib.mpv_command_node_async(
            self.handle, ident, ctypes.byref(encode(list(args), keep))), args[0])

    def reply(self, ident, timeout=10):
        """The error (0: none) and the result of the command sent as ident."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            event = self.lib.mpv_wait_event(self.handle, 0.025).contents
            if event.id == 5 and event.userdata == ident:
                return event.error, decode(ctypes.cast(event.data, ctypes.POINTER(Node)).contents)
        raise AssertionError(f"no reply to command {ident}")

    def readings(self):
        """The newest connection of curl-link-readings, or None before there is one."""
        links = (self.get("curl-link-readings") or {}).get("connections")
        return max(links, key=lambda link: link["socket-generation"]) if links else None

    def wait_for_connection(self, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.lib.mpv_wait_event(self.handle, 0.01)
            # Opening a file reads its header on a connection of its own.
            link = self.readings() if self.get("time-pos") else None
            # Windows counts no segments.
            last = link["readings"][-1] if link else {}
            if link and "path" in link and last.get("segments", last.get("bytes", 0)) > 0 and \
                    last["idle-reason"] != "closed":
                return link["socket-generation"]
        raise AssertionError("no connection carried anything")

    def probe(self, connection, within):
        """The first probe that may go out within so many seconds, or None."""
        deadline = time.monotonic() + within
        while time.monotonic() < deadline:
            self.command_async(100, "curl-link-probe", connection)
            error, probe = self.reply(100)
            if error == 0:
                return probe
            time.sleep(.05)
        return None

    def get(self, name):
        node = Node()
        if self.lib.mpv_get_property(self.handle, name.encode(), 6, ctypes.byref(node)) < 0:
            return None
        try:
            return decode(node)
        finally:
            self.lib.mpv_free_node_contents(ctypes.byref(node))

    def set(self, name, value):
        self.check(
            self.lib.mpv_set_property_string(self.handle, name.encode(), str(value).encode()), name,
        )

    def transport_control(self, values):
        # Returns libmpv's result: tests assert rejections as well as success.
        keep: list[object] = []
        node = encode(values, keep)
        return self.lib.mpv_set_property(
            self.handle, b"curl-transport-control", 6, ctypes.byref(node),
        )

    def configure(self, epoch, **facts):
        self.check(
            self.transport_control(
                {
                    "format": 2,
                    "op": 0,
                    "playback-epoch": epoch,
                    **{key.replace("_", "-"): value for key, value in facts.items()},
                },
            ),
            "configure",
        )

    def play(self, url, loaded=None, timeout=90, file_options="", progress=None, until=None):
        if self.initial_requests or self.delivery_bitrate:
            current = self.get("curl-transport-metrics") or {}
            epoch = current.get("playback-epoch", 0) + 1
            parts = urllib.parse.urlsplit(url)
            authority = f"{parts.scheme}://{parts.hostname}:{parts.port}"
            priors = []
            if self.initial_requests:
                priors.append({"requests": self.initial_requests, "http-version": 0,
                    "range-bytes": 0,
                    "ordered-bytes-per-second": 1 << 20, "ttfb-ms": self.prior_ttfb_ms,
                    "updated-at-ms": int(time.time() * 1000), "source": 1, "samples": 1})
            self.configure(epoch, max_requests=self.maximum_requests,
                primary_origin=authority, delivery_bitrate=self.delivery_bitrate,
                transport_samples=priors)
        started = time.monotonic()
        if file_options:
            self.command("loadfile", url, "replace", "-1", file_options)
        else:
            self.command("loadfile", url)
        samples = []
        positions = []
        first_progress = None
        was_loaded = False
        while time.monotonic() - started < timeout:
            event = self.lib.mpv_wait_event(self.handle, 0.025).contents
            metrics = self.get("curl-transport-metrics")
            if metrics:
                samples.append((time.monotonic() - started, metrics))
            if event.id == 8:
                was_loaded = True
                if loaded:
                    loaded(self)
            if until and metrics and until(metrics):
                return {"metrics": metrics}
            position = self.get("time-pos")
            if position is not None:
                positions.append((time.monotonic(), position))
                if progress:
                    progress(self, position)
            if first_progress is None and position is not None and position > 0:
                first_progress = time.monotonic() - started
            if event.id == 7:
                end = ctypes.cast(event.data, ctypes.POINTER(EndFile)).contents
                if not was_loaded:
                    raise AssertionError(f"transport failed before file-loaded: error={end.error}")
                if end.reason != 0:
                    raise AssertionError(
                        f"playback did not reach EOF: reason={end.reason}, error={end.error}",
                    )
                return {"seconds": time.monotonic() - started, "started": started,
                        "first-progress-seconds": first_progress,
                        "samples": samples, "positions": positions,
                        "metrics": self.get("curl-transport-metrics")}
        state = {name: self.get(name) for name in
                 ("time-pos", "paused-for-cache", "core-idle", "eof-reached", "demuxer-cache-state")}
        raise AssertionError(f"transport did not reach EOF: {state}, "
                             f"metrics {samples[-1:]}, ten seconds before "
                             f"{[s for s in samples if s[0] < samples[-1][0] - 10][-1:] if samples else []}")


# Eight channels of 192 kHz 32-bit PCM: about 49 Mbit/s, so the observed
# demand matches the 48 Mbit/s these deficit tests declare.
HEAVY_WAV = (8, 192000, 32)


class Origin:
    def __init__(self, size=8 << 20, latency=0.04, per_lane=2 << 20,
                 shared=0, serialized=False, reorder=False, fault=None,
                 cap=0, unknown_size=False, contention=False, etag=None,
                 changed=False, pause=None, fault_after=1, fault_start=None, tls=None,
                 wav=(2, 48000, 16), handshake_delay=0, head_delay=0, nagle=True,
                 connection_limit=0, excess=503):
        # A frame counter, never periodic: a duplicated, dropped or reordered
        # range of any alignment changes the PCM, not only its length.
        frames = array.array("I", range(size // 4))
        if sys.byteorder != "little":
            frames.byteswap()
        pcm = frames.tobytes()
        self.pcm = pcm
        self.payload = (
            b"RIFF"
            + struct.pack("<I", len(pcm) + 36)
            + b"WAVEfmt "
            + struct.pack(
                "<IHHIIHH",
                16,
                1,
                wav[0],
                wav[1],
                wav[0] * wav[1] * wav[2] // 8,
                wav[0] * wav[2] // 8,
                wav[2],
            )
            + b"data"
            + struct.pack("<I", len(pcm))
            + pcm
        )
        self.latency, self.per_lane, self.shared = latency, per_lane, shared
        self.serialized, self.reorder, self.fault = serialized, reorder, fault
        self.cap, self.unknown_size = cap, unknown_size
        self.contention = contention
        # etag: strong validator to send; changed: the file is replaced after
        # the injected fault; pause: (offset, seconds) to go quiet mid-body.
        self.etag, self.changed, self.pause = etag, changed, pause
        self.fault_after = fault_after  # first request start eligible for the fault
        self.fault_start = fault_start  # or only a request starting exactly here
        self.handshake_delay = handshake_delay  # seconds a TLS connection waits to be accepted
        self.head_delay = head_delay  # seconds before a HEAD is answered; math.inf: never
        self.head_status = 200
        self.replaced = False
        self.resumed: list[bool] = []  # per TLS request: did the handshake resume a session
        self.peers: list[tuple[str, int]] = []  # per GET: the client end of its connection
        self.heads: list[tuple[str, int]] = []  # the same, per HEAD
        self.authorizations: list[tuple[str, str | None]] = []  # per request: method, credentials
        self.cookie_seen = False
        self.redirects: dict[str, str] = {}  # request path: the Location a GET of it answers
        self.redirect_status = 302
        self.redirect_ranges = None
        self.referrers = []
        self.tokens: list[tuple[str, str | None]] = []  # per GET: redirect or media, X-Fixture-Token
        self.fault_range = None
        self.last_modified = None
        self.range_response = None  # optional reply for a particular range
        self.slow_peers = set()
        self.pause_started = threading.Event()
        self.pause_window = None
        self.connections = 0
        self.sockets = set()
        self.active = 0
        self.reject = None  # under lock, (path, offset) -> (HTTP status, Retry-After) or None
                            # a status of 0 never answers
        self.before_body = None
        self.silent = None  # hold selected connections open without a reply
        self.single_use = False  # close each connection after its reply
        self.lock = threading.Lock()
        self.admitted = set()
        self.open_connections = 0
        self.admission = threading.Condition(self.lock)
        self.excess_connections = 0
        self.limited = threading.Event()
        self.disk = threading.Lock()
        self.next_shared = 0
        self.allow_headers = None
        self.playlists = {}
        self.requests: list[tuple[int, int]] = []
        self.if_ranges: list[str | None] = []
        self.faulted = False
        origin = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            disable_nagle_algorithm = not nagle

            def setup(self):
                with origin.lock:
                    origin.connections += 1
                    origin.sockets.add(self.request)
                    if connection_limit:
                        origin.open_connections += 1
                if origin.handshake_delay:
                    time.sleep(origin.handshake_delay)
                    self.request.do_handshake()
                super().setup()

            def handle(self):
                try:
                    super().handle()
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    with origin.lock:
                        origin.sockets.discard(self.request)
                    if connection_limit:
                        with origin.admission:
                            origin.admitted.discard(self)
                            origin.open_connections -= 1
                            origin.admission.notify_all()

            def log_message(self, *_args):
                pass

            def do_HEAD(self):
                with origin.lock:
                    origin.heads.append(self.client_address)
                    origin.authorizations.append(("HEAD", self.headers.get("Authorization")))
                if origin.head_delay == math.inf:
                    # The handler leaves when the client gives the connection up.
                    self.close_connection = True
                    with contextlib.suppress(OSError):
                        while self.connection.recv(65536):
                            pass
                    return
                time.sleep(origin.head_delay)
                self.send_response(origin.head_status)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def do_GET(self):
                # The server counts live sockets, even between GETs. A
                # queued socket waits for one to close before it can serve.
                if connection_limit:
                    with origin.admission:
                        if self not in origin.admitted and len(origin.admitted) >= connection_limit:
                            origin.excess_connections += 1
                            origin.limited.set()
                            if excess:
                                self.close_connection = True
                                if excess > 0:
                                    self.send_error(excess)
                                return
                            if not origin.admission.wait_for(
                                    lambda: len(origin.admitted) < connection_limit, timeout=10):
                                self.close_connection = True
                                return
                        origin.admitted.add(self)
                location = origin.redirects.get(self.path)
                with origin.lock:
                    origin.authorizations.append(("GET", self.headers.get("Authorization")))
                    origin.cookie_seen |= bool(self.headers.get("Cookie"))
                    if origin.requests and origin.redirect_ranges:
                        location = origin.redirect_ranges
                    origin.referrers.append(self.headers.get("Referer"))
                    origin.tokens.append(
                        ("redirect" if location else "media", self.headers.get("X-Fixture-Token")))
                if location:
                    self.send_response(origin.redirect_status)
                    self.send_header("Location", location)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                if origin.allow_headers and not origin.allow_headers(self.path, self.headers):
                    self.send_response(403)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                if self.path in origin.playlists:
                    data = origin.playlists[self.path]
                    self.send_response(200)
                    self.send_header("Content-Type", "application/vnd.apple.mpegurl")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
                start = int(match[1]) if match else 0
                end = min(
                    int(match[2]) + 1 if match and match[2] else len(origin.payload),
                    len(origin.payload),
                )
                if start >= end:
                    self.send_response(416)
                    total = "*" if origin.unknown_size else len(origin.payload)
                    self.send_header("Content-Range", f"bytes */{total}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                if origin.cap and match:
                    end = min(end, start + origin.cap)
                with origin.lock:
                    rejection = origin.reject and origin.reject(self.path, start)
                    if rejection and rejection[0]:
                        status, delay = rejection
                        self.send_response(status)
                        if delay is not None:
                            self.send_header("Retry-After", str(delay))
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    origin.peers.append(self.client_address)
                    if origin.tls:
                        origin.resumed.append(self.connection.session_reused)
                    inject = bool(
                        origin.fault
                        and not origin.faulted
                        and start >= origin.fault_after
                        and origin.fault_start in (None, start),
                    )
                    origin.faulted |= inject
                    if inject:
                        origin.fault_range = (start, end)
                        if origin.fault == "slow-peer":
                            origin.slow_peers.add(self.client_address)
                    payload, etag = origin.representation()
                    origin.requests.append((start, end))
                    origin.if_ranges.append(self.headers.get("If-Range"))
                    origin.active += 1
                guard = origin.disk if origin.serialized else contextlib.nullcontext()
                try:
                    if rejection or (origin.silent and origin.silent(self, start)):
                        self.close_connection = True
                        while self.connection.recv(65536):
                            pass
                        return
                    with guard:
                        time.sleep(origin.latency + (0.1 if origin.reorder and start == 0 else 0))
                        if inject and origin.fault == "late-headers":
                            time.sleep(1.9)
                        if inject and origin.fault == "unavailable":
                            # A transient error document has no media validator.
                            self.send_response(503)
                            self.send_header("Content-Length", "0")
                            self.end_headers()
                            return
                        if origin.range_response and origin.range_response(self, start, end):
                            return
                        # The whole range is sent chunked, then the connection
                        # drops before the terminating chunk; or a chunked reply
                        # carries on past the end of its Content-Range.
                        unterminated = inject and origin.fault == "unterminated"
                        overlong = inject and origin.fault == "overlong"
                        self.send_response(206 if match else 200)
                        self.send_header("Accept-Ranges", "bytes")
                        if origin.single_use:
                            self.send_header("Connection", "close")
                        self.send_header("Content-Type", "audio/wav")
                        if unterminated or overlong:
                            self.send_header("Transfer-Encoding", "chunked")
                        else:
                            self.send_header("Content-Length", str(end - start))
                        if etag:
                            self.send_header("ETag", etag)
                        if origin.last_modified:
                            self.send_header("Last-Modified", origin.last_modified)
                        if match:
                            first = start + 1 if inject and origin.fault == "range" else start
                            total = "*" if origin.unknown_size else len(origin.payload)
                            self.send_header("Content-Range", f"bytes {first}-{end - 1}/{total}")
                        self.end_headers()
                        if origin.before_body:
                            origin.before_body(start)
                        cut = inject and origin.fault in ("truncate", "stall")
                        stop = start + (end - start) // 2 if cut else end
                        if overlong:
                            stop = min(end + 4096, len(payload))
                        deadline = time.monotonic()
                        rate = 100000 if self.client_address in origin.slow_peers else origin.per_lane
                        chunk = 2048 if origin.slow_peers or origin.fault == "slow-peer" else 16384
                        for offset in range(start, stop, chunk):
                            if inject and origin.fault == "trickle":
                                time.sleep(.2)
                            if origin.pause and origin.pause_window is None and \
                                    offset <= origin.pause[0] < offset + 16384:
                                paused = time.monotonic()
                                origin.pause_started.set()
                                time.sleep(origin.pause[1])
                                origin.pause_window = (paused, time.monotonic())
                            block = payload[offset:min(offset + chunk, stop)]
                            if origin.shared:
                                with origin.lock:
                                    deadline_shared = max(time.monotonic(), origin.next_shared)
                                    origin.next_shared = (
                                        deadline_shared + len(block) / origin.shared
                                    )
                                time.sleep(max(0, deadline_shared - time.monotonic()))
                            if rate:
                                with origin.lock:
                                    # Model an origin/client whose aggregate
                                    # capacity falls with concurrent requests.
                                    penalty = origin.active ** 2 if origin.contention else 1
                                deadline += len(block) * penalty / rate
                                time.sleep(max(0, deadline - time.monotonic()))
                            chunked = unterminated or overlong
                            self.wfile.write(
                                b"%x\r\n%s\r\n" % (len(block), block) if chunked else block,
                            )
                            self.wfile.flush()
                        if overlong:
                            self.wfile.write(b"0\r\n\r\n")
                        if unterminated:
                            # Long enough for playback to read the range.
                            time.sleep(0.5)
                            self.close_connection = True
                        if stop < end and origin.fault == "stall":
                            # Go quiet with the connection open, as a server
                            # that lost interest without closing does.
                            time.sleep(STALL_SECONDS)
                        if stop < end:
                            self.close_connection = True
                            if origin.changed:
                                with origin.lock:
                                    origin.replaced = True
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    with origin.admission:
                        origin.active -= 1
                        origin.admission.notify_all()

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.tls = tls
        if tls:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(tls / "cert.pem", tls / "key.pem")
            context.options |= getattr(ssl, "OP_IGNORE_UNEXPECTED_EOF", 0)
            self.server.socket = context.wrap_socket(
                self.server.socket, server_side=True, do_handshake_on_connect=not handshake_delay)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def representation(self):
        if not self.replaced:
            return self.payload, self.etag
        # Same length, different samples: only validators or bytes reveal it.
        body = self.payload[:44] + bytes(b ^ 0x5a for b in self.payload[44:])
        return body, '"replaced"' if self.etag else None

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_args):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()

    @contextlib.contextmanager
    def offline(self):
        # Every connection is lost and new ones are refused.
        address, handler = self.server.server_address, self.server.RequestHandlerClass
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()
        with self.lock:
            for connection in self.sockets:
                with contextlib.suppress(OSError):
                    connection.shutdown(socket.SHUT_RDWR)
        try:
            yield
        finally:
            self.server = http.server.ThreadingHTTPServer(address, handler)
            self.server.daemon_threads = True
            self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
            self.thread.start()

    @contextlib.contextmanager
    def full_queue(self):
        # Nobody is let in, and one already waits.
        go_on, accept = threading.Event(), self.server.get_request
        self.server.get_request = lambda: go_on.wait() and accept()
        self.server.socket.listen(0)
        try:
            with socket.create_connection(self.server.server_address):
                yield
        finally:
            self.server.socket.listen(5)
            self.server.get_request = accept
            go_on.set()

    @property
    def url(self):
        scheme = "https" if self.tls else "http"
        return f"{scheme}://127.0.0.1:{self.server.server_port}/fixture.wav"

    @property
    def authenticated_url(self):
        return self.url.replace("://", "://user:pass@")


LIBRARY = None
# One request for the whole file and room for all of it: data is always on its way.
ALWAYS_HUNGRY = {"ao-null-untimed": "no", "curl-parallel-requests": "1", "curl-max-request-size": "128MiB",
                 "curl-buffer-size": "128MiB", "demuxer-max-bytes": "128MiB", "demuxer-readahead-secs": "1000"}
LAN_REPORT = None
STALL_SECONDS = 30
BASIC_AUTH = "Basic " + base64.b64encode(b"user:pass").decode()


def make_certificate(directory):
    subprocess.run(
        [
            "openssl",
            "req",
            "-x509",
            "-newkey",
            "ec",
            "-pkeyopt",
            "ec_paramgen_curve:P-256",
            "-nodes",
            "-days",
            "1",
            "-subj",
            "/CN=127.0.0.1",
            "-addext",
            "subjectAltName=IP:127.0.0.1",
            "-keyout",
            directory / "key.pem",
            "-out",
            directory / "cert.pem",
        ],
        check=True,
        capture_output=True,
    )


@contextlib.contextmanager
def http2_proxy(directory, origin, *extra):
    """Offer an origin over TLS, as HTTP/2 and as HTTP/1.1."""
    make_certificate(directory)
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    proxy = subprocess.Popen(["nghttpx", "--conf=/dev/null", "--log-level=ERROR", "--workers=1", *(text.format(port=port) for text in extra),
                              f"--frontend=127.0.0.1,{port}", f"--backend=127.0.0.1,{origin.server.server_port}",
                              str(directory / "key.pem"), str(directory / "cert.pem")],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.monotonic() + 5
        while True:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=1).close()
                break
            except OSError:
                if time.monotonic() > deadline or proxy.poll() is not None:
                    raise
                time.sleep(.02)
        yield f"https://127.0.0.1:{port}/fixture.wav"
    finally:
        proxy.terminate()
        proxy.wait()


def slow_lan_playback(library):
    demand = 65_000_000
    with tempfile.TemporaryDirectory() as directory:
        tls = pathlib.Path(directory)
        make_certificate(tls)
        with Origin(size=32 << 20, latency=0.226, per_lane=0, shared=125_000_000,
                    etag='"lan-fixture"', tls=tls, wav=(8, 256000, 32)) as origin:
            player = Player(library, delivery_bitrate=demand, **{
                "tls-ca-file": tls / "cert.pem", "tls-verify": "yes",
                "curl-max-request-size": "1MiB", "curl-buffer-size": "4MiB",
            })
            try:
                result = player.play(origin.url, timeout=30)
            finally:
                player.close()
            return {
                "seconds": result["seconds"],
                "first-progress-seconds": result["first-progress-seconds"],
                "ttfb-ms": result["metrics"]["ttfb-ms"],
                "media-megabit-per-second": len(origin.pcm) * 8 / result["seconds"] / 1e6,
                "peak-physical-connections": max(sample["physical-connections"]
                                                 for _, sample in result["samples"]),
                "peak-selected-requests": max(sample["selected-requests"]
                                              for _, sample in result["samples"]),
                "peak-allocated-raw-bytes": max(sample["allocated-raw-bytes"]
                                               for _, sample in result["samples"]),
                "requests": len(origin.requests),
                "longest-response-bytes": max(end - start for start, end in origin.requests),
            }


class CurlTransport(unittest.TestCase):
    def test_slow_lan_origin_keeps_one_streaming_request(self):
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        result = slow_lan_playback(LIBRARY)
        if LAN_REPORT:
            LAN_REPORT.parent.mkdir(parents=True, exist_ok=True)
            LAN_REPORT.write_text(json.dumps(result, indent=2) + "\n")
        self.assertEqual(result["peak-physical-connections"], 1, result)
        self.assertEqual(result["peak-selected-requests"], 1, result)
        self.assertGreater(result["ttfb-ms"], 200, result)
        self.assertGreater(result["longest-response-bytes"], 16 << 20, result)
        self.assertLessEqual(result["peak-allocated-raw-bytes"], 4 << 20, result)
        self.assertLess(result["first-progress-seconds"], 1.25, result)
        self.assertGreater(result["media-megabit-per-second"], 65, result)

    def test_received_wall_rate_and_ordered_pcm(self):
        # This is the primary regression: parallel bytes previously advanced the
        # numerator without advancing the primary-only time denominator.
        with Origin(reorder=True) as origin, tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "actual.pcm"
            player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                       "ao-pcm-waveheader": "no", "audio-format": "s16"})
            try:
                player.set("options/curl-fixed-requests", "4")
                result = player.play(origin.url)
                metrics = result["metrics"]
                wall_rate = metrics["received-bytes"] / result["seconds"]
                self.assertLessEqual(metrics["average-received-bytes-per-second"], wall_rate * 1.2)
                self.assertGreater(metrics["average-received-bytes-per-second"], wall_rate * 0.8)
                self.assertEqual(
                    sum(lane["received-bytes"] for lane in metrics["lane-samples"]),
                    metrics["received-bytes"],
                )
                self.assertGreater(metrics["consumer-delivered-bytes"], len(origin.pcm))
                self.assertEqual(metrics["copy-out-bytes"], metrics["consumer-delivered-bytes"])
                self.assertGreaterEqual(
                    metrics["ordered-available-bytes"], metrics["consumer-delivered-bytes"],
                )
                self.assertGreaterEqual(
                    metrics["received-bytes"], metrics["ordered-available-bytes"],
                )
                # What has just been written is published a moment later.
                self.assertGreaterEqual(metrics["copy-in-bytes"], metrics["ordered-available-bytes"])
                self.assertLessEqual(metrics["copy-in-bytes"], metrics["received-bytes"])
                self.assertEqual(metrics["reorder-copy-bytes"], 0)
                self.assertGreater(metrics["body-callbacks"], 0)
                self.assertGreater(metrics["worker-iterations"], 0)
                self.assertGreater(metrics["perform-wall-seconds"], 0)
                self.assertGreater(metrics["poll-wall-seconds"], 0)
                self.assertLessEqual(sum(metrics[key] for key in
                    ("perform-wall-seconds", "dispatch-wall-seconds", "poll-wall-seconds")),
                    metrics["curl-thread-wall-seconds"])
                consumer_cpu = metrics["consumer-thread-cpu-seconds"]
                self.assertGreaterEqual(consumer_cpu, 0)
                if metrics["consumer-thread-cpu-available"]:
                    if (
                        sys.platform == "win32"
                        and platform.machine().lower() in ("arm64", "aarch64")
                    ):
                        # ARM Windows uses GetThreadTimes, which can round short work to zero.
                        sampled_cpu = [
                            sample["consumer-thread-cpu-seconds"]
                            for _, sample in result["samples"]
                            if sample.get("consumer-thread-cpu-available")
                        ]
                        self.assertTrue(sampled_cpu)
                        sampled_cpu.append(consumer_cpu)
                        self.assertEqual(sampled_cpu, sorted(sampled_cpu))
                    else:
                        self.assertGreater(consumer_cpu, 0)
                for lane in metrics["lane-samples"]:
                    expected = lane["received-bytes"] / lane["active-seconds"]
                    self.assertAlmostEqual(lane["average-bytes-per-second"], expected, delta=2)
            finally:
                player.close()
            self.assertEqual(
                hashlib.sha256(output.read_bytes()).digest(), hashlib.sha256(origin.pcm).digest(),
            )

    def test_pause_seek_reopen_lifetime(self):
        with Origin(size=3 << 20, latency=0.02) as origin:
            # The pause outlasts --network-timeout: a transfer held on a full
            # ring is not a stall and must resume without a retry.
            player = Player(LIBRARY, **{"pause": "yes", "curl-buffer-size": "64KiB",
                                       "network-timeout": "1"})
            observed = {}

            def pause_seek_resume(current):
                time.sleep(2.5)
                settled = current.get("curl-transport-metrics")
                time.sleep(1.25)
                idle = current.get("curl-transport-metrics")
                self.assertEqual(idle["received-bytes"], settled["received-bytes"])
                self.assertEqual(idle["current-received-bytes-per-second"], 0)
                self.assertTrue(idle["scheduling-lateness-available"])
                self.assertGreaterEqual(idle["scheduling-lateness-p50-ms"], 0)
                self.assertGreaterEqual(
                    idle["scheduling-lateness-p99-ms"], idle["scheduling-lateness-p50-ms"],
                )
                self.assertGreater(idle["ring-wait-seconds"] -
                                   settled["ring-wait-seconds"], 1)
                self.assertGreater(idle["curl-thread-wall-seconds"],
                                   settled["curl-thread-wall-seconds"])
                if idle["curl-thread-cpu-available"]:
                    self.assertGreaterEqual(idle["curl-thread-cpu-seconds"],
                                            settled["curl-thread-cpu-seconds"])
                    self.assertLessEqual(idle["curl-thread-cpu-seconds"],
                                         idle["curl-thread-wall-seconds"])
                observed["before-seek"] = idle["received-bytes"]
                current.command("seek", "2", "absolute+exact")
                current.set("pause", "no")

            try:
                first = player.play(origin.url, loaded=pause_seek_resume)["metrics"]
                self.assertGreaterEqual(first["received-bytes"], observed["before-seek"])
                self.assertEqual(first["retry-attempts"], 0)
                self.assertGreater(first["consumer-wait-seconds"], 0)
                second = player.play(origin.url)["metrics"]
                self.assertGreater(second["received-bytes"], first["received-bytes"])
                self.assertGreater(second["stream-id"], first["stream-id"])
                for key in (
                    "curl-thread-wall-seconds",
                    "ring-wait-seconds",
                    "consumer-wait-seconds",
                    "consumer-delivered-bytes",
                    "ordered-available-bytes",
                    "copy-in-bytes",
                    "copy-out-bytes",
                    "body-callbacks",
                    "consumer-thread-cpu-seconds",
                ):
                    self.assertGreaterEqual(second[key], first[key])
            finally:
                player.close()

    def test_a_film_closed_as_its_reply_arrives(self):
        # The reply asks for parallel ranges just as the reader, whose load was
        # given up, closes the stream. Nothing may run for it after that.
        with Origin(size=3 << 20, latency=0.004, per_lane=0) as origin:
            player = Player(LIBRARY)
            try:
                for n in range(150):
                    before = len(origin.requests)
                    player.command("loadfile", origin.url)
                    deadline = time.monotonic() + 5
                    while len(origin.requests) == before and time.monotonic() < deadline:
                        time.sleep(0.0002)
                    # Spread around the moment the reply leaves the server.
                    time.sleep(0.003 + n % 15 * 0.0002)
                    player.command("stop")
                    while (event := player.lib.mpv_wait_event(player.handle, 5).contents.id) != 7:
                        self.assertNotEqual(event, 0, "the closed film never ended")
                player.play(origin.url)
            finally:
                player.close()

    def test_invalid_and_truncated_ranges_preserve_pcm(self):
        for fault in ("range", "truncate", "unavailable"):
            with (
                self.subTest(fault=fault),
                Origin(
                    size=2 << 20, fault=fault, etag='"v1"' if fault == "unavailable" else None,
                ) as origin,
                tempfile.TemporaryDirectory() as directory,
            ):
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16",
                                           "curl-fixed-requests": "4"})
                try:
                    metrics = player.play(origin.url)["metrics"]
                    self.assertGreater(metrics["retry-attempts"], 0)
                finally:
                    player.close()
                self.assertEqual(output.read_bytes(), origin.pcm)

    def test_transient_server_errors_preserve_pcm(self):
        for case in ("probe", "outage", "backoff"):
            with self.subTest(case=case), Origin(size=4 << 20, latency=.005,
                    per_lane=8 << 20, etag='"v1"') as origin, tempfile.TemporaryDirectory() as directory:
                attempts = []

                def reject(path, start):
                    # Let the WAV probe seek back to the audio payload first.
                    if case != "probe" and start < 2 << 20:
                        return
                    # A late first retry may already outlast a 300 ms outage.
                    # Force two rejections of the same range to time both waits.
                    if case == "backoff" and attempts and start != attempts[0][0]:
                        return
                    attempts.append((start, time.monotonic()))
                    if case == "backoff":
                        if len(attempts) <= 2:
                            return 503, None
                    elif attempts[-1][1] - attempts[0][1] < .3:
                        return 503, 1 if case == "probe" else None

                origin.reject = reject
                output = pathlib.Path(directory) / "actual.pcm"
                with contextlib.closing(Player(LIBRARY, **{
                        "ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no",
                        "audio-format": "s16", "curl-fixed-requests": "4"})) as player:
                    player.play(origin.url, timeout=10)
                self.assertTrue(output.read_bytes() == origin.pcm)
                times = [t for start, t in attempts if start == attempts[0][0]]
                if case == "backoff":
                    self.assertGreaterEqual(times[1] - times[0], .24)
                    self.assertGreaterEqual(times[2] - times[1], .48)
                    self.assertGreaterEqual(times[2] - times[0], .7)
                elif case == "probe":
                    self.assertGreaterEqual(times[1] - times[0], .95)
                else:
                    self.assertGreaterEqual(times[-1] - times[0], .3)

    def test_a_delayed_reply_on_a_serving_connection_keeps_the_count(self):
        # All sockets have served earlier ranges. Delay one response
        # as when a segment carrying its headers is retransmitted.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-max-request-size": "256KiB", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        with Origin(size=8 << 20, latency=.01, per_lane=4 << 20,
                    fault="late-headers", fault_after=3 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            result = player.play(origin.url, timeout=12)
            self.assertTrue(origin.faulted)
            self.assertEqual(result["metrics"]["selected-requests"], 4)
            self.assertEqual(result["metrics"]["retry-attempts"], 0)

    def test_silence_on_a_used_connection_is_not_waited_out(self):
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-max-request-size": "256KiB", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        with Origin(size=8 << 20, latency=.01, per_lane=4 << 20, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            silent = []

            def reject(path, start):
                if start >= 4 << 20 and not silent:
                    silent.append(start)
                    return 0, None

            origin.reject = reject
            result = player.play(origin.url, timeout=12)
            self.assertTrue(silent)
            self.assertLess(result["seconds"], 9)
            self.assertEqual(result["metrics"]["selected-requests"], 4)

    def test_refusal_keeps_serving_connections_and_remembers_the_origin(self):
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-spare-connections": "2", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        for status in (503, 429, 403, -1, 0):
            for limit in (1, 2):
                with self.subTest(status=status, limit=limit), \
                        Origin(size=4 << 20, latency=.02, per_lane=4 << 20, etag='"file"',
                               connection_limit=limit, excess=status) as origin:
                    origin.payload = origin.pcm
                    with contextlib.closing(Player(LIBRARY, **options)) as player:
                        result = player.play(origin.url, timeout=9)
                    self.assertTrue(origin.limited.is_set())
                    self.assertLessEqual(origin.excess_connections, 4)
                    self.assertEqual(result["metrics"]["selected-requests"], limit)
                    # Closing the core must not immediately repeat the burst.
                    with origin.admission:
                        self.assertTrue(origin.admission.wait_for(lambda: not origin.open_connections,
                                                                  timeout=3))
                    refused = origin.excess_connections
                    with contextlib.closing(Player(LIBRARY, **options)) as player:
                        result = player.play(origin.url, timeout=9)
                    self.assertEqual(result["metrics"]["selected-requests"], limit)
                    self.assertEqual(origin.excess_connections, refused)

    def test_a_server_busy_for_a_moment_keeps_its_connections(self):
        # 503 can mean one connection too many, or just now. The film asks
        # again beside what was let in, and then it and the next one have all.
        # It does so only with film in hand, so this one plays in real time.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "384000", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "8MiB", "demuxer-readahead-secs": "5"}
        for closed_early in (False, True):
            with self.subTest(closed_early=closed_early), \
                    Origin(size=12 << 20, latency=.02, per_lane=5 << 19, etag='"film"') as origin:
                origin.payload = origin.pcm
                refused, counts = [], []

                def reject(path, start):
                    if start and len(refused) < 3:
                        refused.append(start)
                        return 503, None

                origin.reject = reject
                for film in range(2):
                    with contextlib.closing(Player(LIBRARY, **options)) as player:
                        early = closed_early and not film
                        result = player.play(origin.url, timeout=20, until=(
                            lambda metrics: len(refused) == 3 and metrics["received-bytes"] > 1 << 20) if early else None)
                        counts.append(result["metrics"]["selected-requests"])
                self.assertEqual(len(refused), 3)
                self.assertEqual(counts, [1 if closed_early else 4, 4])

    def test_a_connection_limit_told_by_503_is_soon_believed(self):
        # Two tries, and nothing more for the rest of the film and the next.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000"}
        with Origin(size=34 << 20, latency=.02, per_lane=2 << 20, etag='"film"',
                    connection_limit=1, excess=503) as origin:
            origin.payload = origin.pcm
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(origin.url, timeout=40)
            self.assertEqual(result["metrics"]["selected-requests"], 1)
            tried = origin.excess_connections
            self.assertGreaterEqual(tried, 4)
            self.assertLessEqual(tried, 6)
            with origin.admission:
                self.assertTrue(origin.admission.wait_for(lambda: not origin.open_connections, timeout=3))
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.play(origin.url, timeout=10, until=lambda metrics: metrics["received-bytes"] > 8 << 20)
            self.assertEqual(origin.excess_connections, tried)

    def test_no_try_at_a_busy_server_without_film_in_hand(self):
        # A refused one costs time. The film gains a third of a second per
        # second here, and after the jump it begins with nothing.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "8MiB", "demuxer-readahead-secs": "5"}
        with Origin(size=64 << 20, latency=.02, per_lane=1 << 20, etag='"film"',
                    connection_limit=1, excess=503) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.command("loadfile", origin.url)
            self.wait(lambda: origin.excess_connections >= 3, 5)
            time.sleep(1)
            player.command("seek", 40, "absolute+exact")
            jumped = time.monotonic()
            # Its new connection can be refused while the old one closes.
            time.sleep(.4)
            opening = origin.excess_connections
            self.wait(lambda: origin.excess_connections > opening, 12)
            in_hand = player.get("demuxer-cache-duration") or 0
            self.assertTrue(in_hand > .8 or time.monotonic() - jumped > 5, in_hand)

    def test_a_try_that_costs_the_connection_in_use_is_the_last(self):
        # Busy at first. Later a newer connection ends the older one, which
        # only the first try can show.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000"}
        with Origin(size=28 << 20, latency=.02, per_lane=2 << 20, etag='"film"') as origin:
            origin.payload = origin.pcm
            refused = []
            extra = self.serve_one_connection(origin, "older", lambda: len(refused) == 3)

            def busy(handler, start, end):
                with origin.lock:
                    if not start or len(refused) == 3:
                        return False
                    refused.append(start)
                handler.close_connection = True
                handler.send_response(503)
                handler.send_header("Content-Length", "0")
                handler.send_header("Connection", "close")
                handler.end_headers()
                return True

            origin.range_response = busy
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(origin.url, timeout=30)
            self.assertGreater(result["seconds"], 12)
            self.assertEqual(result["metrics"]["selected-requests"], 1)
            # The try, and a new connection for the reply that it cut.
            self.assertLessEqual(len(extra), 2)
            self.assertLess(extra[-1] - extra[0], 1)

    def test_a_queueing_server_does_not_hold_up_the_first_picture(self):
        # One connection is served. Playback needs more than the first
        # request brings, and that arrives after the batch has been opened.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1", "ao-null-untimed": "no",
                   "cache-pause-initial": "yes", "cache-pause-wait": ".2"}
        with Origin(size=12 << 20, latency=.02, per_lane=8 << 20, etag='"file"', wav=HEAVY_WAV,
                    connection_limit=1, excess=0) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            result = player.play(origin.url, timeout=14)
            self.assertTrue(origin.limited.is_set())
            self.assertLess(result["first-progress-seconds"], 5)

    def test_one_lost_handshake_is_no_lesson_for_the_next_film(self):
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-max-request-size": "256KiB", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        with Origin(size=8 << 20, latency=.01, per_lane=2 << 20, etag='"file"') as origin:
            origin.payload = origin.pcm
            silent = []

            def reject(path, start):
                # The third connection opens with the first parallel batch.
                if origin.connections >= 3 and not silent:
                    silent.append(start)
                    return 0, None

            origin.reject = reject
            counts = []
            for _ in range(2):
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    result = player.play(origin.url, timeout=12)
                    counts.append(result["metrics"]["selected-requests"])
            self.assertTrue(silent)
            # Nor for this one: every jump would open new connections again.
            self.assertEqual(counts, [4, 4])

    def run_with_network_hook(self):
        if not sys.platform.startswith("linux") or not shutil.which("cc"):
            self.skipTest("needs Linux and a C compiler")
        if hasattr(ctypes.CDLL(None), "switch_after"):
            return False
        with tempfile.TemporaryDirectory() as directory:
            hook = pathlib.Path(directory) / "network.so"
            source = pathlib.Path(__file__).with_name("curl_network.c")
            subprocess.run(["cc", "-shared", "-fPIC", source, "-ldl", "-o", hook],
                           check=True, timeout=15)
            subprocess.run([sys.executable, "-B", __file__, "--libmpv", LIBRARY,
                            f"CurlTransport.{self._testMethodName}"],
                           env={**os.environ, "LD_PRELOAD": f"{os.environ.get('LD_PRELOAD', '')} {hook}"},
                           check=True, timeout=40)
        return True

    def test_a_lost_connect_gets_a_second_try(self):
        # TCP repeats a lost first packet after a whole second. Nearby the
        # piece behind it is there long before that by another connection.
        if self.run_with_network_hook():
            return
        network = ctypes.CDLL(None)
        with contextlib.ExitStack() as stack:
            # A full waiting queue drops the packet without a word.
            deaf = stack.enter_context(socket.socket())
            deaf.bind(("127.0.0.1", 0))
            deaf.listen(0)
            for _ in range(2):
                waiting = stack.enter_context(socket.socket())
                waiting.setblocking(False)
                waiting.connect_ex(deaf.getsockname())
            for jump, dead in ((False, False), (True, False), (True, True)):
                options = {"curl-fixed-requests": 1 if jump else 4, "curl-http-mode": "http1",
                           "curl-max-request-size": "1MiB", "demuxer": "rawaudio",
                           "demuxer-rawaudio-rate": 48000, "demuxer-max-bytes": "1MiB",
                           "ao-null-untimed": "no"}
                with self.subTest(jump=jump, dead=dead), \
                        Origin(size=24 << 20, latency=.002, per_lane=4 << 20, etag='"file"', nagle=False) as origin, \
                        contextlib.closing(Player(LIBRARY, **options)) as player:
                    origin.payload = origin.pcm
                    origin.single_use = jump
                    place = 256 << 10
                    if not jump:
                        network.lose_connects(1, deaf.getsockname()[1], 1)
                    player.configure(1, max_requests=4, fixed_requests=1 if jump else 4, http_mode=2,
                                     direct_file=True)
                    player.command("loadfile", origin.url)
                    deadline = time.monotonic() + 10
                    if jump:
                        while not (player.get("time-pos") or 0) > 0:
                            self.assertLess(time.monotonic(), deadline)
                            time.sleep(.01)
                        # What is asked for before the jump must not count.
                        while (player.get("curl-transport-metrics") or {}).get("active-requests"):
                            self.assertLess(time.monotonic(), deadline)
                            time.sleep(.002)
                        place = 20 << 20
                        network.lose_connects(0, deaf.getsockname()[1], 9 if dead else 1)
                        player.command("seek", place / (48000 * 4), "absolute+exact")
                    while not network.connects_lost():
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(.002)
                    lost = time.monotonic()
                    if dead:
                        time.sleep(.9)
                        self.assertEqual(network.connects_lost(), 2)
                        network.lose_connects(0, 0, 0)
                        continue
                    while not any(start <= place < end for start, end in list(origin.requests)):
                        self.assertLess(time.monotonic(), lost + 8)
                        time.sleep(.002)
                    self.assertLess(time.monotonic() - lost, .9)

    def test_old_path_closes_while_the_new_one_serves(self):
        if self.run_with_network_hook():
            return
        for before in (False, True):
            with self.subTest(before_first_byte=before):
                self.handoff(before)

    def handoff(self, before):
        options = {"curl-fixed-requests": 4, "curl-http-mode": "http1",
                   "curl-max-request-size": "1MiB", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": 48000}
        with Origin(size=6 << 20, latency=.02, per_lane=1 << 20, etag='"file"') as origin:
            origin.payload = origin.pcm
            # The opening request and two parallel ranges use the first
            # address. The fourth connection already uses the next one.
            origin.single_use = True
            ctypes.CDLL(None).switch_after(3)
            old = []
            new = threading.Event()
            deliver = threading.Event()

            def wait_on_old(handler, start):
                if handler.client_address[0] == "127.0.0.2":
                    new.set()
                    if before:
                        deliver.wait(5)
                elif start:
                    old.append(handler.connection)
                    return True
                return False

            def handoff(player):
                self.assertTrue(new.wait(4))
                deadline = time.monotonic() + 4
                # The primary range has finished. The other two have
                # sent no headers. Only the new path can supply more.
                for n in range(2):
                    target = (256 if before else 640 + n * 128) << 10
                    while len(old) < 2 or player.get("curl-transport-metrics")["received-bytes"] < target:
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(.01)
                    old[n].shutdown(socket.SHUT_RDWR)
                    while player.get("curl-transport-metrics")["retry-attempts"] <= n:
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(.01)
                deliver.set()

            origin.silent = wait_on_old
            counts = []
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(origin.url, loaded=handoff, timeout=12)
                self.assertGreaterEqual(result["metrics"]["retry-attempts"], 2)
                counts.append(result["metrics"]["selected-requests"])
            origin.silent = None
            origin.single_use = False
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                counts.append(player.play(origin.url, timeout=12)["metrics"]["selected-requests"])
            self.assertEqual(counts, [4, 4])

    def test_sixteen_connections_return_after_a_cut_with_bytes_in_flight(self):
        options = {"curl-fixed-requests": "16", "curl-parallel-requests": "16",
                   "curl-http-mode": "http1", "curl-max-request-size": "64KiB",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
        with Origin(size=10 << 20, latency=.02, etag='"film"', nagle=False) as origin:
            origin.payload = origin.pcm
            origin.single_use = True
            failed = []
            cut = threading.Barrier(16)
            resumed = threading.Event()

            def interrupt(handler, start, end):
                if start < 2 << 20:
                    return False
                with origin.lock:
                    n = len(failed)
                    if n < 16:
                        failed.append(start)
                if n == 16:
                    resumed.wait(5)
                    return False
                cut.wait(5)
                handler.close_connection = True
                if n < 13:
                    return True
                # The last three sockets still deliver some buffered
                # data after their peers close. None finishes its piece.
                time.sleep(.1)
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                handler.wfile.write(origin.payload[start:start + 4096])
                if n == 15:
                    threading.Timer(1, resumed.set).start()
                return True

            origin.range_response = interrupt
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(origin.url, timeout=20)
            self.assertEqual(len(failed), 16)
            self.assertTrue(resumed.is_set())
            self.assertGreaterEqual(result["metrics"]["retry-attempts"], 16)
            self.assertEqual(result["metrics"]["selected-requests"], 16)
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                self.assertEqual(player.play(origin.url, timeout=15)["metrics"]["selected-requests"], 16)

    def test_an_outage_is_no_connection_limit(self):
        # Every connection fails at once, and so do the first retries.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
        # A jump can come before the first retry, or after it has failed.
        for jump in (None, .1, .6):
            with self.subTest(jump=jump), Origin(size=8 << 20, latency=.02, per_lane=1 << 20,
                                                 etag='"file"') as origin:
                origin.payload = origin.pcm
                started = threading.Event()

                def record(path, start):
                    if start >= 2 << 20:
                        started.set()

                def lose_network(player):
                    self.assertTrue(started.wait(5))
                    with origin.offline():
                        time.sleep(jump or .6)
                        if jump:
                            player.command("seek", 25, "absolute+exact")
                        time.sleep(.9 - (jump or .6))

                origin.reject = record
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    result = player.play(origin.url, loaded=lose_network, timeout=15)
                self.assertGreater(result["metrics"]["retry-attempts"], 0)
                self.assertEqual(result["metrics"]["selected-requests"], 4)
                # Four before, one that retries, four after. Spare ones
                # for the jump, but never one for each of the 30 ranges.
                self.assertLessEqual(origin.connections, 14)
                # Nor does it teach the next film anything.
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    result = player.play(origin.url, timeout=9)
                self.assertEqual(result["metrics"]["selected-requests"], 4)

    def test_surviving_connection_gets_the_full_ring(self):
        with Origin(size=4 << 20, latency=.02, per_lane=4 << 20,
                    connection_limit=1, excess=503) as origin, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio",
                    "demuxer-rawaudio-rate": "48000"})) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=4, fixed_requests=4)
            player.play(origin.url, timeout=12)
            self.assertTrue(origin.limited.is_set())
            self.assertTrue(any(end - start >= 256 << 10 for start, end in origin.requests
                                if start >= 1 << 20))

    def test_one_connection_ceiling_survives_a_jump(self):
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-spare-connections": "2", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        with Origin(size=8 << 20, latency=.02, per_lane=2 << 20, etag='"file"',
                    connection_limit=1) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm

            def jump(current):
                self.assertTrue(origin.limited.wait(3))
                deadline = time.monotonic() + 3
                while current.get("curl-transport-metrics")["selected-requests"] != 1:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.02)
                current.command("seek", 30, "absolute+exact")

            result = player.play(origin.url, loaded=jump, timeout=12)
            self.assertTrue(any(start >= 5 << 20 for start, _ in origin.requests))
            self.assertLessEqual(origin.excess_connections, 4)
            self.assertEqual(result["metrics"]["selected-requests"], 1)

    def test_rate_limit_keeps_two_lanes(self):
        for status in (429, 509):
            with self.subTest(status=status), \
                    Origin(size=4 << 20, latency=.02, per_lane=4 << 20) as origin:
                refused = []

                def reject(path, start):
                    # A reply counts until its handler has returned.
                    if not origin.admission.wait_for(lambda: origin.active < 2, timeout=.005):
                        refused.append(start)
                        return status, None

                origin.reject = reject
                with contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "4"})) as player:
                    metrics = player.play(origin.url, timeout=12)["metrics"]
                self.assertTrue(refused)
                self.assertEqual(metrics["selected-requests"], 2)
                self.assertGreaterEqual(metrics["consumer-delivered-bytes"], len(origin.payload))

    def test_used_up_traffic_ends_the_film(self):
        for requests in (1, 4):
            with self.subTest(requests=requests), \
                    Origin(size=16 << 20, latency=.02, per_lane=4 << 20) as origin, \
                    contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": str(requests),
                        "ao-null-untimed": "no", "demuxer": "rawaudio",
                        "demuxer-rawaudio-rate": "48000"})) as player:
                origin.payload = origin.pcm
                refused = []

                def reject(path, start):
                    if start >= 4 << 20:
                        refused.append(time.monotonic())
                        return 509, None

                origin.reject = reject
                # No more tries although there are seconds left to play.
                with self.assertRaisesRegex(AssertionError, "error=-13"):
                    player.play(origin.url, timeout=45)
                self.assertLess(refused[-1] - refused[0], 18)

    def test_a_long_outage_does_not_end_parallel_requests(self):
        self.outlast_outage(4)

    def test_a_long_outage_does_not_end_a_jump(self):
        self.outlast_outage(4, jump=True)

    def test_a_long_outage_does_not_end_a_single_request(self):
        self.outlast_outage(1)
        self.outlast_outage(1, **{"curl-max-request-size": "0"})

    def outlast_outage(self, requests, jump=False, **options):
        # Longer than the five retries of a single transfer.
        options |= {"curl-fixed-requests": str(requests), "curl-http-mode": "http1",
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
        with Origin(size=8 << 20, latency=.02, per_lane=1 << 20, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm

            def lose_network(player):
                with origin.offline():
                    if jump:
                        player.command("seek", 25, "absolute+exact")
                    time.sleep(9)

            result = player.play(origin.url, loaded=lose_network, timeout=30)
            self.assertEqual(result["metrics"]["selected-requests"], requests)

    def test_an_outage_during_the_opening_does_not_end_the_film(self):
        # Two requests lose the line in the middle of their first ranges.
        # While they fail together the other one never counts as gone.
        with Origin(size=4 << 20, latency=.02, per_lane=0, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **{
                    "curl-fixed-requests": "2", "curl-http-mode": "http1",
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
            origin.payload = origin.pcm
            halfway, lost = threading.Semaphore(0), threading.Event()

            def stop_halfway(handler, start, end):
                if lost.is_set():
                    return False
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                handler.wfile.write(origin.payload[start:(start + end) // 2])
                halfway.release()
                handler.close_connection = lost.wait(10)
                return True

            def lose_network(player):
                for _ in range(2):
                    self.assertTrue(halfway.acquire(timeout=5))
                with origin.offline():
                    lost.set()
                    time.sleep(9)

            origin.range_response = stop_halfway
            result = player.play(origin.url, loaded=lose_network, timeout=30)
            self.assertEqual(result["metrics"]["selected-requests"], 2)

    def test_a_range_that_gets_further_keeps_the_others(self):
        # One range loses its connection twice. In between it gets further,
        # or it does not. Each time only one retry is allowed.
        for length, requests in ((4096, 4), (0, 1)):
            with self.subTest(length=length), Origin(size=4 << 20, per_lane=0, etag='"file"') as origin:
                broken = []

                def lose(handler, start, end):
                    if start < 1 << 20 or len(broken) == 2 or (broken and not broken[0] <= start < broken[0] + 8192):
                        return False
                    broken.append(start)
                    handler.send_response(206)
                    handler.send_header("ETag", origin.etag)
                    handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                    handler.send_header("Content-Length", str(end - start))
                    handler.end_headers()
                    handler.wfile.write(origin.payload[start:start + length])
                    handler.close_connection = True
                    return True

                origin.range_response = lose
                with contextlib.closing(Player(LIBRARY, **{
                        "curl-fixed-requests": "4", "curl-max-retries": "1",
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
                    result = player.play(origin.url, timeout=20)
                self.assertEqual(broken, [broken[0], broken[0] + length])
                self.assertEqual(result["metrics"]["selected-requests"], requests)

    def test_two_outages_in_a_row_are_no_connection_limit(self):
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
        with Origin(size=12 << 20, latency=.02, per_lane=1 << 20, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm

            def flap(player):
                for position in (2 << 20, 5 << 20):
                    deadline = time.monotonic() + 6
                    while max(end for _, end in origin.requests) < position:
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(.02)
                    with origin.offline():
                        time.sleep(.9)

            result = player.play(origin.url, loaded=flap, timeout=20)
            self.assertEqual(result["metrics"]["selected-requests"], 4)

    def test_retry_after_leaves_the_admitted_connections_alone(self):
        with Origin(size=4 << 20, latency=.02, per_lane=2 << 20, etag='"file"') as origin:
            refused = []

            def reject(path, start):
                # A reply counts until its handler has returned.
                if not origin.admission.wait_for(lambda: origin.active < 2, timeout=.05):
                    refused.append(start)
                    return 429, 10

            origin.reject = reject
            origin.payload = origin.pcm
            options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                       "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(origin.url, timeout=20)
            self.assertTrue(refused)
            self.assertLessEqual(len(refused), 3)
            self.assertLess(result["seconds"], 9)
            self.assertEqual(result["metrics"]["selected-requests"], 2)

    def test_a_late_refusal_belongs_to_the_same_batch(self):
        # One connection is admitted. It has finished its range when the
        # last of the three others, slow to connect, is refused.
        with Origin(size=4 << 20, latency=.02, per_lane=16 << 20, etag='"file"') as origin:
            refused = []
            connections = []
            late = threading.local()

            def delay(path, headers):
                # A thread serves one connection. The first one is admitted.
                if not hasattr(late, "turn"):
                    late.turn = len(connections)
                    connections.append(path)
                    if 1 <= late.turn <= 3:
                        time.sleep(.06 * late.turn)
                return True

            def reject(path, start):
                if 1 <= late.turn <= 3:
                    refused.append(start)
                    return 429, 10

            origin.allow_headers = delay
            origin.reject = reject
            origin.payload = origin.pcm
            options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                       "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(origin.url, timeout=20)
            self.assertEqual(len(refused), 3)
            self.assertLess(result["seconds"], 9)

    def test_refused_parallel_range_falls_back_before_refresh(self):
        # WAV probing also seeks while a request is active. A strict server
        # can still count the cancelled request when that seek reaches it.
        for redirect, wav in ((False, False), (True, False), (False, True), (True, True)):
            options = {} if wav else {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
            with self.subTest(redirect=redirect, wav=wav), Origin(size=4096) as entry, \
                    Origin(size=24 * 192000, latency=.01, per_lane=4 << 20) as media, \
                    contextlib.closing(Player(LIBRARY, **options, **{"curl-fixed-requests": "2",
                        "http-header-fields": "X-Fixture-Token: secret"})) as player:
                if not wav:
                    media.payload = media.pcm
                entry.redirects["/fixture.wav"] = media.url
                refused = []

                def reject(path, start):
                    if media.active:
                        refused.append(start)
                        return 403, None

                media.reject = reject
                result = player.play(entry.url if redirect else media.url, timeout=15)
                self.assertTrue(refused)
                self.assertEqual(len(entry.tokens), int(redirect))
                self.assertEqual(result["metrics"]["selected-requests"], 1)
                self.assertGreaterEqual(result["metrics"]["consumer-delivered-bytes"], len(media.payload))

    def test_busy_lanes_do_not_probe_again_at_once(self):
        with Origin(size=12 << 20, latency=.04, per_lane=2 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "4",
                    "curl-buffer-size": "1MiB"})) as player:
            # Both refusals belong to the same burst. No fresh probes
            # should arrive immediately after those ranges recover. One
            # does after two seconds, and then the server has time again.
            burst = threading.Condition(origin.lock)
            limited = []

            def reject(path, start):
                if start > 3 << 20 and len(limited) < 2:
                    limited.append(start)
                    burst.notify_all()
                    burst.wait_for(lambda: len(limited) == 2, timeout=1)
                    return 503, None

            origin.reject = reject
            result = player.play(origin.url, timeout=12)
            self.assertEqual(len(limited), 2)
            lanes = [(at, m["selected-requests"]) for at, m in result["samples"]]
            # Two stay, or one if another was between two ranges just then.
            full = next(at for at, count in lanes if count == 4)
            first = next(at for at, count in lanes if at > full and count < 4)
            soon = [count for at, count in lanes if first <= at < first + 1.8]
            self.assertLessEqual(max(soon), 2)

    def test_pause_does_not_consume_the_outage_limit(self):
        with Origin(size=5 << 20, latency=.005, per_lane=8 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "1",
                    "curl-buffer-size": "512KiB"})) as player:
            online = threading.Event()
            refused = threading.Event()

            def reject(path, start):
                if start >= 3 << 20 and not online.is_set():
                    refused.set()
                    return 503, 1

            def pause(p):
                self.assertTrue(refused.wait(3))
                p.set("pause", "yes")
                epoch = p.get("curl-transport-metrics")["playback-epoch"]
                update = {"format": 2, "op": 1, "playback-epoch": epoch}
                self.assertGreaterEqual(p.transport_control(dict(update, **{"suspend-retries": True})), 0)
                refused.clear()
                self.assertFalse(refused.wait(16), "retried during background suspension")
                online.set()
                self.assertGreaterEqual(p.transport_control(dict(update, **{"suspend-retries": False})), 0)
                p.set("pause", "no")

            origin.reject = reject
            player.configure(1)
            player.play(origin.url, loaded=pause, timeout=26)

    def opening_requests_during_pause(self, offset, fixed=False):
        # The automatic cases use a 20 ms round trip. On a nearby path
        # one connection is enough and there is no batch to exercise.
        options = {"initial_requests": 4, "delivery_bitrate": 6144000,
                   "cache-pause-initial": "yes", "cache-pause-wait": "1",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "demuxer-max-bytes": "4MiB", "demuxer-readahead-secs": "5"}
        if fixed:
            del options["initial_requests"], options["delivery_bitrate"]
        else:
            # Keep the three 64 KiB ranges after the probe the same size
            # as the reserve grows. Otherwise a larger batch can hide a
            # failure to refill after the first range reaches the reader.
            options["curl-buffer-size"] = "1MiB"
        with Origin(size=4 << 20, latency=.01, per_lane=4 << 20,
                    pause=(offset, .6)) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            early = []

            def record(path, start):
                if origin.pause_window is None:
                    early.append(start)

            origin.reject = record
            if fixed:
                player.configure(1, max_requests=4, fixed_requests=4, delivery_bitrate=6144000)
            player.play(origin.url, timeout=12)
            self.assertIsNotNone(origin.pause_window)
            self.assertIn(256 << 10, early)
            self.assertTrue(any(offset > 256 << 10 for offset in early))
            return set(early)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_opening_batch_waits_for_the_missing_head(self):
        if self.repeated_far_away(20):
            return
        self.assertLessEqual(len(self.opening_requests_during_pause(256 << 10)), 4)

    def test_fixed_count_protects_the_opening_batch_too(self):
        self.assertLessEqual(len(self.opening_requests_during_pause(256 << 10, fixed=True)), 4)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_one_late_range_does_not_idle_every_other_lane(self):
        if self.repeated_far_away(20):
            return
        # Once playback is running, one lane can help the delayed head.
        # The other lanes must be able to start the following batch.
        offset = 3 << 20
        options = {"initial_requests": 4, "delivery_bitrate": 6144000,
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "demuxer-max-bytes": "256KiB", "demuxer-readahead-secs": "0.2"}
        with Origin(size=8 << 20, latency=.01, per_lane=2 << 20, etag='"v1"',
                    pause=(offset, .8)) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            ahead = []

            def record(path, start):
                if start > offset and not origin.pause_window:
                    ahead.append(start)

            origin.reject = record
            player.play(origin.url, timeout=12)
            self.assertIsNotNone(origin.pause_window)
            self.assertGreater(len(set(ahead)), 4)

    def test_a_late_reply_on_a_used_connection_has_a_second_way(self):
        modified = "Sun, 06 Nov 1994 08:49:37 GMT"
        for tag, date, condition in (('"v1"', None, '"v1"'), (None, modified, modified),
                                     ('W/"v1"', modified, None), (None, None, None),
                                     (None, "Sun, 06 Nov 2095 08:49:37 GMT", None)):
            with self.subTest(tag=tag, date=date):
                self.late_reply(tag, date, condition)

    def late_reply(self, tag, date, condition):
        # The first response after the barrier is missing its headers.
        # Other connections have already served the same representation.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-max-request-size": "64KiB", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000"}
        with Origin(size=8 << 20, latency=.01, per_lane=4 << 20, etag=tag) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            origin.last_modified = date
            missing = None
            rescued = []

            def hold(path, start):
                nonlocal missing
                if start >= 3 << 20 and missing is None:
                    missing = start
                    origin.admission.wait_for(lambda: rescued, timeout=4)
                elif start == missing:
                    rescued.append(start)
                    origin.admission.notify_all()

            origin.reject = hold
            player.configure(1, max_requests=4, fixed_requests=4, http_mode=2,
                             delivery_bitrate=6144000)
            metrics = player.play(origin.url, timeout=12)["metrics"]
            self.assertEqual(rescued, [missing])
            self.assertEqual([h for (pos, _), h in zip(origin.requests, origin.if_ranges)
                              if pos == missing], [condition, condition])
            self.assertEqual(metrics["retry-attempts"], 0)
            self.assertEqual(metrics["competing-requests"], 1)

    def test_a_changed_racing_reply_cannot_be_hidden_by_its_peer(self):
        for validator in ("etag", "date", "length", "overlap"):
            for valid_first in (True, False):
                with self.subTest(validator=validator, valid_first=valid_first):
                    self.changed_racing_reply(validator, valid_first)

    def changed_racing_reply(self, validator, valid_first):
        # Send the mismatch first. Either let the valid peer finish
        # while its body waits, or finish the failed transfer first.
        tag = '"v1"' if validator in ("etag", "overlap") else None
        with Origin(size=6 << 20, latency=.01, per_lane=4 << 20, etag=tag) as origin, \
                tempfile.TemporaryDirectory() as directory:
            origin.payload = origin.pcm
            if validator == "date":
                origin.last_modified = "Sun, 06 Nov 1994 08:49:37 GMT"
            missing = None
            ready = threading.Event()
            read = threading.Event()
            sent = threading.Event()
            release = threading.Event()
            peer = threading.local()

            def identify(path, start):
                nonlocal missing
                peer.first = False
                if start >= 3 << 20 and missing is None:
                    missing = start
                    peer.first = True

            def respond(handler, start, end):
                if start != missing:
                    return False
                if peer.first:
                    if validator == "overlap":
                        # Both responses claim the same bytes. Let the
                        # reader consume the first half before the copy
                        # contradicts it, with neither body complete.
                        ready.wait(4)
                        handler.send_response(206)
                        handler.send_header("ETag", tag)
                        handler.send_header("Content-Length", str(end - start))
                        handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.pcm)}")
                        handler.end_headers()
                        middle = (start + end) // 2
                        handler.wfile.write(origin.pcm[start:middle])
                        (sent if valid_first else release).wait(6)
                        handler.wfile.write(origin.pcm[middle:end])
                        return True
                    (sent if valid_first else release).wait(6)
                    return False
                if validator == "overlap":
                    ready.set()
                    read.wait(4)
                handler.send_response(206)
                total = len(origin.payload) + (validator == "length")
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{total}")
                handler.send_header("Content-Length", str(end - start))
                if tag:
                    handler.send_header("ETag", tag if validator == "overlap" else '"v2"')
                if origin.last_modified:
                    handler.send_header("Last-Modified", "Mon, 07 Nov 1994 08:49:37 GMT")
                handler.end_headers()
                corrupt = 4096 if validator == "overlap" else 0
                if corrupt:
                    handler.wfile.write(bytes(corrupt))
                sent.set()
                if valid_first:
                    release.wait(6)
                handler.wfile.write(bytes(end - start - corrupt))
                return True

            def progress(current, position):
                if ready.is_set() and current.get("curl-transport-metrics")["consumer-delivered-bytes"] > missing:
                    read.set()

            origin.reject, origin.range_response = identify, respond
            output = pathlib.Path(directory) / "actual.pcm"
            # A raw packet is 32 KiB. Align both cut points to avoid EOF padding.
            options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                       "curl-max-request-size": "64KiB", "demuxer": "rawaudio",
                       "demuxer-rawaudio-rate": "65536", "ao": "pcm",
                       "ao-pcm-file": output, "ao-pcm-waveheader": "no", "audio-format": "s16"}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                try:
                    player.play(origin.url, progress=progress, timeout=10)
                except AssertionError as error:
                    self.assertIn("playback did not reach EOF", str(error))
                finally:
                    release.set()
            self.assertTrue(sent.is_set())
            actual = output.read_bytes()
            self.assertGreater(len(actual), 0)
            if validator == "overlap":
                self.assertTrue(read.is_set())
            self.assertTrue(actual == origin.pcm[:len(actual)])
            # The valid copy can also complete the range before the client has
            # read the other one. Then the film goes on with only its bytes.
            if validator != "overlap" or not valid_first or len(actual) != len(origin.pcm):
                self.assertLessEqual(len(actual), missing + (32768 if validator == "overlap" else 0))

    def test_buffered_ranges_use_memory_instead_of_request_slots(self):
        # Hold both copies of the untouched range. Forty small
        # replies fit comfortably inside the 8 MiB budget.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1",
                   "curl-max-request-size": "64KiB", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000"}
        with Origin(size=9 << 20, latency=.01, per_lane=4 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            missing = None
            ahead = set()
            reached = []

            def hold(path, start):
                nonlocal missing
                if start >= 3 << 20 and missing is None:
                    missing = start
                if start == missing:
                    reached.append(origin.admission.wait_for(lambda: len(ahead) >= 40, timeout=4))
                elif missing is not None and start > missing:
                    ahead.add(start)
                    origin.admission.notify_all()

            origin.reject = hold
            result = player.play(origin.url, timeout=12)
            self.assertEqual(reached, [True, True])
            self.assertLessEqual(max(m["allocated-raw-bytes"] for _, m in result["samples"]), 8 << 20)
            self.assertEqual(result["metrics"]["competing-requests"], 1)

    def test_a_range_grant_fits_the_empty_packet_cache(self):
        # Stop at a full cache with space for many more ranges in the grant.
        # Only the independent transport baseline can remain beside it.
        mib = 1 << 20
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "pause": "yes", "curl-buffer-size": "512KiB",
                   "curl-max-request-size": "256KiB", "demuxer-max-bytes": "4MiB",
                   "demuxer-max-back-bytes": "0", "demuxer-readahead-secs": "1000"}
        with Origin(size=12 * mib, latency=.01, per_lane=0, etag='"v1"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=8, fixed_requests=8, delivery_bitrate=6144000)
            self.assertGreaterEqual(player.transport_control({
                "format": 2, "op": 1, "playback-epoch": 1,
                "joint-extra-grant-bytes": 64 * mib,
            }), 0)

            def full(metrics):
                cache = player.get("demuxer-cache-state") or {}
                return cache.get("fw-bytes", 0) >= 4 * mib and not metrics["active-requests"]

            metrics = player.play(origin.url, until=full, timeout=15)["metrics"]
            self.assertLessEqual(metrics["allocated-raw-bytes"], 512 << 10)
            self.assertLess(metrics["received-bytes"], len(origin.payload))
            self.assertGreater(metrics["started-requests"], 8)

    def test_changing_the_grant_does_not_wait_for_a_slow_lane(self):
        # Leave the last of four requests waiting for headers. With
        # enough room, the other lanes can start their next requests.
        for delta in (1, -1):
            with self.subTest(delta=delta), Origin(size=8 << 20, latency=.01) as origin, \
                    contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio",
                        "demuxer-rawaudio-rate": "192000"})) as player:
                origin.payload = origin.pcm
                player.configure(1, max_requests=4, fixed_requests=4, delivery_bitrate=6144000)
                waiting = set()
                changed = done = False

                def grant(amount):
                    self.assertGreaterEqual(player.transport_control({
                        "format": 2, "op": 1, "playback-epoch": 1,
                        "joint-extra-grant-bytes": amount,
                    }), 0)

                def hold(path, start):
                    if start >= 3 << 20 and not done:
                        waiting.add(start)
                        origin.admission.notify_all()
                        origin.admission.wait_for(
                            lambda: done or (changed and start != max(waiting)), timeout=10)

                def resize(current):
                    nonlocal changed, done
                    with origin.admission:
                        try:
                            self.assertTrue(origin.admission.wait_for(lambda: len(waiting) == 4, timeout=5))
                            grant((8 << 20) + delta)
                            changed = True
                            origin.admission.notify_all()
                            self.assertTrue(origin.admission.wait_for(lambda: len(waiting) > 4, timeout=4))
                        finally:
                            done = True
                            origin.admission.notify_all()

                grant(8 << 20)
                origin.reject = hold
                player.play(origin.url, loaded=resize, timeout=15)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_opening_refills_after_the_first_range(self):
        if self.repeated_far_away(20):
            return
        # A late tail must not idle the lanes that delivered the head.
        self.assertGreater(len(self.opening_requests_during_pause(384 << 10)), 4)

    def test_ten_uncached_jumps_share_the_open_connections(self):
        # Paced raw audio gives exact offsets. The cache cannot
        # satisfy the next seek, even if all eight lanes ran for .5 s.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "ao-null-untimed": "no", "curl-http-mode": "http1",
                   "demuxer-max-bytes": "12MiB", "demuxer-max-back-bytes": "0",
                   "curl-max-request-size": "1MiB", "curl-buffer-size": "4MiB",
                   "curl-parallel-requests": "8"}
        with Origin(size=72 << 20, latency=.04, per_lane=1 << 20,
                    etag='"v1"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            player.command("loadfile", origin.url)

            def metrics():
                return player.get("curl-transport-metrics")

            deadline = time.monotonic() + 6
            while not metrics()["playback-state-updates"] or (player.get("time-pos") or 0) <= 0:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            asked = []
            opened = origin.connections
            start = time.monotonic()
            for n in range(1, 11):
                index = len(origin.requests)
                player.command("seek", 9 * n, "absolute+exact")
                time.sleep(max(0, start + .5 * n - time.monotonic()))
                asked.append(sum(end - pos for pos, end in origin.requests[index:]))
                offset = 9 * n * 192000 * 4
                self.assertTrue(any(abs(pos - offset) < 256 << 10
                                    for pos, _ in origin.requests[index:]))
            new = origin.connections - opened
            # The release opened 38 connections.
            self.assertLessEqual(new, 30)
            # The first jump fills the ring. Each later one asks for its
            # first pictures only, however long the decoder took for them.
            self.assertLess(statistics.median(asked[1:]), 3 << 19)

    def film_with_its_index_at_the_end(self):
        if not shutil.which("ffmpeg"):
            self.skipTest("ffmpeg is required for the film")
        with tempfile.TemporaryDirectory() as directory:
            # Sound makes up the size. Without a picture mpv would seek, and
            # read the index, when it selects the track.
            film = pathlib.Path(directory) / "film.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1",
                            "-f", "lavfi", "-i", "testsrc=size=160x90:rate=10:duration=100",
                            "-f", "lavfi", "-i", "sine=sample_rate=192000:duration=100", "-c:v", "mpeg4",
                            "-threads", "1", "-g", "10", "-ac", "2", "-c:a", "pcm_s16le", str(film)],
                           check=True, timeout=60)
            return film.read_bytes()

    def jump_through(self, origin, jumps, pause):
        # As on the television. No jump finds its place in the cache.
        options = {"vid": "1", "vo": "null", "ao-null-untimed": "no", "curl-http-mode": "http1",
                   "demuxer-max-bytes": "12MiB", "demuxer-max-back-bytes": "0",
                   "curl-max-request-size": "1MiB", "curl-buffer-size": "4MiB",
                   "curl-parallel-requests": "8"}
        with contextlib.closing(Player(LIBRARY, **options)) as player:
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 8
            while (player.get("time-pos") or 0) < 1:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            before, opened, active = len(origin.requests), origin.connections, 0

            def at_the_place():
                # The first jump read the index, and only then went there.
                starts = [start for start, _ in origin.requests[before:]]
                index = next((n for n, start in enumerate(starts) if start > len(origin.payload) * .98), None)
                return index is not None and len(starts) > index + 1

            for n in range(1, jumps + 1):
                player.command("seek", 30 + 6 * n, "absolute+exact")
                until = time.monotonic() + pause
                while time.monotonic() < until:
                    if at_the_place():
                        active = max(active, player.get("curl-transport-metrics")["active-requests"])
                    time.sleep(.005)
            self.assertTrue(at_the_place())
            return active, origin.connections - opened

    def test_one_jump_uses_all_connections_after_reading_the_index(self):
        # The line is slow enough that the jump comes before the reserve is full.
        with Origin(size=4, latency=.05, per_lane=256 << 10, etag='"v1"') as origin:
            origin.payload = self.film_with_its_index_at_the_end()
            active, _ = self.jump_through(origin, 1, .7)
            self.assertGreater(active, 4)

    def test_ten_quick_jumps_in_such_a_film_save_connections(self):
        with Origin(size=4, latency=.05, per_lane=1 << 20, etag='"v1"') as origin:
            origin.payload = self.film_with_its_index_at_the_end()
            _, opened = self.jump_through(origin, 10, .5)
            self.assertLessEqual(opened, 24)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_distant_index_is_read_beside_the_film(self):
        # The index is a few KiB. While it is on its way the film goes on
        # loading on the connections it has.
        if self.repeated_far_away(150):
            return
        options = {"vid": "1", "vo": "null", "ao-null-untimed": "no", "curl-http-mode": "http1",
                   "demuxer-max-bytes": "48MiB", "curl-max-request-size": "1MiB",
                   "curl-buffer-size": "4MiB", "curl-parallel-requests": "8"}
        with Origin(size=4, per_lane=256 << 10, etag='"v1"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = self.film_with_its_index_at_the_end()
            during = []

            def hold(handler, start, end):
                if start < len(origin.payload) * .98 or during:
                    return False
                during.append(None)
                asked, opened = len(origin.requests), origin.connections
                time.sleep(2)
                during.append(len(origin.requests) - asked)
                during.append(origin.connections - opened)
                return False

            origin.range_response = hold
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 20
            while (player.get("time-pos") or 0) < 2:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            player.command("seek", 80, "absolute+exact")
            while len(during) < 3 or (player.get("time-pos") or 0) < 80:
                self.assertLess(time.monotonic(), deadline + 20, during)
                time.sleep(.02)
            self.assertGreaterEqual(during[1], 4)
            self.assertLessEqual(during[2], 2)

    def test_a_nearby_jump_waits_for_the_rest_of_the_first_reply(self):
        # A start elsewhere leaves the beginning after its head, as does an
        # index at the end. Closing the connection would cost a new one.
        options = {"curl-http-mode": "http1", "curl-max-request-size": "1MiB", "curl-parallel-requests": "8",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000, "start": "60"}
        with Origin(size=24 << 20, per_lane=16 << 20, latency=.001, etag='"v1"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            place = 60 * 48000 * 4
            there = []

            def note(handler, start, end):
                if start >= place // 2:
                    there.append(origin.connections)
                return False

            origin.range_response = note
            player.configure(1, max_requests=8, http_mode=2, direct_file=True, delivery_bitrate=150e6)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 20
            while not there:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            self.assertEqual(there[0], 1, origin.requests)

    def test_a_film_goes_on_without_its_index_request(self):
        # The one request beside the film fails. Its bytes are then asked for
        # like any other place, however often the server refuses the first way.
        if self.repeated_far_away(150):
            return
        options = {"vid": "1", "vo": "null", "ao-null-untimed": "no", "curl-http-mode": "http1",
                   "demuxer-max-bytes": "48MiB", "curl-max-request-size": "1MiB",
                   "curl-buffer-size": "4MiB", "curl-parallel-requests": "8"}
        film = self.film_with_its_index_at_the_end()
        for fault in ("refused", "silent", "cut", "closed"):
            with self.subTest(fault), \
                    Origin(size=4, per_lane=256 << 10, etag='"v1"', nagle=False) as origin:
                origin.payload = film
                player = Player(LIBRARY, **options)
                index, given_up = [], threading.Event()

                def reject(path, start):
                    if start >= len(film) * .98:
                        index.append(start)
                        if len(index) == 1 and fault in ("refused", "closed"):
                            return 503, None
                    return None

                def reply(handler, start, end):
                    if start < len(film) * .98 or len(index) > 1:
                        return False
                    if fault == "silent":
                        given_up.wait(20)
                        handler.close_connection = True
                        return True
                    handler.send_response(206)
                    handler.send_header("ETag", origin.etag)
                    handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(film)}")
                    handler.send_header("Content-Length", str(end - start))
                    handler.end_headers()
                    handler.wfile.write(film[start:start + 500])
                    handler.close_connection = True
                    return True

                origin.reject, origin.range_response = reject, reply
                player.configure(1, max_requests=8, delivery_bitrate=6144000)
                player.command("loadfile", origin.url)
                deadline = time.monotonic() + 20
                while (player.get("time-pos") or 0) < 2:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.02)
                player.command("seek", 80, "absolute+exact")
                while not index or (fault != "closed" and (player.get("time-pos") or 0) < 80.2):
                    self.assertLess(time.monotonic(), deadline + 20, index)
                    time.sleep(.02)
                given_up.set()
                if fault == "closed":
                    time.sleep(.5) # the refusal is there
                closing = threading.Thread(target=player.close, daemon=True)
                closing.start()
                closing.join(10)
                self.assertFalse(closing.is_alive(), "closing hangs")

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_missing_seek_tail_gets_the_next_free_lane(self):
        if self.repeated_far_away(20):
            return
        # After the probe the first three ranges are 64 KiB each. Hold
        # the last 16 KiB of the third while the earlier lanes finish.
        tail = None
        options = {"initial_requests": 4, "delivery_bitrate": 6144000,
                   "cache-pause-initial": "yes", "cache-pause-wait": "1",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "demuxer-max-bytes": "4MiB", "demuxer-readahead-secs": "5"}
        with Origin(size=12 << 20, latency=.01, per_lane=4 << 20,
                    etag='"v1"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            attempts = []

            def record(path, start):
                nonlocal tail
                if start >= 8 << 20 and tail is None:
                    tail = start + (432 << 10)
                    origin.pause = (tail, .8)
                if start == tail and origin.pause_started.is_set() and not origin.pause_window:
                    attempts.append(len(origin.requests))
                    origin.pause = None  # only the original request is slow

            def jump(current):
                deadline = time.monotonic() + 3
                while not current.get("curl-transport-metrics")["playback-state-updates"]:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.02)
                current.command("seek", 13, "absolute+exact")

            origin.reject = record
            metrics = player.play(origin.url, loaded=jump, timeout=12)["metrics"]
            self.assertTrue(origin.pause_started.is_set())
            self.assertEqual(len(attempts), 1)
            self.assertEqual(metrics["retry-attempts"], 0)
            self.assertEqual(metrics["competing-requests"], 1)
            self.assertEqual(origin.requests[attempts[0]], (tail, tail + (16 << 10)))
            self.assertEqual(origin.if_ranges[attempts[0]], '"v1"')

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_probe_gets_a_short_first_refill(self):
        # The learned parallel batch needs a path outside the nearby
        # single-connection opening.
        if self.repeated_far_away(20):
            return
        with Origin(size=6 << 20, latency=.025, per_lane=4 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-max-request-size": "1MiB",
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
            origin.payload = origin.pcm
            sample = {"requests": 4, "http-version": 11, "range-bytes": 512 << 10,
                      "ordered-bytes-per-second": 4000000, "ttfb-ms": 25.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3,
                      "demand-bps": 2000000, "winner": 1}
            player.configure(1, max_requests=4, delivery_bitrate=2000000.,
                             primary_origin=origin.url.rsplit("/", 1)[0], transport_samples=[sample])
            player.play(origin.url)
            ranges = sorted(set(origin.requests))
            self.assertEqual(ranges[1][1] - ranges[1][0], 512 << 10, ranges[:9])
            self.assertLessEqual(ranges[4][1] - ranges[4][0], 256 << 10)

    def test_ready_cache_wakes_the_player(self):
        # A burst takes the queue across the wait threshold. Observe the
        # pause edges without issuing periodic commands that wake the core.
        delays = []
        options = {"cache-pause-initial": "yes", "cache-pause-wait": "1.2",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                   "demuxer-max-bytes": "2MiB", "demuxer-readahead-secs": "8",
                   "curl-max-request-size": "0", "ao-null-untimed": "no"}
        for hold in (.27, .3, .32, .34, .36, .42, .46):
            with Origin(size=4 << 20, pause=(128 << 10, hold), per_lane=2 << 20) as origin, \
                    contextlib.closing(Player(LIBRARY, **options)) as player:
                origin.payload = origin.pcm
                observe = player.lib.mpv_observe_property
                observe.argtypes = (ctypes.c_void_p, ctypes.c_uint64, ctypes.c_char_p, ctypes.c_int)
                player.check(observe(player.handle, 1, b"paused-for-cache", 3), "observe")
                player.command("loadfile", origin.url)
                paused = False
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    event = player.lib.mpv_wait_event(player.handle, .5).contents
                    if event.id != 22 or event.userdata != 1:
                        continue
                    if player.get("paused-for-cache"):
                        paused = True
                    elif paused:
                        self.assertIsNotNone(origin.pause_window)
                        delays.append(time.monotonic() - origin.pause_window[1])
                        break
                else:
                    self.fail("missing cache pause or resume")
        # Allow sporadic scheduling delays. A core waiting for its regular
        # 200 ms tick misses this margin across multiple staggered bursts.
        self.assertLess(sorted(delays)[-2], .1, delays)

    def test_cache_pause_bounds_busy_server_with_media_in_hand(self):
        # At 192000 bytes/s the first two ranges leave about two seconds
        # after priming audio. Neither a film nor a live body with no known
        # end can consume that reserve while waiting for four seconds.
        for live in (False, True):
            with self.subTest(live=live), Origin(size=4 << 20, unknown_size=live,
                    latency=.01, per_lane=1 << 20) as origin, contextlib.closing(Player(LIBRARY, **{
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                        "cache-pause": "yes", "cache-pause-initial": "yes", "cache-pause-wait": "4",
                        "demuxer-max-bytes": "4MiB", "demuxer-readahead-secs": "8",
                        "ao-null-untimed": "no", "curl-fixed-requests": "1"})) as player:
                busy = threading.Event()

                def reject(path, start):
                    if start >= 512 << 10:
                        busy.set()
                        return 503, None

                def check_wait(p):
                    self.assertTrue(busy.wait(5))
                    self.assertTrue(p.get("paused-for-cache"))
                    self.assertTrue(1 < p.get("demuxer-cache-duration") < 4)

                origin.reject = reject
                with self.assertRaisesRegex(AssertionError, "reason=4, error=-21"):
                    player.play(origin.url, loaded=check_wait, timeout=23)

    def test_exhausted_server_errors_are_not_eof(self):
        with Origin(size=8 << 20, latency=.004, per_lane=8 << 20) as origin:
            origin.reject = lambda path, start: (503, None) if start >= 6 << 20 else None
            with contextlib.closing(Player(LIBRARY, **{"curl-max-retries": "1",
                    "curl-fixed-requests": "4"})) as player:
                started = time.monotonic()
                with self.assertRaisesRegex(AssertionError, "reason=4, error=-21"):
                    player.play(origin.url, timeout=22)
                self.assertGreaterEqual(time.monotonic() - started, 14.9)

    def test_corrective_seeks_do_not_restart_an_outage(self):
        with Origin(size=32 << 20, latency=.005, per_lane=16 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "1",
                    "curl-buffer-size": "512KiB"})) as player:
            dry = threading.Event()

            def reject(path, start):
                if start >= 6 << 20:
                    dry.set()
                    return 503, None

            def chase_clock(p):
                self.assertTrue(dry.wait(3))
                for second in range(40, 53, 3):
                    time.sleep(2)
                    p.command("seek", second, "absolute+exact")

            origin.reject = reject
            with self.assertRaisesRegex(AssertionError, "reason=4, error=-21"):
                player.play(origin.url, loaded=chase_clock, timeout=20)

    def test_external_audio_read_error_reaches_player(self):
        with Origin(size=8 << 20, latency=.005, per_lane=8 << 20) as origin, \
                tempfile.TemporaryDirectory() as directory:
            main = pathlib.Path(directory) / "local.wav"
            main.write_bytes(origin.payload)
            origin.reject = lambda path, start: (403, None) if start >= 6 << 20 else None
            with contextlib.closing(Player(LIBRARY, aid="2")) as player:
                keep = []
                tracks = encode([origin.url], keep)
                player.check(player.lib.mpv_set_property(
                    player.handle, b"audio-files", 6, ctypes.byref(tracks)), "audio-files")
                with self.assertRaisesRegex(AssertionError, "reason=4, error=-"):
                    player.play(str(main), timeout=8)
                self.assertGreater(len(origin.tokens), len(origin.requests))

    def test_prefetched_episode_takes_over_the_main_stream(self):
        options = {"prefetch-playlist": "yes", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "4MiB", "demuxer-readahead-secs": "6",
                   "curl-parallel-requests": "8"}
        with Origin(size=2 << 20, latency=.01) as first, \
                Origin(size=24 << 20, latency=.02, per_lane=2 << 20) as second, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            first.payload, second.payload = first.pcm, second.pcm
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            player.command("loadfile", first.url)
            player.command("loadfile", second.url, "append")

            def wait_for(condition):
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline:
                    metrics = player.get("curl-transport-metrics")
                    if metrics and condition(metrics):
                        return metrics
                    player.lib.mpv_wait_event(player.handle, .025)
                self.fail("playlist did not advance with the prefetched stream")

            before = wait_for(lambda m: len(m["streams"]) == 2 and len(second.requests) > 1)
            self.assertEqual(player.get("playlist-pos"), 0)
            playing = before["stream-id"]
            prepared, = [s["stream-id"] for s in before["streams"] if s["stream-id"] != playing]
            after = wait_for(lambda m: player.get("playlist-pos") == 1 and
                             len(m["streams"]) == 1 and (player.get("time-pos") or 0) > 0)
            self.assertEqual(after["streams"][0]["stream-id"], prepared)
            self.assertEqual(after["stream-id"], prepared)
            # An uncached jump must use the main file's demand.
            player.command("seek", 24, "absolute+exact")
            wait_for(lambda m: (player.get("time-pos") or 0) > 24 and m["selected-requests"] == 8)

    def test_prefetched_episode_takes_the_settings_made_for_it(self):
        # The host describes the next film after it was prepared and before it
        # plays. Its learned count belongs to this film.
        options = {"prefetch-playlist": "yes", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "4MiB", "demuxer-readahead-secs": "6",
                   "curl-parallel-requests": "8", "curl-http-mode": "http1"}
        with Origin(size=3 << 20, latency=.01) as first, \
                Origin(size=24 << 20, latency=.02, per_lane=2 << 20) as second, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            first.payload, second.payload = first.pcm, second.pcm
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            player.command("loadfile", first.url)
            player.command("loadfile", second.url, "append")
            sample = {"requests": 7, "http-version": 11, "range-bytes": 64 << 10,
                      "ordered-bytes-per-second": 5000000, "ttfb-ms": 20.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3,
                      "demand-bps": 6144000, "winner": 1}
            deadline = time.monotonic() + 12
            described = False
            counts = set()
            while time.monotonic() < deadline and not (counts and (player.get("time-pos") or 0) > 2):
                metrics = player.get("curl-transport-metrics")
                if metrics and not described and len(metrics["streams"]) == 2 and len(second.requests) > 1:
                    player.configure(2, max_requests=8, delivery_bitrate=6144000, explore=False,
                                     primary_origin=second.url.rsplit("/", 1)[0], transport_samples=[sample])
                    described = True
                elif metrics and described and player.get("playlist-pos") == 1:
                    counts.add(metrics["selected-requests"])
                player.lib.mpv_wait_event(player.handle, .01)
            self.assertTrue(described)
            self.assertIn(7, counts)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_distant_file_without_a_declared_rate_plans_before_the_first_frame(self):
        if self.repeated_far_away(400):
            return
        if not shutil.which("ffmpeg"):
            self.skipTest("ffmpeg is required for the film")
        # Make the first picture larger than the opening range. The header
        # can size the batch before either the index or the picture arrives.
        with tempfile.TemporaryDirectory() as directory:
            film = pathlib.Path(directory) / "film.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1", "-f", "lavfi", "-i",
                            "testsrc2=size=1280x720:rate=6:duration=2,noise=alls=60:allf=t",
                            "-c:v", "libx264", "-preset", "ultrafast", "-qp", "0", "-threads", "1",
                            str(film)], check=True, timeout=30)
            content = film.read_bytes()
        options = {"vid": "1", "vo": "null", "demuxer": "mkv",
                   "demuxer-max-bytes": "32MiB", "curl-http-mode": "http1",
                   "curl-parallel-requests": "32", "curl-buffer-size": "4MiB", "curl-max-request-size": "4MiB"}
        with Origin(size=4, latency=.005, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = content
            release = threading.Event()

            def hold(start):
                if start > 0:
                    release.wait(20)

            origin.before_body = hold
            player.configure(1, max_requests=32, http_mode=2)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 15
            try:
                while time.monotonic() < deadline:
                    metrics = player.get("curl-transport-metrics")
                    if metrics and metrics["requested-range-grant-bytes"] >= 16 << 20:
                        break
                    event = player.lib.mpv_wait_event(player.handle, .02).contents
                    self.assertNotEqual(event.id, 7)
                self.assertGreaterEqual(metrics["requested-range-grant-bytes"], 16 << 20)
                self.assertGreaterEqual(metrics["selected-requests"], 16)
                self.assertAlmostEqual(metrics["playback-demand-bits-per-second"], len(content) * 8 / 2, delta=1)
                self.assertFalse(player.get("video-frame-info"))
            finally:
                release.set()

    @unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg")
    def test_a_single_picture_with_sound_is_still_an_image(self):
        with tempfile.TemporaryDirectory() as directory:
            film = pathlib.Path(directory) / "still.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1", "-f", "lavfi",
                            "-i", "color=size=320x180:rate=1:duration=1", "-f", "lavfi",
                            "-i", "anullsrc=r=48000:cl=stereo:d=6", "-c:a", "aac",
                            "-c:v", "libx264", "-threads", "1", str(film)], check=True, timeout=30)
            with contextlib.closing(Player(LIBRARY, vid="1", vo="null", pause="yes", demuxer="mkv")) as player:
                player.command("loadfile", str(film))
                self.wait(lambda: player.get("track-list"), 10)
                tracks = player.get("track-list")
                self.assertEqual([t["image"] for t in tracks if t["type"] == "video"], [True])

    @unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg")
    def test_a_nearby_film_does_not_seek_to_cues_while_opening(self):
        with tempfile.TemporaryDirectory() as directory:
            film = pathlib.Path(directory) / "film.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1", "-f", "lavfi", "-i",
                            "testsrc2=size=1280x720:rate=6:duration=2,noise=alls=60:allf=t",
                            "-c:v", "libx264", "-preset", "ultrafast", "-qp", "8", "-g", "2",
                            "-threads", "1", str(film)], check=True, timeout=30)
            content = film.read_bytes()
        cues = content.rfind(bytes.fromhex("1c53bb6b"))
        self.assertGreater(cues, len(content) - (64 << 10))
        options = {"vid": "1", "vo": "null", "demuxer": "mkv", "curl-http-mode": "http1",
                   "curl-buffer-size": "4MiB", "curl-parallel-requests": "8"}
        with Origin(size=4, latency=.002, per_lane=8 << 20, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = content
            player.configure(1, max_requests=8, http_mode=2, direct_file=True)
            player.play(origin.url, timeout=20)
            self.assertNotIn(cues, [start for start, end in origin.requests])

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc") and shutil.which("ffmpeg"),
                         "needs ffmpeg and a network of its own")
    def test_a_distant_index_can_replace_a_picture_except_for_x264_444(self):
        if self.repeated_far_away(300):
            return
        for fmt in ["yuv420p", "yuv444p"]:
            with self.subTest(fmt=fmt), tempfile.TemporaryDirectory() as directory:
                film = pathlib.Path(directory) / "film.mkv"
                subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1", "-f", "lavfi", "-i",
                                "testsrc2=size=1280x720:rate=6:duration=2,noise=alls=60:allf=t",
                                "-pix_fmt", fmt, "-c:v", "libx264", "-preset", "ultrafast", "-qp", "8",
                                "-g", "2", "-threads", "1", str(film)], check=True, timeout=30)
                content = film.read_bytes()
                if fmt == "yuv444p":
                    # The decoder needs the build number in the first packet for old x264.
                    content, count = re.subn(rb"x264 - core \d{3}", b"x264 - core 148", content, count=1)
                    self.assertEqual(count, 1)
                options = {"vid": "1", "vo": "null", "demuxer": "mkv", "pause": "yes",
                           "curl-http-mode": "http1", "curl-parallel-requests": "16",
                           "curl-buffer-size": "4MiB", "curl-max-request-size": "4MiB"}
                with Origin(size=4, latency=.005, etag='"film"', nagle=False) as origin, \
                        contextlib.closing(Player(LIBRARY, **options)) as player:
                    origin.payload = content
                    release = threading.Event()

                    def hold(start):
                        if 0 < start < len(content) // 2 and fmt == "yuv420p":
                            release.wait(20)

                    origin.before_body = hold
                    player.configure(1, max_requests=16, http_mode=2, delivery_bitrate=90000000.)
                    player.command("loadfile", origin.url)
                    try:
                        end = time.monotonic() + 12
                        while time.monotonic() < end:
                            event = player.lib.mpv_wait_event(player.handle, .05).contents
                            self.assertNotEqual(event.id, 7)
                            if event.id == 8:  # MPV_EVENT_FILE_LOADED
                                break
                        else:
                            self.fail("opening waited for the rest of the first picture")
                        if fmt == "yuv444p":
                            metrics = player.get("curl-transport-metrics")
                            self.assertGreater(metrics["consumer-delivered-bytes"], 256 << 10)
                        tracks = player.get("track-list")
                        self.assertEqual([t["image"] for t in tracks if t["type"] == "video"], [False])
                    finally:
                        release.set()

    def test_sound_alone_still_needs_the_whole_film_file(self):
        if not shutil.which("ffmpeg"):
            self.skipTest("ffmpeg is required for the film")
        with tempfile.TemporaryDirectory() as directory:
            film = pathlib.Path(directory) / "film.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1",
                            "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=40",
                            "-f", "lavfi", "-i", "sine=duration=40", "-c:v", "mpeg4", "-threads", "1",
                            "-b:v", "3M", "-minrate", "3M", "-maxrate", "3M", "-bufsize", "1M", "-g", "25",
                            "-c:a", "aac", "-b:a", "64k", str(film)], check=True, timeout=60)
            content = film.read_bytes()
        rate = len(content) * 8 / 40
        # The app takes the picture away behind another one, or never had it.
        for declared, hidden in ((0, True), (rate, False)):
            with self.subTest(hidden=hidden), Origin(size=4, latency=.01) as origin, \
                    contextlib.closing(Player(LIBRARY, vid="1" if hidden else "no", vo="null", **{
                        "ao-null-untimed": "no", "demuxer-max-bytes": "2MiB",
                        "demuxer-readahead-secs": "4"})) as player:
                origin.payload = content
                if declared:
                    player.configure(1, max_requests=8, delivery_bitrate=int(declared))
                player.command("loadfile", origin.url)
                deadline = time.monotonic() + 25
                while (player.get("time-pos") or 0) < 5 and time.monotonic() < deadline:
                    player.lib.mpv_wait_event(player.handle, .05)
                if hidden:
                    player.check(player.lib.mpv_set_property_string(player.handle, b"vid", b"no"), "vid")
                while (player.get("time-pos") or 0) < 15 and time.monotonic() < deadline:
                    player.lib.mpv_wait_event(player.handle, .05)
                self.assertGreaterEqual(player.get("time-pos") or 0, 15)
                metrics = player.get("curl-transport-metrics")
                self.assertGreater(metrics["playback-demand-bits-per-second"], rate / 2)

    def test_a_conversion_ceiling_is_not_a_playback_floor(self):
        # A server can allow 20 Mbit/s but actually deliver 1.536 Mbit/s.
        # Only an average of the delivered bytes or a direct file's rate
        # should survive several seconds of lower measured demand.
        for facts, expected in (({}, 1536000), ({"direct_file": True}, 20000000),
                                ({"delivery_size_bytes": 5000000, "delivery_duration_seconds": 10.}, 4000000)):
            with self.subTest(facts=facts), Origin(size=2 << 20, latency=.005, unknown_size=True) as origin, \
                    contextlib.closing(Player(LIBRARY, demuxer="rawaudio", **{
                        "demuxer-rawaudio-rate": "48000", "ao-null-untimed": "no"})) as player:
                origin.payload = origin.pcm
                player.configure(1, max_requests=4, delivery_bitrate=20000000, **facts)
                player.command("loadfile", origin.url)
                deadline = time.monotonic() + 15
                while (player.get("time-pos") or 0) < 4:
                    self.assertLess(time.monotonic(), deadline)
                    player.lib.mpv_wait_event(player.handle, .05)
                demand = player.get("curl-transport-metrics")["playback-demand-bits-per-second"]
                self.assertAlmostEqual(demand, expected, delta=expected * .05)

    def test_the_next_file_starts_without_the_rate_of_the_last(self):
        with Origin(size=12 << 20, latency=.01) as first, Origin(size=4 << 20, latency=.5) as second, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio", "ao-null-untimed": "no",
                    "demuxer-rawaudio-rate": "192000", "demuxer-readahead-secs": "6",
                    "curl-parallel-requests": "8"})) as player:
            first.payload, second.payload = first.pcm, second.pcm
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            player.command("loadfile", first.url)
            deadline = time.monotonic() + 15
            while (player.get("time-pos") or 0) < 4 and time.monotonic() < deadline:
                player.lib.mpv_wait_event(player.handle, .05)
            self.assertGreater(player.get("curl-transport-metrics")["playback-demand-bits-per-second"], 5000000)
            player.configure(2, max_requests=8, delivery_bitrate=1536000)
            player.command("loadfile", second.url, "replace", "-1", "demuxer-rawaudio-rate=48000")
            seen = []
            while time.monotonic() < deadline and not (seen and (player.get("time-pos") or 0) > 1):
                metrics = player.get("curl-transport-metrics")
                if metrics and second.requests and player.get("path") == second.url:
                    seen.append((metrics["playback-demand-bits-per-second"], metrics["playback-state-updates"],
                                 metrics["playback-buffer-seconds"]))
                player.lib.mpv_wait_event(player.handle, .01)
            self.assertTrue(seen)
            self.assertEqual(seen[0], (1536000, 0, 0))
            self.assertLess(max(demand for demand, _, _ in seen), 3000000)

    def test_an_episode_prepared_long_before_takes_its_settings(self):
        # Its start was over before the film before it ended.
        sample = {"requests": 7, "http-version": 11, "range-bytes": 64 << 10,
                  "ordered-bytes-per-second": 5000000, "ttfb-ms": 20.0,
                  "source": 2, "samples": 3, "demand-bps": 6144000, "winner": 1}
        for fixed in (0, 3):
            with self.subTest(fixed=fixed), Origin(size=7 << 20, latency=.01) as first, \
                    Origin(size=24 << 20, latency=.02, per_lane=256 << 10) as second, \
                    contextlib.closing(Player(LIBRARY, **{
                        "prefetch-playlist": "yes", "demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                        "ao-null-untimed": "no", "demuxer-max-bytes": "4MiB", "demuxer-readahead-secs": "6",
                        "curl-parallel-requests": "8", "curl-http-mode": "http1"})) as player:
                first.payload, second.payload = first.pcm, second.pcm
                player.configure(1, max_requests=8, delivery_bitrate=6144000)
                player.command("loadfile", first.url)
                player.command("loadfile", second.url, "append")
                deadline = time.monotonic() + 25
                prepared = described = None
                counts, reasons = set(), set()
                while time.monotonic() < deadline and not (
                        player.get("playlist-pos") == 1 and (player.get("time-pos") or 0) > 9):
                    if prepared is None and len(second.requests) > 1:
                        prepared = time.monotonic()
                    if prepared and not described and time.monotonic() - prepared > 3:
                        self.assertEqual(player.get("playlist-pos"), 0)
                        player.configure(2, max_requests=8, delivery_bitrate=6144000, explore=False,
                                         fixed_requests=fixed,
                                         primary_origin=second.url.rsplit("/", 1)[0],
                                         transport_samples=[{**sample, "updated-at-ms": int(time.time() * 1000)}])
                        described = True
                    metrics = player.get("curl-transport-metrics")
                    if player.get("playlist-pos") == 1:
                        counts.add(metrics["selected-requests"])
                        reasons.update(s["last-reason"] for s in metrics["streams"])
                    player.lib.mpv_wait_event(player.handle, .02)
                self.assertTrue(described)
                self.assertIn(fixed or 7, counts)
                if fixed:
                    self.assertEqual(metrics["selected-requests"], fixed)
                # A busy machine may need another count, but never out of curiosity.
                self.assertNotIn(5, reasons)  # MP_CURL_REASON_EXPLORE

    def test_one_nearby_connection_gets_help_only_for_the_missing_suffix(self):
        # Try both the ring at the opening and a later queue entry. A
        # refusal of the second request must leave the first one alive.
        for first in (0, 1 << 20):
            for refuse in (False, True):
                with self.subTest(first=first, refuse=refuse), tempfile.TemporaryDirectory() as tmp, \
                        Origin(size=3 << 20, latency=.002, per_lane=16 << 20, etag='"film"') as origin:
                    origin.payload = origin.pcm
                    offset = first + (64 << 10)
                    origin.pause = (offset, 1.5)
                    attempts = []

                    def second(path, start):
                        if first < start < first + (256 << 10):
                            attempts.append(start)
                            # Only the first connection is stalled.
                            origin.pause = None
                            if refuse:
                                return 503, 10

                    origin.reject = second
                    output = pathlib.Path(tmp) / "actual.pcm"
                    options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "65536",
                               "ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no",
                               "audio-format": "s16"}
                    with contextlib.closing(Player(LIBRARY, **options)) as player:
                        player.configure(1, max_requests=4, delivery_bitrate=2097152.)
                        result = player.play(origin.url, timeout=12)
                    self.assertTrue(origin.pause_started.is_set())
                    self.assertEqual(attempts, [offset])
                    self.assertEqual(result["metrics"]["competing-requests"], 1)
                    self.assertEqual(result["metrics"]["peak-active-requests"], 2)
                    self.assertTrue(output.read_bytes() == origin.pcm)
                    if not refuse:
                        index = origin.requests.index((offset, first + (256 << 10)))
                        self.assertEqual(origin.if_ranges[index], '"film"')

    def partial_reply(self, origin, handler, start, end, sent=0):
        # The headers of a whole reply, and only the first bytes of its body.
        handler.send_response(206)
        handler.send_header("ETag", origin.etag)
        handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
        handler.send_header("Content-Length", str(end - start))
        handler.end_headers()
        handler.wfile.write(origin.payload[start:start + sent])
        handler.wfile.flush()

    def play_to_file(self, origin, timeout=20, **options):
        # Every byte in order, not just as many of them.
        with tempfile.TemporaryDirectory() as tmp:
            output = pathlib.Path(tmp) / "actual.pcm"
            options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "65536", "ao": "pcm",
                       "ao-pcm-file": output, "ao-pcm-waveheader": "no", "audio-format": "s16",
                       **options}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=4, http_mode=2, direct_file=True,
                                 delivery_bitrate=2097152.)
                result = player.play(origin.url, timeout=timeout)
            self.assertTrue(output.read_bytes() == origin.payload, origin.requests)
            return result

    def test_slow_nearby_answers_are_not_asked_for_twice(self):
        # A busy server takes time to find each piece, then sends it all.
        with Origin(size=8 << 20, latency=.002, per_lane=0, etag='"film"') as origin:
            origin.payload = origin.pcm

            def lookup(handler, start, end):
                if start >= 1 << 20:
                    time.sleep(.5)

            origin.range_response = lookup
            result = self.play_to_file(origin, **{"curl-max-request-size": "4MiB"})
            self.assertEqual(result["metrics"]["competing-requests"], 0, origin.requests)
            self.assertEqual(sum(end - start for start, end in origin.requests), len(origin.payload))

    def test_a_waking_disk_nearby_costs_one_more_request(self):
        # It falls asleep twice. Nobody else has the piece any sooner.
        with Origin(size=6 << 20, latency=.002, per_lane=0, etag='"film"') as origin:
            origin.payload = origin.pcm
            asleep = {1 << 20, 4 << 20}
            awake = {}

            def disk(handler, start, end):
                for place in asleep:
                    if start <= place < end:
                        ready = awake.setdefault(place, time.monotonic() + 2)
                        time.sleep(max(0, ready - time.monotonic()))

            origin.range_response = disk
            self.play_to_file(origin)
            for place in asleep:
                self.assertLessEqual(sum(a <= place < b for a, b in origin.requests), 2, origin.requests)
            self.assertLessEqual(sum(b - a for a, b in origin.requests), len(origin.payload) + (512 << 10))

    def play_nearby(self, origin, timeout=30, progress=None, **options):
        # In real time, with room for most of the film.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "65536", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "8MiB", "demuxer-readahead-secs": "60", "speed": "4",
                   "audio-pitch-correction": "no", **options}
        with contextlib.closing(Player(LIBRARY, **options)) as player:
            player.configure(1, max_requests=4, http_mode=2, direct_file=True, delivery_bitrate=2097152.)
            result = player.play(origin.url, timeout=timeout, progress=progress)
        self.assertEqual(result["metrics"]["consumer-delivered-bytes"], len(origin.payload))
        return result

    def test_a_nearby_film_that_ran_dry_moves_as_soon_as_its_opening_is_there(self):
        # Of a light film the beginning of the opening is enough to play. It
        # stands while both replies pause, and never again after them.
        with Origin(size=1 << 20, latency=.002, per_lane=0, etag='"film"') as origin:
            origin.payload = origin.pcm
            complete, stood = [], []

            def stalled(handler, start, end):
                if start >= 256 << 10:
                    return False
                sent = 0 if start else 192 << 10
                self.partial_reply(origin, handler, start, end, sent)
                time.sleep(3)
                complete.append(time.monotonic())
                handler.wfile.write(origin.payload[start + sent:end])
                return True

            origin.range_response = stalled
            result = self.play_nearby(origin, speed=1, progress=lambda player, position: stood.append(
                (time.monotonic(), player.get("paused-for-cache"))))
            self.assertEqual(sum(a < 256 << 10 for a, _ in origin.requests), 2, origin.requests)
            dry = [when for when, paused in stood if paused]
            self.assertTrue(dry and dry[0] < complete[0], stood)
            self.assertLess(dry[-1] - complete[0], 1)

    def play_without_a_rate(self, origin, **options):
        # The opening stops within the header. Until it goes on nobody knows
        # the rate of the film, and the other connections fill the queue.
        with tempfile.TemporaryDirectory() as tmp:
            output = pathlib.Path(tmp) / "actual.pcm"
            options = {"ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no",
                       "audio-format": "s16", **options}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=4, http_mode=2, direct_file=True)
                result = player.play(origin.url, timeout=25)
            self.assertTrue(output.read_bytes() == origin.pcm, origin.requests)
        self.assertEqual(result["metrics"]["competing-requests"], 1)
        self.assertGreaterEqual(result["metrics"]["peak-active-requests"], 3)
        return result["seconds"]

    def test_an_unanswered_copy_of_the_opening_does_not_end_the_film(self):
        # Others are served meanwhile. That must not look like a connection
        # which the server keeps waiting: nobody takes up a retry of a copy.
        with Origin(size=8 << 20, latency=.002, per_lane=0, etag='"film"') as origin:
            copied, done = threading.Event(), threading.Event()
            self.addCleanup(done.set)

            def reply(handler, start, end):
                if start == 20:
                    copied.set()
                    done.wait(25)
                    handler.close_connection = True
                    return True
                if start:
                    return False
                self.partial_reply(origin, handler, start, end, 20)
                copied.wait(10)
                time.sleep(3)
                handler.wfile.write(origin.payload[20:end])
                return True

            origin.range_response = reply
            # Too little for the header and what the demuxer reads with it.
            seconds = self.play_without_a_rate(origin, **{"curl-buffer-size": "1MiB"})
            self.assertTrue(copied.is_set())
            self.assertLess(seconds, 10)

    def test_the_copy_of_the_opening_outlives_the_first_reply(self):
        # The first connection breaks while the second one already delivers.
        # Nothing is asked for a third time unless that one breaks as well.
        for both in False, True:
            with self.subTest(both=both), \
                    Origin(size=3 << 20, latency=.002, per_lane=0, etag='"film"') as origin:
                origin.payload = origin.pcm
                delivering = threading.Event()

                def reply(handler, start, end):
                    if start >= 256 << 10 or len([r for r in origin.requests if r[0] < 256 << 10]) > 2:
                        return False
                    self.partial_reply(origin, handler, start, end, 16384 if start else 65536)
                    if start:
                        delivering.set()
                        time.sleep(.15)
                        if not both:
                            handler.wfile.write(origin.payload[start + 16384:end])
                        handler.close_connection = both
                    else:
                        delivering.wait(4)
                        time.sleep(.075)
                        handler.close_connection = True
                    return True

                origin.range_response = reply
                self.play_to_file(origin)
                opening = [r for r in origin.requests if r[0] < 256 << 10]
                self.assertEqual(len(opening), 3 if both else 2, origin.requests)

    def test_a_nearby_film_that_ran_dry_goes_on_with_several_connections(self):
        # One connection carries a third of the film. Near by it starts alone.
        with Origin(size=6 << 20, latency=.002, per_lane=350 << 10, etag='"film"', nagle=False) as origin:
            origin.payload = origin.pcm
            result = self.play_nearby(origin, timeout=40, **{"curl-buffer-size": "4MiB"})
            metrics = result["metrics"]
            self.assertGreaterEqual(metrics["peak-active-requests"], 3)
            self.assertEqual(origin.active, 0)

    def test_a_learned_single_connection_does_not_wait_out_a_stall(self):
        # The count and the waiting time come from another evening.
        sample = {"requests": 1, "http-version": 11, "range-bytes": 256 << 10,
                  "ordered-bytes-per-second": 5000000, "ttfb-ms": 800.0, "source": 2, "samples": 3,
                  "demand-bps": 6144000, "winner": 1, "updated-at-ms": int(time.time() * 1000)}
        with Origin(size=6 << 20, latency=.002, per_lane=4 << 20, pause=(100 << 10, 3)) as origin, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                    "curl-parallel-requests": "8", "curl-http-mode": "http1"})) as player:
            origin.payload = origin.pcm
            asked = []
            origin.reject = lambda path, start: asked.append(time.monotonic())
            player.configure(1, max_requests=8, delivery_bitrate=6144000,
                             primary_origin=origin.url.rsplit("/", 1)[0], transport_samples=[sample])
            result = player.play(origin.url, timeout=20)
            self.assertTrue(origin.pause_started.is_set())
            self.assertLess(asked[1] - asked[0], .8)
            self.assertLess(max(metrics["ttfb-ms"] for _, metrics in result["samples"]), 300)

    def test_full_main_cache_does_not_hide_busy_external_audio(self):
        if not shutil.which("ffmpeg"):
            self.skipTest("ffmpeg is required for the local video track")
        with Origin(size=16 << 20, latency=.005, per_lane=16 << 20) as origin, \
                tempfile.TemporaryDirectory() as directory:
            main = pathlib.Path(directory) / "local.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-filter_threads", "1", "-f", "lavfi", "-i",
                            "testsrc=size=160x90:rate=10:duration=85", "-c:v", "mpeg4",
                            "-threads", "1", "-g", "10", str(main)], check=True, timeout=15)
            busy = threading.Event()
            origin.reject = lambda path, start: (503, None) if busy.is_set() else None

            def jump(player):
                deadline = time.monotonic() + 5
                while (player.get("time-pos") or 0) < 1:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.025)
                busy.set()
                player.command("seek", 50, "absolute+exact")

            with contextlib.closing(Player(LIBRARY, vid="1", vo="null", **{"ao-null-untimed": "no",
                    "demuxer-max-bytes": "3MiB", "curl-buffer-size": "512KiB",
                    "cache": "yes", "demuxer-readahead-secs": "20"})) as player:
                keep = []
                tracks = encode([origin.url], keep)
                player.check(player.lib.mpv_set_property(
                    player.handle, b"audio-files", 6, ctypes.byref(tracks)), "audio-files")
                with self.assertRaisesRegex(AssertionError, "reason=4, error=-21"):
                    player.play(str(main), loaded=jump, timeout=26)

    def test_retry_after_cannot_extend_the_outage_deadline(self):
        with Origin(size=4096) as origin, contextlib.closing(Player(LIBRARY)) as player:
            origin.reject = lambda path, start: (503, 60)
            started = time.monotonic()
            with self.assertRaisesRegex(AssertionError, "before file-loaded: error=-21"):
                player.play(origin.url, timeout=20)
            self.assertGreaterEqual(time.monotonic() - started, 4.9)
            self.assertLess(time.monotonic() - started, 10)
            self.assertEqual(len(origin.tokens), 2)

    def test_an_old_outage_does_not_end_the_film_later(self):
        # The reader waits out a first outage. Long after it, a connection
        # that gets no answer makes its range pending again.
        options = {"curl-fixed-requests": "2", "curl-http-mode": "http1",
                   "curl-max-request-size": "64KiB", "curl-buffer-size": "512KiB",
                   "ao-null-untimed": "no", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        with Origin(size=7 << 19, latency=.005, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            outage = []
            silent = []
            asked = []

            def reject(path, start):
                now = time.monotonic()
                asked.append(start)
                if start >= 256 << 10 and (not outage or now - outage[0] < 3):
                    outage.append(now)
                    return 500, None
                # From here on no connection is used twice, so that a new one
                # stays silent. A used one would be replaced instead.
                origin.single_use = bool(outage) and now - outage[0] > 14
                if outage and now - outage[0] > 17 and not silent:
                    silent.append(start)
                    return 0, None

            origin.reject = reject
            result = player.play(origin.url, timeout=40)
            self.assertEqual(len(silent), 1)
            # It was taken for a queue, which makes its range pending. That
            # alone is no lesson.
            self.assertEqual(asked.count(silent[0]), 2)
            self.assertEqual(result["metrics"]["selected-requests"], 2)

    def test_seek_stop_and_quit_interrupt_retry_after(self):
        for command in ("seek", "stop", "quit"):
            with self.subTest(command=command), Origin(size=12 << 20, latency=.002,
                    per_lane=16 << 20) as origin, contextlib.closing(Player(LIBRARY, **{
                        "curl-fixed-requests": "1", "curl-buffer-size": "512KiB"})) as player:
                waiting = threading.Event()

                def reject(path, start):
                    if 6 << 20 <= start < 9 << 20:
                        waiting.set()
                        return 503, 12

                origin.reject = reject
                player.command("loadfile", origin.url)
                self.assertTrue(waiting.wait(6))
                time.sleep(.1)
                t = time.monotonic()
                if command == "quit":
                    player.close()
                else:
                    if command == "seek":
                        player.command("seek", 55, "absolute+exact")
                    else:
                        player.command("stop")
                    while time.monotonic() - t < 2:
                        if player.lib.mpv_wait_event(player.handle, .02).contents.id == 7:
                            break
                    else:
                        self.fail("playback did not finish")
                    if command == "seek":
                        self.assertTrue(any(start >= 9 << 20 for start, _ in origin.requests))
                self.assertLess(time.monotonic() - t, 2)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_refused_second_copy_does_not_delay_another_range(self):
        if self.repeated_far_away(20):
            return
        # The second copy of a slow range is refused for ten seconds, while
        # another range waits a quarter of a second after a failure.
        with Origin(size=16 << 20, latency=.005, per_lane=16 << 20, etag='"v1"',
                    fault="trickle", fault_after=6 << 20) as origin:
            racing = []
            failed = []
            again = []

            def reject(path, start):
                slow = origin.fault_range
                if not slow:
                    return
                if slow[0] <= start < slow[1] and not racing:
                    racing.append(start)
                    origin.admission.wait_for(lambda: failed, timeout=3)
                    # Let the client read the failure first.
                    origin.admission.wait_for(lambda: again, timeout=.1)
                    return 429, 10
                if start >= slow[1] and racing and not failed:
                    failed.append((start, time.monotonic()))
                    origin.admission.notify_all()
                    return 500, None
                if failed and start == failed[0][0]:
                    again.append(time.monotonic())

            origin.reject = reject
            options = {"ao-null-untimed": "yes", "curl-max-request-size": "256KiB"}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=4, delivery_bitrate=1536000.)
                player.play(origin.url, timeout=20)
            self.assertTrue(racing)
            self.assertTrue(failed)
            self.assertTrue(again)
            # One connection is left, and the slow range needs it for 3 s.
            self.assertLess(again[0] - failed[0][1], 6)

    def test_slow_nearby_body_before_the_film_rate_is_known(self):
        # The header alone takes eight seconds. Start the next piece
        # alongside it, before a completed request or a picture can help.
        with Origin(size=8 << 20, latency=.003, per_lane=32 << 10) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 5
            while not any(start == origin.requests[0][1] for start, end in origin.requests):
                self.assertLess(time.monotonic(), deadline, origin.requests)
                time.sleep(.02)
            self.assertEqual(player.get("curl-transport-metrics")["finished-requests"], 0)

    def test_fast_nearby_film_starts_on_one_connection(self):
        options = {"curl-buffer-size": "4MiB", "curl-max-request-size": "1MiB",
                   "curl-parallel-requests": "16"}
        # The WAV header reports only 49 Mbit/s. It must not undo the
        # nearby rule during a conversion's first two measured seconds.
        for direct, rate in [(False, 90e6), (True, 90e6), (True, 60e6), (True, 8e6), (True, 0.)]:
            with self.subTest(direct=direct, rate=rate), Origin(
                    size=16 << 20, latency=.003, etag='"film"',
                    per_lane=30 << 20, nagle=False, wav=HEAVY_WAV) as origin, \
                    contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=16, http_mode=2, direct_file=direct,
                                 delivery_bitrate=rate)
                result = player.play(origin.url)
                self.assertEqual(result["metrics"]["peak-active-requests"], 1)
                self.assertIn(1 << 20, [b - a for a, b in origin.requests])

    def test_a_light_film_nearby_plays_what_has_arrived(self):
        # Without an ETag or a date a piece only plays once it is complete.
        # The server goes quiet after 6 s of a film of 1.5 Mbit/s. Later it
        # sends 3 s more, by then to more than one connection.
        options = {"curl-buffer-size": "8MiB", "curl-max-request-size": "4MiB",
                   "curl-parallel-requests": "16", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "32MiB", "demuxer-readahead-secs": "20"}
        for rate in (0., 1536000.):
            with self.subTest(rate=rate), Origin(size=4 << 20, latency=.002) as origin, \
                    contextlib.closing(Player(LIBRARY, **options)) as player:
                sent = [1200 << 10]

                def send(handler, start, end):
                    handler.send_response(206)
                    handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                    handler.send_header("Content-Length", str(end - start))
                    handler.end_headers()
                    while start < end:
                        block = origin.payload[start:min(end, sent[0])]
                        handler.wfile.write(block)
                        start += len(block)
                        time.sleep(0 if block else .02)
                    return True

                def wait(done):
                    deadline = time.monotonic() + 12
                    while not done():
                        self.assertLess(time.monotonic(), deadline, origin.requests)
                        time.sleep(.05)

                origin.range_response = send
                player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=rate)
                player.command("loadfile", origin.url)
                wait(lambda: (player.get("time-pos") or 0) > 3)
                self.assertEqual(player.get("curl-transport-metrics")["peak-active-requests"], 1)
                wait(lambda: player.get("paused-for-cache"))
                stopped = player.get("time-pos")
                time.sleep(1)
                sent[0] += 560 << 10
                wait(lambda: player.get("time-pos") > stopped + 1.5)
                sent[0] = len(origin.payload)

    def test_a_light_film_nearby_asks_for_little_at_once(self):
        # A server of 1.2 Mbit/s in all and a film of 1 Mbit/s, without an ETag
        # or a date. Much asked for at once keeps the piece in front waiting.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "31250", "ao-null-untimed": "no",
                   "cache-pause-initial": "no", "cache-pause-wait": "1", "curl-buffer-size": "8MiB",
                   "curl-max-request-size": "4MiB", "curl-parallel-requests": "16"}
        with Origin(size=6 << 20, latency=.002, per_lane=0, shared=150000, nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            most = []
            origin.before_body = lambda start: most.append(origin.active)
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=1000000.)
            player.command("loadfile", origin.url)
            started = time.monotonic()
            while time.monotonic() - started < 14:
                player.lib.mpv_wait_event(player.handle, .05)
            self.assertGreater(player.get("time-pos"), 12, origin.requests)
            self.assertLessEqual(max(most), 3)
            self.assertLessEqual(max(b - a for a, b in origin.requests[1:]), 64 << 10)

    def check_nearby_playback(self, bitrate, latency, per_lane, shared=50000000, etag='"film"'):
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": str(round(bitrate / (16 * 32))),
                   "demuxer-rawaudio-channels": "16", "demuxer-rawaudio-format": "s32le",
                   "ao-null-untimed": "no", "cache-pause-initial": "no", "cache-pause-wait": "1",
                   "demuxer-max-bytes": "32MiB", "demuxer-readahead-secs": "6",
                   "curl-buffer-size": "4MiB", "curl-max-request-size": "4MiB", "curl-parallel-requests": "16"}
        with Origin(size=4, latency=latency, per_lane=per_lane, shared=shared,
                    nagle=False, etag=etag) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = bytes(64 << 20)
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=bitrate)

            def check_playback(p, position):
                if position > 0:
                    self.assertFalse(p.get("paused-for-cache"))

            result = player.play(origin.url, progress=check_playback, timeout=15)
            return result["metrics"]["peak-active-requests"]

    def test_dense_film_nearby_without_a_validator_keeps_one_connection(self):
        for bitrate in (60000000., 150000000.):
            with self.subTest(bitrate=bitrate):
                self.assertEqual(self.check_nearby_playback(bitrate, .003, 0, 33000000, None), 1)

    def test_nearby_film_with_slow_replies_keeps_playing(self):
        # A 400 Mbit/s link can carry 150 Mbit/s of PCM, but a single
        # 1 MiB request every 60 ms cannot, even before sending the body.
        self.assertGreater(self.check_nearby_playback(150000000., .06, 0), 1)

    def test_nearby_film_outgrows_two_limited_connections(self):
        # First bytes arrive quickly, but two 30 Mbit/s connections
        # cannot supply 90 Mbit/s of film.
        self.assertGreater(self.check_nearby_playback(90000000., .002, 3750000), 2)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_distant_batch_keeps_working_behind_three_slow_pieces(self):
        if self.repeated_far_away(120):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "4MiB", "demuxer-max-bytes": "96MiB"}
        with Origin(size=72 << 20, latency=.01, etag='"film"', per_lane=3 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            late = {}
            copies = set()
            busy = []

            def trickle(handler, start, end):
                with origin.lock:
                    if end in late:
                        if start > late[end]:
                            copies.add(end)
                        return False
                    if len(late) >= 3 or start < 4 << 20 or end - start < 512 << 10:
                        return False
                    late[end] = start
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                # Each slow lane carries 1.5 Mbit/s and still progresses.
                for offset in range(start, end, 15000):
                    handler.wfile.write(origin.payload[offset:min(offset + 15000, end)])
                    time.sleep(.08)
                return True

            def observe(metrics):
                if len(late) == 3 and len(copies) < 3 and metrics["reorder-bytes"] > 2 << 20:
                    busy.append(metrics["active-requests"])
                return False

            origin.range_response = trickle
            player.configure(1, max_requests=16, fixed_requests=16, http_mode=2, direct_file=True,
                             delivery_bitrate=150000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.play(origin.url, until=observe, timeout=35)
            self.assertEqual(len(late), 3)
            self.assertEqual(copies, set(late))
            self.assertTrue(busy)
            self.assertGreaterEqual(min(busy), 8)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_distant_jump_asks_on_all_connections_at_once(self):
        # The first reply after the jump waits for the other requests. The
        # file and its server are known, so they need not wait for it.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=176 << 20, latency=.005, etag='"film"', per_lane=3 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4
            early = []

            def hold(handler, start, end):
                if start < target - (1 << 20) or early:
                    return False
                with origin.lock:
                    early.append(None)
                    seen = len(origin.requests)
                deadline = time.monotonic() + 4
                while len(origin.requests) < seen + 15 and time.monotonic() < deadline:
                    time.sleep(.01)
                early.append(len(origin.requests) - seen)
                return False

            origin.range_response = hold
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 20
            # Every connection has grown by then, and most of them are at work.
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12 or \
                    player.get("curl-transport-metrics")["active-requests"] < 12:
                self.assertLess(time.monotonic(), deadline, [origin.peers.count(peer) for peer in set(origin.peers)])
                time.sleep(.02)
            before = set(origin.peers)
            asked = len(origin.requests)
            player.command("seek", 200, "absolute+exact")
            while len(early) < 2 or (player.get("time-pos") or 0) < 200:
                self.assertLess(time.monotonic(), deadline + 20)
                time.sleep(.02)
            self.assertGreaterEqual(early[1], 12)
            # Short rests are read to their end, and their connections used again.
            after = [peer for peer, (start, _) in zip(origin.peers[asked:], origin.requests[asked:])
                     if start >= target - (1 << 20)][:16]
            self.assertGreaterEqual(len(set(after) & before), 5)

    def test_the_front_of_a_distant_jump_goes_to_connections_already_open(self):
        # They only have to finish an old reply. A new one cannot bring the
        # first byte of the new place for three round trips.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=176 << 20, latency=.005, etag='"film"', per_lane=3 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4
            grown, jumped, ending = threading.Event(), threading.Event(), set()

            def nearly_done(handler, start, end):
                if not grown.is_set() or jumped.is_set():
                    return False
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Length", str(end - start))
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.end_headers()
                rest = max(start, end - (192 << 10))
                handler.wfile.write(origin.payload[start:rest])
                ending.add(handler.client_address)
                # A little at a time, so that nobody takes it for lost.
                while rest < end - (32 << 10) and not jumped.wait(.05):
                    handler.wfile.write(origin.payload[rest:rest + 2048])
                    rest += 2048
                handler.wfile.write(origin.payload[rest:end])
                return True

            origin.range_response = nearly_done
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            grown.set()
            while len(ending) < 14:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            before, asked = set(origin.peers), len(origin.requests)
            player.command("seek", 200, "absolute+exact")
            time.sleep(.2)
            jumped.set()
            pieces = []
            while len(pieces) < 8:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
                with origin.lock:
                    sent = list(zip(origin.requests[asked:], origin.peers[asked:]))
                pieces, end = [], target - (1 << 20)
                # A second request for a late rest lies inside its piece.
                for (start, stop), peer in sorted(sent):
                    if start >= end:
                        pieces.append(peer in before)
                        end = stop + 1
            self.assertEqual(pieces[:4], [True] * 4, pieces)

    def test_a_distant_jump_keeps_the_connections_that_wait_for_a_reply(self):
        # Far away a small piece is nearly always still waiting for its reply,
        # so a jump may find every connection in that state.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=176 << 20, latency=.005, etag='"film"', per_lane=3 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4 - (1 << 20)
            grown, jumped, waiting = threading.Event(), threading.Event(), set()
            together = threading.Event()
            previous = set()

            def late(handler, start, end):
                if grown.is_set() and not jumped.is_set():
                    # Finish a batch together before holding its next replies.
                    # Otherwise the first requests can already be two round
                    # trips old by the time twelve connections are waiting.
                    if not together.is_set():
                        previous.add(handler.client_address)
                        if len(previous) >= 12:
                            together.set()
                        together.wait(10)
                        return False
                    waiting.add(handler.client_address)
                    jumped.wait(20)
                return False

            origin.range_response = late
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            grown.set()
            while len(waiting) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            held = set(waiting)
            player.command("seek", 200, "absolute+exact")
            time.sleep(.2)
            jumped.set()
            kept = set()
            while len(kept) < 8:
                self.assertLess(time.monotonic(), deadline, f"{len(kept)} of {len(held)} kept")
                time.sleep(.02)
                with origin.lock:
                    kept = {peer for (start, _), peer in zip(origin.requests, origin.peers)
                            if start >= target and peer in held}

    def test_a_distant_jump_with_a_full_cache_keeps_its_connections(self):
        # The player has given its loan back then, and the pieces are the smallest.
        # A jump needs the connections just as much.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "96MiB"}
        with Origin(size=256 << 20, latency=.005, etag='"film"', per_lane=3 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4 - (1 << 20)
            grown, jumped, waiting, small = threading.Event(), threading.Event(), {}, []

            def late(handler, start, end):
                if start > 72 << 20 and end - start < 200 << 10:
                    small.append(handler.client_address)
                    if len(set(small)) >= 12:
                        grown.set()
                if grown.is_set() and not jumped.is_set():
                    waiting[handler.client_address] = time.monotonic()
                    jumped.wait(20)
                return False

            origin.range_response = late
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            held = set()
            # One silent for longer has lost its window.
            while len(held) < 8:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
                held = {peer for peer, since in list(waiting.items()) if time.monotonic() - since < .4}
            player.command("seek", 200, "absolute+exact")
            time.sleep(.2)
            jumped.set()
            kept = set()
            while len(kept) < .75 * len(held):
                self.assertLess(time.monotonic(), deadline, f"{len(kept)} of {len(held)} kept")
                time.sleep(.02)
                with origin.lock:
                    kept = {peer for (start, _), peer in zip(origin.requests, origin.peers)
                            if start >= target and peer in held}

    def test_a_distant_reply_that_falls_silent_is_finished_by_an_open_connection(self):
        # When the last packets of a reply are lost, nothing behind them tells
        # the server. Its timer takes seconds, and so does a new connection.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        # Before the first picture every second of it is a second longer to wait.
        with Origin(size=176 << 20, latency=.005, etag='"film"', per_lane=6 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            piece = []

            def cut_short(handler, start, end):
                with origin.lock:
                    again = origin.peers.count(handler.client_address) > 1
                    if not piece and again and start > 4 << 20:
                        piece.extend((start, end))
                        # The second try gets here 1.2 to 1.5 s after the pause
                        # began. Without one for silence it took 2.4 s or more.
                        origin.pause = (end - (48 << 10), 1.8)
                return False

            origin.range_response = cut_short
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            second = []
            while not second:
                self.assertIsNone(origin.pause_window, "the server had to repair it")
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
                with origin.lock:
                    second = [n for n, (start, _) in enumerate(origin.requests)
                              if piece and piece[0] < start < piece[1]]
                    peers = list(origin.peers)
            self.assertIn(peers[second[0]], peers[:second[0]])

    def test_the_front_of_a_distant_jump_goes_to_each_connection_as_it_gets_free(self):
        # The old replies end one after the other. Each of these connections has
        # to get its piece then, and not together with the others a while later.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=256 << 20, latency=0, etag='"film"', per_lane=6 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4 - (1 << 20)
            grown, jumped, waiting, asked = threading.Event(), threading.Event(), [], []

            def one_by_one(handler, start, end):
                if start >= target:
                    asked.append((time.monotonic(), handler.client_address, start))
                elif grown.is_set() and not jumped.is_set():
                    with origin.lock:
                        waiting.append(handler.client_address)
                        turn = len(waiting)
                    jumped.wait(20)
                    time.sleep(.05 * turn)
                return False

            origin.range_response = one_by_one
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            grown.set()
            while len(waiting) < 8:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            player.command("seek", 200, "absolute+exact")
            time.sleep(.2)
            jumped.set()
            while len({peer for _, peer, _ in asked if peer in waiting}) < 6:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            first = {}
            for at, peer, _ in asked:
                if peer in waiting:
                    first.setdefault(peer, at)
            times = sorted(first.values())
            together = sum(b - a < .01 for a, b in zip(times, times[1:]))
            self.assertLessEqual(together, 2, [round(at - times[0], 3) for at in times])

    def test_a_distant_jump_opens_connections_when_the_old_ones_are_dead(self):
        # After a change of network the old sockets look open and say nothing.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=256 << 20, latency=.005, etag='"film"', per_lane=6 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4 - (1 << 20)
            # Not by the port: a new connection can get that of a dead one.
            old, fresh, jumped = set(), [], threading.Event()

            def silent(handler, start):
                if not jumped.is_set():
                    old.add(handler)
                    return False
                if start >= target and handler not in old:
                    fresh.append(start)
                return handler in old

            origin.silent = silent
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            jumped.set()
            player.command("seek", 200, "absolute+exact")
            while len(fresh) < 4:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            while (player.get("time-pos") or 0) < 200.5:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)

    def test_quick_distant_skips_keep_the_connections_for_the_last(self):
        # The second skip comes before the first has a single reply. What it
        # asked for is on grown connections, and the last place needs those.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=176 << 20, latency=.005, etag='"film"', per_lane=6 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            first, last = (seconds * 192000 * 4 - (1 << 20) for seconds in (120, 200))
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 40
            while sum(origin.peers.count(peer) >= 3 for peer in set(origin.peers)) < 12:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)

            def asked_from(place):
                with origin.lock:
                    return [(start, peer) for (start, _), peer in zip(origin.requests, origin.peers)
                            if place <= start < place + (32 << 20)]

            player.command("seek", 120, "absolute+exact")
            while len(asked_from(first)) < 6:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.005)
            before = set(origin.peers)
            player.command("seek", 200, "absolute+exact")
            while len(asked_from(last)) < 4:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.005)
            pieces = [peer in before for _, peer in sorted(asked_from(last))]
            self.assertTrue(pieces[0], pieces)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc") and shutil.which("openssl"),
                         "needs TLS and a network of its own")
    def test_a_large_opening_spreads_the_first_ranges(self):
        if self.repeated_far_away(400):
            return
        with self.distant_tls_film(64 << 20, **{"curl-parallel-requests": "16"}) as (origin, options), \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            arrivals = []

            def record(handler, start, end):
                if start:
                    with origin.lock:
                        arrivals.append(time.monotonic())
                return False

            origin.range_response = record
            player.configure(1, max_requests=16, direct_file=True, delivery_bitrate=150000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.play(origin.url, timeout=30, until=lambda m: len(arrivals) >= 8)
            # The first eight parallel ranges would reach a warm pool in
            # one burst. Allow half of their nominal 7/16 RTT spread.
            self.assertGreaterEqual(len(arrivals), 8)
            self.assertGreater(arrivals[7] - arrivals[0], .4 * 7 / 32, arrivals[:8])

    def test_a_distant_opening_goes_out_before_the_file_is_open(self):
        # The player lends once a second, here after the first answer. No
        # packet has been read by then, for the head of the file is still
        # on its way. The rest of the opening must not wait for it.
        if self.repeated_far_away(300):
            return
        options = {"ao-null-untimed": "no", "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=64 << 20, latency=.005, etag='"film"', wav=(8, 192000, 32),
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            answered, asked = threading.Event(), []

            def hold(start):
                if start or asked:
                    return
                answered.set()
                deadline = time.monotonic() + 4
                while len(origin.requests) < 16 and time.monotonic() < deadline:
                    time.sleep(.01)
                asked.append(len(origin.requests))

            origin.before_body = hold
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            player.command("loadfile", origin.url)
            self.assertTrue(answered.wait(10))
            time.sleep(.5)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            deadline = time.monotonic() + 10
            while not asked:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            self.assertGreaterEqual(asked[0], 16)
            # Not in crumbs either.
            self.assertGreaterEqual(max(end for _, end in origin.requests[:16]), 5 << 20)

    def test_a_distant_jump_from_a_full_cache_asks_for_a_whole_batch(self):
        # The packets of the old place fill the cache that the pieces of the
        # new one are allowed to use.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "32MiB",
                   "demuxer-max-back-bytes": "8MiB", "cache": "yes", "demuxer-readahead-secs": "1000"}
        with Origin(size=176 << 20, latency=.005, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            target = 200 * 192000 * 4
            early = []

            def hold(handler, start, end):
                if start < target - (1 << 20) or early:
                    return False
                with origin.lock:
                    early.append(None)
                    seen = len(origin.requests)
                deadline = time.monotonic() + 3
                while len(origin.requests) < seen + 11 and time.monotonic() < deadline:
                    time.sleep(.01)
                early.append(len(origin.requests) - seen)
                return False

            origin.range_response = hold
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 30
            # One or two small pieces at a time replace what is played.
            while ((player.get("demuxer-cache-state") or {}).get("fw-bytes") or 0) < 31 << 20 or \
                    player.get("curl-transport-metrics")["active-requests"] > 2:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.05)
            player.command("seek", 200, "absolute+exact")
            while len(early) < 2:
                self.assertLess(time.monotonic(), deadline + 20)
                time.sleep(.02)
            self.assertGreaterEqual(early[1], 11)

    def test_a_remembered_place_far_away_takes_only_the_head_of_the_beginning(self):
        # Nobody sees the beginning. Its pieces would hold the connections and
        # the line for round trips after the real place is known.
        if self.repeated_far_away(300):
            return
        options = {"vid": "1", "vo": "null", "ao-null-untimed": "no", "curl-parallel-requests": "16",
                   "curl-buffer-size": "4MiB", "start": "70", "curl-max-request-size": "1MiB",
                   "demuxer-max-bytes": "128MiB"}
        with Origin(size=4, latency=.005, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = self.film_with_its_index_at_the_end()
            size, together = len(origin.payload), []

            def hold(handler, start, end):
                # The index lies behind the last packets.
                if not size * .6 < start < size * .98 or together:
                    return False
                with origin.lock:
                    together.append(None)
                    seen = len(origin.requests)
                deadline = time.monotonic() + 2
                while len(origin.requests) < seen + 7 and time.monotonic() < deadline:
                    time.sleep(.01)
                together.append(len(origin.requests) - seen)
                return False

            origin.range_response = hold
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 20
            while len(together) < 2:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            self.assertLessEqual(max(end for start, end in origin.requests if start < size * .6), 1 << 20)
            self.assertGreaterEqual(together[1], 7)

    def test_a_distant_jump_right_after_the_next_episode_took_over(self):
        # It was opened beside the film before it. Its cache is full, and the
        # jump comes before it has read anything as the playing one.
        if self.repeated_far_away(300):
            return
        options = {"prefetch-playlist": "yes", "pause": "yes", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "2MiB",
                   "curl-max-request-size": "1MiB", "demuxer-max-bytes": "32MiB",
                   "demuxer-max-back-bytes": "8MiB", "cache": "yes", "demuxer-readahead-secs": "1000"}
        with Origin(size=20 << 20, latency=.005) as first, \
                Origin(size=176 << 20, latency=.005, etag='"film"', nagle=False) as second, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            first.payload, second.payload = first.pcm, second.pcm
            target = 200 * 192000 * 4
            early = []

            def hold(handler, start, end):
                if start < target - (1 << 20) or early:
                    return False
                early.append(None)
                deadline = time.monotonic() + 2
                while max(end for _, end in second.requests) < target + (4 << 20) and \
                        time.monotonic() < deadline:
                    time.sleep(.01)
                early.append(max(end for _, end in second.requests) - target)
                return False

            second.range_response = hold
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", first.url)
            player.command("loadfile", second.url, "append")
            deadline = time.monotonic() + 50
            while sum(end - start for start, end in second.requests) < 31 << 20 or second.active:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.05)
            player.command("playlist-next")
            # "playlist-pos" says 1 while the first film is still there, and
            # "seeking" has no value before the film takes a jump.
            while player.get("playlist-playing-pos") != 1 or player.get("seeking") is None:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.005)
            player.command("seek", 200, "absolute+exact")
            while len(early) < 2:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            # Without the room of the old packets it asks for 2 MiB.
            self.assertGreaterEqual(early[1], 4 << 20)

    def test_a_new_distant_connection_gets_a_small_piece(self):
        # It starts with ten packets, and a large piece on it holds up the
        # film for many round trips. Here every reply needs a new one.
        if self.repeated_far_away(300):
            return
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "ao-null-untimed": "no",
                   "curl-parallel-requests": "16", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "2MiB", "demuxer-max-bytes": "128MiB"}
        with Origin(size=64 << 20, latency=.005, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            origin.single_use = True
            player.configure(1, max_requests=16, http_mode=2, direct_file=True, delivery_bitrate=90000000.)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 96 << 20}), 0)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 30
            # Behind the opening, which shares its pieces out.
            while sum(start >= 9 << 20 for start, _ in origin.requests) < 10:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            later = [end - start for start, end in origin.requests if start >= 9 << 20]
            self.assertLessEqual(max(later), 512 << 10)

    def test_a_short_pause_in_one_of_eight_replies_uses_the_reserve(self):
        # A short prefix followed by a delay can look like a trickle.
        # The other seven lanes overtake it, but the film has time to spare.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "ao-null-untimed": "no", "demuxer-max-bytes": "24MiB",
                   "demuxer-readahead-secs": "30", "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "128KiB"}
        with Origin(size=20 << 20, latency=.003, per_lane=1 << 20, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            delayed = []

            def pause(handler, start, end):
                if start < 4 << 20 or start // (128 << 10) % 24 or end - start < 65536:
                    return False
                delayed.append(start)
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                handler.wfile.write(origin.payload[start:start + 4096])
                time.sleep(.24)
                handler.wfile.write(origin.payload[start + 4096:end])
                return True

            origin.range_response = pause
            player.configure(1, max_requests=16, fixed_requests=8, http_mode=2, delivery_bitrate=60000000)
            metrics = player.play(origin.url, timeout=15,
                                  until=lambda m: m["consumer-delivered-bytes"] >= 16 << 20)["metrics"]
            self.assertGreater(len(delayed), 2)
            self.assertEqual(metrics["competing-requests"], 0)
            self.assertLessEqual(len(set(origin.peers)), 8)

    def test_ordinary_reordering_does_not_replace_the_pool(self):
        # Delayed tails let later ranges finish first. A duplicate would
        # still be waiting for its own headers when the original finishes.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "curl-parallel-requests": 8, "curl-buffer-size": "4MiB",
                   "curl-max-request-size": "128KiB"}
        with Origin(size=24 << 20, latency=.05, per_lane=32 << 20, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            delayed = []

            def stagger(handler, start, end):
                if start < 2 << 20 or start // (128 << 10) % 8 or end - start < 65536:
                    return False
                delayed.append(start)
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                handler.wfile.write(origin.payload[start:start + 16384])
                time.sleep(.035)
                handler.wfile.write(origin.payload[start + 16384:end])
                return True

            origin.range_response = stagger
            player.configure(1, max_requests=8, fixed_requests=8, http_mode=2, delivery_bitrate=60000000)
            result = player.play(origin.url, timeout=20)
            self.assertGreater(len(delayed), 8)
            self.assertLessEqual(len(set(origin.peers)), 10)
            self.assertLessEqual(result["metrics"]["sockets-opened"], 10)

    def test_sixteen_connections_do_not_wait_for_one_trickling_range(self):
        # One admitted connection takes about two seconds for a piece.
        # Further data arriving every 20 ms keeps its inactivity clock fresh.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "curl-parallel-requests": "16", "curl-buffer-size": "8MiB"}
        with Origin(size=24 << 20, latency=.025, etag='"film"', per_lane=4 << 20,
                    nagle=False) as origin, contextlib.closing(Player(LIBRARY, **options)) as player:
            # A full listen queue can delay an earlier range by a TCP
            # retransmission, hiding the trickle behind a different gap.
            origin.server.socket.listen(16)
            origin.payload = origin.pcm
            late = []
            copies = []

            def trickle(handler, start, end):
                if late:
                    a, b = late[0]
                    if a < start < b == end:
                        copies.append((start, handler.client_address))
                    return False
                if start < 8 << 20:
                    return False
                late.append((start, end))
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                chunk = (end - start + 99) // 100
                for offset in range(start, end, chunk):
                    handler.wfile.write(origin.payload[offset:min(offset + chunk, end)])
                    time.sleep(.02)
                return True

            origin.range_response = trickle
            player.configure(1, max_requests=16, fixed_requests=16, http_mode=2, delivery_bitrate=6144000)
            result = player.play(origin.url, timeout=20)
            self.assertTrue(late)
            a, b = late[0]
            self.assertEqual(len(copies), 1, (late, copies))
            offset, peer = copies[0]
            # Judge progress in chunks, not the wall clock. Even a quarter
            # of the slow body would take several normal replies.
            self.assertLess(offset - a, (b - a) // 4)
            self.assertIn(peer, origin.peers[:origin.requests.index((offset, b))])
            self.assertLessEqual(result["metrics"]["peak-active-requests"], 16)

    def test_slow_front_with_an_idle_connection_below_the_server_limit(self):
        # A third socket is refused. Once the other admitted socket has
        # finished later ranges, it can take the missing suffix as well.
        for where in ("start", "middle", "jump", "uniform"):
            jump = where == "jump"
            uniform = where == "uniform"
            options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                       "curl-max-request-size": "512KiB"}
            target = 12 * 768000 if jump else 0
            after = 5 << 20 if where == "middle" else target + (256 << 10)
            with self.subTest(where=where), \
                    Origin(size=after + (2 << 20), latency=.015, etag='"film"',
                           per_lane=100000 if uniform else 5 << 20, nagle=False,
                           fault="slow-peer", fault_after=after, connection_limit=2) as origin, \
                    contextlib.closing(Player(LIBRARY, **options)) as player:
                origin.payload = origin.pcm
                player.configure(1, max_requests=3, fixed_requests=3, http_mode=2,
                                 delivery_bitrate=6144000)

                def loaded(current):
                    if jump:
                        self.assertTrue(origin.limited.wait(5))
                        deadline = time.monotonic() + 5
                        while current.get("curl-transport-metrics")["selected-requests"] != 2:
                            self.assertLess(time.monotonic(), deadline)
                            time.sleep(.02)
                        current.command("seek", 12, "absolute+exact")

                result = player.play(origin.url, timeout=45, loaded=loaded)
                self.assertTrue(origin.limited.is_set())
                self.assertIsNotNone(origin.fault_range)
                start, end = origin.fault_range
                copies = [(n, a, b) for n, (a, b) in enumerate(origin.requests) if start < a < end]
                metrics = result["metrics"]
                if uniform:
                    self.assertLessEqual(metrics["competing-requests"], 1)
                    continue
                self.assertEqual(len(copies), 1, (origin.fault_range, copies, metrics["competing-requests"]))
                n, a, b = copies[0]
                self.assertEqual(b, end)
                self.assertNotIn(origin.peers[n], origin.slow_peers)
                self.assertEqual(origin.if_ranges[n], '"film"')
                self.assertIn(origin.peers[n], origin.peers[:n])
                self.assertEqual(metrics["competing-requests"], 1)
                # Both bodies count as traffic. Only new bytes reach the ring.
                self.assertLessEqual(metrics["received-bytes"] - metrics["copy-in-bytes"], b - a)

    def test_a_slow_spare_rules_out_a_second_copy(self):
        # The last three ranges use the three admitted connections. Finish
        # the short tail at 100 kB/s, then the middle at full speed. curl
        # could give the missing suffix to either now idle connection.
        piece = 256 << 10
        size = (4 << 20) + (32 << 10)
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "curl-max-request-size": "256KiB"}
        with Origin(size=size, latency=.015, etag='"film"', per_lane=5 << 20,
                    nagle=False, connection_limit=3) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            last = set()
            order = []

            def arrange(handler, start, end):
                if start < size - 3 * piece:
                    return
                with origin.admission:
                    last.add(start)
                    origin.admission.notify_all()
                    if len(last) > 3 or not origin.admission.wait_for(lambda: len(last) == 3, 3):
                        return
                    if start == min(last) or end == size:
                        origin.slow_peers.add(handler.client_address)
                    if end < size:
                        active = 1 if start == min(last) else 2
                        origin.admission.wait_for(lambda: origin.active <= active, 3)
                    order.append(start)

            origin.range_response = arrange
            player.configure(1, max_requests=4, fixed_requests=4, http_mode=2, delivery_bitrate=12288000)
            result = player.play(origin.url, timeout=20)
            self.assertTrue(origin.limited.is_set())
            self.assertEqual(len(origin.slow_peers), 2)
            self.assertEqual(len(order), 3, origin.requests[-5:])
            self.assertEqual(order, sorted(order, reverse=True))
            self.assertEqual(result["metrics"]["competing-requests"], 0, origin.requests[-5:])

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_an_idle_connection_finishing_during_a_trial(self):
        if self.repeated_far_away(20):
            return
        # Keep enough film to admit a trial. A 429 holds the two-socket
        # limit through it, while a 503 invites an early third probe.
        # Hold the reply behind the slow piece until an adaptive trial
        # starts. Its rate belongs to the connection, not to the new phase.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "ao-null-untimed": "no", "demuxer-max-bytes": "2MiB",
                   "demuxer-readahead-secs": "10",
                   "curl-max-request-size": "512KiB", "cache-pause": "no",
                   "initial_requests": 3, "curl-parallel-requests": 3, "delivery_bitrate": 48000000}
        with Origin(size=12 << 20, latency=.015, etag='"film"', per_lane=1536 << 10,
                    nagle=False, fault="slow-peer", fault_after=4 << 20, connection_limit=2, excess=429) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            trial = threading.Event()
            waiting = threading.Event()

            def hold(start):
                if origin.fault_range and start >= origin.fault_range[1] and not waiting.is_set():
                    waiting.set()
                    trial.wait(4)

            def observe(metrics):
                if waiting.is_set() and any(s["state"] == 1 for s in metrics["streams"]):
                    trial.set()

            origin.before_body = hold
            result = player.play(origin.url, timeout=30, until=observe)
            self.assertTrue(origin.limited.is_set())
            self.assertTrue(trial.is_set())
            start, end = origin.fault_range
            self.assertEqual(sum(start < a < b == end for a, b in origin.requests), 1)
            self.assertEqual(result["metrics"]["competing-requests"], 1)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_trickling_head_resumes_only_its_validated_suffix(self):
        if self.repeated_far_away(20):
            return
        # An occasional block resets an inactivity timeout. Playback needs
        # the rest of this range while later requests are already complete.
        for refuse, after in (None, None), (429, None), (503, None), (429, 10):
            with self.subTest(refuse=refuse, after=after), tempfile.TemporaryDirectory() as directory, \
                    Origin(size=(16 if refuse else 4) << 20, latency=.005, per_lane=16 << 20, etag='"v1"',
                           fault="trickle", fault_after=6 << 20 if refuse else 1,
                           fault_start=None if refuse else 256 << 10) as origin:
                attempts = []

                def reject(path, start):
                    # A WAV rewind near the start can ask for the same range again.
                    # Further on any second request is the other way, whether the
                    # first has brought a whole block by then or nothing at all.
                    resumed = 0 if refuse else 16384
                    if origin.fault_range and origin.fault_range[0] + resumed <= start < origin.fault_range[1]:
                        attempts.append(len(origin.requests))
                        if refuse:
                            return refuse, after

                origin.reject = reject
                output = pathlib.Path(directory) / "actual.pcm"
                options = {"ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no",
                           "audio-format": "s16", "curl-max-request-size": "256KiB"}
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    player.configure(1, max_requests=4, delivery_bitrate=1536000.)
                    result = player.play(origin.url, timeout=12)
                self.assertTrue(output.read_bytes() == origin.pcm)
                self.assertEqual(len(attempts), 1)
                if after:
                    self.assertLess(result["seconds"], after - 1)
                if not refuse:
                    self.assertEqual(result["metrics"]["retry-attempts"], 0)
                    self.assertEqual(result["metrics"]["competing-requests"], 1)
                first, end = origin.fault_range
                self.assertGreater(result["metrics"]["peak-reorder-bytes"], 0)
                if refuse:
                    # The WAV probe rewind clears backoff. Refuse well past
                    # it and require new requests after the survivor finishes.
                    self.assertGreaterEqual(first, 6 << 20)
                    self.assertGreater(len(origin.requests), attempts[0])
                else:
                    # At most one batch should collect behind the slow probe.
                    ahead = sum(b - a for a, b in origin.requests[:attempts[0]] if a >= end)
                    self.assertLessEqual(ahead, 4 * (256 << 10))
                    self.assertEqual(origin.requests[attempts[0]][1], end)
                    self.assertEqual(origin.if_ranges[attempts[0]], '"v1"')

    def test_the_slow_reply_goes_on_after_its_rival_is_lost(self):
        # The faster copy of a piece feeds the reader, then its connection
        # drops. The first reply still has to bring bytes already played.
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=4 << 20, latency=.005, per_lane=16 << 20, etag='"v1"',
                       fault="trickle", fault_after=2 << 20) as origin:
            copies = []

            def drop(handler, start, end):
                if not origin.fault_range or not origin.fault_range[0] <= start < origin.fault_range[1]:
                    return False
                copies.append((start, end))
                if len(copies) != 2:
                    return False
                handler.send_response(206)
                handler.send_header("Content-Length", str(end - start))
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("ETag", origin.etag)
                handler.end_headers()
                handler.wfile.write(origin.payload[start:end - 4096])
                # Long enough for the reader to take it.
                time.sleep(.5)
                handler.close_connection = True
                return True

            origin.range_response = drop
            output = pathlib.Path(directory) / "actual.pcm"
            options = {"ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no",
                       "audio-format": "s16", "curl-max-request-size": "256KiB"}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=4, delivery_bitrate=1536000.)
                metrics = player.play(origin.url, timeout=15)["metrics"]
            self.assertTrue(output.read_bytes() == origin.pcm)
            self.assertEqual(len(copies), 2, copies)
            self.assertEqual(metrics["competing-requests"], 1)

    def test_published_prefix_is_read_before_its_range_completes(self):
        # The first parallel range goes quiet halfway while later ranges are
        # ready. Its received prefix must reach playback during the pause
        # instead of waiting for the whole range (or the ranges behind it).
        mib = 1 << 20
        with Origin(size=8 << 20, latency=0.01, per_lane=4 << 20, etag='"v1"',
                    pause=(mib + mib // 2, 3.0)) as origin:
            player = Player(LIBRARY, **{"curl-fixed-requests": "4", "curl-max-request-size": "1MiB",
                                       "curl-buffer-size": "8MiB"})
            try:
                result = player.play(origin.url)
            finally:
                player.close()
            self.assertIsNotNone(origin.pause_window)
            paused, resumed = origin.pause_window
            during = [position for at, position in result["positions"]
                      if paused + 1.0 <= at <= resumed - 0.2]
            self.assertTrue(during)
            range_start = (mib - 44) / 192000
            self.assertGreater(max(during), range_start + 1.5)
            # The consumer then waits on the paused range with later ranges
            # retained: that wait is head-of-line blocking, nothing else.
            metrics = result["metrics"]
            self.assertGreater(metrics["head-of-line-seconds"], 1.0)
            self.assertLess(
                metrics["head-of-line-seconds"], metrics["consumer-wait-seconds"] + 0.01,
            )
            self.assertGreater(metrics["peak-reorder-bytes"], mib)
            self.assertGreater(metrics["head-of-line-events"], 0)
            self.assertGreaterEqual(
                metrics["reorder-wait-seconds"], metrics["head-of-line-seconds"],
            )
            gaps = [sample for at, sample in result["samples"]
                    if paused + 1.0 <= result["started"] + at <= resumed - 0.2
                    and sample["reorder-bytes"] > 0]
            self.assertGreaterEqual(len(gaps), 2)
            self.assertGreater(gaps[-1]["oldest-gap-seconds"], gaps[0]["oldest-gap-seconds"])
            self.assertGreater(gaps[-1]["reorder-wait-seconds"], gaps[0]["reorder-wait-seconds"])
            known = set()
            for sample in gaps:
                self.assertGreaterEqual(
                    sample["retained-bytes"], sample["readable-bytes"] + sample["reorder-bytes"],
                )
                self.assertFalse(sample["snapshot-truncated"])
                self.assertTrue(sample["streams"])
                self.assertLessEqual(sum(row["active-requests"] for row in sample["connections"]),
                                     sample["active-requests"])
                for row in sample["connections"]:
                    self.assertGreater(row["connection-id"], 0)
                    # A new socket can be sampled before its first reply.
                    if row["http-version-available"]:
                        self.assertEqual(row["http-version"], 11)
                        known.add(row["connection-id"])
                    else:
                        self.assertNotIn(row["connection-id"], known)
                        self.assertEqual(row["idle-reason"], 1)  # MP_CURL_AWAITING_HEADERS
                    if SOCKET_PROBES:
                        self.assertGreater(row["socket-generation"], 0)
                        self.assertEqual(row["transport"], 1)
                    else:
                        self.assertEqual(row["socket-generation"], 0)
                        self.assertEqual(row["transport"], 0)
            connections = [sample["physical-connections"] for _, sample in result["samples"]]
            self.assertGreaterEqual(max(connections), 2)
            self.assertLessEqual(max(connections), 4)

    def test_a_connection_keeps_its_protocol_between_requests(self):
        # Read without a break, so that some readings come after a request is
        # queued and before curl has given it a connection.
        with Origin(size=8 << 20, latency=.01, per_lane=8 << 20, etag='"v1"') as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "4"})) as player:
            known, forgotten, ended = set(), set(), threading.Event()

            def read():
                while not ended.is_set():
                    for row in (player.get("curl-transport-metrics") or {}).get("connections", ()):
                        if row["http-version"]:
                            known.add(row["connection-id"])
                        elif row["connection-id"] in known:
                            forgotten.add(row["connection-id"])

            reader = threading.Thread(target=read)
            reader.start()
            try:
                player.play(origin.url, timeout=20)
            finally:
                ended.set()
                reader.join()
            self.assertTrue(known)
            self.assertFalse(forgotten)

    def test_no_validator_withholds_incomplete_range(self):
        # An exact 206 alone cannot authorize exposing a retriable prefix.
        # Later completed ranges must not make this incomplete leading one
        # visible, but completing it must still deliver exact PCM.
        mib = 1 << 20
        # Beyond lavf's initial format probe: playback, not probing, is now
        # requesting this prefix. Lifetime counters include probe re-reads.
        with (
            Origin(
                size=10 << 20, latency=0.01, per_lane=4 << 20, pause=(7 * mib + mib // 2, 3.0),
            ) as origin,
            tempfile.TemporaryDirectory() as directory,
        ):
            output = pathlib.Path(directory) / "actual.pcm"
            player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                       "ao-pcm-waveheader": "no", "audio-format": "s16",
                                       "curl-fixed-requests": "4", "curl-max-request-size": "1MiB",
                                       "curl-buffer-size": "8MiB"})
            try:
                result = player.play(origin.url)
            finally:
                player.close()
            self.assertIsNotNone(origin.pause_window)
            paused, resumed = origin.pause_window
            during = [position for at, position in result["positions"]
                      if paused + 1.0 <= at <= resumed - 0.2]
            self.assertTrue(during, "playback reached the incomplete leading range")
            paused_range = next((start, end) for start, end in origin.requests
                if start <= origin.pause[0] < end)
            self.assertLessEqual(max(during), (paused_range[0] - 44) / 192000 + 0.1)
            self.assertEqual(output.read_bytes(), origin.pcm)

    def test_seek_during_partial_publication_delivers_exact_bytes(self):
        # Seek while one range is half published and later ranges are
        # retained: the queue is torn down mid-flight, and everything played
        # after the seek must be exactly the file from the seek target on.
        mib = 1 << 20
        with (
            Origin(
                size=6 << 20,
                latency=0.01,
                per_lane=4 << 20,
                etag='"v1"',
                pause=(mib + mib // 2, 3.0),
            ) as origin,
            tempfile.TemporaryDirectory() as directory,
        ):
            output = pathlib.Path(directory) / "actual.pcm"
            player = Player(
                LIBRARY,
                **{
                    "ao": "pcm",
                    "ao-pcm-file": output,
                    "ao-pcm-waveheader": "no",
                    "audio-format": "s16",
                    "curl-fixed-requests": "4",
                    "curl-max-request-size": "1MiB",
                    "curl-buffer-size": "8MiB",
                },
            )
            target = 2.0

            def seek_during_pause():
                if origin.pause_started.wait(30):
                    time.sleep(0.5)
                    player.command("seek", target, "absolute+exact")

            seeker = threading.Thread(target=seek_during_pause, daemon=True)
            try:
                seeker.start()
                player.play(origin.url)
                seeker.join(5)
            finally:
                player.close()
            self.assertIsNotNone(origin.pause_window)
            tail = origin.pcm[int(target * 192000):]
            self.assertTrue(output.read_bytes().endswith(tail))

    def test_retry_resumes_or_verifies_published_prefix(self):
        # A strong validator permits suffix retry; without one the incomplete
        # descriptor remains hidden and is re-read in full. Every byte still
        # reaches playback exactly once.
        for etag in ('"v1"', None):
            with self.subTest(etag=etag), Origin(size=2 << 20, fault="truncate", etag=etag,
                                                 fault_after=512 << 10) as origin, \
                    tempfile.TemporaryDirectory() as directory:
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16",
                                           "curl-fixed-requests": "4"})
                try:
                    player.play(origin.url)
                finally:
                    player.close()
                self.assertEqual(output.read_bytes(), origin.pcm)
                start, end = origin.fault_range
                middle = start + (end - start) // 2
                starts = [first for first, _ in origin.requests]
                if etag:
                    self.assertIn(middle, starts)
                    self.assertEqual(starts.count(start), 1)
                    retried = next(
                        index for index, (first, _) in enumerate(origin.requests) if first == middle
                    )
                    self.assertEqual(origin.if_ranges[retried], etag)
                else:
                    self.assertNotIn(middle, starts)
                    self.assertEqual(starts.count(start), 2)

    def test_connection_lost_after_a_whole_range_is_not_retried(self):
        # Every byte of the range arrived and was validated, then the
        # connection dropped. The range is complete: refetching from its end
        # would duplicate bytes the parallel queue also delivers (primary) or
        # request an empty range for a descriptor playback may already have
        # read and reused (parallel range). Both faults follow lavf's seek
        # back to the WAV data at byte 44, so playback reads what follows.
        for name, fault in (
            ("primary", {"fault_start": 44}),
            ("parallel range", {"fault_after": 3 << 20}),
        ):
            # Long enough that playback is still reading when the faulted
            # connection finally drops.
            with (
                self.subTest(request=name),
                Origin(size=12 << 20, fault="unterminated", etag='"v1"', **fault) as origin,
                tempfile.TemporaryDirectory() as directory,
            ):
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16",
                                           "curl-fixed-requests": "4"})
                try:
                    metrics = player.play(origin.url)["metrics"]
                finally:
                    player.close()
                self.assertIsNotNone(origin.fault_range)
                self.assertEqual(output.read_bytes(), origin.pcm)
                self.assertEqual(metrics["retry-attempts"], 0)

    def test_fallback_restarts_at_the_first_unread_byte(self):
        # A parallel range fails with no retries left, so the queue is dropped
        # for one request. With a strong validator its prefix may already be
        # read; without one it is still hidden. Either way playback continues
        # from exactly the first byte it has not read.
        for etag in ('"v1"', None):
            with self.subTest(etag=etag), Origin(size=12 << 20, fault="truncate", etag=etag,
                                                 fault_after=3 << 20) as origin, \
                    tempfile.TemporaryDirectory() as directory:
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16",
                                           "curl-fixed-requests": "4", "curl-max-retries": "0"})
                try:
                    metrics = player.play(origin.url)["metrics"]
                finally:
                    player.close()
                self.assertIsNotNone(origin.fault_range)
                self.assertEqual(metrics["selected-requests"], 1)
                self.assertEqual(output.read_bytes(), origin.pcm)

    def assert_stream_bytes(self, url, expected, **options):
        # Written out before any demuxer could pad, skip or seek.
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "stream"
            player = Player(LIBRARY, **{"stream-dump": output, **options})
            player.command("loadfile", url)
            deadline = time.monotonic() + 15
            while (event := player.lib.mpv_wait_event(player.handle, .1).contents).id != 7:
                # A player stuck in a dump cannot be closed either.
                self.assertLess(time.monotonic(), deadline, "the stream does not end")
            error = ctypes.cast(event.data, ctypes.POINTER(EndFile)).contents.error
            player.close()
            self.assertEqual(error, 0)
            actual = output.read_bytes()
            self.assertEqual(len(actual), len(expected))
            self.assertTrue(actual == expected)

    def test_a_compressed_range_does_not_end_the_file(self):
        # An object store serves ranges of the file as it was uploaded.
        # Subtitles grow when unpacked, other files are long when packed.
        for name, data in (("unpacked", b"0:00:01.00 a line of subtitles\n" * 20000),
                           ("packed", random.Random(0).randbytes(1 << 20))):
            with self.subTest(long=name), Origin() as origin:
                origin.payload = gzip.compress(data)

                def packed(handler, start, end):
                    ranged = "Range" in handler.headers
                    handler.send_response(206 if ranged else 200)
                    if ranged:
                        handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                    handler.send_header("Content-Encoding", "gzip")
                    handler.send_header("Content-Length", str(end - start))
                    handler.end_headers()
                    handler.wfile.write(origin.payload[start:end])
                    return True

                origin.range_response = packed
                self.assert_stream_bytes(origin.url, data)

    @staticmethod
    def send_part(handler, payload, start, end, length):
        # The header promises start to end, the body has only this length.
        handler.send_response(206)
        handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(payload)}")
        handler.send_header("Content-Length", str(length))
        handler.end_headers()
        handler.wfile.write(payload[start:start + length])
        return True

    def test_a_link_expires_for_two_requests_at_once(self):
        # The first reply leaves a gap before the queue. The request for it
        # and a later range are refused together, the earlier request first.
        gap, late = 100000, 1 << 20
        with Origin(size=4096) as entry, Origin(size=2 << 20, per_lane=0) as media:
            entry.redirects["/fixture.wav"] = media.url + "?old"
            waiting, both = {}, threading.Condition()

            def expire(handler, start, end):
                if handler.path.endswith("?new") or gap < start < late:
                    return False
                if not start:
                    return self.send_part(handler, media.payload, start, end, gap)
                with both:
                    waiting[start] = handler.connection
                    if len(waiting) == 2:
                        entry.redirects["/fixture.wav"] = media.url + "?new"
                        for offset in sorted(waiting):
                            waiting[offset].sendall(b"HTTP/1.1 410 Gone\r\nContent-Length: 0\r\n\r\n")
                        both.notify_all()
                    else:
                        both.wait_for(lambda: len(waiting) == 2, 5)
                return True

            media.range_response = expire
            self.assert_stream_bytes(entry.url, media.payload, **{
                "curl-fixed-requests": "2", "referrer": entry.url})
            self.assertEqual(len(waiting), 2)

    def test_an_expired_link_costs_no_requests(self):
        # The rest of the opening and the ranges are refused together. curl
        # reports them in the order they were started. The ranges are either
        # the first ones, or the next ones, started after the rest. Of those
        # the last one gets no answer, or a 509 that allows no retry.
        gap = 100000
        for first in ("ranges", "opening"):
            for status in (403, 509):
                with self.subTest(first=first, status=status), Origin(size=4096) as entry, \
                        Origin(size=8 << 20, per_lane=0) as media:
                    media.payload = media.pcm
                    entry.redirects["/fixture.wav"] = media.url + "?old"
                    served, waiting, refused, change = set(), {}, [], threading.Condition()

                    def expire(handler, start, end):
                        if handler.path.endswith("?new"):
                            return False
                        if not start:
                            return self.send_part(handler, media.payload, start, end, gap)
                        with change:
                            if first == "opening" and start != gap and len(served) < 4:
                                served.add(start)
                                change.wait_for(lambda: gap in waiting, 5)
                                return False
                            waiting[start] = handler.connection
                            change.notify_all()
                            if start != gap:
                                change.wait_for(lambda: not waiting, 5)
                                return True
                            # Without the opening there are three or four.
                            change.wait_for(lambda: len(waiting) == 5, .5)
                            refused.append(len(waiting))
                            entry.redirects["/fixture.wav"] = media.url + "?new"
                            order = sorted(waiting, key=lambda n: (n == gap) == (first == "ranges"))
                            for offset in order[:-1] if (first, status) == ("opening", 403) else order:
                                if offset == gap and first == "ranges":
                                    time.sleep(.05)
                                waiting[offset].sendall(b"HTTP/1.1 %d Refused\r\nContent-Length: 0\r\n\r\n"
                                                        % (403 if offset == gap else status))
                            waiting.clear()
                            change.notify_all()
                        return True

                    media.range_response = expire
                    with contextlib.closing(Player(LIBRARY, **{
                            "curl-fixed-requests": "4",
                            "curl-max-retries": "0" if first == "opening" else "1",
                            "http-header-fields": "X-Fixture-Token: secret",
                            "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
                        result = player.play(entry.url, timeout=15)
                    self.assertGreaterEqual(refused[0], 4)
                    self.assertEqual(len(entry.tokens), 2)
                    self.assertEqual(result["metrics"]["selected-requests"], 4)
                    self.assertGreaterEqual(result["metrics"]["consumer-delivered-bytes"], len(media.payload))

    def test_a_long_first_reply_leaves_no_gap_before_the_queue(self):
        # The server sends twice the range asked for and loses the connection.
        # The queue starts after all of it, further than the next request goes.
        with Origin(size=2 << 20, per_lane=0) as origin:
            def twice(handler, start, end):
                if start:
                    return False
                handler.send_response(206)
                handler.send_header("Content-Range", f"bytes 0-{2 * end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(2 * end))
                handler.end_headers()
                handler.wfile.write(origin.payload[:100000])
                handler.close_connection = True
                return True

            origin.range_response = twice
            self.assert_stream_bytes(origin.url, origin.payload, **{"curl-fixed-requests": "2"})

    def test_an_empty_range_is_asked_for_again(self):
        for name, empty in (("opening", 0), ("rest of the opening", 100000)):
            with self.subTest(request=name), Origin(size=1 << 20, per_lane=0) as origin:
                replies = []

                def part(handler, start, end):
                    if start == empty and start not in replies:
                        replies.append(start)
                        return self.send_part(handler, origin.payload, start, end, 0)
                    if not start and empty:
                        return self.send_part(handler, origin.payload, start, end, empty)
                    return False

                origin.range_response = part
                self.assert_stream_bytes(origin.url, origin.payload, **{"curl-fixed-requests": "2"})
                self.assertEqual(replies, [empty])

    def test_an_empty_hls_byte_range_is_skipped(self):
        with Origin(size=4096) as origin, contextlib.closing(Player(LIBRARY)) as player:
            origin.playlists["/list.m3u8"] = (b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
                b"#EXTINF:1,\n#EXT-X-BYTERANGE:0@100\nempty.aac\n"
                b"#EXTINF:1,\npart.aac\n#EXT-X-ENDLIST\n")
            # One second of silent AAC-LC in ADTS frames.
            origin.payload = bytes.fromhex("fff14c8001bffc211004608c1c") * 47
            player.play(origin.url.replace("/fixture.wav", "/list.m3u8"), timeout=8)

    def test_range_reply_longer_than_its_range_is_rejected(self):
        # A chunked 206 has no Content-Length to stop it. Bytes past the end
        # of the range belong to later offsets and must never be played here.
        for name, fault in (
            ("primary", {"fault_start": 44}),
            ("parallel range", {"fault_after": 3 << 20}),
        ):
            with self.subTest(request=name), Origin(size=6 << 20, fault="overlong", etag='"v1"',
                                                    **fault) as origin, \
                    tempfile.TemporaryDirectory() as directory:
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16",
                                           "curl-fixed-requests": "4"})
                try:
                    player.play(origin.url)
                finally:
                    player.close()
                self.assertIsNotNone(origin.fault_range)
                self.assertEqual(output.read_bytes(), origin.pcm)

    def test_replaced_file_is_never_spliced_into_playback(self):
        # The file changes while a published range is being retried. Whether
        # the validator or the re-read bytes reveal it, playback must stop
        # with a prefix of the original rather than mix two files.
        for etag in ('"v1"', None):
            # Fault after lavf's 5 MB format probe, which reads and seeks back.
            with self.subTest(etag=etag), Origin(size=8 << 20, fault="truncate", etag=etag,
                                                 changed=True, fault_after=7 << 20) as origin, \
                    tempfile.TemporaryDirectory() as directory:
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16",
                                           "curl-fixed-requests": "4", "curl-max-retries": "1"})
                try:
                    with contextlib.suppress(AssertionError):
                        player.play(origin.url, timeout=30)
                finally:
                    player.close()
                actual = output.read_bytes() if output.exists() else b""
                self.assertTrue(origin.replaced)
                self.assertLess(len(actual), len(origin.pcm))
                self.assertEqual(actual, origin.pcm[:len(actual)])

    def test_player_reports_playback_state_to_transport(self):
        # No host control at all: the player itself tells the transport when
        # the viewer paused, and what playback actually consumes, including
        # while the cache is full and the ordinary cache timer is idle.
        with Origin(size=4 << 20, latency=0.01) as origin:
            player = Player(LIBRARY, **{"pause": "yes", "ao-null-untimed": "no"})
            observed: dict[str, Any] = {}

            def paused_then_play(current):
                time.sleep(0.5)
                before = current.get("curl-transport-metrics")
                time.sleep(1.5)
                after = current.get("curl-transport-metrics")
                observed["paused"] = (before, after)
                observed["resumed-at"] = time.monotonic()
                current.set("pause", "no")

            try:
                result = player.play(origin.url, loaded=paused_then_play)
            finally:
                player.close()
            before, after = observed["paused"]
            self.assertTrue(after["playback-user-paused"])
            self.assertTrue(before["playback-user-paused"])
            self.assertEqual(after["playback-state-updates"], before["playback-state-updates"])
            playing = [metrics for at, metrics in result["samples"]
                       if result["started"] + at >= observed["resumed-at"] + 2]
            self.assertTrue(playing)
            self.assertFalse(playing[-1]["playback-user-paused"])
            # Even a full cache must report consumption every quarter second.
            self.assertGreaterEqual(
                playing[0]["playback-state-updates"] - after["playback-state-updates"], 7,
            )
            demand = playing[-1]["playback-demand-bits-per-second"]
            self.assertGreater(demand, 1536000 * 0.75)
            self.assertLess(demand, 1536000 * 1.25)

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_tcp_leaves_receive_buffers_to_the_kernel(self):
        with Origin(size=4 << 20) as origin, contextlib.closing(Player(LIBRARY)) as player:
            result = player.play(origin.url)
            connections = [row for _, metrics in result["samples"]
                           for row in metrics["connections"] if row["socket-generation"]]
            self.assertTrue(connections)
            for row in connections:
                self.assertEqual(row["receive-requested-bytes"], 0)
                self.assertGreater(row["receive-effective-bytes"], 0)
                self.assertEqual(row["receive-status"], 0)

    def test_a_larger_ceiling_alone_does_not_open_more_connections(self):
        with Origin(size=6 << 20, latency=.02, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-parallel-requests": "32"})) as player:
            player.configure(1, max_requests=32, delivery_bitrate=23000000)
            result = player.play(origin.url, timeout=20)
            self.assertLessEqual(result["metrics"]["peak-active-requests"], 16)

    def test_a_refusal_above_sixteen_keeps_the_server_limit(self):
        with Origin(size=12 << 20, latency=.04, per_lane=4 << 20, etag='"file"',
                    connection_limit=16, excess=429) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-http-mode": "http1",
                    "curl-parallel-requests": "32", "curl-fixed-requests": "20"})) as player:
            player.configure(1, max_requests=32, fixed_requests=20, http_mode=2)
            result = player.play(origin.url, timeout=30)
            self.assertTrue(origin.limited.is_set())
            self.assertLessEqual(result["metrics"]["selected-requests"], 16)

    def test_transport_restrictions_are_validated_atomically(self):
        player = Player(LIBRARY)
        try:
            player.configure(1, max_requests=3, fixed_requests=2,
                explore=False, http_mode=2,
                primary_origin="https://example.invalid:443", transport_samples=[])
            invalid_controls: tuple[dict[str, object], ...] = (
                {"max-requests": 0},
                {"max-requests": 33},
                {"max-requests": 2, "fixed-requests": 3},
                {"receive-mode": 2},
                {"receive-bytes": 4 << 20},
                {"http-mode": 4},
                {"explore": 1},
                {"primary-origin": "https://example.invalid/media"},
                {"primary-origin": "https://user:password@example.invalid"},
                {"transport-samples": [{}]},
                {"transport-samples": [0]},
                {"joint-extra-grant-bytes": 1},
                {"delivery-size-bytes": 1 << 60, "delivery-duration-seconds": 1e-300},
                {"direct-file": True, "source-size-bytes": 1 << 60, "source-duration-seconds": 1e-300},
            )
            for bad in invalid_controls:
                with self.subTest(fields=tuple(bad)):
                    self.assertLess(player.transport_control(
                        {"format": 2, "op": 0, "playback-epoch": 2, **bad}), 0)
                    self.assertEqual(player.get("curl-transport-metrics")["playback-epoch"], 1)
            sample = {"requests": 2, "http-version": 20, "range-bytes": 524288,
                      "ordered-bytes-per-second": 8000000, "ttfb-ms": 70.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3}
            player.configure(2, transport_samples=[sample])
            self.assertEqual(player.get("curl-transport-metrics")["playback-epoch"], 2)
            self.assertLess(player.transport_control({"format": 2, "op": 1,
                "playback-epoch": 2, "joint-extra-grant-bytes": 513 << 20}), 0)
        finally:
            player.close()

    LINK_NUMBERS = {"bytes", "unread", "segments", "mss", "window", "window-cap", "adv-mss",
                    "rcvbuf", "delay-us", "base-delay-us", "out-of-order", "idle-ms"}

    @unittest.skipUnless(sys.platform.startswith("linux"), "reads Linux's TCP state")
    def test_link_readings_follow_a_connection(self):
        # Ten readings a second for as long as data is on its way, kept long
        # enough that a host asking once a second misses none.
        with Origin(size=3 << 20, latency=.4, per_lane=512 << 10) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-parallel-requests": "1",
                                                      "curl-max-request-size": "8MiB"})) as player:
            seen = {}
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                player.lib.mpv_wait_event(player.handle, 1)
                for link in (player.get("curl-link-readings") or {}).get("connections", []):
                    seen.setdefault(link["socket-generation"], {}).update(
                        {row["t-us"]: row for row in link["readings"]})
            rows = [row for _, row in sorted(max(seen.values(), key=len).items())]
        self.assertGreater(len(rows), 25)
        steps = [b["t-us"] - a["t-us"] for a, b in zip(rows, rows[1:])]
        self.assertAlmostEqual(statistics.mean(steps), 100_000, delta=15_000)
        # Requests may follow one another every 100 ms. At an even pace every
        # reading would catch them at the same point.
        self.assertGreater(sum(abs(step - 100_000) > 10_000 for step in steps), len(steps) / 3)
        self.assertLess(max(steps), 300_000)
        moving = [(b["t-us"] - a["t-us"], b["bytes"] - a["bytes"]) for a, b in zip(rows, rows[1:])
                  if a["idle-reason"] == b["idle-reason"] == "reading" and a.get("bytes")]
        self.assertGreater(len(moving), 8)
        for field in ("bytes", "segments", "out-of-order"):
            values = [row[field] for row in rows if field in row]
            self.assertEqual(values, sorted(values), field)
        rate = sum(size for _, size in moving) / sum(step for step, _ in moving) * 1e6
        self.assertAlmostEqual(rate / (512 << 10), 1, delta=.2)
        self.assertIn("waiting-for-headers", [row["idle-reason"] for row in rows[:6]])
        for row in rows:
            self.assertLessEqual(row.keys() - {"t-us", "idle-reason"}, self.LINK_NUMBERS)
        # Only what cannot be zero: these are absent until the kernel knows.
        for field in ("mss", "window-cap", "adv-mss", "rcvbuf", "delay-us", "base-delay-us"):
            self.assertTrue(all(row[field] > 0 for row in rows if field in row), field)
        self.assertLess(rows[-1]["base-delay-us"], 20_000)

    @unittest.skipUnless(sys.platform.startswith("linux"), "reads Linux's TCP state")
    def test_link_readings_name_a_full_cache(self):
        with Origin(size=8 << 20, latency=0, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **{"ao-null-untimed": "no",
                                                      "curl-buffer-size": "1MiB",
                                                      "curl-parallel-requests": "1"})) as player:
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                player.lib.mpv_wait_event(player.handle, .1)
            # One reading may fall into a refill.
            reasons = [row["idle-reason"] for row in player.readings()["readings"][-5:]]
            self.assertEqual(statistics.mode(reasons), "paused-cache-full")
            player.command("stop")
            deadline = time.monotonic() + 1
            while time.monotonic() < deadline:
                player.lib.mpv_wait_event(player.handle, .1)
            last = player.readings()["readings"][-1]["idle-reason"]
            self.assertIn(last, ("closed", "between-requests"))

    @unittest.skipUnless(sys.platform.startswith("linux"), "reads Linux's TCP state")
    def test_link_trace_sees_each_arrival(self):
        # 16 KiB every 8 ms.
        with Origin(size=48 << 20, latency=0, per_lane=2 << 20, nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **ALWAYS_HUNGRY)) as player:
            player.command("loadfile", origin.url)
            connection = player.wait_for_connection()
            for attempt in range(5):
                start = time.monotonic()
                player.command_async(1, "curl-link-trace", connection)
                error, trace = player.reply(1)
                self.assertEqual(error, 0)
                # The limit runs from the start of the first trace. Check it
                # only when both calls fit inside the same second.
                player.command_async(2, "curl-link-trace", connection)
                again, _ = player.reply(2)
                if time.monotonic() - start < 1:
                    self.assertLess(again, 0)
                    if trace["looks"] > 100 or attempt == 4:
                        break
                time.sleep(1.1)  # a busy machine let it look too rarely
            else:
                self.fail("could not issue two trace requests within a second")
            offsets, segments = trace["arrivals"][::2], trace["arrivals"][1::2]
            self.assertEqual((offsets[0], segments[0]), (0, 0))
            self.assertEqual(offsets, sorted(offsets))
            self.assertEqual(segments, sorted(set(segments)))
            self.assertAlmostEqual(trace["duration-us"], 50_000, delta=10_000)
            self.assertGreater(trace["looks"], 2 * len(offsets))  # it does not wait for data
            self.assertGreaterEqual(len(offsets), 4)
            self.assertAlmostEqual(statistics.median(
                b - a for a, b in zip(offsets, offsets[1:]) if b - a > 1000), 7800, delta=2500)
            player.command_async(3, "curl-link-trace", 1 << 40)
            self.assertLess(player.reply(3)[0], 0)
            time.sleep(1)
            player.command_async(4, "curl-link-trace", connection)
            self.assertEqual(player.reply(4)[0], 0)

    @unittest.skipUnless(sys.platform.startswith("linux"), "Linux drops a SYN to a full listener")
    def test_link_probe_times_a_connect_or_says_it_never_returned(self):
        with Origin(size=48 << 20, latency=0, per_lane=2 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **ALWAYS_HUNGRY)) as player:
            player.command("loadfile", origin.url)
            connection = player.wait_for_connection()
            probe = player.probe(connection, within=5)
            self.assertIsNotNone(probe)
            self.assertGreater(probe["delay-us"], 0)
            self.assertLess(probe["delay-us"], 100_000)
            # Nobody accepts, and the queue is full.
            origin.server.shutdown()
            origin.server.socket.listen(0)
            address = origin.server.server_address
            waiting = []
            try:
                for _ in range(4):
                    client = socket.socket()
                    client.setblocking(False)
                    waiting.append(client)
                    client.connect_ex(address)
                probe = player.probe(connection, within=5)
                self.assertIsNotNone(probe)
                self.assertNotIn("delay-us", probe)
                # Such a server is left alone for ten seconds.
                self.assertIsNone(player.probe(connection, within=1))
            finally:
                for client in waiting:
                    client.close()

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_link_probe_keeps_to_its_budget(self):
        # Each probe is one more connection to somebody's server.
        with Origin(size=96 << 20, latency=0, per_lane=2 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **ALWAYS_HUNGRY)) as player:
            player.command("loadfile", origin.url)
            connection = player.wait_for_connection()
            self.assertIsNotNone(player.probe(connection, within=5))
            time.sleep(.8)
            player.command("set", "pause", "yes")
            self.assertIsNone(player.probe(connection, within=1), "nobody needs to know while paused")
            player.command("set", "pause", "no")
            sent = [time.monotonic()]
            for _ in range(14):
                self.assertIsNotNone(player.probe(connection, within=5))
                sent.append(time.monotonic())
            self.assertGreater(sent[-1] - sent[1], 12 * .7, "never one upon the other")
            before = player.readings()["readings"][-1]["bytes"]
            self.assertIsNone(player.probe(connection, within=1), "fifteen a minute")
            self.assertGreater(player.readings()["readings"][-1]["bytes"], before, "though data still came")
            # Another quality or the next film is another player. The server is the same.
            with contextlib.closing(Player(LIBRARY, **ALWAYS_HUNGRY)) as other:
                other.command("loadfile", origin.url)
                self.assertIsNone(other.probe(other.wait_for_connection(), within=1), "whoever asks")

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_link_probe_remembers_who_refused(self):
        with Origin(size=96 << 20, latency=0, per_lane=2 << 20) as origin, \
                Origin(size=96 << 20, latency=0, per_lane=2 << 20) as other, \
                contextlib.closing(Player(LIBRARY, **ALWAYS_HUNGRY)) as player:
            player.command("loadfile", origin.url)
            film = player.wait_for_connection()
            player.command("audio-add", other.url, "auto")
            beside = player.wait_for_connection()
            self.assertNotEqual(film, beside)
            origin.server.shutdown()
            origin.server.socket.close()
            self.assertNotIn("delay-us", player.probe(film, within=5))
            player.probe(beside, within=.2)
            self.assertIsNone(player.probe(film, within=1), "asking for another server changes nothing here")

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_link_probe_keeps_off_a_full_cache(self):
        with Origin(size=96 << 20, latency=0, per_lane=2 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **ALWAYS_HUNGRY)) as player:
            player.command("loadfile", origin.url)
            film = player.wait_for_connection()
            self.assertIsNotNone(player.probe(film, within=5))
            # Nobody plays this one, so its buffer fills while the film goes on.
            player.command("audio-add", origin.url, "auto")
            deadline = time.monotonic() + 30
            while True:
                last = {c["socket-generation"]: c["readings"][-1]["idle-reason"]
                        for c in player.get("curl-link-readings")["connections"]}
                if "paused-cache-full" in last.values() and last.get(film) == "reading":
                    break
                self.assertLess(time.monotonic(), deadline, last)
                time.sleep(.1)
            self.assertIsNone(player.probe(film, within=1), "there is no room for more")

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_link_probe_needs_data_on_the_way(self):
        with Origin(size=8 << 20, latency=0, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **{"ao-null-untimed": "no",
                                                      "curl-buffer-size": "1MiB",
                                                      "curl-parallel-requests": "1"})) as player:
            player.command("loadfile", origin.url)
            connection = player.wait_for_connection()
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                player.lib.mpv_wait_event(player.handle, .05)
                if player.readings()["readings"][-1]["idle-reason"] == "paused-cache-full":
                    break
            refused = 0
            for _ in range(5):
                player.command_async(1, "curl-link-probe", connection)
                refused += player.reply(1)[0] < 0
                time.sleep(.75)
            self.assertGreaterEqual(refused, 4, "a full cache needs no probe, a refill may allow one")
            player.command("stop")
            player.command_async(2, "curl-link-probe", connection)
            self.assertLess(player.reply(2)[0], 0)

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_link_paths_tell_servers_apart(self):
        with Origin(size=8 << 20, latency=0, per_lane=1 << 20) as origin, \
                Origin(size=8 << 20, latency=0, per_lane=1 << 20) as other, \
                contextlib.closing(Player(LIBRARY, **{"curl-parallel-requests": "3",
                                                      "curl-max-request-size": "256KiB"})) as player:
            player.command("loadfile", origin.url)
            film = player.wait_for_connection()
            time.sleep(1)
            before = {link["socket-generation"]: link.get("path")
                      for link in player.get("curl-link-readings")["connections"]}
            self.assertGreater(len(before), 1)
            self.assertEqual({path for path in before.values() if path}, {before[film]})
            if sys.platform != "win32":  # counts no segments
                player.command_async(1, "curl-link-trace", film)
                self.assertEqual(player.reply(1)[1]["path"], before[film])
            self.assertEqual(player.probe(film, within=5)["path"], before[film])
            player.command_async(2, "audio-add", other.url)
            player.reply(2)
            time.sleep(1)
            paths = {link["path"] for link in player.get("curl-link-readings")["connections"]
                     if link["socket-generation"] not in before and "path" in link}
            self.assertTrue(paths - {before[film]}, "another server is another path")

    @unittest.skipUnless(SOCKET_PROBES, "requires native socket probes")
    def test_link_trace_and_probe_do_not_outlive_the_stream(self):
        # Under AddressSanitizer this also finds a trace that reads a socket
        # or a context that is gone.
        with Origin(size=8 << 20, latency=0, per_lane=1 << 20) as origin:
            for delay in (0, .005, .02, .06):
                for ending in ("stop", "quit"):
                    with self.subTest(delay=delay, ending=ending):
                        player = Player(LIBRARY, **{"curl-parallel-requests": "1",
                                                    "curl-max-request-size": "16MiB"})
                        try:
                            player.command("loadfile", origin.url)
                            connection = player.wait_for_connection()
                            player.command_async(1, "curl-link-trace", connection)
                            player.command_async(2, "curl-link-probe", connection)
                            time.sleep(delay)
                            started = time.monotonic()
                            if ending == "stop":
                                player.command("stop")
                                player.reply(1, 2)
                        finally:
                            player.close()
                        self.assertLess(time.monotonic() - started, 1)

    def test_matching_playback_sample_guides_startup(self):
        # A healthy single request already covers this stream. A saved
        # playback measurement has a concrete HTTP version and range size,
        # unlike the protocol-agnostic speed probe.
        with Origin(size=1 << 20, latency=.025, per_lane=2 << 20) as origin:
            player = Player(LIBRARY)
            sample = {"requests": 1, "http-version": 11, "range-bytes": 64 << 10,
                      "demand-bps": 1536000, "winner": 1,
                      "ordered-bytes-per-second": 2000000, "ttfb-ms": 25.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3}
            try:
                player.configure(1, max_requests=4, delivery_bitrate=1536000.,
                                 primary_origin=origin.url.rsplit("/", 1)[0],
                                 transport_samples=[sample])
                result = player.play(origin.url)
                self.assertEqual(result["metrics"]["peak-active-requests"], 1)
            finally:
                player.close()

    def test_one_request_uses_the_ring_regardless_of_the_ceiling(self):
        with Origin(size=2 << 20, latency=0, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            player.configure(1, max_requests=8, fixed_requests=1)
            player.play(origin.url)
            self.assertEqual(origin.requests[1], (256 << 10, 512 << 10))

    def test_a_subtitle_leaves_the_film_measured(self):
        # A late piece is rescued by what the film's own lanes deliver, not by
        # the rate of a subtitle that came beside it.
        with Origin(size=48 << 20, latency=.02, per_lane=1 << 20, wav=HEAVY_WAV) as origin, \
                Origin(size=1 << 20, latency=.02, per_lane=16 << 10) as subtitle, \
                contextlib.closing(Player(LIBRARY, **{"ao-null-untimed": "no"})) as player:
            subtitle.payload = b"".join(b"%d\n00:00:%02d,000 --> 00:00:%02d,500\n%s\n\n" % (n + 1, n, n, b"line " * 20)
                                        for n in range(50))
            player.configure(1, max_requests=4, fixed_requests=4, delivery_bitrate=8000000.)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 5
            while True:
                metrics = player.get("curl-transport-metrics")
                before = [lane["capacity-bytes-per-second"] for lane in metrics["lane-samples"] if lane["samples"]]
                if len(before) >= 3:
                    break
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)
            player.command_async(1, "sub-add", subtitle.url)
            self.assertEqual(player.reply(1)[0], 0)
            after = player.get("curl-transport-metrics")
            self.assertTrue(subtitle.requests)
            self.assertEqual(after["stream-id"], metrics["stream-id"])
            rates = [lane["capacity-bytes-per-second"] for lane in after["lane-samples"] if lane["samples"]]
            self.assertGreaterEqual(len(rates), 3, rates)
            self.assertGreater(min(rates), 128 << 10, rates)
            # The next film takes over.
            player.configure(2, max_requests=4, delivery_bitrate=8000000.)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 3
            while player.get("curl-transport-metrics")["stream-id"] <= after["stream-id"]:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.02)

    def test_a_subtitle_does_not_outrun_a_film_that_has_just_begun(self):
        with Origin(size=8 << 20, latency=.02, per_lane=32 << 10) as film, \
                Origin(size=4 << 20, latency=.005) as subtitle, \
                contextlib.closing(Player(LIBRARY, **{"ao-null-untimed": "no"})) as player:
            subtitle.payload = b"".join(b"%d\n00:%02d:%02d,000 --> 00:%02d:%02d,500\n%s\n\n" %
                                        (n + 1, n // 60, n % 60, n // 60, n % 60, b"line " * 400) for n in range(2000))
            player.command("loadfile", film.url)
            # At 32 KiB/s the opening MiB takes eight seconds even on four
            # sockets, plus the initial single request and the seek back.
            player.wait_for_connection(timeout=15)
            playing = player.get("curl-transport-metrics")["stream-id"]
            player.command_async(1, "sub-add", subtitle.url)
            measured = set()
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                measured.add(player.get("curl-transport-metrics")["stream-id"])
                time.sleep(.01)
            self.assertGreater(sum(end - start for start, end in subtitle.requests), 2 << 20)
            self.assertEqual(measured, {playing})

    def test_the_larger_of_separate_streams_is_the_measured_one(self):
        # Neither of two parts of one EDL is the film's own stream.
        with Origin(size=4 << 20, latency=.02, per_lane=32 << 10) as sound, \
                Origin(size=24 << 20, latency=.02, per_lane=2 << 20) as film, \
                contextlib.closing(Player(LIBRARY, **{"ao-null-untimed": "no"})) as player:
            player.command("loadfile", "edl://" + ";!new_stream;".join(
                f"%{len(part.url)}%{part.url}" for part in (sound, film)))
            deadline = time.monotonic() + 10
            while True:
                metrics = player.get("curl-transport-metrics") or {"streams": []}
                streams = [s["stream-id"] for s in metrics["streams"]]
                if len(streams) == 2 and metrics["stream-id"] == max(streams):
                    break
                self.assertLess(time.monotonic(), deadline, streams)
                time.sleep(.02)

    def test_one_http2_timeout_does_not_ban_the_protocol(self):
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=2 << 20, latency=.01, per_lane=4 << 20, etag='"film"',
                       pause=(64 << 10, 10)) as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url:
            options = {"curl-fixed-requests": 1, "curl-parallel-requests": 1,
                       "curl-http-mode": "tcp", "network-timeout": 1,
                       "demuxer": "rawaudio", "tls-verify": "yes",
                       "tls-ca-file": pathlib.Path(directory) / "cert.pem"}
            versions = []

            def remember(path, headers):
                if versions:
                    origin.pause = None
                versions.append(headers.get("Via", "").split()[0])
                return True

            origin.allow_headers = remember
            for play in range(2):
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    result = player.play(url, timeout=12)
                    if play == 0:
                        self.assertGreater(result["metrics"]["retry-attempts"], 0)
            self.assertGreater(len(versions), 8)
            self.assertTrue(all(v.startswith("2") for v in versions), versions)

    def test_failed_http2_batch_shares_one_new_connection(self):
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=3 << 20, latency=.02, per_lane=4 << 20, etag='"film"') as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url:
            options = {"curl-fixed-requests": 4, "curl-http-mode": "tcp",
                       "network-timeout": 1, "demuxer": "rawaudio", "tls-verify": "yes",
                       "tls-ca-file": pathlib.Path(directory) / "cert.pem"}
            held = set()

            def stall(start):
                with origin.lock:
                    if start in held or len(held) == 4:
                        return
                    held.add(start)
                time.sleep(5)

            origin.before_body = stall
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                result = player.play(url, timeout=12)
            self.assertEqual(len(held), 4)
            self.assertGreaterEqual(result["metrics"]["retry-attempts"], 4)
            self.assertEqual(result["metrics"]["sockets-opened"], 2)

    def test_repeated_http2_timeout_obeys_the_http1_limit(self):
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=5 << 20, latency=.02, per_lane=4 << 20, etag='"film"') as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url:
            options = {"curl-fixed-requests": 4, "curl-http-mode": "http1",
                       "demuxer": "rawaudio", "tls-verify": "yes",
                       "tls-ca-file": pathlib.Path(directory) / "cert.pem"}
            origin.payload = origin.pcm
            origin.reject = lambda path, start: (429, None) if origin.active else None
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                first = player.play(url, timeout=12)
                self.assertEqual(first["metrics"]["selected-requests"], 1)

            # No more refusals. Two HTTP/2 attempts at the same hole stall.
            # Once back on HTTP/1.1 the first film's limit still applies.
            origin.reject = None
            origin.pause = (320 << 10, 8)
            versions = []

            def remember(path, headers):
                version = headers.get("Via", "").split()[0]
                versions.append((version, headers.get("Range")))
                if version.startswith("1.1"):
                    origin.pause = None
                return True

            origin.allow_headers = remember
            options.update({"curl-http-mode": "tcp", "network-timeout": 1})
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                second = player.play(url, timeout=16)
            self.assertTrue(versions[0][0].startswith("2"), versions)
            self.assertTrue(versions[-1][0].startswith("1.1"), versions)
            self.assertEqual(second["metrics"]["selected-requests"], 1)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_http2_failure_during_a_jump_starts_http1_with_its_own_count(self):
        if self.repeated_far_away(20):
            return
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        for learned in (3, None):
            with self.subTest(learned=learned):
                self.check_http2_jump(learned)

    def check_http2_jump(self, learned):
        # The probe completes on HTTP/2. Stall its following ranges through
        # their retry, then count the first HTTP/1.1 batch before it can reply.
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=24 << 20, latency=.02, per_lane=4 << 20, etag='"film"') as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url, \
                contextlib.closing(Player(LIBRARY, **{
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000,
                    "curl-http-mode": "tcp", "network-timeout": 1,
                    "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes",
                })) as player:
            origin.payload = origin.pcm
            sample = {"requests": 12, "http-version": 20, "range-bytes": 128 << 10,
                      "ordered-bytes-per-second": 5000000, "ttfb-ms": 20.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3,
                      "demand-bps": 1536000, "winner": 1}
            prior = {**sample, "requests": learned, "http-version": 11,
                     "updated-at-ms": sample["updated-at-ms"] - 1000}
            # Configure TCP here since configure also sets the HTTP mode.
            # The two delayed hops would otherwise trigger automatic slow-origin handling.
            player.configure(1, max_requests=12, http_mode=1, delivery_bitrate=1536000.,
                             primary_origin=url.rsplit("/", 1)[0],
                             transport_samples=[sample, prior] if learned else [sample])
            via = threading.local()
            held = []
            measured = threading.Event()
            fallback = threading.Event()

            def remember(path, headers):
                via.version = headers.get("Via", "")
                if via.version.startswith("1.1"):
                    fallback.set()
                    measured.wait(3)
                return True

            def stall(start):
                if start < 16 << 20 or not via.version.startswith("2"):
                    return
                with origin.lock:
                    held.append(start)
                    if len(held) == 1:
                        return
                fallback.wait(8)

            def jump(current):
                # At 20 ms the file can load before the probe finishes.
                # Jump from an established batch, after the probe and two ranges.
                self.wait(lambda: current.get("curl-transport-metrics")["finished-requests"] >= 3, 3)
                self.assertEqual(current.get("curl-transport-metrics")["selected-requests"], 12)
                current.command("seek", 100, "absolute+exact")
                self.assertTrue(fallback.wait(10), held)
                m = current.get("curl-transport-metrics")
                measured.set()
                self.assertEqual(m["selected-requests"], learned or 8)
                self.assertEqual(m["active-requests"], learned or 8)

            origin.allow_headers = remember
            origin.before_body = stall
            player.play(url, loaded=jump, timeout=16)
            self.assertLess(len(set(held)), len(held))

    def test_a_film_that_left_http2_learns_the_connection_limit(self):
        # Two HTTP/1.1 connections are served, others wait without a word.
        # The next film begins with HTTP/2 too and keeps to two from the start.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=12 << 20, latency=.15, per_lane=1 << 20, etag='"file"') as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url:
            via = threading.local()
            silent = []

            def remember(path, headers):
                via.version = headers.get("Via", "")
                return True

            def reject(path, start):
                if via.version.startswith("1.1") and origin.active - len(silent) >= 2:
                    silent.append(start)
                    return 0, None

            origin.payload = origin.pcm
            origin.allow_headers = remember
            origin.reject = reject
            counts = []
            for _ in range(2):
                # A WAV file would seek back to its start, over HTTP/1.1.
                with contextlib.closing(Player(LIBRARY, **{
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                        "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes"})) as player:
                    player.configure(1, max_requests=4, delivery_bitrate=20000000.)
                    counts.append(player.play(url, timeout=30)["metrics"]["selected-requests"])
            self.assertTrue(silent)
            self.assertEqual(counts, [2, 2])

    def test_a_shared_connections_count_opens_no_connections(self):
        with Origin(size=2 << 20, latency=.06, per_lane=1 << 20) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            sample = {"requests": 16, "http-version": 20, "range-bytes": 64 << 10,
                      "ordered-bytes-per-second": 5000000, "ttfb-ms": 60.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3,
                      "demand-bps": 2000000, "winner": 1}
            player.configure(1, max_requests=16, delivery_bitrate=2000000.,
                             primary_origin=origin.url.rsplit("/", 1)[0], transport_samples=[sample])
            counts = [m["selected-requests"] for _, m in player.play(origin.url)["samples"]]
            self.assertLess(next((n for n in counts if n > 1), 1), 16)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_an_http2_answer_keeps_the_count_http1_learned(self):
        if self.repeated_far_away(20):
            return
        # Automatic begins with HTTP/2. The server answers late and its first
        # piece is too slow for the film, so it goes on with HTTP/1.1.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=24 << 20, latency=.15, per_lane=1 << 20) as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url, \
                contextlib.closing(Player(LIBRARY, **{
                    "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes",
                })) as player:
            sample = {"requests": 6, "http-version": 11, "range-bytes": 256 << 10,
                      "ordered-bytes-per-second": 5000000, "ttfb-ms": 60.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3,
                      "demand-bps": 20000000, "winner": 1}
            player.configure(1, max_requests=8, delivery_bitrate=20000000.,
                             primary_origin=url.rsplit("/", 1)[0], transport_samples=[sample])
            samples = player.play(url)["samples"]
            self.assertIn(20, [c["http-version"] for _, m in samples for c in m["connections"]])
            counts = [m["selected-requests"] for _, m in samples]
            self.assertEqual(next((n for n in counts if n > 1), 1), 6, counts[:40])
            parallel = [m["selected-requests"] for _, m in samples
                        if sum(c["http-version"] == 11 for c in m["connections"]) > 1]
            self.assertTrue(parallel, "did not leave HTTP/2")
            self.assertEqual(parallel[0], 6, parallel[:40])

    def test_only_a_recent_winner_for_this_demand_can_seed_the_count(self):
        day = 86400000
        for age, demand, winner, use in [(6, 2000000, 1, True), (8, 2000000, 1, False),
                                         (0, 96000000, 1, False), (0, 2000000, 0, False)]:
            with self.subTest(age=age, demand=demand, winner=winner), \
                    Origin(size=1 << 20, latency=.025, per_lane=2 << 20) as origin, \
                    contextlib.closing(Player(LIBRARY)) as player:
                sample = {"requests": 1, "http-version": 11, "range-bytes": 256 << 10,
                          "ordered-bytes-per-second": 400000, "ttfb-ms": 25.0,
                          "updated-at-ms": int(time.time() * 1000) - age * day,
                          "source": 2, "samples": 3, "demand-bps": demand, "winner": winner}
                player.configure(1, max_requests=4, delivery_bitrate=2000000.,
                                 primary_origin=origin.url.rsplit("/", 1)[0],
                                 transport_samples=[sample])
                result = player.play(origin.url)
                self.assertEqual(result["metrics"]["peak-active-requests"] == 1, use)

    def test_warm_wait_costs_more_bytes_for_a_higher_bitrate(self):
        for bitrate, grow in [(2000000, False), (96000000, True)]:
            with self.subTest(bitrate=bitrate), \
                    Origin(size=4 << 20, latency=.027, per_lane=0) as origin, \
                    contextlib.closing(Player(LIBRARY, **{"curl-max-request-size": "1MiB"})) as player:
                player.configure(1, max_requests=1, fixed_requests=1, delivery_bitrate=bitrate)
                player.play(origin.url)
                sizes = [end - start for start, end in origin.requests]
                self.assertEqual(sizes[0], 256 << 10)
                self.assertEqual(max(sizes) > 256 << 10, grow)
                self.assertLessEqual(max(sizes), 1 << 20)

    def test_a_slow_answer_nearby_needs_no_extra_range_memory(self):
        # A long wait for the server on loopback is not a long TCP path.
        with Origin(size=8 << 20, latency=.15, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-buffer-size": "4MiB",
                    "curl-max-request-size": "2MiB"})) as player:
            player.configure(1, max_requests=8, fixed_requests=8, delivery_bitrate=96000000)
            result = player.play(origin.url, timeout=30)
            samples = [m for _, m in result["samples"] if m["active-streams"]]
            self.assertTrue(samples)
            self.assertEqual({m.get("requested-range-grant-bytes") for m in samples}, {0})
            self.assertLessEqual(max(m["allocated-raw-bytes"] for m in samples), 4 << 20)

    def test_saved_larger_range_guides_growth(self):
        with Origin(size=1 << 20, latency=.11, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            sample = {"requests": 1, "http-version": 11, "range-bytes": 256 << 10,
                      "ordered-bytes-per-second": 2000000, "ttfb-ms": 110.0,
                      "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3}
            player.configure(1, max_requests=4, fixed_requests=1,
                             primary_origin=origin.url.rsplit("/", 1)[0], transport_samples=[sample])
            player.play(origin.url)
            start, end = origin.requests[1]
            self.assertEqual(end - start, 256 << 10)

    def test_a_full_link_is_not_a_long_path(self):
        # Eight requests share 600 KiB/s, so each answer waits for the others.
        # Larger ranges would only make that wait longer, and the piece that
        # playback needs next would come with an eighth of the link.
        with Origin(size=6 << 20, latency=.01, per_lane=0, shared=600 << 10) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            player.configure(1, max_requests=8, fixed_requests=8,
                             primary_origin=origin.url.rsplit("/", 1)[0])
            result = player.play(origin.url)
            self.assertGreater(result["metrics"]["ttfb-ms"], 200)
            # Opening and seeking ask for 256 KiB, which here is at the start.
            self.assertEqual({end - start for start, end in origin.requests if start > 256 << 10}
                             - {len(origin.payload) % (64 << 10)}, {64 << 10})

    def test_one_late_seek_reply_does_not_turn_off_parallel_requests(self):
        # A burst on a shared connection can delay the next headers
        # and then deliver the entire primary body at once. That says
        # nothing about how fast the rest of the file can arrive.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "demuxer-max-bytes": "256KiB", "ao-null-untimed": "no"}
        with Origin(size=12 << 20, latency=.01, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=8, delivery_bitrate=6144000)
            late = []

            def delay(path, offset):
                if offset >= 10 << 20 and not late:
                    late.append(offset)
                    time.sleep(.25)

            def jump(current):
                deadline = time.monotonic() + 5
                while (current.get("time-pos") or 0) <= 0:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.02)
                current.command("seek", 14, "absolute+exact")

            origin.reject = delay
            player.play(origin.url, loaded=jump, timeout=12)
            self.assertTrue(late)
            following = [end - start for start, end in origin.requests if start > late[0]]
            self.assertGreater(len(following), 1)
            self.assertLessEqual(max(following), 256 << 10)

    @unittest.skipUnless(sys.platform.startswith("linux"), "Linux drops who finds the queue full")
    def test_a_lost_handshake_is_not_a_long_path(self):
        # The film starts in its middle, so the first answer is cut off. The next
        # connection loses its first packet, which is sent again after a second.
        with Origin(size=8 << 20, latency=1.5, per_lane=1 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, demuxer="rawaudio")) as player:
            player.configure(1, max_requests=8, fixed_requests=8, delivery_bitrate=8000000,
                             primary_origin=origin.url.rsplit("/", 1)[0])
            player.command("loadfile", origin.url, "replace", "0", "start=30")
            time.sleep(1.2)
            origin.latency = .01
            with origin.full_queue():
                time.sleep(.8)
                self.assertEqual(len(origin.requests), 1)
            time.sleep(2)
            # Opening and seeking ask for 256 KiB.
            after = [end - start for start, end in origin.requests[2:]]
            self.assertGreater(len(after), 8)
            self.assertEqual(max(after), 64 << 10)

    def test_a_new_address_brings_its_own_distance(self):
        # The address of the film expires, and the next one is much further away.
        with Origin(size=4096) as entry, \
                Origin(size=16 << 20, latency=.01, per_lane=2 << 20, etag='"v1"') as near, \
                Origin(size=16 << 20, latency=.15, per_lane=2 << 20, etag='"v1"') as far, \
                contextlib.closing(Player(LIBRARY)) as player:
            entry.redirects["/fixture.wav"] = near.url

            def expire(path, start):
                if start >= 8 << 20:
                    entry.redirects["/fixture.wav"] = far.url
                    return 403, None

            near.reject = expire
            player.configure(1, max_requests=4, fixed_requests=4)
            player.play(entry.url)
            # Opening an address asks for 256 KiB.
            self.assertEqual({end - start for start, end in near.requests if start > 256 << 10}, {64 << 10})
            self.assertGreater(max(end - start for start, end in far.requests[1:]), 64 << 10)

    def test_an_early_quick_answer_does_not_count_forever(self):
        # A proxy nearby holds the start of the film and fetches the rest from far
        # away. Ranges of 64 KiB would carry 10 Mbit/s of what it could send.
        with Origin(size=20 << 20, latency=.01) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            def fetch(path, start):
                if start >= 4 << 20:
                    origin.latency = .2

            origin.reject = fetch
            player.configure(1, max_requests=4, fixed_requests=4,
                             primary_origin=origin.url.rsplit("/", 1)[0])
            player.play(origin.url)
            sizes = [end - start for start, end in origin.requests if start > 256 << 10]
            self.assertEqual(set(sizes[:48]), {64 << 10})
            self.assertGreaterEqual(max(sizes[-16:]), 256 << 10)

    def repeated_far_away(self, milliseconds):
        # Run this test again in a network where the server is that far away.
        if "CURL_TRANSPORT_FAR" in os.environ:
            return False
        shell = f'ip link set lo up && tc qdisc add dev lo root netem delay {milliseconds / 2}ms || exit 77; exec "$@"'
        inside = subprocess.run(
            ["unshare", "--user", "--map-root-user", "--net", "sh", "-c", shell, "sh", sys.executable,
             __file__, "--libmpv", LIBRARY, self.id().split(".", 1)[1]],
            env=os.environ | {"CURL_TRANSPORT_FAR": "1"}, capture_output=True, text=True, timeout=120)
        if inside.returncode == 77 or "unshare" in inside.stderr:
            self.skipTest("no private network here")
        self.assertEqual(inside.returncode, 0, inside.stderr)
        return True

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_the_first_http1_requests_keep_the_learned_limit(self):
        # Automatic leaves HTTP/2 here before its first parallel request. The
        # first film is refused all but two connections, the second knows it.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        if self.repeated_far_away(120):
            return
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=8 << 20, latency=.02, per_lane=4 << 20, etag='"file"') as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url:
            via = threading.local()
            refused = []

            def remember(path, headers):
                via.version = headers.get("Via", "")
                return True

            def reject(path, start):
                if via.version.startswith("1.1") and origin.active >= 2:
                    refused.append(start)
                    return 429, None

            origin.payload = origin.pcm
            origin.allow_headers = remember
            origin.reject = reject
            counts = []
            learned = []
            for _ in range(2):
                counts.append(len(refused))
                # A WAV file would seek back to its start, over HTTP/1.1.
                with contextlib.closing(Player(LIBRARY, **{
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                        "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes"})) as player:
                    player.configure(1, max_requests=8, delivery_bitrate=20000000.)
                    learned.append(player.play(url, timeout=40)["metrics"]["selected-requests"])
            self.assertGreater(counts[1], 0)
            # A range that ends just then can let a third request in, and
            # the first film learns three.
            self.assertLessEqual(len(refused) - counts[1], learned[0] - 2)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_known_rate_opens_all_connections_at_once(self):
        # Automatic leaves HTTP/2 with the first answer. The count for separate
        # connections follows in the next pass, not a quarter of a second later.
        # This far away the first answer comes just after a tick of that timer.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        if self.repeated_far_away(65):
            return
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=8 << 20, latency=0, per_lane=4 << 20) as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url, \
                contextlib.closing(Player(LIBRARY, **{
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                    "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes"})) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=8, delivery_bitrate=23000000.)
            counts = [m["selected-requests"] for _, m in player.play(url, timeout=40)["samples"]]
            self.assertIn(8, counts)
            # One look can fall between the two passes.
            between = [n for n in counts[:counts.index(8)] if n > 1]
            self.assertLessEqual(len(between), 1, counts[:40])

    def batching(self):
        with contextlib.closing(Player(LIBRARY)) as player:
            facts = player.get("curl-transport-capabilities")
        return facts["http3"] and facts["quic-batching"] and facts["hw-aes"] == 1

    def test_http3_needs_a_kernel_that_batches(self):
        if self.run_with_network_hook():
            return
        ctypes.CDLL(None).limit_udp(0, 1)
        self.assertFalse(self.batching())

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_no_buffer_for_http3_leaves_the_other_ways_open(self):
        # The server offers HTTP/3, but the system gives its socket no room.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        if "CURL_TRANSPORT_FAR" not in os.environ and not self.batching():
            self.skipTest("this build never chooses HTTP/3 by itself")
        if self.repeated_far_away(100) or self.run_with_network_hook():
            return
        ctypes.CDLL(None).limit_udp(4096, 0)
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=96 << 20, latency=0, per_lane=2 << 20) as origin, \
                http2_proxy(pathlib.Path(directory), origin, "--http2-altsvc=h3,{port}") as url, \
                contextlib.closing(Player(LIBRARY, **{
                    "curl-buffer-size": "32MiB", "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                    "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes"})) as player:
            origin.payload = origin.pcm
            # One connection was enough last time. Today it is too slow.
            player.configure(1, max_requests=8, delivery_bitrate=60000000.,
                             primary_origin=url.rsplit("/", 1)[0], transport_samples=[{
                                 "requests": 1, "http-version": 20, "range-bytes": 256 << 10,
                                 "ordered-bytes-per-second": 9000000, "ttfb-ms": 105.0, "source": 2,
                                 "samples": 3, "winner": 1, "demand-bps": 60000000,
                                 "updated-at-ms": int(time.time() * 1000)}])
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "joint-extra-grant-bytes": 32 << 20}), 0)
            refused = ctypes.CDLL(None).udp_sockets_limited
            looks = []

            def look(metrics):
                if refused():
                    looks.append((time.monotonic(), refused(),
                                  sum(c["http-version"] == 11 for c in metrics["connections"])))
                return looks and looks[-1][0] - looks[0][0] > 5

            player.play(url, timeout=60, until=look)
            self.assertTrue(looks, "HTTP/3 was never tried")
            self.assertGreaterEqual(looks[-1][2], 4)
            halfway = next(count for when, count, _ in looks if when - looks[0][0] > 2.5)
            self.assertEqual(refused(), halfway, "tried again and again")

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_the_front_is_asked_for_before_what_lies_behind(self):
        # Far away, the first reply over HTTP/2 ends while the separate
        # connections are still busy with their short first pieces.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        if self.repeated_far_away(300):
            return
        # One more connection is open only until that reply is through, and
        # none where eight are all the viewer or the server allows.
        for limits, most in (({"max_requests": 16}, 9), ({"max_requests": 8}, 8),
                             ({"max_requests": 16, "fixed_requests": 8}, 8)):
            with self.subTest(limits=limits):
                self.check_front_order(limits, most)

    def check_front_order(self, limits, most):
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=12 << 20, latency=0) as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url, \
                contextlib.closing(Player(LIBRARY, **{
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                    "cache-pause-initial": "yes", "cache-pause-wait": "8",
                    "demuxer-max-bytes": "16MiB", "demuxer-readahead-secs": "30",
                    "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes"})) as player:
            origin.payload = origin.pcm
            others = threading.Semaphore(0)
            replied = threading.Event()
            place = itertools.count()
            active = []
            front = 704 << 10

            def in_turn(handler, start, end):
                active.append((replied.is_set(), origin.active))
                if start > front:
                    return False
                handler.send_response(206)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                last = end - 1024
                handler.wfile.write(origin.payload[start:last])
                if start:
                    others.release()
                    replied.wait(5)
                    # One after the other, all before a new connection can ask.
                    time.sleep(.25 + next(place) * .03)
                else:
                    for _ in range(7):
                        others.acquire(timeout=5)
                    time.sleep(.3)
                    replied.set()
                handler.wfile.write(origin.payload[last:end])
                return True

            origin.range_response = in_turn
            player.configure(1, delivery_bitrate=23000000., **limits)
            player.play(url, timeout=40)
            # Two sent together can change places on the way.
            self.assertLess([start for start, _ in origin.requests].index(front), 10, origin.requests[:20])
            self.assertEqual(max(count for _, count in active[:8 if most == 8 else 9]), most, active[:16])
            self.assertLessEqual(max(count for after, count in active[:16] if after), 8, active[:16])

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_slow_server_counts_behind_a_long_way(self):
        # A proxy 90 ms away takes 95 ms more for what it has to fetch. None of
        # that is our own queue, and four ranges of 64 KiB carry 11 Mbit/s at most.
        if self.repeated_far_away(90):
            return
        with Origin(size=16 << 20, latency=.095, per_lane=8 << 20) as origin, \
                contextlib.closing(Player(LIBRARY)) as player:
            player.configure(1, max_requests=4, fixed_requests=4,
                             primary_origin=origin.url.rsplit("/", 1)[0])
            player.play(origin.url)
            self.assertGreater(max(end - start for start, end in origin.requests[-16:]), 64 << 10)

    def test_socket_and_host_probes_match_the_kernel(self):
        # RTT comes from the kernel's TCP state, not request timing, and host
        # receive ceilings and AES support are what the system reports.
        if not sys.platform.startswith("linux"):
            self.skipTest("compares against Linux /proc")
        with Origin(size=4 << 20, latency=0.05) as origin:
            player = Player(LIBRARY)
            try:
                result = player.play(origin.url)
            finally:
                player.close()
        live = [metrics for _, metrics in result["samples"] if metrics["open-sockets"] > 0]
        self.assertTrue(live)
        rtts = [metrics["tcp-rtt-min-ms"] for metrics in live if metrics["tcp-rtt-min-ms"] >= 0]
        self.assertTrue(rtts)
        # Loopback RTT is far below the origin's 50 ms response delay.
        self.assertLess(max(rtts), 20)
        self.assertTrue(any(metrics["max-socket-receive-buffer-bytes"] > 0 for metrics in live))
        connections = [row for sample in live for row in sample["connections"]
                       if row["transport"] == 1 and row["socket-generation"]]
        self.assertTrue(any(row["unread-bytes"] >= 0 for row in connections))
        self.assertTrue(any(row["idle-reason"] == 1 for row in connections))
        # Linux 4.6 added the receive byte counter. Older kernels must report
        # unavailable, not a fabricated zero or a different TCP statistic.
        totals = {}
        for row in connections:
            key = row["socket-generation"]
            received = row["tcp-bytes-received"]
            self.assertGreaterEqual(received, totals.get(key, -1))
            totals[key] = received
            self.assertGreaterEqual(row["tcp-out-of-order-packets"], -1)
        if any(total >= 0 for total in totals.values()):
            self.assertGreater(sum(totals.values()), 0)
        metrics = result["metrics"]
        self.assertGreater(metrics["sockets-opened"], 0)
        rmem_max = int(pathlib.Path("/proc/sys/net/core/rmem_max").read_text())
        autotune = int(pathlib.Path("/proc/sys/net/ipv4/tcp_rmem").read_text().split()[2])
        self.assertEqual(metrics["host-rmem-max-bytes"], rmem_max)
        self.assertEqual(metrics["host-receive-autotune-max-bytes"], autotune)
        flags = re.search(
            r"^(?:flags|Features)\s*:(.*)$", pathlib.Path("/proc/cpuinfo").read_text(), re.M,
        )
        if flags:
            self.assertEqual(metrics["hw-aes"], int("aes" in flags[1].split()))

    def test_transport_control_epochs_facts_and_background_traffic(self):
        # Configure installs one playback's facts under a newer epoch; stale
        # or malformed controls change nothing. Background host traffic makes
        # capacity evidence invalid while it lasts.
        with Origin(size=3 << 20, latency=0.02, per_lane=256 << 10) as origin:
            player = Player(LIBRARY, **{"ao-null-untimed": "no", "initial_requests": "4"})
            checks = {}

            def control(current):
                # 20 Mbit/s from delivered size over duration, well above the
                # WAV's measured 1.5 Mbit/s: demand follows the larger.
                current.configure(5, delivery_size_bytes=25000000, delivery_duration_seconds=10.0)
                checks["duplicate"] = current.transport_control(
                    {"format": 2, "op": 0, "playback-epoch": 5,
                     "delivery-size-bytes": 25000000, "delivery-duration-seconds": 10.0})
                checks["conflict"] = current.transport_control(
                    {"format": 2, "op": 0, "playback-epoch": 5, "delivery-bitrate": 1.0})
                checks["stale"] = current.transport_control(
                    {"format": 2, "op": 0, "playback-epoch": 4, "delivery-bitrate": 9e9})
                for bad in ({"format": 1, "op": 0, "playback-epoch": 6},
                            {"format": 2, "op": 0, "playback-epoch": 6, "media-bitrate": 1.0},
                            {"format": 2, "op": 0, "playback-epoch": 0},
                            {"format": 2, "op": 0, "playback-epoch": 6, "delivery-size-bytes": -1},
                            {"format": 2, "op": 1, "playback-epoch": 5, "delivery-bitrate": 1.0}):
                    checks.setdefault("malformed", []).append(current.transport_control(bad))
                checks["after"] = current.get("curl-transport-metrics")
                self.assertGreaterEqual(current.transport_control(
                    {"format": 2, "op": 1, "playback-epoch": 5, "background-network": True}), 0)

            try:
                result = player.play(origin.url, loaded=control)
            finally:
                player.close()
            self.assertLess(checks["duplicate"], 0)
            self.assertLess(checks["conflict"], 0)
            self.assertLess(checks["stale"], 0)
            self.assertTrue(all(code < 0 for code in checks["malformed"]))
            after = checks["after"]
            self.assertEqual(after["playback-epoch"], 5)
            self.assertEqual(after["stale-controls"], 1)
            self.assertEqual(after["rejected-controls"], 2)
            self.assertAlmostEqual(after["declared-bits-per-second"], 20e6, delta=1)
            self.assertAlmostEqual(after["playback-demand-bits-per-second"], 20e6, delta=1)
            metrics = result["metrics"]
            self.assertTrue(metrics["background-network"])
            # Throughout background traffic no capacity sample is accepted.
            self.assertEqual(metrics["capacity-samples"], after["capacity-samples"])

    def test_paused_core_does_not_stop_another_core_learning(self):
        # The first player's ring is full. Its open request uses no bandwidth.
        with Origin(size=2 << 20) as idle, Origin(size=5 << 20, per_lane=1 << 20) as active:
            parked = Player(LIBRARY, **{"pause": "yes", "curl-buffer-size": "64KiB",
                                        "curl-max-request-size": "0"})
            playing = Player(LIBRARY, **{"curl-fixed-requests": "1"})
            try:
                parked.command("loadfile", idle.url)
                deadline = time.monotonic() + 5
                while parked.get("curl-transport-metrics")["ring-wait-seconds"] <= 0:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.025)
                result = playing.play(active.url)
                self.assertEqual(parked.get("curl-transport-metrics")["active-requests"], 1)
                self.assertGreater(result["metrics"]["capacity-samples"], 0)
            finally:
                playing.close()
                parked.close()

    def test_broken_handshake_is_network_but_bad_certificate_is_not(self):
        if not shutil.which("openssl"):
            self.skipTest("openssl not installed")
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            # Plain HTTP on a TLS port fails the handshake before a certificate.
            for certificate in (False, True):
                with self.subTest(certificate=certificate), \
                        Origin(size=4096, tls=tls if certificate else None) as origin, \
                        contextlib.closing(Player(LIBRARY, **{"tls-verify": "yes"})) as player:
                    error = -13 if certificate else -21
                    with self.assertRaisesRegex(AssertionError, f"before file-loaded: error={error}"):
                        player.play(origin.url.replace("http:", "https:"), timeout=8)

    def test_cores_share_tls_sessions(self):
        # Every playback starts a new core. A second core must resume the
        # first core's TLS session instead of a full handshake, while each
        # core keeps its own connections.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            options = {"tls-ca-file": tls / "cert.pem", "tls-verify": "yes",
                       "curl-fixed-requests": "1", "curl-parallel-requests": "1"}
            with Origin(size=1 << 20, tls=tls) as origin:
                first = Player(LIBRARY, **options)
                try:
                    first.play(origin.url)
                    handshakes = len(origin.resumed)
                    second = Player(LIBRARY, **options)
                    try:
                        second.play(origin.url)
                    finally:
                        second.close()
                finally:
                    first.close()
            self.assertGreater(handshakes, 0)
            self.assertFalse(origin.resumed[0])
            self.assertGreater(len(origin.resumed), handshakes)
            self.assertTrue(origin.resumed[handshakes])

    def test_first_request_after_a_jump_uses_the_spare(self):
        # Four busy lanes have not started their replies. A single
        # spare is fast enough for sixteen 48 KiB packets of audio.
        options = {"curl-spare-connections": "1", "cache-pause-initial": "yes",
                   "cache-pause-wait": "4", "ao-null-untimed": "no",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                   "demuxer-max-bytes": "8MiB", "demuxer-readahead-secs": "35"}
        with Origin(size=12 << 20, latency=.02, per_lane=768 << 10) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=8, fixed_requests=4, http_mode=2,
                             delivery_bitrate=1536000)
            busy = set()
            target = 10 << 20
            jumped = False

            def hold(path, start):
                nonlocal jumped
                if start >= target:
                    jumped = True
                    origin.admission.notify_all()
                elif start >= 3 << 20:
                    busy.add(start)
                    origin.admission.notify_all()
                    origin.admission.wait_for(lambda: jumped, timeout=8)

            def jump(current):
                with origin.admission:
                    self.assertTrue(origin.admission.wait_for(lambda: len(busy) >= 4, timeout=6))
                    self.assertEqual(origin.connections, 5)
                # A snapshot while all four requests await headers must
                # remember the protocol of the previously used sockets.
                # Only the extra connection can be on its first request.
                if SOCKET_PROBES:
                    links = current.get("curl-transport-metrics")["connections"]
                    self.assertGreaterEqual(sum(c["http-version"] == 11 for c in links), 3)
                current.command("seek", 60, "absolute+exact")

            origin.reject = hold
            player.play(origin.url, loaded=jump, timeout=15)
            first = next(i for i, (start, _) in enumerate(origin.requests) if start >= target)
            begin = origin.requests[first][0]
            prefix = [i for i, (start, _) in enumerate(origin.requests)
                      if begin <= start < begin + 16 * (48 << 10)]
            self.assertGreater(len(prefix), 1)
            self.assertTrue(all(origin.peers[i] in origin.peers[:first] for i in prefix))
            self.assertFalse(origin.heads)

    def test_background_audio_opens_no_spare(self):
        with Origin(size=4 << 20, latency=.02, per_lane=2 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-spare-connections": "1",
                    "curl-fixed-requests": "2", "curl-parallel-requests": "4",
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
            origin.payload = origin.pcm
            player.configure(1, fixed_requests=2, max_requests=4)
            self.assertGreaterEqual(player.transport_control(
                {"format": 2, "op": 1, "playback-epoch": 1, "app-hidden": True}), 0)
            player.play(origin.url, timeout=10)
            self.assertEqual(origin.connections, 2)

    @unittest.skipUnless(hasattr(signal, "SIGSTOP"), "needs a process that can be stopped")
    def test_a_frozen_player_goes_on_with_new_connections(self):
        # A phone stops an app it has put away, while every clock goes on. The
        # player runs in a process of its own, the server stays awake.
        def player(name, options, body):
            code = (f"import sys, time; sys.path.insert(0, {str(pathlib.Path(__file__).parent)!r})\n"
                    f"import curl_transport as t; player = t.Player({LIBRARY!r}, **{options!r})\n"
                    f"def loaded(player):\n{textwrap.indent(textwrap.dedent(body), '    ')}\n"
                    f"player.play(sys.argv[1], loaded=loaded, timeout=60); player.close()")
            return subprocess.Popen([sys.executable, "-B", "-c", code, name], text=True,
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        paused = """
            player.set("pause", "yes")
            while player.get("curl-transport-metrics")["active-requests"]:
                time.sleep(.05)
            time.sleep(1)
            print("ready", flush=True)
            sys.stdin.readline()
            player.set("pause", "no")
        """
        playing = """
            while (player.get("time-pos") or 0) < 1:
                time.sleep(.05)
            print("ready", flush=True)
        """
        raw = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"}
        film = {"ao-null-untimed": "no", "curl-fixed-requests": "2"}
        with Origin(size=24 << 20, latency=.01, per_lane=16 << 20) as pause, \
                Origin(size=48 << 20, latency=.01, per_lane=8 << 20, wav=HEAVY_WAV) as play, \
                Origin(size=32 << 20, latency=.01, per_lane=8 << 20, wav=HEAVY_WAV) as outage:
            pause.payload = pause.pcm
            origins = {"pause": pause, "play": play, "outage": outage}
            players = {"pause": player(pause.url, raw, paused), "play": player(play.url, film, playing),
                       "outage": player(outage.url, film, playing)}
            try:
                for process in players.values():
                    self.assertEqual(process.stdout.readline(), "ready\n")
                # This film has run dry when the time stops.
                outage.reject = lambda path, start: (503, None)
                time.sleep(4)
                for process in players.values():
                    self.assertIsNone(process.poll())
                    process.send_signal(signal.SIGSTOP)
                time.sleep(20)
                before = {name: len(origin.peers) for name, origin in origins.items()}
                for process in players.values():
                    process.send_signal(signal.SIGCONT)
                time.sleep(2)
                outage.reject = None
                for name, process in players.items():
                    with self.subTest(frozen=name):
                        _, error = process.communicate("go\n", timeout=40)
                        self.assertEqual(process.returncode, 0, error)
                        peers = origins[name].peers
                        self.assertGreater(len(peers), before[name])
                        self.assertFalse(set(peers[:before[name]]) & set(peers[before[name]:]))
            finally:
                for process in players.values():
                    process.kill()
                    process.wait()

    def test_a_slow_tls_handshake_is_not_a_lost_connect(self):
        # Curl says nothing of a connection until TLS is through as well. The
        # early one tells how near the server is, and is no use to the film.
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            with Origin(size=1 << 20, tls=tls, handshake_delay=.5, head_delay=math.inf) as origin, \
                    contextlib.closing(Player(LIBRARY, **{
                        "tls-ca-file": tls / "cert.pem", "tls-verify": "yes",
                        "curl-fixed-requests": 1, "curl-parallel-requests": 1})) as player:
                player.command("curl-preconnect", origin.url)
                result = player.play(origin.url)
                self.assertEqual(result["metrics"]["retry-attempts"], 0)
                self.assertLessEqual(origin.connections, 3)

    def test_a_connect_sent_late_is_not_a_lost_one(self):
        # The network thread is held for a second between opening the socket
        # and connecting it. The server answers in time after that.
        if self.repeated_far_away(50) or self.run_with_network_hook():
            return
        options = {"curl-fixed-requests": 1, "curl-http-mode": "http1", "curl-max-request-size": "1MiB",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000, "demuxer-max-bytes": "1MiB"}
        with Origin(size=24 << 20, latency=0, per_lane=4 << 20, etag='"film"', nagle=False) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            origin.single_use = True
            player.configure(1, max_requests=4, fixed_requests=1, http_mode=2,
                             direct_file=True)
            player.command("loadfile", origin.url)
            deadline = time.monotonic() + 20
            while not (player.get("time-pos") or 0) > 0:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            ctypes.CDLL(None).hold_each_connect(1)
            player.command("seek", 100, "absolute+exact")
            place = 100 * 48000 * 4
            while not any(start <= place < end for start, end in list(origin.requests)):
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.01)
            self.assertEqual(player.get("curl-transport-metrics")["retry-attempts"], 0)

    def test_a_slow_machine_opens_a_film(self):
        # Each connection holds up the network thread for so long that it looks
        # like a freeze, and the server takes more than a second to answer.
        if self.run_with_network_hook():
            return
        ctypes.CDLL(None).hold_each_connect(6)
        with Origin(size=128 << 10, latency=1.5, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio"})) as player:
            player.play(origin.url, timeout=22)
            self.assertLessEqual(origin.connections, 2)

    def test_a_slow_machine_asks_for_nothing_twice(self):
        if self.run_with_network_hook():
            return
        options = {"curl-fixed-requests": 2, "curl-http-mode": "http1",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000}
        with Origin(size=8 << 20, latency=.02, per_lane=0, etag='"film"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            under_way = threading.Semaphore(0)
            slow = []

            def slowly(handler, start, end):
                with origin.lock:
                    if start < 1 << 20 or len(slow) == 2:
                        return False
                    slow.append(start)
                handler.send_response(206)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{len(origin.payload)}")
                handler.send_header("Content-Length", str(end - start))
                handler.end_headers()
                under_way.release()
                # Nine seconds, without a gap that calls for a second copy.
                began, step = time.monotonic(), (end - start) // 900 + 1
                for n, offset in enumerate(range(start, end, step)):
                    handler.wfile.write(origin.payload[offset:min(end, offset + step)])
                    time.sleep(max(0, began + n * .01 - time.monotonic()))
                return True

            def hold(current):
                for _ in range(2):
                    self.assertTrue(under_way.acquire(timeout=5))
                time.sleep(.5)
                ctypes.CDLL(None).hold_network_thread(6)

            origin.range_response = slowly
            result = player.play(origin.url, loaded=hold, timeout=30)
            self.assertEqual(result["metrics"]["consumer-delivered-bytes"], len(origin.payload))
            ranges = sorted(origin.requests)
            for (_, end), (start, _) in itertools.pairwise(ranges):
                self.assertEqual(start, end, ranges)

    def test_the_end_is_found_without_the_end_of_the_last_reply(self):
        # All bytes are here, only the last chunk of the reply is missing when
        # the machine sleeps or the process is held up.
        if self.run_with_network_hook():
            return
        network = ctypes.CDLL(None)
        for name, interrupt in (("sleep", network.simulate_sleep), ("held", lambda: network.hold_network_thread(6))):
            with self.subTest(name), Origin(size=4 << 20, latency=.01, per_lane=0, etag='"film"') as origin, \
                    contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": 2, "curl-http-mode": "http1",
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000})) as player:
                origin.payload = origin.pcm
                over = threading.Event()

                def leave_open(handler, start, end):
                    if end < len(origin.payload):
                        return False
                    handler.send_response(206)
                    handler.send_header("ETag", origin.etag)
                    handler.send_header("Content-Range", f"bytes {start}-{end - 1}/{end}")
                    handler.send_header("Transfer-Encoding", "chunked")
                    handler.end_headers()
                    handler.wfile.write(b"%x\r\n%s\r\n" % (end - start, origin.payload[start:end]))
                    handler.close_connection = over.wait(30)
                    return True

                def wait(current):
                    deadline = time.monotonic() + 5
                    while current.get("curl-transport-metrics")["consumer-delivered-bytes"] < len(origin.payload):
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(.01)
                    time.sleep(.3)
                    interrupt()

                origin.range_response = leave_open
                try:
                    player.play(origin.url, loaded=wait, timeout=12)
                finally:
                    over.set()

    def test_a_held_up_player_replaces_a_silent_full_reply(self):
        # The server answers the first range with the whole file, and its
        # connection dies after more than was asked for.
        if self.run_with_network_hook():
            return
        with Origin(size=4 << 20, latency=.01, per_lane=0, etag='"film"') as origin, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000})) as player:
            origin.payload = origin.pcm
            over = threading.Event()
            cut = 512 << 10

            def whole(handler, start, end):
                if len(origin.requests) > 1:
                    return False
                handler.send_response(200)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Accept-Ranges", "bytes")
                handler.send_header("Content-Length", str(len(origin.payload)))
                handler.end_headers()
                handler.wfile.write(origin.payload[:cut])
                handler.close_connection = over.wait(30)
                return True

            def wait(current):
                deadline = time.monotonic() + 5
                while current.get("curl-transport-metrics")["received-bytes"] < cut:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.01)
                ctypes.CDLL(None).hold_network_thread(6)

            origin.range_response = whole
            try:
                result = player.play(origin.url, loaded=wait, timeout=15)
            finally:
                over.set()
            self.assertEqual(result["metrics"]["consumer-delivered-bytes"], len(origin.payload))
            self.assertEqual(origin.requests[1][0], cut)

    def test_a_jump_while_held_up_keeps_the_deadline(self):
        # The film has run dry in an outage. The jump waits for the network
        # thread, and its request is never answered.
        if self.run_with_network_hook():
            return
        with Origin(size=48 << 20, latency=.01, per_lane=0, etag='"film"') as origin, \
                contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": 2, "curl-http-mode": "http1",
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000})) as player:
            origin.payload = origin.pcm
            origin.reject = lambda path, start: (503, None) if start >= 4 << 20 else None

            def jump(current):
                time.sleep(3)
                ctypes.CDLL(None).hold_network_thread(6)
                time.sleep(.5)
                origin.reject = lambda path, start: (0, None)
                current.command("seek", "200", "absolute")

            with self.assertRaisesRegex(AssertionError, "reason=4"):
                player.play(origin.url, loaded=jump, timeout=32)

    def test_sleep_expires_the_pool_and_restarts_a_silent_request(self):
        if self.run_with_network_hook():
            return
        wake = ctypes.CDLL(None).simulate_sleep
        options = {"curl-fixed-requests": 1, "curl-parallel-requests": 1,
                   "network-timeout": 15, "demuxer": "rawaudio"}
        with Origin(size=128 << 10, latency=.01, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            player.play(origin.url)
            wake()
            player.play(origin.url)
            with self.subTest(idle=True):
                self.assertEqual(len(set(origin.peers)), 2)
            # Suspend a second time with an unanswered reused primary.
            # No seek, competing lane or network timeout can rescue it.
            def suspend(handler, start):
                origin.silent = None
                wake()
                return True

            origin.silent = suspend
            player.play(origin.url, timeout=2)
            self.assertEqual(origin.peers[1], origin.peers[2])
            self.assertNotEqual(origin.peers[2], origin.peers[3])

    def test_sleep_resumes_a_partly_published_range(self):
        if self.run_with_network_hook():
            return
        options = {"curl-fixed-requests": 1, "curl-parallel-requests": 1,
                   "curl-max-request-size": "1MiB", "network-timeout": 15,
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000}
        cut = 320 << 10
        with Origin(size=16 * 192000, latency=.01, per_lane=8 << 20, etag='"film"',
                    pause=(cut, 10)) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm

            def suspend(current):
                self.assertTrue(origin.pause_started.wait(3))
                deadline = time.monotonic() + 2
                while current.get("curl-transport-metrics")["received-bytes"] < cut:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.01)
                origin.pause = None
                ctypes.CDLL(None).simulate_sleep()

            result = player.play(origin.url, loaded=suspend, timeout=5)
            retry = next(n for n, (start, _) in enumerate(origin.requests) if start == cut)
            self.assertEqual(origin.if_ranges[retry], '"film"')
            self.assertNotEqual(origin.peers[retry], origin.peers[retry - 1])
            self.assertEqual(result["metrics"]["consumer-delivered-bytes"], len(origin.payload))

    def test_sleep_during_a_seek_keeps_the_short_probe(self):
        if not self.run_with_network_hook():
            self.check_silent_seek(ctypes.CDLL(None).simulate_sleep)

    def check_silent_seek(self, wake=None):
        options = {"curl-fixed-requests": 4, "curl-http-mode": "http1",
                   "curl-max-request-size": "16MiB",
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000,
                   "network-timeout": 15}
        with Origin(size=24 << 20, latency=.02, per_lane=8 << 20, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            silent = []

            def jump(current):
                current.set("pause", "yes")
                deadline = time.monotonic() + 6
                while origin.connections < 3 or current.get("curl-transport-metrics")["active-requests"]:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.05)
                old = set(origin.peers)

                def drop(handler, start):
                    if handler.client_address in old:
                        silent.append(start)
                        if wake:
                            wake()
                        return True

                origin.silent = drop
                current.command("seek", 100, "absolute+exact")
                current.set("pause", "no")

            player.play(origin.url, loaded=jump, timeout=5 if wake else 10)
            self.assertEqual(len(silent), 1)
            sizes = [end - start for start, end in origin.requests if start == silent[0]]
            self.assertEqual(sizes, [256 << 10, 256 << 10])

    def test_silent_reuse_while_another_range_waits_to_retry(self):
        options = {"curl-fixed-requests": 2, "curl-http-mode": "http1",
                   "demuxer": "rawaudio", "network-timeout": 15, "curl-max-request-size": "128KiB"}
        for after in (None, 5):
            with self.subTest(after=after), Origin(size=2 << 20, latency=.02) as origin, \
                    contextlib.closing(Player(LIBRARY, **options)) as player:
                # Both connections have served data. Leave the earlier
                # range silent and refuse the later one, cutting the limit to
                # one. Its retry must wait for the silent socket to be freed.
                head = []
                refused = []

                def fail(path, start):
                    if start == 512 << 10:
                        head.append(time.monotonic())
                        if len(head) == 1:
                            return 0, None
                    if start == 640 << 10 and not refused:
                        refused.append(time.monotonic())
                        return 509, after

                origin.reject = fail
                player.play(origin.url, timeout=9)
                self.assertEqual(len(refused), 1)
                self.assertEqual(len(head), 2)
                peers = [peer for (start, _), peer in zip(origin.requests, origin.peers)
                         if start == 512 << 10]
                self.assertIn(peers[0], origin.peers[:2])
                self.assertNotIn(peers[1], origin.peers[:2])
                self.assertGreaterEqual(head[1] - head[0], 2.9)
                if after:
                    self.assertGreaterEqual(head[1] - refused[0], after)
                self.assertLess(head[1] - head[0], (after or 3) + 2)

    def test_a_seek_avoids_the_other_silent_spares(self):
        self.check_silent_seek()

    def test_spare_connection_reuse_expires(self):
        # The second load may use the first connection. Once that connection
        # has been idle for longer than the limit, the third must not use it.
        options = {"curl-spare-connections": "1", "curl-spare-seconds": "1",
                   "curl-fixed-requests": "1", "curl-parallel-requests": "1"}
        with Origin(size=128 << 10, latency=0, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            player.play(origin.url)
            player.play(origin.url)
            self.assertEqual(len(set(origin.peers)), 1)
            time.sleep(2.2)
            player.play(origin.url)
            self.assertEqual(len(set(origin.peers)), 2)
            self.assertFalse(origin.heads)

    @unittest.skipUnless(sys.platform.startswith("linux"), "needs per-thread context switch counts")
    def test_idle_core_and_full_paused_cache_sleep(self):
        def counters():
            # Reading properties here would itself wake both threads.
            counts = {}
            for task in pathlib.Path("/proc/self/task").iterdir():
                try:
                    name = (task / "comm").read_text().strip()
                    if name in ("core", "curl"):
                        counts[name] = int(re.search(r"^voluntary_ctxt_switches:\s+(\d+)",
                                                    (task / "status").read_text(), re.M)[1])
                except FileNotFoundError:
                    continue
            self.assertEqual(set(counts), {"core", "curl"})
            return counts

        def wakes():
            before = counters()
            time.sleep(1.25)
            return {name: n - before[name] for name, n in counters().items()}

        options = {"curl-fixed-requests": 4, "curl-spare-seconds": 4,
                   "demuxer": "rawaudio", "demuxer-rawaudio-rate": 48000}
        with Origin(size=12 << 20, latency=.01, per_lane=8 << 20, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            time.sleep(.6)
            idle = wakes()
            paused = []

            def pause(current):
                current.set("pause", "yes")
                time.sleep(1.5)
                self.assertTrue(origin.sockets)
                paused.append(wakes())
                deadline = time.monotonic() + 5
                while origin.sockets:
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.05)
                paused.append(wakes())
                current.set("pause", "no")

            player.play(origin.url, loaded=pause, timeout=16)
            self.assertEqual([idle, *paused], [{"curl": 0, "core": 0}] * 3)

    def test_a_long_pause_closes_the_idle_connections(self):
        options = {"curl-spare-seconds": "1", "curl-fixed-requests": "4",
                   "curl-http-mode": "http1", "demuxer": "rawaudio",
                   "demuxer-rawaudio-rate": "48000"}
        with Origin(size=8 << 20, latency=.01, per_lane=4 << 20, etag='"file"') as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm

            def pause(current):
                current.set("pause", "yes")
                deadline = time.monotonic() + 8
                while origin.sockets or origin.connections < 2:
                    self.assertLess(time.monotonic(), deadline, "still open")
                    time.sleep(.05)
                current.set("pause", "no")

            player.play(origin.url, loaded=pause, timeout=20)

    def test_a_known_distant_origin_connects_before_the_first_answer(self):
        for rtt, parallel in ((300., True), (27., False), (0., False)):
            with self.subTest(rtt=rtt), Origin(size=6 << 20, latency=.025, per_lane=4 << 20,
                    wav=HEAVY_WAV) as origin, contextlib.closing(Player(LIBRARY, **{
                        "http-header-fields": "Authorization: Bearer fixture"})) as player:
                seen = []
                sample = {"requests": 4, "http-version": 11, "range-bytes": 64 << 10,
                          "ordered-bytes-per-second": 4000000, "ttfb-ms": 330., "path-rtt-ms": rtt,
                          "updated-at-ms": int(time.time() * 1000), "source": 2, "samples": 3,
                          "demand-bps": 60000000, "winner": 0}

                def first_reply(handler, start, end):
                    if seen:
                        return
                    if parallel:
                        deadline = time.monotonic() + 3
                        while len(origin.heads) < 3 and time.monotonic() < deadline:
                            time.sleep(.01)
                    seen.append(len(origin.heads))

                origin.range_response = first_reply
                player.configure(1, max_requests=4, http_mode=2, delivery_bitrate=60000000.,
                                 primary_origin=origin.url.rsplit("/", 1)[0], transport_samples=[sample])
                result = player.play(origin.url, timeout=15)
                self.assertEqual(seen, [3 if parallel else 0])
                self.assertLessEqual(result["metrics"]["peak-active-requests"], 4)
                self.assertFalse(any(auth for method, auth in origin.authorizations if method == "HEAD"))
                if parallel:
                    self.assertTrue(set(origin.heads) & set(origin.peers[1:]))

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_connections_opened_early_carry_a_distant_opening(self):
        # Automatic decides with the first answer to use separate connections.
        # These are there by then, also on a server that forbids its root page.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(200):
            return
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                       "curl-parallel-requests": "12", "curl-max-request-size": "1MiB",
                       "curl-buffer-size": "4MiB", "tls-ca-file": tls / "cert.pem", "tls-verify": "yes"}
            with Origin(size=24 << 20, latency=.005, per_lane=4 << 20, tls=tls,
                        handshake_delay=.001, nagle=False) as origin, \
                    contextlib.closing(Player(LIBRARY, **options)) as player:
                origin.payload = origin.pcm
                origin.head_status = 403
                player.configure(1, max_requests=12, delivery_bitrate=60000000.)
                player.play(origin.url, timeout=40, until=lambda m: len(origin.peers) >= 9)
                self.assertGreaterEqual(len(origin.heads), 7)
                self.assertGreaterEqual(len(set(origin.peers[1:9]) & set(origin.heads)), 7)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc") and shutil.which("openssl"),
                         "needs TLS and a network of its own")
    def test_an_unknown_distant_file_warms_only_the_first_step(self):
        if self.repeated_far_away(300):
            return
        with self.distant_tls_film(24 << 20) as (origin, options), \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.head_status = 403
            player.configure(1, max_requests=8, direct_file=True)
            player.play(origin.url, timeout=30, until=lambda m: len(origin.peers) >= 4)
            self.assertTrue(set(origin.heads) & set(origin.peers[1:4]))
            # One more film request, the index and a spare for the change of protocol.
            self.assertLessEqual(len(origin.heads), 3)

    @contextlib.contextmanager
    def distant_tls_film(self, size, **options):
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                       "curl-parallel-requests": "8", "curl-max-request-size": "1MiB",
                       "curl-buffer-size": "4MiB", "tls-ca-file": tls / "cert.pem",
                       "tls-verify": "yes"} | options
            with Origin(size=size, latency=.005, per_lane=4 << 20, tls=tls, etag='"film"',
                        handshake_delay=.001, nagle=False) as origin:
                origin.payload = origin.pcm
                yield origin, options

    @staticmethod
    def drop(connection):
        # A reset, also before the TLS handshake.
        with contextlib.suppress(OSError, ValueError):
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        with contextlib.suppress(OSError, ValueError):
            connection.shutdown(socket.SHUT_RDWR)

    def wait(self, condition, seconds):
        end = time.monotonic() + seconds
        while not condition():
            self.assertLess(time.monotonic(), end, "nothing happened in time")
            time.sleep(.02)

    def serve_one_connection(self, origin, way, now=lambda: True):
        """Let in one connection at a time. Returns when each other one came."""
        lock, inside, kept, extra = threading.Lock(), [], [], []
        serve = origin.server.process_request

        def process(request, address):
            with lock:
                inside[:] = [s for s in inside if s.fileno() >= 0]
                if inside and now():
                    extra.append(time.monotonic())
                    if way == "silent":
                        kept.append(request)
                        return
                    if way == "reset":
                        self.drop(request)
                        request.close()
                        return
                    for older in inside:
                        self.drop(older)
                    inside.clear()
                inside.append(request)
            serve(request, address)

        origin.server.process_request = process
        origin.server.handle_error = lambda *_: None
        return extra

    def check_one_connection_server(self, way, seconds):
        # The first connection serves. The separate ones opened beside it for
        # a distant film must not cost the film what one alone can play.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(120):
            return
        with self.distant_tls_film(12 << 20) as (origin, options):
            extra = self.serve_one_connection(origin, way)
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=8, delivery_bitrate=60000000.)
                result = player.play(origin.url, timeout=40)
                self.assertTrue(extra, "only one connection was ever tried")
                self.assertLess(result["first-progress-seconds"], seconds)
                self.assertEqual(result["metrics"]["selected-requests"], 1)
                # At most three batches: the opening one, one to tell a limit
                # from an outage, and what was under way.
                self.assertLessEqual(len(extra), 24)
                # The next film on this server begins with what this one learned.
                tried = len(extra)
                player.configure(2, max_requests=8, delivery_bitrate=60000000.)
                player.play(origin.url, timeout=40)
                self.assertLessEqual(len(extra) - tried, 1)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_server_that_resets_other_connections_plays_over_the_first(self):
        self.check_one_connection_server("reset", 4)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_server_that_ignores_other_connections_plays_over_the_first(self):
        self.check_one_connection_server("silent", 5)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_jump_while_the_other_connections_are_silent(self):
        # Before the film is back on the first one. The request at the new
        # place joins the silent ones and needs the same way back.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(120):
            return
        with self.distant_tls_film(60 << 20, **{"ao-null-untimed": "no"}) as (origin, options):
            extra = self.serve_one_connection(origin, "silent")
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=8, delivery_bitrate=60000000.)
                player.command("loadfile", origin.url)
                self.wait(lambda: extra, 10)
                time.sleep(.3)
                player.command("seek", 40, "absolute+exact")
                self.wait(lambda: (player.get("time-pos") or 0) > 40.2, 6)

    def check_unanswered_connections(self, head_delay, most):
        # Only the first one is served. That the others finish their
        # handshake says nothing, so they are not all tried again and again.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(120):
            return
        with self.distant_tls_film(64 << 20) as (origin, options):
            origin.server.handle_error = lambda *_: None
            origin.head_delay = head_delay
            served, unanswered = [], []

            def silent(handler, start):
                with origin.lock:
                    if not served or served[0] not in origin.sockets:
                        served[:] = [handler.request]
                    if handler.request is served[0]:
                        return False
                    unanswered.append(start)
                    return True

            origin.silent = silent
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=8, delivery_bitrate=60000000.)
                result = player.play(origin.url, timeout=45)
            self.assertLess(result["first-progress-seconds"], 7)
            self.assertGreater(result["seconds"], 15)
            self.assertEqual(result["metrics"]["selected-requests"], 1)
            self.assertLessEqual(len(unanswered), most)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_connections_let_in_but_never_answered(self):
        self.check_unanswered_connections(math.inf, 9)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_connections_let_in_and_answered_only_the_check(self):
        # The check brings all of them back once, and then not again.
        self.check_unanswered_connections(0, 18)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_server_that_drops_the_older_connection_plays_over_one(self):
        self.check_one_connection_server("older", 5)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_distant_outage_during_the_handshake_is_no_connection_limit(self):
        # Every connection is lost and new ones break in the TLS handshake,
        # as through a tunnel that is down. Afterwards all of them return.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(120):
            return
        with self.distant_tls_film(40 << 20, **{"ao-null-untimed": "no"}) as (origin, options):
            serve, down, times = origin.server.process_request, threading.Event(), []

            def process(request, address):
                if down.is_set():
                    self.drop(request)
                    request.close()
                    return
                serve(request, address)

            def outage():
                down.set()
                with origin.lock:
                    for connection in list(origin.sockets):
                        self.drop(connection)
                time.sleep(.8)
                times.append(len(origin.requests))
                times.append(time.monotonic())
                down.clear()

            cut = threading.Thread(target=outage)

            def headers(path, values):
                if len(origin.requests) >= 14 and not down.is_set() and cut.ident is None:
                    cut.start()
                return True

            origin.server.process_request = process
            origin.server.handle_error = lambda *_: None
            origin.allow_headers = headers

            # Served again on as many connections as before.
            def count(metrics):
                return len(times) == 2 and len(origin.requests) > times[0] + 8 and \
                    metrics["selected-requests"] == 8

            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=8, fixed_requests=8, delivery_bitrate=60000000.)
                player.play(origin.url, timeout=25, until=count)
                self.assertLess(time.monotonic() - times[1], 3)
            cut.join()

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_a_film_closed_early_still_teaches_the_next_one(self):
        # Closed before anybody knows whether it was a limit or a silent line.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(120):
            return
        with self.distant_tls_film(12 << 20) as (origin, options):
            extra = self.serve_one_connection(origin, "silent")
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=8, delivery_bitrate=60000000.)
                # One request at a time again, and the first piece is there.
                player.play(origin.url, timeout=40, until=lambda metrics:
                            extra and metrics["selected-requests"] == 1 and metrics["received-bytes"] > 1 << 20)
            tried = len(extra)
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.configure(1, max_requests=8, delivery_bitrate=60000000.)
                result = player.play(origin.url, timeout=40)
                self.assertLess(result["first-progress-seconds"], 2)
                # The one that asks can still be on its way.
                self.assertLessEqual(len(extra) - tried, 2)

    @contextlib.contextmanager
    def relay_one_connection(self, port, way):
        """In front of a server: one connection at a time. Yields its port and when each other one came."""
        lock, inside, kept, extra = threading.Lock(), [], [], []

        def pump(source, sink, pair):
            with contextlib.suppress(OSError):
                while data := source.recv(1 << 16):
                    sink.sendall(data)
            with lock:
                if pair in inside:
                    inside.remove(pair)
            for end in pair:
                with contextlib.suppress(OSError):
                    end.shutdown(socket.SHUT_RDWR)

        def accept():
            while True:
                try:
                    client, _ = listener.accept()
                except OSError:
                    return
                with lock:
                    if inside:
                        extra.append(time.monotonic())
                        if way == "silent":
                            kept.append(client)
                            continue
                        if way == "reset":
                            self.drop(client)
                            client.close()
                            continue
                        for end in inside.pop():
                            self.drop(end)
                    pair = client, socket.create_connection(("127.0.0.1", port))
                    for end in pair:
                        end.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    inside.append(pair)
                    kept.extend(pair)
                for ends in (pair, pair[::-1]):
                    threading.Thread(target=pump, args=(*ends, pair), daemon=True).start()

        with socket.create_server(("127.0.0.1", 0), backlog=64) as listener:
            threading.Thread(target=accept, daemon=True).start()
            try:
                yield listener.getsockname()[1], extra
            finally:
                with contextlib.suppress(OSError):
                    listener.shutdown(socket.SHUT_RDWR)
                for end in kept:
                    self.drop(end)
                    end.close()

    def check_one_http2_connection(self, way, seconds, later=0):
        # The film begins over HTTP/2 and would move to several HTTP/1.1
        # connections. All requests can share the one that is let in.
        if not shutil.which("nghttpx") or not shutil.which("openssl"):
            self.skipTest("nghttpx and openssl are required to serve HTTP/2")
        if self.repeated_far_away(120):
            return
        with tempfile.TemporaryDirectory() as directory, \
                Origin(size=12 << 20, latency=.005, per_lane=4 << 20, etag='"film"') as origin, \
                http2_proxy(pathlib.Path(directory), origin) as url, \
                self.relay_one_connection(int(url.split(":")[2].split("/")[0]), way) as (port, extra):
            origin.payload = origin.pcm
            url = f"https://127.0.0.1:{port}/fixture.wav"
            with contextlib.closing(Player(LIBRARY, **{
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000", "curl-parallel-requests": "8",
                    "curl-max-request-size": "1MiB", "curl-buffer-size": "4MiB",
                    "tls-ca-file": pathlib.Path(directory) / "cert.pem", "tls-verify": "yes"})) as player:
                player.configure(1, max_requests=8, delivery_bitrate=60000000.)
                result = player.play(url, timeout=40)
                self.assertTrue(extra, "only one connection was ever tried")
                self.assertLess(result["first-progress-seconds"], seconds)
                self.assertLessEqual(len(extra), 24)
                tried = len(extra)
                time.sleep(later)
                player.configure(2, max_requests=8, delivery_bitrate=60000000.)
                player.play(url, timeout=40)
                self.assertLessEqual(len(extra) - tried, 1)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_an_http2_server_that_resets_other_connections_plays_over_the_first(self):
        # A film over HTTP/1.1 tries one more connection after a minute. From
        # HTTP/2 all requests would leave, and all but one be refused again.
        self.check_one_http2_connection("reset", 5, later=61)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_an_http2_server_that_ignores_other_connections_plays_over_the_first(self):
        self.check_one_http2_connection("silent", 6)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_an_http2_server_that_drops_the_older_connection_plays_over_one(self):
        self.check_one_http2_connection("older", 6)

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_connections_ignored_for_a_moment_are_no_connection_limit(self):
        # A line that was silent for some seconds loses what was being opened,
        # while the first connection survives it. Then all of them return.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        if self.repeated_far_away(120):
            return
        with self.distant_tls_film(40 << 20, **{"ao-null-untimed": "no"}) as (origin, options):
            serve, ignored, began = origin.server.process_request, [], []

            def process(request, address):
                began.append(time.monotonic())
                if len(began) > 1 and began[-1] - began[0] < 2:
                    ignored.append(request)
                    return
                serve(request, address)

            origin.server.process_request = process

            def count(metrics):
                return len(began) - len(ignored) >= 8 and metrics["selected-requests"] == 8

            try:
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    player.configure(1, max_requests=8, fixed_requests=8, delivery_bitrate=60000000.)
                    player.play(origin.url, timeout=25, until=count)
                    self.assertGreaterEqual(len(ignored), 4)
                    self.assertLess(time.monotonic() - began[0], 8)
            finally:
                for request in ignored:
                    request.close()

    def test_a_whole_file_in_reply_to_a_range_does_not_end_the_film(self):
        # Some servers answer ranges only while nobody else is being served.
        # The same validator says that it is still the same file.
        options = {"curl-fixed-requests": "4", "curl-http-mode": "http1"}
        with Origin(size=4 << 20, latency=.02, per_lane=4 << 20, etag='"film"') as origin:
            whole = []

            def reply(handler, start, end):
                if origin.active < 2:
                    return False
                whole.append(start)
                handler.send_response(200)
                handler.send_header("ETag", origin.etag)
                handler.send_header("Content-Length", str(len(origin.payload)))
                handler.end_headers()
                handler.wfile.write(origin.payload)
                return True

            origin.range_response = reply
            with tempfile.TemporaryDirectory() as directory:
                output = pathlib.Path(directory) / "actual.pcm"
                with contextlib.closing(Player(LIBRARY, **options, **{
                        "ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no",
                        "audio-format": "s16"})) as player:
                    result = player.play(origin.url, timeout=20)
                self.assertTrue(whole)
                self.assertEqual(result["metrics"]["selected-requests"], 1)
                self.assertEqual(output.read_bytes(), origin.pcm)
            asked = len(whole)
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.play(origin.url, timeout=20)
            self.assertLessEqual(len(whole) - asked, 1)

    def test_a_preconnect_carries_the_first_request(self):
        # The app knows the server before it knows the file. The connection it
        # asks for then must be the one the load's first request goes out on,
        # with and without TLS, or the handshake is paid twice.
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            schemes = [None]
            if shutil.which("openssl"):
                make_certificate(tls)
                schemes.append(tls)
            for scheme in schemes:
                options = {"curl-fixed-requests": "1", "curl-parallel-requests": "1",
                           "http-header-fields": "Authorization: Bearer fixture"}
                if scheme:
                    options |= {"tls-ca-file": tls / "cert.pem", "tls-verify": "yes"}
                with self.subTest(tls=bool(scheme)), Origin(size=1 << 20, tls=scheme) as origin:
                    player = Player(LIBRARY, **options)
                    try:
                        with self.assertRaises(RuntimeError):
                            player.command("curl-preconnect", "file:///fixture.wav")
                        # The load does not wait here for the connection:
                        # it finds it ready, or still being made.
                        player.command("curl-preconnect", origin.url)
                        player.play(origin.url)
                    finally:
                        player.close()
                    self.assertEqual(len(origin.heads), 1)
                    self.assertEqual(origin.peers[0], origin.heads[0])
                    # It is sent for a server, before any file is named: the
                    # headers a load carries stay with the load.
                    self.assertEqual(set(origin.authorizations),
                                     {("HEAD", None), ("GET", "Bearer fixture")})

    def test_home_playlist(self):
        with Origin(size=1 << 20) as home, tempfile.TemporaryDirectory() as directory:
            playlist = pathlib.Path(directory) / "film.m3u"
            playlist.write_text("#EXTM3U\n" + home.url + "\n")
            player = Player(LIBRARY)
            try:
                player.command("loadfile", playlist, "replace", "-1", "curl-allow-home=no")
                ends = 0
                deadline = time.monotonic() + 15
                while ends < 2 and time.monotonic() < deadline:
                    if player.lib.mpv_wait_event(player.handle, 0.1).contents.id == 7:
                        ends += 1
                self.assertEqual(ends, 2)
                self.assertFalse(home.requests)
            finally:
                player.close()

    def test_a_refreshed_link_soon_gets_its_other_connections(self):
        with Origin(size=4096) as entry, \
                Origin(size=32 * 192000, latency=.01, per_lane=512 << 10) as media, \
                contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "4",
                    "curl-max-request-size": "16MiB", "demuxer-max-bytes": "4MiB",
                    "http-header-fields": "X-Fixture-Token: secret",
                    "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
            media.payload = media.pcm
            entry.redirects["/fixture.wav"] = media.url + "?old"
            asked = []

            def expire(path, start):
                if path.endswith("?new"):
                    asked.append(time.monotonic())
                elif start >= 1 << 20:
                    entry.redirects["/fixture.wav"] = media.url + "?new"
                    return 403, None

            media.reject = expire
            player.play(entry.url, timeout=25)
            self.assertGreater(len(asked), 1)
            self.assertLess(asked[1] - asked[0], 2)

    def test_a_preconnect_keeps_to_the_home_rule(self):
        # The app names the server before the file, so the rule of the file
        # comes with the command. The option of the whole core counts too.
        allowed = "curl-allow-home=yes"
        for options, arguments in (({}, ["no"]), ({"curl-allow-home": "no"}, [])):
            with self.subTest(options=options), Origin(size=1 << 20) as origin:
                player = Player(LIBRARY, **options)
                try:
                    player.command("curl-preconnect", origin.url, *arguments)
                    # A load waits for the early connection, so it is decided now.
                    player.play(origin.url, file_options=allowed)
                    self.assertFalse(origin.heads)
                    # Nor does it use the connection that this film left behind.
                    player.command("curl-preconnect", origin.url, *arguments)
                    player.play(origin.url, file_options=allowed)
                    self.assertFalse(origin.heads)
                finally:
                    player.close()

    def test_home_redirect(self):
        # A local proxy stands in for the public origin. The redirect
        # bypasses it, so curl must check the direct connection again.
        with Origin() as proxy, Origin(size=1 << 20) as home, patch.dict(
                os.environ, {"no_proxy": "127.0.0.1", "NO_PROXY": "127.0.0.1"}):
            film = "http://film.invalid/movie.wav"
            proxy.redirects = {film: home.url}
            player = Player(LIBRARY, **{"http-proxy": proxy.url.rsplit("/", 1)[0]})
            try:
                def refused():
                    proxy.tokens.clear()
                    with self.assertRaisesRegex(AssertionError, "before file-loaded"):
                        player.play(film, file_options="curl-allow-home=no")
                    self.assertFalse(home.requests)
                    self.assertEqual(len(proxy.tokens), 1)

                refused()
                self.assertEqual(home.connections, 0)
                player.play(film)
                self.assertTrue(home.requests)
                home.requests.clear()
                refused()  # a connection from the allowed file is still pooled
                player.play(film)
                self.assertTrue(home.requests)
            finally:
                player.close()

    def test_a_redirect_to_another_origin_gets_no_custom_headers(self):
        # http-header-fields carry what the app adds for the server it named,
        # such as account tokens. A redirect within that origin keeps them. One
        # to another origin gets none, on the first request or on any range,
        # retry or reconnect after it, which all go straight to the target.
        options = {"http-header-fields": "X-Fixture-Token: secret"}
        with Origin(size=1 << 20) as entry, Origin(etag='"v1"') as media:
            entry.redirects = {"/fixture.wav": "/moved.wav", "/moved.wav": media.url}
            player = Player(LIBRARY, **options)
            try:
                player.play(entry.url)
            finally:
                player.close()
        self.assertGreater(len(media.requests), 1)
        self.assertEqual(set(media.tokens), {("media", None)})
        self.assertEqual(entry.tokens, [("redirect", "secret")] * 2)
        with Origin(size=1 << 20) as entry:
            entry.redirects = {"/fixture.wav": "/moved.wav"}
            player = Player(LIBRARY, **options)
            try:
                player.play(entry.url)
            finally:
                player.close()
        self.assertEqual(set(entry.tokens), {("redirect", "secret"), ("media", "secret")})

    def test_nested_hls_credentials_belong_to_the_original_origin(self):
        for redirect in (False, True):
            with self.subTest(redirect=redirect), Origin(size=4096) as entry, \
                    Origin(size=4096) as media, contextlib.closing(Player(LIBRARY, **{
                        "http-header-fields": "X-Fixture-Token: secret",
                        "referrer": entry.url})) as player:
                root = "/master.m3u8"
                url = entry.url.replace("/fixture.wav", root)
                if redirect:
                    entry.redirects[root] = media.url.replace("/fixture.wav", root)
                server = media if redirect else entry
                server.playlists[root] = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=128000\nlist.m3u8\n"
                server.playlists["/list.m3u8"] = (b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
                    b"#EXTINF:1,\npart.aac\n#EXT-X-ENDLIST\n")
                # One second of silent AAC-LC in ADTS frames.
                server.payload = bytes.fromhex("fff14c8001bffc211004608c1c") * 47
                player.play(url, timeout=8)
                self.assertTrue(server.requests)
                self.assertGreaterEqual(len(server.tokens), 3)
                self.assertEqual(set(server.tokens), {("media", None if redirect else "secret")})
                self.assertEqual(server.referrers[0], entry.url)
                self.assertEqual(set(server.referrers[1:]), {entry.url})
                if redirect:
                    self.assertEqual(entry.tokens, [("redirect", "secret")])

    def test_nested_hls_cross_origin_playback_headers(self):
        for route in ("absolute", "redirect-master", "redirect-part"):
            for custom in (False, True):
                with self.subTest(route=route, custom=custom), Origin(size=4096) as entry, \
                        Origin(size=4096) as media:
                    root = "/master.m3u8"
                    base = media.url.removesuffix("/fixture.wav")
                    server = entry
                    part = "part.aac"
                    if route == "redirect-master":
                        entry.redirects[root] = base + root
                        server = media
                    elif route == "absolute":
                        part = base + "/part.aac"
                    else:
                        entry.redirects["/part.aac"] = base + "/part.aac"
                    server.playlists[root] = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=128000\nlist.m3u8\n"
                    server.playlists["/list.m3u8"] = (f"#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
                        f"#EXTINF:1,\n{part}\n#EXT-X-ENDLIST\n").encode()
                    media.payload = bytes.fromhex("fff14c8001bffc211004608c1c") * 47
                    fields = ["Authorization: Bearer fixture", "Cookie: fixture=1", "X-Test-Token: fixture",
                              "X-Plex-Token: fixture", "X-Emby-Token: fixture", "Accept-Token: fixture",
                              "oRiGiN: https://example.org", "aCcEpT: audio/aac", "ACCEPT-language: en"]
                    options = {}
                    if custom:
                        fields.extend(["uSeR-aGeNt: Fixture", "rEfErEr: " + entry.url])
                    else:
                        options.update({"user-agent": "Fixture", "referrer": entry.url})
                    options["http-header-fields"] = ",".join(fields)
                    seen = []

                    def allow(path, headers):
                        seen.append((path, headers))
                        return path == root or (headers.get("Referer") == entry.url and
                                               headers.get("User-Agent") == "Fixture")

                    media.allow_headers = allow
                    with contextlib.closing(Player(LIBRARY, **options)) as player:
                        player.play(entry.url.replace("/fixture.wav", root), timeout=8)
                    self.assertTrue(media.requests)
                    self.assertIn(("GET", "Bearer fixture"), entry.authorizations)
                    self.assertTrue(entry.cookie_seen)
                    for path, headers in seen:
                        for name in ("Authorization", "Cookie", "X-Test-Token", "X-Plex-Token",
                                     "X-Emby-Token", "Accept-Token"):
                            self.assertNotIn(name, headers)
                        self.assertEqual(headers.get("Referer"), entry.url)
                        self.assertEqual(headers.get("User-Agent"), "Fixture")
                        self.assertEqual(headers.get("Origin"), "https://example.org")
                        self.assertEqual(headers.get("Accept"), "audio/aac")
                        self.assertEqual(headers.get("Accept-Language"), "en")

    def test_plain_redirect_is_resolved_once_per_target(self):
        for status in (401, 403, 404, 410):
            with self.subTest(status=status), Origin(size=4096) as entry, \
                    Origin(size=16 * 192000, latency=.01, per_lane=4 << 20, etag='"film"') as media, \
                    contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio",
                        "curl-fixed-requests": 2, "demuxer-rawaudio-rate": 48000})) as player:
                media.payload = media.pcm
                entry.redirects["/fixture.wav"] = media.url + "?old"

                def expire(path, start):
                    if start >= 1 << 20 and path.endswith("?old"):
                        entry.redirects["/fixture.wav"] = media.url + "?new"
                        return status, None

                media.reject = expire
                player.play(entry.url, timeout=10)
                self.assertGreater(len(media.requests), 8)
                self.assertEqual(len(entry.tokens), 2)

    def test_plain_redirect_keeps_the_serving_lanes_on_403(self):
        with Origin(size=4096) as entry, \
                Origin(size=4 << 20, etag='"film"', connection_limit=2, excess=403) as media, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio",
                    "curl-fixed-requests": 4, "curl-http-mode": "http1"})) as player:
            entry.redirects["/fixture.wav"] = media.url + "?token"
            result = player.play(entry.url, timeout=12)
            self.assertTrue(media.limited.is_set())
            self.assertEqual(result["metrics"]["selected-requests"], 2)
            self.assertEqual(len(entry.tokens), 1)

    def test_connect_failure_does_not_spend_a_redirect(self):
        with Origin(size=4096) as entry, \
                Origin(size=2 << 20, etag='"film"', pause=(128 << 10, 5)) as media, \
                contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio",
                    "curl-fixed-requests": 1, "curl-http-mode": "http1"})) as player:
            entry.redirects["/fixture.wav"] = media.url + "?token"

            def outage(current):
                # Lose the opening GET and refuse the next connection before
                # the server has seen a second request for the link.
                self.assertTrue(media.pause_started.wait(3))
                with media.offline():
                    media.pause = None
                    deadline = time.monotonic() + 4
                    while current.get("curl-transport-metrics")["retry-attempts"] < 2:
                        self.assertLess(time.monotonic(), deadline)
                        time.sleep(.01)

            player.play(entry.url, loaded=outage, timeout=10)
            self.assertGreater(len(media.requests), 3)
            self.assertEqual(len(entry.tokens), 1)

    def test_single_use_redirect_goes_back_for_each_range(self):
        for count in (1, 4):
            with self.subTest(count=count), Origin(size=4096) as entry, \
                    Origin(size=2 << 20, etag='"film"') as media, \
                    contextlib.closing(Player(LIBRARY, **{"demuxer": "rawaudio",
                        "curl-fixed-requests": count, "curl-parallel-requests": count})) as player:
                # Every GET on the redirector mints its own link, including
                # several that arrive together before the media server replies.
                links = (media.url + f"?{n}" for n in range(1000))

                class Tickets:
                    def get(self, path):
                        return next(links)

                entry.redirects = Tickets()
                used = set()
                refused = []

                def spend(path, start):
                    if path in used:
                        refused.append(path)
                        return 403, None
                    used.add(path)

                media.reject = spend
                result = player.play(entry.url, timeout=10)
                self.assertGreater(len(used), 5)
                self.assertEqual(set(refused), {"/fixture.wav?0"})
                self.assertEqual(len(entry.tokens), len(used))
                self.assertEqual(result["metrics"]["selected-requests"], count)

    def test_expired_redirect_refreshes_without_credentials(self):
        for status in (401, 403, 404, 410):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as directory, \
                    Origin(size=4096) as entry, \
                    Origin(size=16 * 192000, latency=.005, per_lane=8 << 20, etag='"v1"') as media:
                # Whole seconds of raw PCM need neither a probe seek nor
                # final packet padding. Tie each expiry to a byte offset.
                media.payload = media.pcm
                entry.redirects["/fixture.wav"] = media.url + "?0"
                cookies = pathlib.Path(directory) / "cookies"
                cookies.write_text("127.0.0.1\tFALSE\t/\tFALSE\t0\tfixture\tsecret\n")
                output = pathlib.Path(directory) / "actual.pcm"

                def expire(path, start):
                    generation = int(path.split("?")[1])
                    if start >= (generation + 1) << 20:
                        entry.redirects["/fixture.wav"] = media.url + f"?{generation + 1}"
                        return status, None

                media.reject = expire
                with contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "4",
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000",
                        "cookies": "yes", "cookies-file": cookies,
                        "ao": "pcm", "ao-pcm-file": output, "ao-pcm-waveheader": "no", "audio-format": "s16",
                        "http-header-fields": "X-Fixture-Token: secret", "referrer": entry.url})) as player:
                    result = player.play(entry.authenticated_url, timeout=10)
                self.assertEqual(entry.tokens, [("redirect", "secret")] * 3)
                self.assertEqual(set(entry.authorizations), {("GET", BASIC_AUTH)})
                self.assertTrue(entry.cookie_seen)
                self.assertFalse(media.cookie_seen)
                self.assertEqual(set(media.tokens), {("media", None)})
                self.assertEqual(set(media.authorizations), {("GET", None)})
                self.assertEqual(set(media.referrers), {entry.url})
                self.assertGreaterEqual(result["metrics"]["consumer-delivered-bytes"], len(media.payload))
                self.assertTrue(output.read_bytes() == media.pcm)

    def test_refreshed_link_retries_parallel_ranges_once(self):
        for single_only in (False, True):
            with self.subTest(single_only=single_only), Origin(size=4096) as entry, \
                    Origin(size=24 * 192000, latency=.01, per_lane=4 << 20) as media, \
                    contextlib.closing(Player(LIBRARY, **{"curl-fixed-requests": "2",
                        "http-header-fields": "X-Fixture-Token: secret",
                        "demuxer": "rawaudio", "demuxer-rawaudio-rate": "48000"})) as player:
                media.payload = media.pcm
                entry.redirects["/fixture.wav"] = media.url + "?old"
                overlaps = []

                def refuse(path, start):
                    if path.endswith("?old") and start >= 1 << 20:
                        entry.redirects["/fixture.wav"] = media.url + "?new"
                        return 403, None
                    if path.endswith("?new") and media.active:
                        overlaps.append(len(media.requests))
                        if single_only:
                            return 403, None

                media.reject = refuse
                result = player.play(entry.url, timeout=15)
                self.assertEqual(len(entry.tokens), 2)
                self.assertTrue(overlaps)
                if single_only:
                    # The single retry can race the cancelled socket closing.
                    # No further overlap is allowed after it succeeds.
                    self.assertEqual(len(set(overlaps)), 1)
                    self.assertLessEqual(len(overlaps), 2)
                self.assertEqual(result["metrics"]["selected-requests"], 1 if single_only else 2)
                self.assertGreaterEqual(result["metrics"]["consumer-delivered-bytes"], len(media.payload))

    def test_refresh_is_bounded_when_the_new_target_also_refuses(self):
        with Origin(size=4096) as entry, Origin(size=4096) as media, \
                contextlib.closing(Player(LIBRARY)) as player:
            entry.redirects["/fixture.wav"] = media.url
            media.reject = lambda path, start: (403, None)
            with self.assertRaisesRegex(AssertionError, "before file-loaded"):
                player.play(entry.url, timeout=5)
            self.assertEqual(len(entry.tokens), 2)
            self.assertEqual(len(media.tokens), 2)

    def test_only_http_and_https_can_open_or_receive_a_redirect(self):
        # A failed load alone wouldn't show whether curl contacted an FTP
        # server. Leave its listen queue untouched until the load ends.
        with socket.socket() as target, Origin(size=1 << 20) as entry:
            target.bind(("127.0.0.1", 0))
            target.listen()
            target.setblocking(False)
            ftp = f"ftp://127.0.0.1:{target.getsockname()[1]}/fixture.wav"
            entry.redirects = {"/fixture.wav": ftp}
            for url in (ftp, entry.url):
                with self.subTest(url=url), contextlib.closing(Player(LIBRARY)) as player:
                    with self.assertRaisesRegex(AssertionError, "before file-loaded"):
                        player.play(url, timeout=5)
                    with self.assertRaises(BlockingIOError):
                        target.accept()
            self.assertEqual(entry.tokens, [("redirect", None)])

    def test_initial_userinfo_authenticates_every_range(self):
        with Origin(size=1 << 20, etag='"v1"') as media, contextlib.closing(Player(LIBRARY)) as player:
            player.play(media.authenticated_url)
            self.assertGreater(len(media.requests), 1)
            self.assertEqual(set(media.authorizations), {("GET", BASIC_AUTH)})

    def test_relative_redirect_keeps_initial_userinfo(self):
        with Origin(size=1 << 20) as entry, contextlib.closing(Player(LIBRARY)) as player:
            entry.redirects = {"/fixture.wav": "/moved.wav"}
            player.play(entry.authenticated_url)
            self.assertEqual(set(entry.tokens), {("redirect", None), ("media", None)})
            self.assertEqual(set(entry.authorizations), {("GET", BASIC_AUTH)})

    def test_cross_origin_redirect_drops_initial_userinfo(self):
        for custom in (False, True):
            with self.subTest(custom=custom), Origin(size=1 << 20) as entry, Origin(size=1 << 20) as media:
                entry.redirects = {"/fixture.wav": media.url}
                options = {"referrer": entry.url} if custom else {}
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    player.play(entry.authenticated_url)
                self.assertEqual(set(entry.authorizations), {("GET", BASIC_AUTH)})
                self.assertGreater(len(media.requests), 1)
                self.assertEqual(set(media.authorizations), {("GET", None)})

    def test_redirect_refuses_userinfo(self):
        # Cover automatic following and the manual cross-origin restart.
        for custom in (False, True):
            with self.subTest(custom=custom), Origin(size=1 << 20) as entry, Origin(size=1 << 20) as media:
                target = media.url.replace("http://", "//user:pass@" if custom else "http://user@")
                entry.redirects = {"/fixture.wav": "/next", "/next": target}
                options = {"referrer": entry.url} if custom else {}
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    with self.assertRaisesRegex(AssertionError, "before file-loaded"):
                        player.play(entry.url)
                self.assertEqual(entry.tokens, [("redirect", None)] * 2)
                self.assertEqual(media.tokens, [])

    def test_https_redirect_to_http_media(self):
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            with Origin(size=1 << 20, tls=tls) as entry, Origin(size=1 << 20) as media:
                entry.redirects = {"/fixture.wav": media.url}
                options = {"tls-ca-file": tls / "cert.pem", "tls-verify": "yes"}
                with contextlib.closing(Player(LIBRARY, **options)) as player:
                    player.play(entry.url)
                self.assertTrue(media.requests)

    def test_range_redirect_after_open_keeps_only_playback_headers(self):
        with Origin(size=4 << 20, etag='"v1"') as entry, Origin(size=4 << 20, etag='"v1"') as media, \
                Origin(size=4 << 20, etag='"v1"') as mirror:
            entry.redirects["/fixture.wav"] = media.url
            media.redirect_ranges = mirror.url
            fields = ["Authorization: Bearer fixture", "Cookie: fixture=1", "X-Fixture-Token: fixture",
                      "Accept: audio/wav", "Origin: " + entry.url, "Accept-Language: en"]
            seen = []

            def allow(path, headers):
                seen.append(headers)
                return True

            mirror.allow_headers = allow
            options = {"referrer": entry.url, "http-header-fields": ",".join(fields),
                       "user-agent": "Fixture"}
            with contextlib.closing(Player(LIBRARY, **options)) as player:
                player.play(entry.url, timeout=12)
            self.assertTrue(mirror.requests)
            self.assertTrue(seen)
            for headers in seen:
                for name in ("Authorization", "Cookie", "X-Fixture-Token"):
                    self.assertNotIn(name, headers)
                self.assertEqual(headers.get("Referer"), entry.url)
                self.assertEqual(headers.get("User-Agent"), "Fixture")
                self.assertEqual(headers.get("Accept"), "audio/wav")
                self.assertEqual(headers.get("Origin"), entry.url)
                self.assertEqual(headers.get("Accept-Language"), "en")

    def test_redirect_keeps_playback_referrer(self):
        for status in (301, 302, 303, 307, 308):
            with self.subTest(status=status), Origin(size=1 << 20) as entry, Origin(size=1 << 20) as media:
                entry.redirect_status = status
                target = media.url.removeprefix("http:") if status == 307 else media.url
                entry.redirects = {"/fixture.wav": target}
                referrer = entry.url
                options = {"referrer": referrer}
                if status != 302:
                    options["http-header-fields"] = "X-Fixture-Token: secret"
                player = Player(LIBRARY, **options)
                try:
                    player.play(entry.url)
                finally:
                    player.close()
                self.assertEqual(entry.referrers, [referrer])
                self.assertEqual(set(media.referrers), {entry.url})
                self.assertEqual(set(media.tokens), {("media", None)})

    def test_redirect_chain_ranges_start_at_final_origin(self):
        with Origin(size=1 << 20) as entry, Origin(size=1 << 20) as relay, Origin(etag='"v1"') as media:
            entry.redirects = {"/fixture.wav": relay.url}
            relay.redirects = {"/fixture.wav": "/moved.wav", "/moved.wav": media.url}
            player = Player(LIBRARY, referrer=entry.url)
            try:
                player.play(entry.url)
            finally:
                player.close()
        self.assertGreater(len(media.requests), 1)
        self.assertEqual(relay.referrers, [entry.url, entry.url])
        self.assertEqual(set(media.referrers), {entry.url})

    def test_redirect_after_probe_refuses_credentialed_ranges(self):
        with Origin(etag='"v1"') as entry, Origin(size=1 << 20) as media:
            entry.redirect_ranges = media.url
            player = Player(LIBRARY, referrer=entry.url)
            try:
                with self.assertRaisesRegex(AssertionError, "reason=4, error="):
                    player.play(entry.url, timeout=20)
            finally:
                player.close()
        self.assertIn(("redirect", None), entry.tokens)
        self.assertEqual(media.referrers, [])

    def test_a_load_waits_for_a_preconnect_no_longer_than_its_setup_took(self):
        # The preconnect is a request, and an HTTP/1.1 connection is free for
        # the load only once its reply is in. The load waits for that reply
        # about as long as the connection took to set up. A server that never
        # sends one costs it a connection of its own, not the request's limit.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            options = {"tls-ca-file": tls / "cert.pem", "tls-verify": "yes",
                       "curl-fixed-requests": "1", "curl-parallel-requests": "1"}
            # Half a second of setup. The load is named while that runs, or
            # once the request has gone unanswered for three times as long.
            for head_delay, late in ((0.3, False), (math.inf, False), (math.inf, True)):
                fixture = Origin(size=1 << 20, tls=tls, handshake_delay=0.5, head_delay=head_delay)
                with self.subTest(head_delay=head_delay, late=late), fixture as origin:
                    player = Player(LIBRARY, **options)
                    try:
                        player.command("curl-preconnect", origin.url)
                        if late:
                            deadline = time.monotonic() + 10
                            while not origin.heads and time.monotonic() < deadline:
                                time.sleep(0.02)
                            time.sleep(1.5)
                        result = player.play(origin.url)
                    finally:
                        player.close()
                    self.assertEqual(len(origin.heads), 1)
                    if head_delay == math.inf:
                        self.assertNotEqual(origin.peers[0], origin.heads[0])
                        self.assertLess(result["first-progress-seconds"], 3,
                                        "the load waited for a reply that never came")
                    else:
                        self.assertEqual(origin.peers[0], origin.heads[0],
                                         "a reply that is on its way is waited for")

    def test_a_core_closes_with_a_preconnect_in_flight(self):
        # The app builds a core for a play and connects ahead; if the play
        # never starts, the core goes while the handshake is still running.
        # The transport thread then frees a request that holds option caches,
        # and the options have to be there still. Freed too late, that is a
        # use after free: Android's libc aborts on it, glibc says nothing, so
        # here only a sanitizer build fails on it.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            with Origin(size=1 << 20, tls=tls, handshake_delay=1) as origin:
                player = Player(LIBRARY, **{"tls-ca-file": tls / "cert.pem", "tls-verify": "yes"})
                player.command("curl-preconnect", origin.url)
                time.sleep(0.3)
                player.close()
                self.assertEqual(origin.heads, [], "the core went before the handshake finished")

    def test_a_refused_preconnect_leaves_the_load_to_fail_for_itself(self):
        # Nothing listens there. The load that follows is refused as promptly
        # as one that was never preconnected, and the core then plays from a
        # server that answers.
        refusals = []
        with socket.socket() as unheard, Origin(size=1 << 20) as origin:
            unheard.bind(("127.0.0.1", 0))
            dead = f"http://127.0.0.1:{unheard.getsockname()[1]}/fixture.wav"
            for preconnect in (False, True):
                player = Player(LIBRARY, **{"curl-fixed-requests": "1",
                                           "curl-parallel-requests": "1"})
                try:
                    if preconnect:
                        player.command("curl-preconnect", dead)
                    started = time.monotonic()
                    with self.assertRaisesRegex(AssertionError, "before file-loaded"):
                        player.play(dead)
                    refusals.append(time.monotonic() - started)
                    if preconnect:
                        player.play(origin.url)
                finally:
                    player.close()
            self.assertTrue(origin.peers)
        self.assertLess(refusals[1], refusals[0] + 1)

    def test_a_core_that_loads_without_this_stream_preconnects_nothing(self):
        # With the stream off, FFmpeg fetches the file over connections of its
        # own, and one opened here would be a stray request to the server.
        with Origin(size=1 << 20) as origin:
            player = Player(LIBRARY, **{"curl-enabled": "no"})
            try:
                player.command("curl-preconnect", origin.url)
                player.play(origin.url)
            finally:
                player.close()
            self.assertTrue(origin.peers, "the file was fetched from this origin")
            self.assertEqual(origin.heads, [])

    def test_a_preconnected_stream_is_timed_as_if_it_had_connected(self):
        # The transport reads a stream's first reply time as including its
        # connection setup: that is what tells a slow origin from a near one.
        # A stream that finds its connection made must report the same time,
        # and none of the time the connection then sat idle.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            with Origin(size=1 << 20, tls=tls, handshake_delay=0.6) as origin:
                player = Player(LIBRARY, **{"tls-ca-file": tls / "cert.pem", "tls-verify": "yes",
                                           "curl-fixed-requests": "1", "curl-parallel-requests": "1"})
                try:
                    player.command("curl-preconnect", origin.url)
                    deadline = time.monotonic() + 10
                    while not origin.heads and time.monotonic() < deadline:
                        time.sleep(0.02)
                    time.sleep(2)
                    result = player.play(origin.url)
                finally:
                    player.close()
                self.assertEqual(origin.peers[0], origin.heads[0])
                ttfb = max(sample["ttfb-ms"] for _, sample in result["samples"])
                self.assertGreater(ttfb, 600, "the connection's setup is part of the first reply time")
                self.assertLess(ttfb, 1500, "the idle connection's wait is not")

    @unittest.skipUnless(sys.platform.startswith("linux"), "opens are counted with inotify")
    def test_one_core_parses_the_ca_file_once(self):
        # The CA file is the app's whole trust store, hundreds of
        # certificates, and parsing it costs tens of milliseconds on a slow
        # device. A core that opens several TLS connections must read it for
        # the first and reuse the parsed store for the rest.
        if not shutil.which("openssl"):
            self.skipTest("openssl is required to create a test certificate")
        libc = ctypes.CDLL(None, use_errno=True)
        with tempfile.TemporaryDirectory() as directory:
            tls = pathlib.Path(directory)
            make_certificate(tls)
            # The origin reads cert.pem itself; the client gets its own copy.
            ca = shutil.copy(tls / "cert.pem", tls / "ca.pem")
            with Origin(size=4 << 20, tls=tls) as origin:
                player = Player(LIBRARY, **{"tls-ca-file": ca, "tls-verify": "yes",
                                           "curl-fixed-requests": "4"})
                try:
                    if (player.get("curl-transport-capabilities") or {}).get("tls-backend") != "openssl":
                        self.skipTest("the cached store is libcurl's OpenSSL backend's")
                    watch = libc.inotify_init1(0o4000)  # IN_NONBLOCK
                    self.assertGreaterEqual(watch, 0)
                    try:
                        # IN_OPEN | IN_CLOSE_NOWRITE: the queue merges an event
                        # into an identical unread one, and a close between
                        # two opens keeps them apart.
                        self.assertGreaterEqual(libc.inotify_add_watch(watch, str(ca).encode(), 0x30), 0)
                        player.play(origin.url)
                        opens = 0
                        with contextlib.suppress(BlockingIOError):
                            while True:
                                events = os.read(watch, 4096)
                                opens += sum(struct.unpack_from("iIII", events, at)[1] == 0x20
                                             for at in range(0, len(events), 16))
                    finally:
                        os.close(watch)
                finally:
                    player.close()
            self.assertGreater(len(set(origin.peers)), 1, "the fixture must have seen several connections")
            self.assertEqual(opens, 1)

    def test_capped_and_unsized_replies_are_continued(self):
        # Servers may answer a range with less than was asked, and may not
        # know the size, leaving a 416 to mark the end.
        for origin_args in ({"cap": 100 << 10}, {"unknown_size": True}):
            with self.subTest(**origin_args), Origin(size=2 << 20, **origin_args) as origin, \
                    tempfile.TemporaryDirectory() as directory:
                output = pathlib.Path(directory) / "actual.pcm"
                player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                           "ao-pcm-waveheader": "no", "audio-format": "s16"})
                try:
                    player.play(origin.url)
                finally:
                    player.close()
                actual = output.read_bytes()
            if actual != origin.pcm:
                first = next(
                    (n for n, (left, right) in enumerate(zip(actual, origin.pcm)) if left != right),
                    min(len(actual), len(origin.pcm)),
                )
                self.fail(
                    f"PCM coverage differs at {first}; actual={len(actual)}, "
                    f"expected={len(origin.pcm)}, "
                    f"requests={origin.requests[:20]}",
                )

    def test_parallel_ranges_start_while_a_load_finishes_opening(self):
        # The reply's headers wake the loading thread and start the parallel
        # ranges on the curl thread, so both run at once on one stream. With
        # tls-ca-file set, every range expands that path. They once shared
        # an allocation tree there, which has no lock, and libmpv aborted.
        # The window is tiny: a ThreadSanitizer libmpv sees it on any load.
        with tempfile.NamedTemporaryFile() as ca, \
                Origin(size=1 << 20, latency=0, per_lane=0, etag='"v1"') as origin:
            player = Player(LIBRARY, **{"tls-ca-file": ca.name, "curl-parallel-requests": "8"})
            try:
                for _ in range(20):
                    player.play(origin.url)
            finally:
                player.close()
        self.assertGreater(len(origin.requests), 20)

    def test_stalled_transfer_is_retried_after_network_timeout(self):
        with (
            Origin(size=2 << 20, fault="stall") as origin,
            tempfile.TemporaryDirectory() as directory,
        ):
            output = pathlib.Path(directory) / "actual.pcm"
            player = Player(LIBRARY, **{"ao": "pcm", "ao-pcm-file": output,
                                       "ao-pcm-waveheader": "no", "audio-format": "s16",
                                       "curl-fixed-requests": "4", "network-timeout": "1"})
            try:
                result = player.play(origin.url, timeout=STALL_SECONDS - 5)
                self.assertGreater(result["metrics"]["retry-attempts"], 0)
            finally:
                player.close()
            self.assertEqual(output.read_bytes(), origin.pcm)

    def test_the_first_reserve_covers_a_batch_of_useful_work(self):
        # At 23 Mbit/s on a nearby server, eight tiny ranges can
        # still spend most of the time waiting for the next reply.
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "demuxer-max-bytes": "32MiB", "demuxer-readahead-secs": "30"}
        with Origin(size=8 << 20, latency=.027, per_lane=0) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=16, http_mode=2, delivery_bitrate=23000000)
            player.play(origin.url, timeout=12)
            sizes = [end - start for start, end in origin.requests if 1 << 20 <= start < 4 << 20]
            self.assertTrue(sizes)
            self.assertGreaterEqual(max(sizes), 128 << 10)

    def test_empty_cache_uses_the_available_connections_after_a_jump(self):
        options = {"demuxer": "rawaudio", "demuxer-rawaudio-rate": "192000",
                   "demuxer-max-bytes": "256KiB", "ao-null-untimed": "no"}
        with Origin(size=32 << 20, latency=.025, per_lane=2 << 20) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            origin.payload = origin.pcm
            player.configure(1, max_requests=16, http_mode=2, delivery_bitrate=6144000)
            counts = []

            def jump(current):
                for target in (0, 37):
                    if target:
                        current.command("seek", target, "absolute+exact")
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        position = current.get("time-pos")
                        metrics = current.get("curl-transport-metrics")
                        if position is not None and position > target and metrics["active-requests"] >= 8:
                            counts.append(metrics["selected-requests"])
                            break
                        time.sleep(.02)
                    else:
                        self.fail(f"only {metrics['selected-requests']} requests at {target} seconds")

            player.play(origin.url, loaded=jump, timeout=18)
            self.assertEqual(len(counts), 2, counts)
            self.assertGreaterEqual(counts[1], counts[0])
            # The decoder prefix stays short. Even on a short path
            # following requests must carry a full batch between them.
            after = [end - start for start, end in origin.requests
                     if start > 37 * 192000 * 4 + (256 << 10)]
            self.assertGreaterEqual(max(after), (1 << 20) // counts[1])

    def test_sustained_per_connection_limit_refills_in_one_step(self):
        # 60 Mbit/s of PCM, each connection delivers at most 6 Mbit/s.
        options = {"delivery_bitrate": 60000000, "curl-parallel-requests": "16",
                   "curl-http-mode": "http1", "ao-null-untimed": "no",
                   "demuxer-max-bytes": "32MiB", "demuxer-readahead-secs": "6"}
        with Origin(size=48 << 20, latency=.02, per_lane=750000, wav=(8, 234375, 32)) as origin, \
                contextlib.closing(Player(LIBRARY, **options)) as player:
            result = player.play(origin.url, timeout=30)
            counts = [s["selected-requests"] for t, s in result["samples"] if t < 6]
            self.assertGreaterEqual(max(counts), 12, sorted(set(counts)))
            # The last complete interval belongs to the previous count.
            # It remains observable while the larger set starts serving.
            widened = next(s for _, s in result["samples"] if s["selected-requests"] >= 12)
            self.assertGreater(widened["capacity-bytes-per-second"], 0)
            self.assertTrue(any(point["requests"] < widened["selected-requests"]
                                for point in widened["concurrency-samples"]))

    def test_adapts_per_lane_limit_and_reverts_serialization(self):
        for serialized in (False, True):
            with (
                self.subTest(serialized=serialized),
                Origin(
                    # On a serial origin 24 MiB runs long enough for a new
                    # exploration to be in flight at EOF. Measure the first
                    # downshift before that unrelated trial starts.
                    size=(12 if serialized else 24) << 20,
                    latency=0.08,
                    per_lane=1 << 20,
                    serialized=serialized,
                    wav=HEAVY_WAV,
                ) as origin,
            ):
                player = Player(LIBRARY, **{"delivery_bitrate": "48000000"})
                try:
                    result = player.play(origin.url)
                    choices = [sample[1]["selected-requests"] for sample in result["samples"]]
                    self.assertGreater(max(choices), 1)
                    self.assertLessEqual(max(choices), 4)
                    # Startup climbs straight to the lane limit without measuring
                    # the rungs. Each lane adds capacity on a per-lane limited
                    # origin, so the limit stays; a serializing origin gains
                    # nothing from it, so requests are shed and the smaller
                    # count is measured by the downward trial.
                    selected = result["metrics"]["selected-requests"]
                    points = {
                        point["requests"] for point in result["metrics"]["concurrency-samples"]
                    }
                    if serialized:
                        self.assertLess(selected, 4)
                        self.assertIn(selected, points)
                    else:
                        self.assertEqual(selected, 4)
                finally:
                    player.close()

    def test_negative_scaling_downshifts_even_below_demand(self):
        # A learned high count must decay even when no count can satisfy the
        # bitrate target. The real HTTP origin is slower with more requests.
        with Origin(size=24 << 20, latency=0.02, per_lane=1 << 20,
                    contention=True, wav=HEAVY_WAV) as origin:
            player = Player(LIBRARY, **{"initial_requests": "4",
                                       "delivery_bitrate": "48000000"})
            try:
                result = player.play(origin.url)
                metrics = result["metrics"]
                points = {point["requests"]: point["capacity-bytes-per-second"]
                          for point in metrics["concurrency-samples"]}
                self.assertIn(4, points)
                self.assertIn(1, points)
                self.assertGreater(points[1], points[4] * 1.15)
                self.assertLess(points[1], 48000000 * 1.75 / 8)
                self.assertEqual(metrics["selected-requests"], 1)
            finally:
                player.close()

    def test_rejected_downshift_does_not_repeat_below_demand(self):
        # Two lanes are useful but cannot meet headroom. Once a one-lane
        # trial loses capacity, an unchanged origin must not be retried every
        # six seconds, repeatedly starving the consumer.
        with Origin(size=24 << 20, latency=0.02, per_lane=512 << 10, wav=HEAVY_WAV) as origin:
            player = Player(LIBRARY, **{"curl-parallel-requests": "2",
                                       "initial_requests": "2",
                                       "delivery_bitrate": "48000000"})
            try:
                result = player.play(origin.url)
                metrics = result["metrics"]
                points = {point["requests"]: point["capacity-bytes-per-second"]
                          for point in metrics["concurrency-samples"]}
                self.assertIn(1, points)
                self.assertIn(2, points)
                self.assertGreater(points[2], points[1] * 1.15)
                self.assertLess(points[2], 48000000 * 1.75 / 8)
                transitions: list[tuple[float, int]] = []
                for elapsed, sample in result["samples"]:
                    choice = sample["selected-requests"]
                    if not transitions or choice != transitions[-1][1]:
                        transitions.append((elapsed, choice))
                downshifts = [elapsed for (_previous_time, previous), (elapsed, choice)
                              in zip(transitions, transitions[1:])
                              if previous == 2 and choice == 1]
                self.assertEqual(len(downshifts), 1)
                restored = next(elapsed for elapsed, choice in transitions
                                if elapsed > downshifts[0] and choice == 2)
                self.assertGreater(result["seconds"] - restored, 8)
                self.assertEqual(metrics["selected-requests"], 2)
            finally:
                player.close()

    @unittest.skipUnless(shutil.which("unshare") and shutil.which("tc"), "needs a network of its own")
    def test_cached_bursts_still_learn_and_downshift(self):
        if self.repeated_far_away(20):
            return
        # A timed consumer spends most wall time with a full ring. Capacity
        # must accumulate actual active transfers across those idle gaps.
        # Leave enough film for all three phases while the reader drains
        # the ring, and capture the published trial before closing the file.
        # A hiccup of the machine while three requests are compared with four
        # rightly leaves four in place, and the film may end before the next
        # comparison. Give it another film then.
        for _attempt in range(3):
            with Origin(size=16 << 20, latency=0.02, per_lane=256 << 10) as origin:
                player = Player(LIBRARY, **{"ao-null-untimed": "no",
                                           "demuxer-max-bytes": "2MiB", "demuxer-readahead-secs": "15",
                                           "curl-buffer-size": "6MiB", "initial_requests": "4",
                                           "delivery_bitrate": "1536000"})

                trial = None

                def decided(metrics, player=player):
                    nonlocal trial
                    if metrics["selected-requests"] < 4:
                        trial = (player.get("curl-link-readings") or {}).get("trial")
                    return trial is not None

                try:
                    result = player.play(origin.url, until=decided,
                        loaded=lambda current: current.configure(2, delivery_bitrate=1536000.0))
                finally:
                    player.close()
            metrics = result["metrics"]
            points = metrics["concurrency-samples"]
            self.assertGreater(metrics["capacity-samples"], 0)
            four = next(point for point in points if point["requests"] == 4)
            self.assertGreater(four["capacity-bytes-per-second"],
                               metrics["average-received-bytes-per-second"] * 1.5)
            if metrics["selected-requests"] < 4:
                break
        self.assertLess(metrics["selected-requests"], 4)
        self.assertIsNotNone(trial)
        self.assertNotEqual(trial["connections"], trial["trial-connections"])
        for when in ("before", "during", "after"):
            self.assertGreater(trial[f"bytes-per-second-{when}"], 128 << 10)


# Seconds of the longer tests, measured on a desktop with eight parts side by
# side. They only balance the parts of --part.
SECONDS = {
    "a_jump_while_held_up_keeps_the_deadline": 27,
    "a_slow_machine_asks_for_nothing_twice": 12,
    "a_slow_machine_opens_a_film": 17,
    "the_end_is_found_without_the_end_of_the_last_reply": 10,
    "a_held_up_player_replaces_a_silent_full_reply": 9,
    "negative_scaling_downshifts_even_below_demand": 48,
    "cached_bursts_still_learn_and_downshift": 45,
    "a_long_outage_does_not_end_a_single_request": 41,
    "an_episode_prepared_long_before_takes_its_settings": 39,
    "adapts_per_lane_limit_and_reverts_serialization": 37,
    "cache_pause_bounds_busy_server_with_media_in_hand": 37,
    "the_front_is_asked_for_before_what_lies_behind": 37,
    "a_frozen_player_goes_on_with_new_connections": 36,
    "rejected_downshift_does_not_repeat_below_demand": 32,
    "sound_alone_still_needs_the_whole_film_file": 31,
    "used_up_traffic_ends_the_film": 30,
    "refusal_keeps_serving_connections_and_remembers_the_origin": 27,
    "player_reports_playback_state_to_transport": 25,
    "a_film_that_left_http2_learns_the_connection_limit": 22,
    "an_old_outage_does_not_end_the_film_later": 22,
    "an_outage_is_no_connection_limit": 22,
    "the_first_http1_requests_keep_the_learned_limit": 18,
    "full_main_cache_does_not_hide_busy_external_audio": 17,
    "slow_front_with_an_idle_connection_below_the_server_limit": 17,
    "pause_does_not_consume_the_outage_limit": 17,
    "pause_seek_reopen_lifetime": 17,
    "transport_control_epochs_facts_and_background_traffic": 17,
    "corrective_seeks_do_not_restart_an_outage": 16,
    "exhausted_server_errors_are_not_eof": 16,
    "link_probe_keeps_to_its_budget": 16,
    "a_long_outage_does_not_end_parallel_requests": 15,
    "fallback_restarts_at_the_first_unread_byte": 15,
    "a_full_link_is_not_a_long_path": 14,
    "a_long_outage_does_not_end_a_jump": 14,
    "an_idle_connection_finishing_during_a_trial": 8,
    "a_subtitle_does_not_outrun_a_film_that_has_just_begun": 13,
    "an_outage_during_the_opening_does_not_end_the_film": 13,
    "link_trace_and_probe_do_not_outlive_the_stream": 13,
    "a_trickling_head_resumes_only_its_validated_suffix": 12,
    "a_load_waits_for_a_preconnect_no_longer_than_its_setup_took": 11,
    "an_early_quick_answer_does_not_count_forever": 11,
    "silent_reuse_while_another_range_waits_to_retry": 11,
    "sustained_per_connection_limit_refills_in_one_step": 11,
    "old_path_closes_while_the_new_one_serves": 10,
    "a_server_that_resets_other_connections_plays_over_the_first": 12,
    "a_server_that_ignores_other_connections_plays_over_the_first": 14,
    "a_server_that_drops_the_older_connection_plays_over_one": 14,
    "an_http2_server_that_drops_the_older_connection_plays_over_one": 27,
    "an_http2_server_that_ignores_other_connections_plays_over_the_first": 13,
    "an_http2_server_that_resets_other_connections_plays_over_the_first": 74,
    "a_film_closed_early_still_teaches_the_next_one": 9,
}
# On a busy machine a fast server looks slow, and the player is right to open
# more connections.
ALONE = {"slow_lan_origin_keeps_one_streaming_request"}


def part_names(part):
    """The tests of part "3/16", or of the part "alone" for a quiet machine."""
    names = [name.removeprefix("test_") for name in unittest.defaultTestLoader.getTestCaseNames(CurlTransport)]
    if missing := (ALONE | SECONDS.keys()).difference(names):
        raise SystemExit(f"no such test: {', '.join(sorted(missing))}")
    if part == "alone":
        return sorted(ALONE)
    index, count = map(int, part.split("/"))
    if not 1 <= index <= count <= len(names):
        raise SystemExit(f"no part {part}")
    # The longest first, each to the part with the least so far.
    parts = [(0, n, []) for n in range(count)]
    for name in sorted(set(names) - ALONE, key=lambda name: (-SECONDS.get(name, 4), name)):
        load, n, chosen = min(parts, key=lambda entry: entry[:2])
        parts[n] = (load + SECONDS.get(name, 4), n, [*chosen, name])
    return parts[index - 1][2]


def benchmark(library):
    scenarios = {
        "low-rtt": {"latency": 0.005},
        "high-rtt-per-lane": {"latency": 0.2, "per_lane": 1 << 20},
        "shared-cap": {"latency": 0.04, "shared": 2 << 20, "per_lane": 0},
        "serialized-disk": {"latency": 0.04, "per_lane": 1 << 20, "serialized": True},
        "small-startup": {"size": 256 << 10, "latency": 0.2},
    }
    for name, settings in scenarios.items():
        for lanes in (1, 2, 4):
            with Origin(**settings) as origin:
                player = Player(library, **{"curl-fixed-requests": lanes,
                                            "prior_ttfb_ms": settings["latency"] * 1000,
                                            "delivery_bitrate": "12000000"})
                try:
                    result = player.play(origin.url)
                    metrics = result["metrics"]
                    print(
                        json.dumps(
                            {
                                "scenario": name,
                                "initial-lanes": lanes,
                                "seconds": result["seconds"],
                                "first-progress-seconds": result["first-progress-seconds"],
                                "selected-requests": metrics["selected-requests"],
                                "received-bytes": metrics["received-bytes"],
                                "average-bytes-per-second": metrics[
                                    "average-received-bytes-per-second"
                                ],
                                "concurrency-samples": metrics["concurrency-samples"],
                            },
                        ),
                        flush=True,
                    )
                finally:
                    player.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libmpv", required=True)
    parser.add_argument("--benchmark", action="store_true")
    parser.add_argument("--lan-report", type=pathlib.Path)
    parser.add_argument("--part", help='INDEX/COUNT of the tests, or "alone"')
    args, remaining = parser.parse_known_args()
    LIBRARY = str(pathlib.Path(args.libmpv).resolve())
    LAN_REPORT = args.lan_report
    if args.benchmark:
        benchmark(LIBRARY)
    else:
        if args.part:
            remaining += [f"CurlTransport.test_{name}" for name in part_names(args.part)]
        unittest.main(argv=[__file__, *remaining])
