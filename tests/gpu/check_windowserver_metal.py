#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check one GUI boot's full serial log, including compact WindowServer unified logs."""
import argparse
import re
from pathlib import Path


WINDOWSERVER = re.compile(
    r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)\s+\S+\s+WindowServer\[(\d+):[0-9a-fA-F]+\] (.*)"
)
SLOT = re.compile(r"\bUMMetal: slot (\d+) opened by pid (\d+) \(WindowServer\)")
COMPOSITOR = re.compile(r"\[com\.apple\.SkyLight:[^\]]+\] (Metal|Software) compositor activated\.")
ACTIVITY = re.compile(
    r"^metald: activity [\d.]+ s, slot (\d+) \(pid (\d+)\): (\d+) CBs\b[^;]*?, (\d+) draws,"
)


def assess(lines, pid):
    slots = set()
    drawing_slots = set()
    compositor = None
    rejection = None
    for line in lines:
        event = WINDOWSERVER.match(line)
        if event and int(event[2]) == pid:
            timestamp, _, message = event.groups()
            mode = COMPOSITOR.search(message)
            if mode and (compositor is None or timestamp >= compositor[0]):
                compositor = (timestamp, mode[1])
            if "Error loading " in message and "/UMMetal.bundle/" in message:
                rejection = message.strip()
            slot = SLOT.search(message)
            if slot and int(slot[2]) == pid:
                slots.add(int(slot[1]))
        activity = ACTIVITY.match(line)
        if activity:
            slot, owner, buffers, draws = map(int, activity.groups())
            if owner == pid and buffers and draws:
                drawing_slots.add(slot)

    mode = compositor[1] if compositor else "unknown"
    rendered = slots & drawing_slots
    passed = mode == "Metal" and bool(rendered)
    details = [f"WindowServer PID {pid}, compositor={mode}, UMMetal slots={sorted(slots)}, "
               f"slots with completed draws={sorted(rendered)}"]
    if rejection and not passed:
        details.append(rejection)
    return passed, details


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("pid", type=int, help="WindowServer PID for this boot")
    args = parser.parse_args()
    with args.log.open(errors="replace") as lines:
        passed, details = assess(lines, args.pid)
    print("\n".join(details))
    raise SystemExit(0 if passed else 1)
