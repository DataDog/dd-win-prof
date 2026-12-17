#!/usr/bin/env python3
# Unless explicitly stated otherwise all files in this repository are licensed under
# the Apache 2 License. This product includes software developed at Datadog
# (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.
"""Validate the per-session profiles of a UIApp soak run (--soak-sessions).

Each session is stopped during a detected hang, and every session but the first
starts while the UI thread is still blocked, with a stale probe of the previous
session queued before a Sleep hang. For each session, on the UIApp_Main thread:

  * UIHang samples pair by (thread id, hang id) and end with a true: the hang active at
    Stop gets no end sample (a missing start sample for it is tolerated and
    counted, see PROF-16968);
  * from the second session: the first hang starts before the block is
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
from validate_ui_hangs import (UI_THREAD_NAME, ValidationError, _load_all_samples,
                               check_labeled_sample, check_ordinary_wait, hang_key, pair_events)


def validate_session(pprof_dir, row, previous_ids):
    session = int(row["session"])
    samples, _ = _load_all_samples(pprof_dir)
    ui_samples = [
        s for s in samples
        if s.label("thread_name") == UI_THREAD_NAME and s.timestamp_ns is not None
    ]
    events = sorted(
        (s for s in ui_samples if s.label("UIHang") is not None),
        key=lambda s: s.timestamp_ns,
    )
    pairs, active = pair_events(events, allow_final_start=True)
    if session != 1 and not pairs:
        raise ValidationError(f"session {session}: missing completed hang")
    episodes = {hang_key(start): (start, end) for start, end in pairs}
    if active:
        episodes[hang_key(active)] = active, None
    missing_start = None
    ids = set()
    for sample in samples:
        if "hang id" not in sample.labels and sample.label("UIHang") is None:
            check_ordinary_wait(sample, f"session {session}: ")
            continue
        key = hang_key(sample)
        if sample.label("thread_name") != UI_THREAD_NAME or sample.timestamp_ns is None:
            raise ValidationError(f"session {session}: misplaced hang label")
        if sample.label("UIHang") is None:
            if key in episodes:
                # The soak uses the same 5 ms sampling period as the UI hang harness.
                check_labeled_sample(sample, *episodes[key], 10_000_000)
            else:
                # Only the last (stopped) hang can have no endpoint at all.
                context = f"session {session}: unknown hang id {key}"
                if (active or missing_start not in (None, key)
                        or sample.timestamp_ns < int(row["block_ns"])
                        or sample.values["ui-hang-time"]):
                    raise ValidationError(context)
                check_ordinary_wait(sample, f"{context}: ")
                missing_start = key
        ids.add(key[1])
    if ids and previous_ids and min(ids) <= max(previous_ids):
        raise ValidationError(f"session {session}: hang IDs did not advance across restart")
    previous_ids.update(ids)
    # A hang that started before the block can end after it was posted, if the UI
    # thread removes a probe before the block message.
    if any(
        start.timestamp_ns >= int(row["block_ns"])
        for start, _ in pairs
    ):
        raise ValidationError(
            f"session {session}: the hang active at Stop has an end sample"
        )
    # The hang active at Stop gets no end sample, so a session normally ends on its
    # start sample. Rarely, that start sample is missing (PROF-16968): tolerated and
    # counted.
    missed = not active
    if session == 1:
        return missed

    release_ns = int(row["release_ns"])
    sleep_end_ns = int(row["sleep_end_ns"])
    if not 0 < release_ns < sleep_end_ns:
        raise ValidationError(f"session {session}: the Sleep hang did not end in time")
    first_hang, first_end = pairs[0]
    # A start sample is emitted at detection, which a slow watchdog start can push
    # past the release: its ui-hang-time goes back to when the hang started.
    if not first_hang.timestamp_ns - first_hang.values["ui-hang-time"] < release_ns:
        raise ValidationError(
            f"session {session}: the hang left by the previous session did not "
            f"start before its release"
        )
    if first_end.timestamp_ns < sleep_end_ns:
        raise ValidationError(
            f"session {session}: a probe of the previous session ended the hang"
        )
    if not any(
        s.label("UIHang") is None
        and "hang id" not in s.labels
        and s.values.get("wait-time", 0) > 0
        and s.timestamp_ns < first_hang.timestamp_ns
        for s in ui_samples
    ):
        raise ValidationError(
            f"session {session}: no wait sample before the first hang; the hang "
            f"marker of the previous session carried over"
        )
    return missed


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
        missed = []
        previous_ids = set()
        for row in rows:
            session_dir = os.path.join(
                args.pprof_dir, f"session_{int(row['session']):04d}"
            )
            if validate_session(session_dir, row, previous_ids):
                missed.append(row["session"])
    except ValidationError as err:
        print(f"FAILED: {err}", file=sys.stderr)
        return 1
    print(
        f"OK: {len(rows)} session(s), {len(missed)} without a start sample for the "
        f"hang active at Stop (PROF-16968){': ' + ', '.join(missed) if missed else ''}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
