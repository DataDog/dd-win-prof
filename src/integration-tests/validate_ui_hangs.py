#!/usr/bin/env python3
# Unless explicitly stated otherwise all files in this repository are licensed under
# the Apache 2 License. This product includes software developed at Datadog
# (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.
"""Validate UIApp UI-hang profiles produced by the automation mode.

For a directory of .pprof files captured from a single hang kind
(sleep | wait | cpu), this checks that:

  * UIHang=true / UIHang=false samples pair by numeric (thread id, hang id);
  * each recovered stack and view match detection, including the blocking frame;
  * hang samples carry ui-hang-time > 0 and zero CPU/wall/wait values;
  * ordinary samples carry zero ui-hang-time;
  * detected precedes recovered in time;
  * when expected views are provided, each requested profiling session has one
    complete hang pair carrying its distinct RUM view;
  * no ordinary wait sample (no UIHang label, wait-time > 0) overlaps the
    interior of a detected hang interval -- i.e. the profiler suppresses
    ordinary wait accounting while a hang is in progress;
  * ordinary wall-time samples cover at least 90% of each hang interval after
    allowing for one effective per-thread sampling interval at each boundary;
  * for the cpu kind, positive cpu-time is attributed during each hang.

Usage:
    python validate_ui_hangs.py --pprof-dir <dir> --kind sleep|wait|cpu \
        --cycles <n> --duration-ms <n> --sampling-ms <n> \
        --walltime-threads-threshold <n>
"""

import argparse
import glob
import json
import os
import sys

# Reuse the existing pprof reader (LZ4/Zstd decompress + protobuf parse).
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pprof_utils  # noqa: E402


UI_THREAD_NAME = "UIApp_Main"
EXPECTED_TYPES = [
    ("cpu-time", "nanoseconds"),
    ("cpu-samples", "count"),
    ("wall-time", "nanoseconds"),
    ("wait-time", "nanoseconds"),
    ("ui-hang-time", "nanoseconds"),
]

# System/user frames that identify each hang kind in a suspended UI-thread
# stack. Sleep and WaitForSingleObject bottom out in ntdll under symbolization,
# so several acceptable frame names are listed per kind.
EXPECTED_FRAMES = {
    "sleep": ("Sleep", "SleepEx", "RtlDelayExecution", "ZwDelayExecution"),
    "wait": (
        "WaitForSingleObject",
        "WaitForSingleObjectEx",
        "NtWaitForSingleObject",
    ),
    "cpu": ("BusySpin",),
}


class ValidationError(Exception):
    """Raised when a profile does not meet the UI-hang expectations."""


class Sample:
    """A single pprof sample with resolved values, labels and folded stack."""

    def __init__(self, values, labels, stack, frames=None, source=None):
        self.values = values  # dict: sample-type name -> int64 value
        self.labels = labels  # dict: label key -> str | int
        self.stack = stack  # folded string "leaf;...;root"
        self.frames = frames if frames is not None else stack
        self.source = source

    def label(self, key):
        value = self.labels.get(key)
        return str(value) if value is not None else None

    @property
    def timestamp_ns(self):
        ts = self.labels.get("end_timestamp_ns")
        return int(ts) if ts is not None else None


def _build_samples(profile, source=None):
    """Resolve one parsed profile into a list of Sample objects."""
    strings = list(profile.string_table)

    types = [(strings[vt.type], strings[vt.unit]) for vt in profile.sample_type]
    if types != EXPECTED_TYPES:
        raise ValidationError(f"expected production sample types {EXPECTED_TYPES}, got {types}")
    type_names = [name for name, _ in types]

    locations = pprof_utils.location_frames(profile)

    samples = []
    for sample in profile.sample:
        if len(sample.value) != len(type_names):
            raise ValidationError("sample value vector width differs from production columns")
        values = {
            type_names[i]: sample.value[i]
            for i in range(len(type_names))
            if i < len(sample.value)
        }

        labels = {}
        for label in sample.label:
            key = strings[label.key] if label.key < len(strings) else None
            if key is None:
                continue
            if key == "hang id" and key in labels:
                raise ValidationError("duplicate hang id label")
            if label.str:
                labels[key] = (
                    strings[label.str] if label.str < len(strings) else ""
                )
            else:
                labels[key] = label.num

        frames = tuple(locations[loc] for loc in sample.location_id)
        stack = ";".join(name for _, _, lines in frames for name, _, _ in lines)
        samples.append(Sample(values, labels, stack, frames, source))

    return samples


