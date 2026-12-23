"""Self-tests for the .mptr validator (P1-20e2). Every replay is generated at test time from
tests/golden/replay_v0_synthetic.mptr.hex (hex text, never a committed .mptr)."""

import contextlib
import hashlib
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))

import mptr  # noqa: E402
from check_repo import HEAD_BYTES, check_file, main, scan_commits, scan_staged, scan_tree  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[2]
GOLDEN = mptr.from_hex_text((REPO_ROOT / "tests/golden/replay_v0_synthetic.mptr.hex").read_text(encoding="utf-8"))
FIXTURE = mptr.strip_embedded_media(GOLDEN)  # valid as a committed fixture

# Offsets in GOLDEN, as in tests/unit/test_replay.cpp ("corrupt fields fail with a reason").
AFTER_MEDIA = 89 + 12
CHECKPOINTS_AT = AFTER_MEDIA + 16 + 5 * mptr.RUN_BYTES


def patched(data, at, value, n):
    b = bytearray(data)
    b[at:at + n] = value.to_bytes(n, "little")
    return bytes(b)


def encode(frame_count, interval, runs, checkpoint_frames):
    """A replay with FIXTURE's header and the given body. runs: [(length, 128 pad bytes)]."""
    body = struct.pack("<QI", frame_count, interval)
    for length, pads in runs:
        body += struct.pack("<I", length) + pads
    body += struct.pack("<I", len(checkpoint_frames))
    for f in checkpoint_frames:
        body += struct.pack("<QQQ", f, f * 3, f * 7)
    return FIXTURE[:mptr.OFFSET_RUNS_NO_MEDIA - 12] + body


def pads(seed):
    """128 synthetic pad bytes: pad 0 connected, its buttons set from `seed`."""
    one = struct.pack("<I", seed) + bytes(8) + bytes([0, 0, 1, 0]) + bytes(16)
    return one + bytes(3 * mptr.PAD_BYTES)


RULESET_AT = 89 + 4  # with no embedded media, as in FIXTURE
FULL_RULESET = (
    b'{"board":"mp4.board.synthetic","bonus_stars":false,"format":"mpt.resolved_ruleset",'
    b'"minigame_pool":["mp4.minigame.alpha","mp4.minigame.beta_2"],"minigame_time_limit_frames":3600,'
    b'"seed":"0123456789abcdef","star_cost":30,"starting_coins":10,"starting_stars_per_seat":[0,1,2,3],"title":"mp4",'
    b'"title_options":{"mp4.option.alpha":-5,"mp4.option.beta":"slow","mp4.option.gamma":true},'
    b'"turn_count":20,"version":1}')
MINIMAL_RULESET = b'{"format":"mpt.resolved_ruleset","seed":"0000000000000000","title":"mp4","version":1}'


def v1(ruleset, digest=None):
    """FIXTURE as format v1 with `ruleset` in the header."""
    slot = struct.pack("<I", len(ruleset)) + ruleset + (digest or hashlib.sha256(ruleset).digest())
    return patched(FIXTURE, 4, 1, 4)[:RULESET_AT - 4] + slot + FIXTURE[RULESET_AT:]


def minimal_with(before, after=b""):
    """MINIMAL_RULESET with extra fields before "seed" and before "version"."""
    out = MINIMAL_RULESET.replace(b'"seed"', before + b'"seed"')
    return out.replace(b'"version"', after + b'"version"')


def big_pool(count):
    ids = b",".join(b'"mp4.minigame.synthetic_%05d"' % i for i in range(count))
    return minimal_with(b'"minigame_pool":[' + ids + b"],")


def edited(old, new):
    assert FULL_RULESET.count(old) == 1, old
    return FULL_RULESET.replace(old, new)


GOOD_RULESETS = [
    FULL_RULESET, MINIMAL_RULESET, big_pool(1000),
    edited(b'"star_cost":30', b'"star_cost":0'),
    edited(b'"star_cost":30', b'"star_cost":9999999'),
    edited(b'-5', b'-999999999999999999'),
    edited(b'"slow"', b'"' + b"x" * 64 + b'"'),
    edited(b'mp4.board.synthetic', b'mp4.board.' + b"b" * 118),  # 128 characters
]

