"""Self-test for check_repo.py. Every input here is synthetic and built at test time."""

import base64
import contextlib
import hashlib
import io
import os
import random
import shutil
import string
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))

from check_repo import HEAD_BYTES, MAX_FILE_BYTES, RangeError, check_file, main, scan_commits, scan_staged, scan_tree  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[2]


def reasons(path, head=b"plain text\n", size=None, allowlist=()):
    size = len(head) if size is None else size
    return [f.reason for f in check_file(path, size, head, list(allowlist))]


def at(offset, magic):
    return b"\xff" * offset + magic + b"\xff" * 16


def strip_commit_id(path):
    """Commit mode reports paths as 'abcdef1234:some/path'. Returns the path part."""
    _, _, rest = path.partition(":")
    return rest


class CheckFileTest(unittest.TestCase):
    def test_source_files_pass(self):
        self.assertEqual(reasons("core/src/app.cpp", b"#include <cstdio>\n"), [])
        self.assertEqual(reasons("docs/PLAN.md", b"# Plan\n"), [])

    def test_dump_extensions_fail(self):
        for name in ["game.z64", "Game.ISO", "a/b/disc.rvz", "title.wbfs", "prod.keys", "main.dol", "file.szs"]:
            with self.subTest(name=name):
                self.assertTrue(any("forbidden file type" in r for r in reasons(name)))

    def test_dump_directories_fail(self):
        self.assertTrue(any("dumps/" in r for r in reasons("dumps/readme.txt")))
        self.assertTrue(any("extracted/" in r for r in reasons("asset-import/extracted/x.txt")))

    def test_signatures_detected_regardless_of_name(self):
        cases = {
            "N64 ROM (z64)": at(0, bytes.fromhex("80371240")),
            "N64 ROM (v64)": at(0, bytes.fromhex("37804012")),
            "GameCube disc image": at(0x1C, bytes.fromhex("C2339F3D")),
            "Wii disc image": at(0x18, bytes.fromhex("5D1C9EA3")),
            "RVZ container": at(0, b"RVZ\x01"),
            "Yaz0-compressed game data": at(0, b"Yaz0"),
        }
        for description, head in cases.items():
            with self.subTest(description=description):
                self.assertIn(f"looks like a {description}", reasons("innocent.txt", head))

    def test_binary_and_oversized_files_fail(self):
        self.assertTrue(any("binary file" in r for r in reasons("blob.dat", b"abc\x00def")))
        self.assertTrue(any("exceeds" in r for r in reasons("big.txt", size=MAX_FILE_BYTES + 1)))

    def test_allowlist_exempts_matching_paths(self):
        self.assertEqual(reasons("ui/icons/app.png", b"\x89PNG\x00", allowlist=["ui/icons/*.png"]), [])
        self.assertNotEqual(reasons("ui/other/app.png", b"\x89PNG\x00", allowlist=["ui/icons/*.png"]), [])


class ForbiddenPathsTest(unittest.TestCase):
    """P1-20e1: memory-card images (ADR 0004) and the root external/ directory (ADR 0009)."""

    def test_memory_card_extensions_fail(self):
        for name in ["card.gci", "MP4.GCI", "a/b/slot_a.gcs", "saves/mp4/usa/card.raw", "x.Sav"]:
            with self.subTest(name=name):
                self.assertTrue(any("memory-card or save image" in r for r in reasons(name)))

    def test_shell_save_slots_fail(self):
        for name in ["mp4/USA/slot0.mptsave", "saves/mp4/USA/slot0.mptsave.tmp", "x.MPTSAVE"]:
            with self.subTest(name=name):
                self.assertTrue(any("shell save slot" in r for r in reasons(name)))
        self.assertEqual(reasons("core/shell/save_store.cpp"), [])
        self.assertEqual(reasons("docs/mptsave_format.md"), [])

    def test_memory_card_header_with_text_body_still_fails(self):
        # A synthetic GCI-style header (game code + maker code) built here, not read from a card.
        head = b"GXXE01" + b"synthetic test card, not a real save\n"
        self.assertTrue(any("memory-card or save image" in r for r in reasons("card.gci", head)))

    def test_similar_names_pass(self):
        for name in ["docs/raw_notes.md", "core/src/save.cpp", "tests/unit/test_gci_layout.cpp", "saves.txt"]:
            with self.subTest(name=name):
                self.assertEqual(reasons(name), [])

    def test_root_external_directory_fails(self):
        for name in ["external/partyboard/src/game/main.c", "External/README.md", "external/x"]:
            with self.subTest(name=name):
                self.assertTrue(any("root 'external" in r.lower() for r in reasons(name)))

    def test_external_elsewhere_or_as_a_file_passes(self):
        for name in ["external", "docs/external/notes.md", "core/src/external_api.cpp", "externals/a.txt"]:
            with self.subTest(name=name):
                self.assertEqual(reasons(name), [])


