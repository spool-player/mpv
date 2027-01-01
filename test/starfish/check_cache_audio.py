"""Check repeated split-AO cache recoveries in a Starfish session trace."""

import argparse
import re

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("log", type=argparse.FileType("r", errors="replace"))
parser.add_argument("--audio-delay", type=float, default=0, help="mpv delay in seconds for older traces")
args = parser.parse_args()

# Accept both the player's own log and the TV recorder's filtered lines.
held = None
errors = []
for line in args.log:
    hold = re.search(r"Starfish cache hold at ([-.0-9]+)", line)
    if hold:
        held = float(hold[1])
    release = re.search(r"Starfish cache audio release picture=([-.0-9]+) audio=([-.0-9]+)"
                        r"(?: delay=([-.0-9]+))?", line)
    if release:
        video, audio = map(float, release.groups()[:2])
        delay = float(release[3]) if release[3] is not None else args.audio_delay
        if held is None or video <= held:
            raise SystemExit("No matching hold and picture advance")
        errors.append(round(1000 * (audio + delay - video)))
        held = None

print("Audio plus configured delay minus picture at release (ms)", errors)
if len(errors) < 2:
    raise SystemExit("Need at least two complete waits")
# Allow the first picture advance and one PCM block. A growing lead or
# lag must fail even when the SDK doesn't drop any pictures.
if max(map(abs, errors)) > 80:
    raise SystemExit("Audio outside the 80 ms start alignment threshold")
