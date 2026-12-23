"""Self-tests for recovery_seeds.py, with a small Python program in place of the test executable."""

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))

import recovery_seeds  # noqa: E402

# Prints what the recovery model prints. Seed 7 breaks an invariant, 12 crashes, 23 hangs.
FAKE = """
import os, sys, time
assert sys.argv[1:] == ["--test-case=recovery_model*"]
a, b = map(int, os.environ["MPT_RECOVERY_MODEL_SEEDS"].split("-"))
failed = 0
for seed in range(a, b):
    if seed == 7:
        failed += 1
        print(f"recovery model FAILED seed {seed} (lan, 2 peers): stuck\\n  host state 1\\n  peer 0 state 2")
    if seed == 12:
        os._exit(3)
    if seed == 23:
        time.sleep(60)
print(f"recovery model: {b - a} seeds, {failed} failed")
sys.exit(1 if failed else 0)
"""


class RecoverySeedsTest(unittest.TestCase):
    def run_fake(self, source, seeds, chunk=5, timeout=20):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "fake.py"
            path.write_text(source, encoding="utf-8")
            return recovery_seeds.run([sys.executable, str(path)], seeds, chunk, 2, timeout)

    def test_passing_seeds(self):
        self.assertEqual(self.run_fake(FAKE, range(0, 7)), {})

    def test_a_failing_seed_is_named_with_its_state(self):
        failures = self.run_fake(FAKE, range(0, 12))
        self.assertEqual(list(failures), [7])
        self.assertTrue(failures[7].endswith("stuck\n  host state 1\n  peer 0 state 2"))

    def test_a_crash_is_narrowed_to_its_seed(self):
        failures = self.run_fake(FAKE, range(5, 15))
        self.assertEqual(list(failures), [7, 12])
        self.assertIn("exit code 3", failures[12])

    def test_a_hang_is_narrowed_to_its_seed(self):
        failures = self.run_fake(FAKE, range(22, 24), timeout=3)
        self.assertEqual(list(failures), [23])
        self.assertIn("no result after 3 s", failures[23])

    def test_a_run_without_seeds_fails(self):
        # A renamed test case (doctest exits 0), and a program that ignores the variable.
        for source in ["print('0 test cases')", "print('recovery model: 21 seeds, 0 failed')"]:
            with self.subTest(source=source):
                self.assertEqual(list(self.run_fake(source, range(0, 2))), [0, 1])

    def test_the_repeat_command_and_exit_code(self):
        commands = recovery_seeds.repeat_commands("build/x/tests", 44)
        self.assertIn('MPT_RECOVERY_MODEL_SEEDS=44-45 "build/x/tests" "--test-case=recovery_model*"', commands)
        old = recovery_seeds.run
        self.addCleanup(setattr, recovery_seeds, "run", old)
        for failures, code in [({}, 0), ({44: "seed 44: stuck"}, 1)]:
            recovery_seeds.run = lambda *_: failures
            with contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(recovery_seeds.main(["--exe", os.path.abspath(__file__), "--seeds", "0-50"]), code)
            self.assertEqual("44-45" in out.getvalue(), code == 1)

    def test_bad_ranges_are_refused(self):
        for text in ["5", "5-5", "6-5", "a-b", "-1-5", ""]:
            with self.subTest(text=text), self.assertRaises(Exception):
                recovery_seeds.parse_range(text)


if __name__ == "__main__":
    unittest.main()