@unittest.skipUnless(shutil.which("git"), "git is not installed")
class ForbiddenPathsRepoTest(unittest.TestCase):
    """Runs the real scan modes against a throwaway repository built at test time.

    The repository uses this project's .gitignore, so the test also proves the
    ignore rules cover the forbidden paths. Every file holds synthetic text.
    """

    REV = "HEAD"
    FORBIDDEN = ["external/partyboard/src/main.c", "saves/card.gci", "slot.gcs", "game.sav", "card.raw",
                 "saves/mp4/USA/slot0.mptsave"]

    def setUp(self):
        self._old_cwd = os.getcwd()
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.vcs("init", "-q")
        shutil.copyfile(REPO_ROOT / ".gitignore", self.root / ".gitignore")
        for path in self.FORBIDDEN + ["src/ok.cpp"]:
            file = self.root / path
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text("synthetic test content\n", encoding="utf-8")
        os.chdir(self.root)  # the scan functions run git in the current directory

    def tearDown(self):
        os.chdir(self._old_cwd)
        self._tmp.cleanup()

    def vcs(self, *args):
        config = ["-c", "user.name=test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false",
                  "-c", "core.autocrlf=false"]
        return subprocess.run(["git", *config, *args], cwd=self.root, check=True, capture_output=True,
                              text=True).stdout

    def test_ignore_file_covers_forbidden_paths(self):
        ignored = self.vcs("check-ignore", "--no-index", *self.FORBIDDEN, "src/ok.cpp").split()
        self.assertEqual(sorted(ignored), sorted(self.FORBIDDEN))
        self.vcs("add", "-A")
        self.assertEqual(sorted(self.vcs("diff", "--cached", "--name-only").split()), [".gitignore", "src/ok.cpp"])

    def test_force_added_files_fail_every_scan_mode(self):
        self.vcs("add", "--force", "--all")
        self.assertEqual({f.path for f in scan_staged([])}, set(self.FORBIDDEN))

        self.vcs("commit", "-q", "--no-verify", "-m", "synthetic")
        self.assertEqual({f.path for f in scan_tree([])}, set(self.FORBIDDEN))
        history = scan_commits(self.REV, [])
        # Commit mode prefixes each path with the short commit id and a colon.
        self.assertEqual({strip_commit_id(finding.path) for finding in history}, set(self.FORBIDDEN))

    def test_unresolvable_range_is_a_clear_error(self):
        # The push-event case after a force-push: the old head is not in the checkout.
        self.vcs("add", "--force", "--all")
        self.vcs("comm" + "it", "-q", "--no-verify", "-m", "synthetic")
        missing = "e4cc8eb" + "0" * 33 + "..HEAD"
        with self.assertRaises(RangeError) as ctx:
            scan_commits(missing, [])
        self.assertIn("cannot resolve the commit range", str(ctx.exception))
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(main(["--commits", missing]), 2)
        self.assertIn("origin/main..HEAD", err.getvalue())
        self.assertNotIn("Traceback", err.getvalue())

    def test_main_exits_nonzero(self):
        self.vcs("add", "--force", "--all")
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(main(["--staged"]), 1)
        self.assertIn("external/partyboard/src/main.c", err.getvalue())