# (ruleset bytes, part of the reason). The digest always matches.
BAD_RULESETS = [
    (FULL_RULESET + b" ", "canonical form"),
    (FULL_RULESET + b"\n", "canonical form"),
    (b" " + FULL_RULESET, "canonical form"),
    (FULL_RULESET[:-1], "canonical form"),
    (b"{}", "canonical form"),
    (edited(b'"star_cost":30,', b'"star_cost": 30,'), "canonical form"),
    (edited(b'"star_cost":30,', b'"star_cost":030,'), "canonical form"),
    (edited(b'"star_cost":30,', b'"star_cost":30.0,'), "canonical form"),
    (edited(b'"star_cost":30,', b'"star_cost":30,"star_cost":30,'), "canonical form"),
    (edited(b'"star_cost":30,', b'"star_cots":30,'), "canonical form"),
    (edited(b'"star_cost":30,"starting_coins":10', b'"starting_coins":10,"star_cost":30'), "canonical form"),
    (edited(b'-5', b'-0'), "canonical form"),
    (edited(b'-5', b'1' + b'0' * 18), "canonical form"),
    (edited(b'"slow"', b'"Slow"'), "canonical form"),
    (edited(b'"slow"', b'"' + b"x" * 65 + b'"'), "canonical form"),
    (edited(b'"slow"', b'null'), "canonical form"),
    (edited(b'abcdef"', b'ABCDEF"'), "canonical form"),
    (edited(b'[0,1,2,3]', b'[0,1,2]'), "canonical form"),
    (edited(b'mp4.board.synthetic', b'mp4.board.' + b"b" * 119), "canonical form"),
    (minimal_with(b'"minigame_pool":[],'), "canonical form"),
    (minimal_with(b"", b'"title_options":{},'), "canonical form"),
    (edited(b"mpt.resolved_ruleset", b"mpt_resolved_ruleset"), "canonical form"),
    (edited(b'"version":1', b'"version":2'), "unsupported resolved ruleset version"),
    (edited(b'"title":"mp4"', b'"title":"mp11"'), "unknown title"),
    (MINIMAL_RULESET.replace(b"mp4", b"mp5"), "the ruleset is for mp5, the replay is mp4"),
    (edited(b"mp4.board.", b"mp5.board."), "board is not"),
    (edited(b"mp4.board.", b"mp4.minigame."), "board is not"),
    (edited(b"mp4.board.synthetic", b"mp4.board.a__b"), "board is not"),
    (edited(b"mp4.board.synthetic", b"mp4.board.a_"), "board is not"),
    (edited(b"mp4.board.synthetic", b"mp4.board.2a"), "board is not"),
    (edited(b"mp4.board.synthetic", b"mp4.board.a.b"), "board is not"),
    (edited(b"mp4.minigame.beta_2", b"mp4.board.beta_2"), "not a minigame"),
    (edited(b"mp4.minigame.beta_2", b"mp4.minigame.alpha"), "pool is not sorted"),
    (edited(b"mp4.minigame.alpha", b"mp4.minigame.zeta"), "pool is not sorted"),
    (edited(b"mp4.option.beta", b"mp4.board.beta"), "not an option"),
    (edited(b"mp4.option.beta", b"mp4.option.alpha"), "options are not sorted"),
    (edited(b"mp4.option.alpha", b"mp4.option.zeta"), "options are not sorted"),
    (edited(b'"turn_count":20', b'"turn_count":0'), "turn_count is out of range"),
    (edited(b'"turn_count":20', b'"turn_count":10000000'), "turn_count is out of range"),
    (edited(b"frames\":3600", b"frames\":0"), "minigame_time_limit_frames is out of range"),
    (edited(b'"star_cost":30', b'"star_cost":-1'), "star_cost is out of range"),
    (edited(b'"starting_coins":10', b'"starting_coins":-1'), "starting_coins is out of range"),
    (minimal_with(b"", b"").replace(b'"title"', b'"starting_stars":10000000,"title"'), "starting_stars is out of range"),
    (edited(b"[0,1,2,3]", b"[0,1,2,-3]"), "per-seat starting_stars is out of range"),
    (edited(b"[0,1,2,3]", b"[2,2,2,2]"), "all-seats value"),
    (edited(b'"starting_stars_per_seat"', b'"starting_stars":1,"starting_stars_per_seat"'), "both for all seats"),
    (big_pool(3000), "too large"),
]


