# Unless explicitly stated otherwise all files in this repository are licensed under
# the Apache 2 License. This product includes software developed at Datadog
# (https://www.datadoghq.com/). Copyright 2025 Datadog, Inc.
"""Regression guards for production schema and cross-profile isolation checks."""

from types import SimpleNamespace
import unittest
from unittest.mock import patch

from validate_ui_hangs import (EXPECTED_TYPES, Sample, ValidationError, _build_samples,
                               check_labeled_sample, validate)
from validate_restart_soak import validate_session


class ValidateUiHangsTest(unittest.TestCase):
    def profile(self):
        strings = [""]
        types = []
        for name, unit in EXPECTED_TYPES:
            strings.extend((name, unit))
            types.append(SimpleNamespace(type=len(strings) - 2, unit=len(strings) - 1))
        return SimpleNamespace(string_table=strings, sample_type=types, mapping=[], function=[], location=[],
                               sample=[SimpleNamespace(value=[0] * 5, label=[], location_id=[])])

    def test_production_schema_accepts_five_columns(self):
        self.assertEqual(_build_samples(self.profile())[0].values["ui-hang-time"], 0)

    def test_obsolete_label_rejected_even_on_ordinary_samples(self):
        for key in ("rum.view_id", "trace endpoint"):
            with self.subTest(key=key):
                profile = self.profile()
                profile.sample[0].label.append(
                    SimpleNamespace(key=len(profile.string_table), str=0, num=0)
                )
                profile.string_table.append(key)
                with self.assertRaisesRegex(ValidationError, "obsolete view label"):
                    _build_samples(profile)

    def test_legacy_schema_rejected(self):
        profile = self.profile()
        profile.sample_type.pop()
        with self.assertRaises(ValidationError):
            _build_samples(profile)

    def test_wrong_unit_rejected(self):
        profile = self.profile()
        profile.string_table[-1] = "count"
        with self.assertRaises(ValidationError):
            _build_samples(profile)

    def test_truncated_vector_rejected(self):
        profile = self.profile()
        profile.sample[0].value.pop()
        with self.assertRaises(ValidationError):
            _build_samples(profile)

    def reject(self, values, labels, message):
        sample = Sample(dict(zip((name for name, _ in EXPECTED_TYPES), values)), labels, "Sleep")
        with patch("validate_ui_hangs._load_all_samples", return_value=([sample], ["fixture.pprof"])):
            with self.assertRaisesRegex(ValidationError, message):
                validate("unused", "sleep", 1, 1500, 5, 64)

    def test_ordinary_hang_value_rejected(self):
        self.reject([0, 0, 10, 10, 1], {}, "ordinary sample has hang duration")

    def test_hang_cross_profile_values_rejected(self):
        for column in range(4):
            with self.subTest(column=column):
                values = [0, 0, 0, 0, 32]
                values[column] = 1
                self.reject(values, {"UIHang": "true"}, "hang contributes to ordinary columns")

    def test_zero_hang_duration_rejected(self):
        self.reject([0] * 5, {"UIHang": "false"}, "hang duration <= 0")

    def test_unknown_phase_rejected(self):
        self.reject([0, 0, 0, 0, 32], {"UIHang": "detected"}, "unexpected UIHang marker")

    def episode(self, tid=1, hang_id=7, wait_ns=400_000_000, cpu_ns=0, stack="Sleep"):
        def sample(ts, values, phase=None, labeled=True, source="2"):
            labels = {"thread_name": "UIApp_Main", "thread id": tid, "process_id": "42",
                      "end_timestamp_ns": ts * 1_000_000}
            if labeled:
                labels["hang id"] = hang_id
            if phase:
                labels["UIHang"] = phase
            return Sample(dict(zip((k for k, _ in EXPECTED_TYPES), values)), labels,
                          stack, ((1, 0x1234),), source)
        samples = [
            sample(20, [0, 0, 10, 10, 0], labeled=False, source="1"),
            sample(100, [0, 0, 0, 0, 32_000_000], "true", source="1"),
            sample(300, [0, 0, 400_000_000, wait_ns, 0]),
            sample(500, [0, 0, 0, 0, 400_000_000], "false", source="3"),
        ]
        if cpu_ns > 0:
            samples.insert(3, sample(310, [cpu_ns, 1, 0, 0, 0]))
        return samples

    def run_episodes(self, samples, cycles=1, middle=False, kind="sleep"):
        with patch("validate_ui_hangs._load_all_samples", return_value=(samples, ["1", "2", "3"])):
            validate("unused", kind, cycles, 432, 5, 64, require_middle=middle)

    def lifecycle(self, second_id=8, second_source="2", first_recovery="1"):
        first = self.episode()
        second = self.episode(hang_id=second_id)
        for sample in first:
            sample.source = "1"
        first[-1].source = first_recovery
        for sample in second:
            sample.source = second_source
            sample.labels["end_timestamp_ns"] += 1_000_000_000
        with patch("validate_ui_hangs._load_all_samples", return_value=(first + second, ["1", "2"])):
            validate("unused", "sleep", 2, 432, 5, 64, lifecycle=True)

    def test_lifecycle_requires_one_complete_pair_per_run(self):
        self.lifecycle()
        with self.assertRaisesRegex(ValidationError, "one complete hang pair"):
            self.lifecycle(second_source="1")
        with self.assertRaisesRegex(ValidationError, "one complete hang pair"):
            self.lifecycle(first_recovery="2")

    def test_lifecycle_rejects_decreasing_ids(self):
        with self.assertRaisesRegex(ValidationError, "must increase"):
            self.lifecycle(second_id=6)

    def test_overlapping_pairs_across_profiles(self):
        self.run_episodes(self.episode() + self.episode(2, 8), 2, middle=True)

    def test_same_thread_cannot_start_a_second_hang_before_recovery(self):
        with self.assertRaisesRegex(ValidationError, "overlapping hangs on thread 1"):
            self.run_episodes(self.episode() + self.episode(1, 8), 2)

    def test_hang_id_must_be_positive_numeric(self):
        for value in (0, -1, "7"):
            with self.subTest(value=value), self.assertRaisesRegex(ValidationError, "positive numeric"):
                self.run_episodes(self.episode(hang_id=value))

    def test_hang_id_cannot_be_shared_by_threads(self):
        with self.assertRaisesRegex(ValidationError, "multiple threads"):
            self.run_episodes(self.episode() + self.episode(2), 2)

    def test_identical_folded_names_do_not_hide_different_addresses(self):
        samples = self.episode()
        samples[-1].frames = ((1, 0x4567),)
        with self.assertRaisesRegex(ValidationError, "stack differs"):
            self.run_episodes(samples)

    def test_labeled_sample_outside_own_interval(self):
        samples = self.episode()
        samples[2].labels["end_timestamp_ns"] = 700_000_000
        with self.assertRaisesRegex(ValidationError, "outside its hang interval"):
            self.run_episodes(samples)

    def test_unlabeled_sample_cannot_contribute_coverage(self):
        samples = self.episode()
        del samples[2].labels["hang id"]
        with self.assertRaisesRegex(ValidationError, "lacks its hang id"):
            self.run_episodes(samples)

    def test_middle_requires_a_distinct_profile(self):
        samples = self.episode()
        samples[2].source = samples[1].source
        with self.assertRaisesRegex(ValidationError, "no intermediate profile"):
            self.run_episodes(samples, middle=True)

    def test_soak_accepts_open_hang_but_rejects_id_reuse_on_restart(self):
        samples = self.episode()[:-1]
        previous = set()
        row = {"session": 1, "block_ns": 10_000_000}
        with patch("validate_restart_soak._load_all_samples", return_value=(samples, ["fixture"])):
            self.assertFalse(validate_session("unused", row, previous))
            with self.assertRaisesRegex(ValidationError, "advance across restart"):
                validate_session("unused", row, previous)

    def test_labeled_wait_required_for_sleep_and_wait_but_not_cpu(self):
        for kind, stack in (("sleep", "Sleep"), ("wait", "WaitForSingleObject")):
            with self.subTest(kind=kind), self.assertRaisesRegex(ValidationError, "no labeled wait-time"):
                self.run_episodes(self.episode(wait_ns=0, stack=stack), kind=kind)
        self.run_episodes(
            self.episode(wait_ns=0, cpu_ns=100_000_000, stack="BusySpin"), kind="cpu"
        )

    def test_report_counts_overlapping_waits_separately_from_labeled_waits(self):
        samples = self.episode()
        # Recovery is at 500 ms; the protected interval ends at 490 ms.
        for tid, duration_ms in ((1, 30), (1, 20), (2, 30)):
            wait = self.episode(tid=tid)[0]
            wait.labels["end_timestamp_ns"] = 510_000_000
            wait.values["wall-time"] = wait.values["wait-time"] = duration_ms * 1_000_000
            samples.append(wait)
        with patch("validate_ui_hangs._load_all_samples", return_value=(samples, ["fixture"])), \
                patch("builtins.open"), patch("validate_ui_hangs.json.dump") as dump:
            validate("unused", "sleep", 1, 432, 5, 64, report_json="validation.json")
        report = dump.call_args.args[0]
        self.assertEqual(report["ordinary_wait_overlap_count"], 2)
        self.assertEqual(report["labeled_waits"], 1)
        self.assertEqual(report["pairs"][0]["ordinary_wait_ns"], 400_000_000)

    def test_labeled_non_wall_wait_charge_rejected(self):
        samples = self.episode()
        samples[2].values["wall-time"] = 0
        with self.assertRaisesRegex(ValidationError, "non-wall sample charges wait time"):
            self.run_episodes(samples)

    def test_negative_labeled_wall_wait_cannot_reduce_a_positive_total(self):
        samples = self.episode()
        bad = self.episode(wait_ns=-1)[2]
        with self.assertRaisesRegex(ValidationError, "negative wait-time"):
            self.run_episodes(samples + [bad])
        with self.assertRaisesRegex(ValidationError, "negative wait-time"):
            check_labeled_sample(bad, samples[1], samples[-1], 0)

    def test_invalid_unlabeled_waits_rejected_on_every_thread(self):
        cases = (
            (10, -1, "negative wait-time"),
            (0, 1, "non-wall sample charges wait time"),
            (-1, 1, "non-wall sample charges wait time"),
        )
        for tid, name in ((1, "UIApp_Main"), (2, "worker")):
            for wall, wait, error in cases:
                with self.subTest(thread=name, wall=wall, wait=wait):
                    bad = self.episode(tid=tid)[0]
                    bad.labels["thread_name"] = name
                    bad.values.update({"wall-time": wall, "wait-time": wait})
                    with self.assertRaisesRegex(ValidationError, error):
                        self.run_episodes(self.episode() + [bad])
                    with patch("validate_restart_soak._load_all_samples",
                               return_value=([bad], ["fixture"])):
                        with self.assertRaisesRegex(ValidationError, error):
                            validate_session("unused", {"session": 1}, set())

    def test_soak_rejects_negative_wall_wait_with_or_without_start(self):
        samples = self.episode(wait_ns=-1)[:-1]
        row = {"session": 1, "block_ns": 10_000_000}
        for profile in (samples, [samples[2]]):
            with self.subTest(has_start=len(profile) > 1):
                with patch("validate_restart_soak._load_all_samples",
                           return_value=(profile, ["fixture"])):
                    with self.assertRaisesRegex(ValidationError, "negative wait-time"):
                        validate_session("unused", row, set())

    def test_soak_missing_start_accepts_labeled_wait_but_rejects_non_wall_wait_and_hang_time(self):
        samples = [self.episode()[0], self.episode()[2]]
        row = {"session": 1, "block_ns": 10_000_000}
        with patch("validate_restart_soak._load_all_samples", return_value=(samples, ["fixture"])):
            self.assertTrue(validate_session("unused", row, set()))

        bad_non_wall = [self.episode()[0], self.episode()[2]]
        bad_non_wall[1].values["wall-time"] = 0
        with patch("validate_restart_soak._load_all_samples", return_value=(bad_non_wall, ["fixture"])):
            with self.assertRaisesRegex(ValidationError, "unknown hang id"):
                validate_session("unused", row, set())

        bad_hang_time = [self.episode()[0], self.episode()[2]]
        bad_hang_time[1].values["ui-hang-time"] = 1
        with patch("validate_restart_soak._load_all_samples", return_value=(bad_hang_time, ["fixture"])):
            with self.assertRaisesRegex(ValidationError, "unknown hang id"):
                validate_session("unused", row, set())


if __name__ == "__main__":
    unittest.main()