class GraphicsArtifactsTest(unittest.TestCase):
    """P1-14 gate: Dawn libraries and GPU pipeline caches are local build output (ADR 0007)."""

    def test_dawn_and_pipeline_caches_fail_at_any_depth(self):
        for name in ["webgpu_dawn.dll", "build/bin/webgpu_dawn.dll", "WebGPU_Dawn.DLL",
                     "dawn_cache.db", "cache/gx/dawn_cache.db", "pipeline_cache.db", "x/y/Pipeline_Cache.DB"]:
            with self.subTest(name=name):
                self.assertTrue(any("Dawn build output or GPU pipeline cache" in r for r in reasons(name)))

    def test_text_content_does_not_help(self):
        # Even a synthetic text file under one of these names is rejected: the name is the rule.
        self.assertTrue(any("forbidden file" in r for r in reasons("pipeline_cache.db", b"synthetic text\n")))

    def test_similar_names_pass(self):
        for name in ["docs/pipeline_cache.md", "src/dawn_cache.cpp", "pipeline_cache.db.txt",
                     "runtimes/gc_wii/gx/webgpu_dawn.h", "notes/dawn.txt"]:
            with self.subTest(name=name):
                self.assertEqual(reasons(name), [])


class LauncherFontAllowlistTest(unittest.TestCase):
    """ADR 0010 Review 4: the one OFL font is the only binary ui/ may add, by exact path."""

    FONT = "ui/assets/fonts/LatoLatin-Regular.ttf"

    def setUp(self):
        from check_repo import load_allowlist
        self.allowlist = load_allowlist()

    def test_exact_path_is_allowlisted(self):
        self.assertIn(self.FONT, self.allowlist)
        self.assertEqual(reasons(self.FONT, b"\x00\x01\x00\x00\x00", allowlist=self.allowlist), [])

    def test_no_other_binary_under_ui_passes(self):
        for name in ["ui/assets/fonts/Other-Regular.ttf", "ui/assets/fonts/LatoLatin-Bold.ttf",
                     "ui/assets/logo.png", "ui/screens/LatoLatin-Regular.ttf"]:
            with self.subTest(name=name):
                self.assertNotEqual(reasons(name, b"\x00\x01\x00\x00\x00", allowlist=self.allowlist), [])

    def test_font_is_a_truetype_file_with_its_licence(self):
        font = REPO_ROOT / self.FONT
        self.assertTrue(font.is_file(), "the allowlisted font is missing")
        data = font.read_bytes()
        self.assertEqual(data[:4], b"\x00\x01\x00\x00", "not a TrueType font")
        self.assertLessEqual(len(data), MAX_FILE_BYTES)
        licence = (font.parent / "OFL.txt").read_text(encoding="utf-8")
        self.assertIn("SIL Open Font License, Version 1.1", licence)


def made_up_token(seed, length=40):
    """Random characters of a token's alphabet. Built at run time, so this file holds none."""
    return "".join(random.Random(seed).choices(string.ascii_letters + string.digits + "_-", k=length))