def v1_slot_cases():
    """(data, reason or None): the slot itself, apart from the ruleset's own rules."""
    good = v1(FULL_RULESET)
    return [
        (good, None),
        (patched(good, 4, 0, 4), "not supported in format v0"),
        (patched(good, 4, 2, 4), "unsupported format_version 2"),
        (patched(good, 12, 4, 1), "the ruleset is for mp4, the replay is mp5"),
        (v1(FULL_RULESET, bytes(32)), "does not match its digest"),
        (patched(good, RULESET_AT + 1, ord("x"), 1), "does not match its digest"),
        (patched(good, RULESET_AT - 4, 64 * 1024 + 1, 4), "too large"),
        (v1(b"", bytes(32)), "without a ruleset"),
        (v1(b"", bytes(31) + b"\1"), "digest without a ruleset"),
        (good + bytes(1), "trailing"),
        (good[:RULESET_AT + 10], "ends inside the ruleset"),
        (good[:RULESET_AT + len(FULL_RULESET) + 31], "ends inside ruleset_sha256"),
        (patched(FIXTURE, 4, 1, 4), ""),  # a v0 body read as v1
    ]


class PortTest(unittest.TestCase):
    def test_golden_and_fixture_verdicts(self):
        self.assertIsNone(mptr.validate(GOLDEN, fixture=False))
        self.assertIn("embedded save media is not allowed", mptr.validate(GOLDEN, fixture=True))
        self.assertIsNone(mptr.validate(FIXTURE, fixture=True))
        self.assertEqual(len(GOLDEN) - len(FIXTURE), 12)

    def test_core_constants_come_from_the_headers(self):
        version, titles = mptr.core_constants()
        self.assertGreaterEqual(version, 1)
        self.assertEqual(titles, 10)
        self.assertIn("core contract", mptr.validate(FIXTURE, constants=(version + 1, titles)))

    def test_every_truncation_and_trailing_byte_fail(self):
        for n in range(len(FIXTURE)):
            with self.subTest(n=n):
                self.assertIsNotNone(mptr.validate(FIXTURE[:n], fixture=False))
        self.assertEqual(mptr.validate(FIXTURE + bytes(1)), "1 trailing bytes")

    def test_fixed_offset_corruptions(self):
        cases = [
            (patched(GOLDEN, 0, ord("X"), 1), "not an .mptr"),
            (patched(GOLDEN, 4, 2, 4), "unsupported format_version 2"),
            (patched(GOLDEN, 8, mptr.core_constants()[0] + 1, 4), "core contract"),
            (patched(GOLDEN, 12, 200, 1), "unknown title"),
            (patched(GOLDEN, 93, 0, 1), "does not match its digest"),
            (patched(GOLDEN, AFTER_MEDIA, 1, 4), "ruleset"),
            (patched(GOLDEN, AFTER_MEDIA + 4, 9, 8), "exceed frame_count"),
            (patched(GOLDEN, AFTER_MEDIA + 4, 11, 8), "ends inside"),
            (patched(GOLDEN, AFTER_MEDIA + 12, 0, 4), "checkpoint_interval is 0"),
            (patched(GOLDEN, AFTER_MEDIA + 16, 0, 4), "length 0"),
            (patched(GOLDEN, CHECKPOINTS_AT + 4, 5, 8), "multiple"),
            (patched(GOLDEN, CHECKPOINTS_AT + 4 + 24, 4, 8), "does not increase"),
            (patched(GOLDEN, CHECKPOINTS_AT, 0xFFFFFFFF, 4), "ends inside"),
            (GOLDEN[:53] + bytes(32) + GOLDEN[85:], "blank media"),
        ]
        for data, phrase in cases:
            with self.subTest(phrase=phrase):
                self.assertIn(phrase, mptr.validate(data, fixture=False) or "valid")

    def test_canonical_form_is_required_only_for_fixtures(self):
        a, b = pads(1), pads(2)
        canonical = encode(8, 4, [(3, a), (5, b)], [4, 8])
        split = encode(8, 4, [(1, a), (2, a), (5, b)], [4, 8])
        sparse = encode(8, 4, [(3, a), (5, b)], [8])
        self.assertIsNone(mptr.validate(canonical))
        for data, phrase in [(split, "not canonical"), (sparse, "1 checkpoints, a canonical replay has 2")]:
            with self.subTest(phrase=phrase):
                self.assertIsNone(mptr.validate(data, fixture=False))
                self.assertIn(phrase, mptr.validate(data))
        capped = encode(mptr.U32_MAX + 1, mptr.U32_MAX, [(mptr.U32_MAX, a), (1, a)], [mptr.U32_MAX])
        self.assertIsNone(mptr.validate(capped))  # equal runs are allowed after a full u32 run