def _load_all_samples(pprof_dir):
    """Parse every .pprof under pprof_dir and merge their samples.

    The profiler resets the profile after each export, so distinct files hold
    disjoint time slices; merging reconstructs the full run.
    """
    files = sorted(glob.glob(os.path.join(pprof_dir, "*.pprof")))
    if not files:
        raise ValidationError(f"no .pprof files found in {pprof_dir}")

    all_samples = []
    for path in files:
        profile = pprof_utils.parse_pprof(path)
        all_samples.extend(_build_samples(profile, path))
    return all_samples, files


def _describe(sample):
    return (
        f"ts={sample.timestamp_ns} values={sample.values} "
        f"labels={sample.labels} stack={sample.stack}"
    )


def hang_key(sample):
    """Keep protobuf num and str distinct: e.g. "1" is not a numeric ID."""
    hang_id = sample.labels.get("hang id")
    thread_id = sample.labels.get("thread id")
    if type(hang_id) is not int or hang_id <= 0 or type(thread_id) is not int or thread_id <= 0:
        raise ValidationError(f"expected positive numeric thread id and hang id: {_describe(sample)}")
    return thread_id, hang_id


def pair_events(events, allow_final_start=False):
    """Return completed pairs in detection order and the optional open episode."""
    groups = {}
    owners = {}
    open_ids = {}
    events = sorted(events, key=lambda e: e.timestamp_ns)
    for event in events:
        thread_id, hang_id = key = hang_key(event)
        if owners.setdefault(hang_id, thread_id) != thread_id:
            raise ValidationError(f"hang id {hang_id} used by multiple threads")
        if event.label("UIHang") == "true":
            if thread_id in open_ids:
                raise ValidationError(f"overlapping hangs on thread {thread_id}")
            open_ids[thread_id] = hang_id
        elif open_ids.pop(thread_id, None) != hang_id:
            raise ValidationError(f"recovery without matching open hang on thread {thread_id}")
        groups.setdefault(key, []).append(event)
    pairs = []
    active = None
    for key, group in groups.items():
        phases = [s.label("UIHang") for s in group]
        if allow_final_start and phases == ["true"] and group[0] is events[-1]:
            active = group[0]
            continue
        if phases != ["true", "false"]:
            raise ValidationError(f"invalid endpoints for {key}: {phases}")
        start, end = group
        if not start.frames or start.frames != end.frames:
            raise ValidationError(f"recovered stack differs from detected stack for {key}")
        for label in ("rum.view_id", "trace endpoint"):
            if start.label(label) != end.label(label):
                raise ValidationError(f"recovered {label} differs from detection for {key}")
        pairs.append((start, end))
    return pairs, active


def check_labeled_sample(sample, start, end, grace_ns):
    ts = sample.timestamp_ns
    if (ts is None or ts < start.timestamp_ns - grace_ns
            or (end and ts > end.timestamp_ns + grace_ns)):
        raise ValidationError(f"labeled sample outside its hang interval: {_describe(sample)}")
    if sample.values["wait-time"] or sample.values["ui-hang-time"]:
        raise ValidationError(f"labeled ordinary sample charges wait/hang time: {_describe(sample)}")


