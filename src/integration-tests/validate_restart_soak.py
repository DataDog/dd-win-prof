#!/usr/bin/env python3
# Unless explicitly stated otherwise all files in this repository are licensed under
# the Apache 2 License. This product includes software developed at Datadog
# (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.
"""Validate the per-session profiles of a UIApp soak run (--soak-sessions).

Each session is stopped during a detected hang, and every session but the first
starts while the UI thread is still blocked, with a stale probe of the previous
session queued before a Sleep hang. For each session, on the UIApp_Main thread:

  * UIHang samples alternate true/false and end with a true: the hang active at
    Stop gets no end sample;
  * from the second session: the first hang is detected before the block is
    released, and it ends only after the Sleep hang: the stale probe of the
    previous session did not acknowledge this session;
  * from the second session: an ordinary wait sample precedes that first hang:
    the hang marker set when the previous session stopped did not carry over.

Usage:
    python validate_restart_soak.py --pprof-dir <dir> --report <soak.csv>
"""

import argparse
import csv
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from validate_ui_hangs import UI_THREAD_NAME, ValidationError, _load_all_samples  # noqa: E402


def validate_session(pprof_dir, row):
    session = int(row["session"])
    samples, _ = _load_all_samples(pprof_dir)
    ui_samples = [
        s for s in samples
        if s.label("thread_name") == UI_THREAD_NAME and s.timestamp_ns is not None
    ]
    events = sorted(
        (s for s in ui_samples if s.label("UIHang") in ("true", "false")),
        key=lambda s: s.timestamp_ns,
    )
    observed = [s.label("UIHang") for s in events]
    if not observed or observed != ["true", "false"] * (len(observed) // 2) + ["true"]:
        raise ValidationError(
            f"session {session}: expected alternating hangs ending with an active "
            f"one at Stop, got {observed}"
        )
    if session == 1:
        return

    release_ns = int(row["release_ns"])
    sleep_end_ns = int(row["sleep_end_ns"])
    if not 0 < release_ns < sleep_end_ns:
        raise ValidationError(f"session {session}: the Sleep hang did not end in time")
    first_hang = events[0]
    if not first_hang.timestamp_ns < release_ns:
        raise ValidationError(
            f"session {session}: the hang left by the previous session was not "
            f"detected before its release"
        )
    if len(events) < 2 or events[1].timestamp_ns < sleep_end_ns:
        raise ValidationError(
            f"session {session}: a probe of the previous session ended the hang"
        )
    if not any(
        s.label("UIHang") is None
        and s.values.get("wait-time", 0) > 0
        and s.timestamp_ns < first_hang.timestamp_ns
        for s in ui_samples
    ):
        raise ValidationError(
            f"session {session}: no wait sample before the first hang; the hang "
            f"marker of the previous session carried over"
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pprof-dir", required=True)
    parser.add_argument("--report", required=True)
    args = parser.parse_args()

    with open(args.report, newline="", encoding="utf-8") as report:
        rows = list(csv.DictReader(report))
    try:
        if not rows:
            raise ValidationError("empty soak report")
        for row in rows:
            session_dir = os.path.join(
                args.pprof_dir, f"session_{int(row['session']):04d}"
            )
            validate_session(session_dir, row)
    except ValidationError as err:
        print(f"FAILED: {err}", file=sys.stderr)
        return 1
    print(f"OK: {len(rows)} session(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
