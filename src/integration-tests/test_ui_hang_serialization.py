"""Wire isolation across ordinary provider exports and reset boundaries."""

import os
import unittest

from pprof_utils import extract_labels, location_frames
from test_profile_serialization import exported_profiles, type_pairs

ID_BASE = 2**53

@unittest.skipUnless(os.name == "nt", "Native serialization runs on Windows")
class UiHangSerializationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.profiles = exported_profiles(
            "ProfilingDataCallbackTests.SamplesWithLabelsSurviveStringClearBoundary:"
            "UiHangProfileTest.CallbackKeepsWaitAndHangCustomSlotsAcrossTwoFlushes:"
            "UiHangProfileTest.HttpKeepsWaitAndHangCustomSlotsAcrossTwoFlushes:"
            "UiHangProfileTest.PartialEndpointsAcrossFlushesDoNotInventDurations:"
            "UiHangProfileTest.FourFlushesHaveOnlyOrdinarySamplesInTheMiddle:"
            "UiHangProfileTest.OverlappingThreadsKeepIndependentLabels:"
            "ProfileExporterExportTests.SameMillisecondDebugExportsKeepDistinctProfilesAndCompanions"
        )

    def samples(self, name):
        profile = self.profiles[name]
        self.assertEqual(
            type_pairs(profile),
            [
                ("cpu-time", "nanoseconds"),
                ("cpu-samples", "count"),
                ("wall-time", "nanoseconds"),
                ("wait-time", "nanoseconds"),
                ("ui-hang-time", "nanoseconds"),
            ],
        )
        self.assertEqual(profile.period, 0)
        strings = profile.string_table
        self.assertEqual(
            (strings[profile.period_type.type], strings[profile.period_type.unit]),
            ("", ""),
        )
        labels = [entry["labels"] for entry in extract_labels(profile)]
        for entry in labels:
            self.assertNotIn("rum.view_id", entry)
            self.assertNotIn("trace endpoint", entry)
        identities = {(entry["process_id"], entry["thread id"]) for entry in labels}
        self.assertEqual(len(identities), 1)
        self.assertTrue(
            all(entry["process_id"] and entry["thread id"] > 0 for entry in labels)
        )
        self.assertTrue(
            all(entry["thread_name"] == "HangFixture_Main" for entry in labels)
        )
        return list(zip(profile.sample, labels))

    def check_sample(self, sample, labels, values, cycle, phase=None):
        self.assertEqual(list(sample.value), values)
        self.assertEqual(labels.get("UIHang"), phase)
        timestamp = 1_700_000_000_000_000_000 + cycle
        if phase is not None:
            self.assertIs(type(labels["hang id"]), int)
            self.assertEqual(labels["hang id"], ID_BASE + cycle)
            timestamp += 100_000_000
            if phase == "false":
                timestamp += 1_410_000_000 * cycle
        else:
            self.assertNotIn("hang id", labels)
        self.assertEqual(labels["end_timestamp_ns"], timestamp)

    def check_cycles(self, mode):
        for cycle in (1, 2):
            samples = self.samples(f"{mode}-{cycle}")
            self.assertEqual(len(samples), 4)
            ordinary = [
                (sample, labels) for sample, labels in samples if "UIHang" not in labels
            ]
            self.assertEqual(len(ordinary), 2)
            self.assertCountEqual(
                [list(sample.value) for sample, _ in ordinary],
                [
                    [1_000_000 * cycle, 1, 0, 0, 0],
                    [0, 0, 2_000_000 * cycle, 3_000_000 * cycle, 0],
                ],
            )
            for sample, labels in ordinary:
                values = (
                    [1_000_000 * cycle, 1, 0, 0, 0]
                    if sample.value[0]
                    else [0, 0, 2_000_000 * cycle, 3_000_000 * cycle, 0]
                )
                self.check_sample(sample, labels, values, cycle)
            for phase, duration in (("true", 32_000_000), ("false", 1_410_000_000)):
                matches = [
                    (sample, labels)
                    for sample, labels in samples
                    if labels.get("UIHang") == phase
                ]
                self.assertEqual(len(matches), 1)
                self.check_sample(
                    *matches[0], [0, 0, 0, 0, duration * cycle], cycle, phase
                )

    def test_callback_values_survive_two_flushes(self):
        self.check_cycles("hang")

    def test_callback_labels_survive_string_clear_after_tenth_export(self):
        # The fixture records the actual process and thread IDs in each filename.
        names = [name for name in self.profiles if name.startswith("reset-")]
        self.assertEqual(len(names), 11)
        _, pid, tid, _ = names[0].split("-")
        for cycle in range(1, 12):
            with self.subTest(cycle=cycle):
                profile = self.profiles[f"reset-{pid}-{tid}-{cycle}"]
                self.assertEqual(len(profile.sample), 1)
                labels = extract_labels(profile)[0]["labels"]
                self.assertEqual(labels["process_id"], pid)
                self.assertEqual(labels["thread id"], int(tid))
                self.assertEqual(labels["thread_name"], "ResetFixture")
                self.assertEqual(labels["UIHang"], "true" if cycle % 2 == 0 else "false")
                self.assertIs(type(labels["hang id"]), int)
                self.assertEqual(labels["hang id"], cycle)
                self.assertNotIn("rum.view_id", labels)
                self.assertNotIn("trace endpoint", labels)

    def test_http_values_survive_two_flushes(self):
        if "http-1" not in self.profiles:
            self.skipTest("Standalone HTTP exporter is disabled")
        self.check_cycles("http")

    def test_same_millisecond_disk_exports_decode_independently(self):
        for i in range(1, 5):
            profile = self.profiles[f"disk-{i}"]
            self.assertEqual(len(profile.sample), 1)
            self.assertEqual(extract_labels(profile)[0]["labels"]["hang id"], i)

    def test_hang_spans_two_and_four_profiles(self):
        modes = ("callback", "http") if "http-1" in self.profiles else ("callback",)
        for mode in modes:
            for count in (2, 4):
                with self.subTest(mode=mode, count=count):
                    endpoints = []
                    total = 0
                    for i in range(1, count + 1):
                        name = f"{mode}-span-{count}-{i}"
                        locations = location_frames(self.profiles[name])
                        ordinary = []
                        phases = []
                        for sample, labels in self.samples(name):
                            self.assertEqual(labels["hang id"], ID_BASE + 1)
                            total += sample.value[4]
                            if "UIHang" not in labels:
                                self.assertEqual(labels["end_timestamp_ns"], 1_700_000_000_105_000_000 + i)
                                ordinary.append(list(sample.value))
                                continue
                            phase = labels["UIHang"]
                            phases.append(phase)
                            frames = [locations[loc] for loc in sample.location_id]
                            self.assertEqual(len(frames), 2)
                            endpoints.append((labels["thread id"], frames))
                            duration = 32_000_000 if phase == "true" else 1_410_000_000
                            self.check_sample(sample, labels, [0, 0, 0, 0, duration], 1, phase)
                        self.assertEqual(phases, ["true"] if i == 1 else ["false"] if i == count else [])
                        self.assertCountEqual(ordinary, [[1_000_000*i, 1, 0, 0, 0],
                                                         [0, 0, 2_000_000*i, 0, 0]])
                    self.assertEqual(endpoints[0], endpoints[1])
                    self.assertEqual(total, 1_442_000_000)

    def test_overlapping_threads_and_unaffected_control(self):
        profile = self.profiles["overlap"]
        kinds = {101: [], 102: [], 103: []}
        for sample, entry in zip(profile.sample, extract_labels(profile)):
            labels = entry["labels"]
            self.assertNotIn("rum.view_id", labels)
            self.assertNotIn("trace endpoint", labels)
            tid = labels["thread id"]
            if tid == 103:
                self.assertNotIn("hang id", labels)
                self.assertNotIn("UIHang", labels)
            else:
                self.assertEqual(labels["hang id"], ID_BASE + tid - 100)
            if "UIHang" in labels:
                kinds[tid].append(labels["UIHang"])
            else:
                self.assertEqual(sample.value[4], 0)
                kinds[tid].append("cpu" if sample.value[0] else "wall")
        for tid, observed in kinds.items():
            endpoints = [] if tid == 103 else ["true", "false"]
            self.assertCountEqual(observed, ["cpu", "wall"] + endpoints)