def validate(
    pprof_dir,
    kind,
    cycles,
    duration_ms,
    sampling_ms,
    walltime_threads_threshold,
    expected_views,
    report_json=None,
    require_middle=False,
):
    all_samples, files = _load_all_samples(pprof_dir)

    for sample in all_samples:
        marker = sample.label("UIHang")
        if marker is None:
            if sample.values["ui-hang-time"] != 0:
                raise ValidationError(f"ordinary sample has hang duration: {_describe(sample)}")
        elif marker in ("true", "false"):
            if sample.values["ui-hang-time"] <= 0:
                raise ValidationError(f"hang duration <= 0: {_describe(sample)}")
            if any(sample.values[name] != 0 for name in
                   ("cpu-time", "cpu-samples", "wall-time", "wait-time")):
                raise ValidationError(f"hang contributes to ordinary columns: {_describe(sample)}")
        else:
            raise ValidationError(f"unexpected UIHang marker: {_describe(sample)}")
        if marker is not None or "hang id" in sample.labels:
            hang_key(sample)
            if sample.label("thread_name") != UI_THREAD_NAME:
                raise ValidationError(f"hang label on unmonitored thread: {_describe(sample)}")

    ui_samples = [s for s in all_samples if s.label("thread_name") == UI_THREAD_NAME]
    if not ui_samples:
        raise ValidationError(
            f"no samples on thread '{UI_THREAD_NAME}' across {len(files)} file(s)"
        )

    thread_ids = {
        s.label("thread id")
        for s in all_samples
        if s.label("thread id") is not None
        and s.values.get("wall-time", 0) > 0
    }
    thread_count = len(thread_ids)
    if thread_count == 0:
        raise ValidationError("no thread_id labels found; cannot estimate sampling interval")

    iterations_per_thread = (
        thread_count + walltime_threads_threshold - 1
    ) // walltime_threads_threshold
    effective_sampling_ns = iterations_per_thread * sampling_ms * 1_000_000

    # -- UIHang event pairs ---------------------------------------------------
    events = sorted(
        (s for s in ui_samples if s.label("UIHang") in ("true", "false")),
        key=lambda s: (s.timestamp_ns if s.timestamp_ns is not None else 0),
    )
    for event in events:
        if event.timestamp_ns is None:
            raise ValidationError(f"UIHang sample missing end_timestamp_ns: {_describe(event)}")

    expected_frames = EXPECTED_FRAMES[kind]
    pairs, _ = pair_events(events)

    # The very first paint of the window can itself exceed the hang threshold on
    # a slow/Debug run, producing one extra "startup jank" pair whose detected
    # stack is a paint stack rather than the requested blocking call. Tolerate at
    # most one such non-matching pair; every other pair must match this kind.
    matching = []
    nonmatching = []
    for pair in pairs:
        detected, _ = pair
        if any(f in detected.stack for f in expected_frames):
            matching.append(pair)
        else:
            nonmatching.append(pair)

    if len(matching) != cycles:
        raise ValidationError(
            f"expected {cycles} detected hang(s) with a {kind} stack "
            f"(frames {expected_frames}), found {len(matching)}; "
            f"non-matching detected stacks: "
            f"{[p[0].stack.split(';')[:6] for p in nonmatching]}"
        )
    if len(nonmatching) > 1:
        raise ValidationError(
            f"too many non-{kind} hang pairs ({len(nonmatching)}); "
            f"expected at most one startup-jank pair"
        )

    if expected_views:
        observed_views = []
        observed_view_ids = []
        for detected, recovered in matching:
            detected_view = detected.label("trace endpoint")
            recovered_view = recovered.label("trace endpoint")
            detected_view_id = detected.label("rum.view_id")
            recovered_view_id = recovered.label("rum.view_id")

            if not detected_view_id or detected_view_id != recovered_view_id:
                raise ValidationError(
                    "hang pair does not have one consistent RUM view_id: "
                    f"{_describe(detected)} | {_describe(recovered)}"
                )
            if not detected_view or detected_view != recovered_view:
                raise ValidationError(
                    "hang pair does not have one consistent trace endpoint: "
                    f"{_describe(detected)} | {_describe(recovered)}"
                )

            observed_views.append(detected_view)
            observed_view_ids.append(detected_view_id)

        if observed_views != expected_views:
            raise ValidationError(
                f"expected hang views {expected_views}, found {observed_views}"
            )
        if len(set(observed_view_ids)) != len(expected_views):
            raise ValidationError(
                "expected a distinct rum.view_id for each profiling session, "
                f"found {observed_view_ids}"
            )

    pair_evidence = []
    for detected, recovered in matching:
        if not detected.timestamp_ns < recovered.timestamp_ns:
            raise ValidationError(
                "detected timestamp not before recovered timestamp: "
                f"{_describe(detected)} | {_describe(recovered)}"
            )
        for key in ("process_id", "thread id"):
            if not detected.label(key) or detected.label(key) != recovered.label(key):
                raise ValidationError(f"hang pair lost {key}: {_describe(detected)} | {_describe(recovered)}")
        recovery_ns = recovered.timestamp_ns - detected.timestamp_ns
        if recovered.values["ui-hang-time"] != recovery_ns:
            raise ValidationError("recovery duration must cover only the detected-to-recovered interval")
        total_ns = detected.values["ui-hang-time"] + recovered.values["ui-hang-time"]
        # Controlled completed hangs allow eight watchdog ticks for probe/scheduling slack.
        if abs(total_ns - duration_ms * 1_000_000) > 256_000_000:
            raise ValidationError(f"hang duration {total_ns}ns differs from requested {duration_ms}ms")
        pair_evidence.append({
            "hang_id": detected.labels["hang id"],
            "detected_timestamp_ns": detected.timestamp_ns,
            "recovered_timestamp_ns": recovered.timestamp_ns,
            "detected_duration_ns": detected.values["ui-hang-time"],
            "recovered_duration_ns": recovered.values["ui-hang-time"],
            "total_duration_ns": total_ns,
        })

    # -- No ordinary wait accounting during a detected hang -------------------
    # An ordinary wait sample's interval is [end_timestamp - wait-time, end_timestamp].
    # Allow two sampling periods of slack at each boundary to absorb cross-thread
    # timestamp ordering between the sampler and the hang watchdog.
    grace_ns = 2 * sampling_ms * 1_000_000

    by_id = {hang_key(start): (start, end) for start, end in pairs}
    for sample in ui_samples:
        if sample.label("UIHang") is not None or "hang id" not in sample.labels:
            continue
        pair = by_id.get(hang_key(sample))
        if pair is None:
            raise ValidationError(f"ordinary sample has unknown hang id: {_describe(sample)}")
        check_labeled_sample(sample, *pair, grace_ns)

    ordinary_waits = [
        s
        for s in ui_samples
        if s.label("UIHang") is None
        and s.values.get("wait-time", 0) > 0
        and s.timestamp_ns is not None
    ]
    if not ordinary_waits:
        raise ValidationError(
            "found no ordinary wait samples on UIApp_Main; the no-overlap check "
            "would be vacuous (expected pre/post-hang wait samples)"
        )

    for wait in ordinary_waits:
        wait_start = wait.timestamp_ns - wait.values["wait-time"]
        for detected, recovered in pairs:
            if wait.labels["thread id"] != detected.labels["thread id"]:
                continue
            protected_start = detected.timestamp_ns + grace_ns
            protected_end = recovered.timestamp_ns - grace_ns
            if wait_start < protected_end and wait.timestamp_ns > protected_start:
                raise ValidationError(
                    "ordinary wait sample overlaps a detected hang interval "
                    f"[{protected_start}, {protected_end}]: {_describe(wait)}"
                )

    # -- Wall-time coverage during hangs --------------------------------------
    # Samples are attributed to their end timestamp. The samples crossing the
    # hang boundaries may therefore end just outside the interval. Allow one
    # effective per-thread sampling interval at each boundary, accounting for
    # round-robin sampling when the thread count exceeds the per-iteration limit.
    for evidence, (detected, recovered) in zip(pair_evidence, matching):
        hang_duration_ns = recovered.timestamp_ns - detected.timestamp_ns
        if any(s.labels.get("thread id") == detected.labels["thread id"]
               and s.label("UIHang") is None and s.timestamp_ns is not None
               and detected.timestamp_ns + grace_ns < s.timestamp_ns < recovered.timestamp_ns - grace_ns
               and s.labels.get("hang id") != detected.labels["hang id"] for s in ui_samples):
            raise ValidationError("ordinary sample inside detected hang lacks its hang id")
        boundary_allowance_ns = min(
            hang_duration_ns, 2 * effective_sampling_ns
        )
        expected_walltime_ns = hang_duration_ns - boundary_allowance_ns
        walltime_ns = sum(
            s.values.get("wall-time", 0)
            for s in ui_samples
            if s.label("UIHang") is None
            and s.labels.get("hang id") == detected.labels["hang id"]
            and s.timestamp_ns is not None
            and detected.timestamp_ns < s.timestamp_ns < recovered.timestamp_ns
        )
        evidence["ordinary_wall_ns"] = walltime_ns
        if require_middle:
            middle = {s.source for s in ui_samples
                      if s.labels.get("hang id") == detected.labels["hang id"]
                      and s.values["wall-time"] > 0
                      and detected.timestamp_ns < s.timestamp_ns < recovered.timestamp_ns
                      and detected.source < s.source < recovered.source}
            if not middle:
                raise ValidationError("no intermediate profile with labeled ordinary samples")
        minimum_walltime_ns = 0.90 * expected_walltime_ns
        if walltime_ns < minimum_walltime_ns:
            raise ValidationError(
                "insufficient ordinary wall-time coverage during hang: "
                f"observed={walltime_ns}ns minimum={minimum_walltime_ns:.0f}ns "
                f"hang={hang_duration_ns}ns effective_sampling="
                f"{effective_sampling_ns}ns thread_count={thread_count} "
                f"threshold={walltime_threads_threshold}"
            )

    # -- CPU attribution during CPU hangs -------------------------------------
    for evidence, (detected, recovered) in zip(pair_evidence, matching):
        cpu_ns = sum(
            s.values.get("cpu-time", 0)
            for s in ui_samples
            if s.labels.get("hang id") == detected.labels["hang id"]
            and s.timestamp_ns is not None
            and detected.timestamp_ns <= s.timestamp_ns <= recovered.timestamp_ns
        )
        evidence["ordinary_cpu_ns"] = cpu_ns
        if kind == "cpu" and cpu_ns <= 0:
            raise ValidationError(
                "no cpu-time attributed during CPU hang interval "
                f"[{detected.timestamp_ns}, {recovered.timestamp_ns}]"
            )

    if report_json:
        with open(report_json, "w", encoding="utf-8") as output:
            json.dump({"kind": kind, "files": files, "types": EXPECTED_TYPES,
                       "pairs": pair_evidence, "ordinary_waits": len(ordinary_waits),
                       "ordinary_wait_overlap_count": 0,
                       "samples": [{"values": s.values, "labels": s.labels, "stack": s.stack}
                                   for s in all_samples]}, output, indent=2)
    print(f"Evidence: {pair_evidence}")
    print(
        f"OK: kind={kind} files={len(files)} matching_pairs={len(matching)} "
        f"(expected {cycles}) startup_pairs={len(nonmatching)} "
        f"ordinary_waits={len(ordinary_waits)}"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pprof-dir", required=True)
    parser.add_argument("--require-middle", action="store_true")
    parser.add_argument("--report-json", help="Retain decoded samples and per-pair isolation/CPU/wall evidence")
    parser.add_argument("--kind", required=True, choices=("sleep", "wait", "cpu"))
    parser.add_argument("--cycles", required=True, type=int)
    parser.add_argument("--duration-ms", required=True, type=int)
    parser.add_argument("--sampling-ms", required=True, type=int)
    parser.add_argument("--walltime-threads-threshold", required=True, type=int)
    parser.add_argument(
        "--expected-view",
        action="append",
        default=[],
        help="Expected trace endpoint for one hang pair; repeat in session order",
    )
    args = parser.parse_args()

    try:
        validate(
            args.pprof_dir,
            args.kind,
            args.cycles,
            args.duration_ms,
            args.sampling_ms,
            args.walltime_threads_threshold,
            args.expected_view,
            args.report_json,
            args.require_middle,
        )
    except ValidationError as err:
        print(f"FAILED: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