class RulesetV1Test(unittest.TestCase):
    """Format v1 (ADR 0006 amendment for P2-03)."""

    def test_canonical_rulesets_pass(self):
        for ruleset in GOOD_RULESETS:
            with self.subTest(ruleset=ruleset[:200]):
                self.assertIsNone(mptr.validate(v1(ruleset)))

    def test_the_slot(self):
        for i, (data, reason) in enumerate(v1_slot_cases()):
            with self.subTest(case=i):
                if reason is None:
                    self.assertIsNone(mptr.validate(data))
                else:
                    self.assertIn(reason, mptr.validate(data) or "valid")

    def test_an_empty_slot_parses_but_is_no_fixture(self):
        data = v1(b"", bytes(32))
        self.assertIsNone(mptr.validate(data, fixture=False))
        self.assertIn("without a ruleset", mptr.validate(data))

    def test_non_canonical_rulesets_fail(self):
        for ruleset, reason in BAD_RULESETS:
            with self.subTest(ruleset=ruleset[:400]):
                self.assertIn(reason, mptr.validate(v1(ruleset)) or "valid")

    def test_every_truncation_fails(self):
        data = v1(FULL_RULESET)
        for n in range(len(data)):
            with self.subTest(n=n):
                self.assertIsNotNone(mptr.validate(data[:n], fixture=False))

    def test_limits_come_from_the_header(self):
        self.assertEqual(mptr.ruleset_constants(), (1, 64 * 1024, 9_999_999))


class ScannerRuleTest(unittest.TestCase):
    def test_a_v1_fixture_passes_and_a_bad_one_fails(self):
        for data, count in [(v1(FULL_RULESET), 0), (v1(b"", bytes(32)), 1), (v1(FULL_RULESET + b" "), 1)]:
            with self.subTest(count=count, size=len(data)):
                self.assertEqual(len(check_file("tests/replays/party.mptr", len(data), data, [])), count)

    def test_fixture_under_tests_replays_passes(self):
        self.assertEqual(check_file("tests/replays/party.mptr", len(FIXTURE), FIXTURE, []), [])

    def test_invalid_fixture_fails(self):
        for data in [GOLDEN, FIXTURE + bytes(1), FIXTURE[:40]]:
            findings = check_file("tests/replays/party.mptr", len(data), data, [])
            self.assertTrue(any("invalid replay fixture" in f.reason for f in findings))

    def test_replays_elsewhere_fail(self):
        for path in ["assets/party.mptr", "tests/golden/party.MPTR", "replays/x.mptr", "tests/replays_old/x.mptr"]:
            with self.subTest(path=path):
                reasons = [f.reason for f in check_file(path, len(FIXTURE), FIXTURE, [])]
                self.assertTrue(any("belong only in tests/replays/" in r for r in reasons))

    def test_hex_golden_is_plain_text(self):
        path = "tests/golden/replay_v0_synthetic.mptr.hex"
        text = (REPO_ROOT / path).read_bytes()
        self.assertEqual(check_file(path, len(text), text, []), [])