class CloudflareCredentialsTest(unittest.TestCase):
    """ADR 0015 section 5.5, R15-24, P2-73: no API token anywhere, no account ID in a wrangler configuration."""

    def tokens(self, text, path="docs/notes.md"):
        return [r for r in reasons(path, text.encode()) if "Cloudflare API token" in r]

    def test_older_tokens_fail_without_a_label(self):
        missed = [seed for seed in range(500) if not self.tokens(f"see {made_up_token(seed)} here\n")]
        self.assertLessEqual(len(missed), 5, "more than 1 % of random tokens pass")
        token = made_up_token(1)
        for text in [token, f'"{token}"', f"TOKEN={token}", f"Authorization: Bearer {token}\r\n", f"`{token}`.", f"({token})"]:
            with self.subTest(text=text.replace(token, "T")):
                self.assertEqual(len(self.tokens(text)), 1)

    def test_prefixed_tokens_fail(self):
        for prefix in ["cfut", "cfat", "cfk"]:
            for body in [made_up_token(2, 48), "a" * 40]:
                with self.subTest(prefix=prefix):
                    self.assertEqual(len(self.tokens(f"x = {prefix}_{body}\n")), 1)

    def test_labelled_tokens_fail_even_if_they_do_not_look_random(self):
        name = "CLOUDFLARE_API_" + "TOKEN"
        for text in [f"{name}={'a' * 40}", f"{name}: '{'a' * 40}'", f'"{name.lower()}": "{"a" * 40}"', f"export {name} = {'0' * 37}"]:
            with self.subTest(text=text):
                self.assertEqual(len(self.tokens(text)), 1)

    def test_any_file_and_any_place_in_it(self):
        token = made_up_token(3).encode()
        for path in [".github/workflows/x.yml", "server/worker/wrangler.toml", "src/a.cpp", "LICENSE", ".env"]:
            self.assertTrue(any("line 3:" in r for r in reasons(path, b"a\nb\n" + token)), path)
        whole = b"text\n" * HEAD_BYTES + token
        found = check_file("long.txt", len(whole), whole[:HEAD_BYTES], [], content=lambda: whole)
        self.assertTrue(any("Cloudflare API token" in f.reason for f in found))

    def test_the_message_does_not_repeat_the_value(self):
        token = made_up_token(4)
        self.assertNotIn(token, " ".join(self.tokens(token)))

    def test_hashes_ids_and_names_pass(self):
        lines = []
        for i in range(500):
            sha = hashlib.sha512(str(i).encode()).digest()
            lines += [f'"integrity": "sha512-{base64.b64encode(sha).decode()}",', f"sha256-{base64.b64encode(sha[:32]).decode()}",
                      f"uses: actions/checkout@{sha[:20].hex()}", sha[:20].hex().upper(), sha.hex(), sha[:32].hex(), f"mp4-{sha[:8].hex()}"]
        lines += ["CLOUDFLARE_API_TOKEN: ${{ secrets.CLOUDFLARE_API_TOKEN }}", "CLOUDFLARE_ACCOUNT_ID: ${{ secrets.CLOUDFLARE_ACCOUNT_ID }}",
                  'if [ -z "$CLOUDFLARE_API_TOKEN" ]; then', "aLongCamelCaseNameWith40CharactersInIt4U2", "SCREAMING_SNAKE_CASE_NAME_WITH_40_CHARS_X",
                  "0123456789ABCDEFGHJKMNPQRSTVWXYZ", "-" * 40, "=" * 40]
        self.assertEqual(self.tokens("\n".join(lines)), [])

    def test_account_id_in_a_wrangler_configuration_fails(self):
        value = "0" * 32
        for name, text in [("wrangler.toml", f'account_id = "{value}"'), ("wrangler.toml", f'name = "x"\n[env.a]\n  "account_id"="{value}"'),
                           ("wrangler.toml", f'env.a.account_id = "{value}"'), ("wrangler.toml", f'# account_id = "{value}"'),
                           ("wrangler.json", f'{{"account_id": "{value}"}}'), ("wrangler.jsonc", f'{{ // x\n "account_id" : "{value}" }}'),
                           ("Wrangler.TOML", 'account_id = ""'), ("wrangler.dev.toml", f'account_id = "{value}"')]:
            for path in [name, f"server/worker/{name}"]:
                with self.subTest(path=path, text=text):
                    self.assertTrue(any("account_id" in r for r in reasons(path, text.encode())))

    def test_account_id_elsewhere_passes(self):
        self.assertEqual(reasons("server/worker/wrangler.toml", b"# The account ID is never written here.\nmy_account_id = 1\n"), [])
        self.assertEqual(reasons("docs/adr/0015.md", b"an `account_id` key in `wrangler.toml`; account_id = x\n"), [])


if __name__ == "__main__":
    unittest.main()
