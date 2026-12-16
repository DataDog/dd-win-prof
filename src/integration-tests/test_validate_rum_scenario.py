"""Exercise both scenario scripts' shared assertions without running an uploader."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


S1 = "11111111-2222-3333-4444-555555555555"
S2 = "99999999-2222-3333-4444-555555555555"
ORDINARY = {"labels": {"thread id": 42}}


@unittest.skipUnless(os.name == "nt", "Requires Windows PowerShell and PowerShell 7")
class RumScenarioValidationTests(unittest.TestCase):
    def check_output(self, samples, ids=(S1, S2, S1, S2), starts=(10, 20, 30, 40), error=None):
        records = [
            {"sessionId": sid, "startClocks": {"timeStamp": start}, "duration": 10}
            for sid, start in zip(ids, starts)
        ]
        with tempfile.TemporaryDirectory() as directory:
            # Split the first iteration across two exports with the same timestamp.
            for index, entries, decoded in [(1, records[1:], samples), (0, records[:1], [])]:
                stem = f"profile_20261215T120000Z_000_{index:010}"
                (Path(directory) / f"{stem}.rum-views.json").write_text(
                    json.dumps({"views": [], "sessions": entries}), encoding="utf-8"
                )
                (Path(directory) / f"{stem}.zstd.pprof").write_text(
                    json.dumps(decoded, indent=2), encoding="utf-8"
                )

            # Substitute only the decoder; its real stdout is multiline JSON.
            command = """
                $ErrorActionPreference = 'Stop'
                . ./rum_test_helpers.ps1
                function Invoke-PprofLabels { Get-Content -LiteralPath $args[2] }
                Assert-RumScenarioOutput $env:FIXTURE_DIR unused $env:S1 2
                exit $script:failed
            """
            for shell in ("powershell.exe", "pwsh.exe"):
                with self.subTest(shell=shell):
                    result = subprocess.run(
                        [shell, "-NoProfile", "-NonInteractive", "-Command", command],
                        cwd=Path(__file__).parent, env=dict(os.environ, FIXTURE_DIR=directory, S1=S1),
                        capture_output=True, text=True, timeout=60,
                    )
                    if error:
                        self.assertGreater(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn("FAIL: " + error, result.stdout)
                    else:
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn("Parsed samples from pprof files (2 total)", result.stdout)

    def test_empty_profile_then_multiple_samples(self):
        self.check_output([ORDINARY, ORDINARY])

    def test_all_profiles_empty(self):
        self.check_output([], error="Parsed samples from pprof files")

    def test_obsolete_label_on_second_sample(self):
        for key in ("rum.view_id", "trace endpoint"):
            with self.subTest(key=key):
                self.check_output([ORDINARY, {"labels": {key: ""}}], error="No samples carry obsolete")

    def test_balanced_counts_in_wrong_order(self):
        self.check_output([ORDINARY], ids=(S1, S1, S2, S2), error="Record 2 expects session")

    def test_overlap_across_exports(self):
        self.check_output([ORDINARY], starts=(10, 19, 30, 40), error="Record 2 starts at or after")