@unittest.skipUnless(shutil.which("git"), "git is not installed")
class ScannerRepoTest(unittest.TestCase):
    """The scan modes read the whole fixture, not just the first HEAD_BYTES."""

    def setUp(self):
        self._old_cwd = os.getcwd()
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.vcs("init", "-q")
        a, b = pads(1), pads(2)
        frames = 600
        runs = [(1, a if i % 2 == 0 else b) for i in range(frames)]  # about 79 KB, past HEAD_BYTES
        self.big = encode(frames, 60, runs, list(range(60, frames + 1, 60)))
        self.assertGreater(len(self.big), HEAD_BYTES)
        self.assertIsNone(mptr.validate(self.big))
        (self.root / "tests/replays").mkdir(parents=True)
        (self.root / "tests/replays/long.mptr").write_bytes(self.big)
        os.chdir(self.root)

    def tearDown(self):
        os.chdir(self._old_cwd)
        self._tmp.cleanup()

    def vcs(self, *args):
        config = ["-c", "user.name=test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false",
                  "-c", "core.autocrlf=false"]
        return subprocess.run(["git", *config, *args], cwd=self.root, check=True, capture_output=True).stdout

    def test_every_scan_mode_accepts_a_long_fixture(self):
        self.vcs("add", "--all")
        self.assertEqual(scan_staged([]), [])
        self.vcs("comm" + "it", "-q", "--no-verify", "-m", "synthetic")
        self.assertEqual(scan_tree([]), [])
        self.assertEqual(scan_commits("HE" + "AD", []), [])

    def test_a_corrupt_long_fixture_fails(self):
        (self.root / "tests/replays/long.mptr").write_bytes(self.big[:-1])
        self.vcs("add", "--all")
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(main(["--staged"]), 1)
        self.assertIn("invalid replay fixture", err.getvalue())


TOOL = os.environ.get("MPT_REPLAY_CHECK")
REQUIRE_TOOL = os.environ.get("MPT_REQUIRE_REPLAY_CHECK") == "1"


class ToolCrossCheckTest(unittest.TestCase):
    """mptr.py and the built mpt_replay_check --fixture must agree on every case. CTest runs
    this with the tool (replay_check_agrees_with_scanner); without it the class skips."""

    def setUp(self):
        if not TOOL:
            if REQUIRE_TOOL:
                self.fail("MPT_REQUIRE_REPLAY_CHECK=1 but MPT_REPLAY_CHECK is not set")
            self.skipTest("MPT_REPLAY_CHECK is not set")
        self.assertTrue(Path(TOOL).is_file(), f"MPT_REPLAY_CHECK does not exist: {TOOL}")

    def run_tool(self, data):
        handle, name = tempfile.mkstemp(suffix=".mptr")
        try:
            with os.fdopen(handle, "wb") as f:
                f.write(data)
            return subprocess.run([TOOL, "--fixture", name], capture_output=True, text=True)
        finally:
            os.unlink(name)

    def test_the_tool_accepts_a_valid_fixture(self):
        result = self.run_tool(FIXTURE)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_the_tool_rejects_embedded_media(self):
        result = self.run_tool(GOLDEN)
        self.assertEqual(result.returncode, 1)
        self.assertIn("embedded save media", result.stdout)

    def test_both_validators_agree(self):
        a, b = pads(1), pads(2)
        cases = [
            FIXTURE, GOLDEN, FIXTURE + bytes(1), FIXTURE[:100], FIXTURE[:-24],
            encode(8, 4, [(3, a), (5, b)], [4, 8]),
            encode(8, 4, [(1, a), (2, a), (5, b)], [4, 8]),
            encode(8, 4, [(3, a), (5, b)], [8]),
            encode(8, 4, [(3, a), (5, b)], [4, 8, 12]),
            patched(FIXTURE, 4, 1, 4), patched(FIXTURE, 12, 200, 1), patched(FIXTURE, 89, 1, 4),
        ]
        cases += [data for data, _ in v1_slot_cases()]
        cases += [v1(ruleset) for ruleset in GOOD_RULESETS]
        cases += [v1(ruleset) for ruleset, _ in BAD_RULESETS]
        for i, data in enumerate(cases):
            with self.subTest(case=i):
                python_ok = mptr.validate(data) is None
                tool_ok = self.run_tool(data).returncode == 0
                self.assertEqual(python_ok, tool_ok)


if __name__ == "__main__":
    unittest.main()
