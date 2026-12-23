"""Python port of the .mptr replay rules (ADR 0006 with its amendments for P1-05, points 1-3 and 6,
and for P2-03, format v1: a resolved ruleset and its digest in the header).

The compliance scanner uses it to check committed replay fixtures under tests/replays/
(P1-20e2) without needing a build. core/src/replay.cpp is the reference implementation:
when the built mpt_replay_check is available, check_repo.py runs it as well and requires
both to agree. The core contract version, the number of known titles and the ruleset limits
are read from the core headers, so this port cannot drift from them silently.

ruleset_problem() ports decode_canonical_ruleset (core/src/canonical_ruleset.cpp, ADR 0016). The
C++ decoder parses, checks and re-encodes; here one pattern states the canonical form (every key in
byte order, no whitespace), and the rules a pattern cannot state are checked after it.
"""

from __future__ import annotations

import hashlib
import json
import re
import struct
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]

MAGIC = b"MPTR"
FORMAT_V0 = 0
FORMAT_V1 = 1  # v0 plus a ruleset and its digest
PAD_BYTES = 32
RUN_BYTES = 4 + 4 * PAD_BYTES
CHECKPOINT_BYTES = 24
U32_MAX = 0xFFFFFFFF
BLANK_DIGEST = bytes(32)

# Byte offsets in a file with no embedded save media (amendment point 1).
OFFSET_EMBEDDED_LENGTH = 85
OFFSET_RUNS_NO_MEDIA = 105


def core_constants(root: Path = REPO_ROOT) -> tuple[int, int]:
    """(kCoreContractVersion, number of TitleId values) from the core headers."""
    runtime_h = (root / "core/include/mpt/core/title_runtime.h").read_text(encoding="utf-8")
    title_h = (root / "core/include/mpt/core/title_id.h").read_text(encoding="utf-8")
    version = re.search(r"kCoreContractVersion\s*=\s*(\d+)", runtime_h)
    titles = re.search(r"std::array<TitleId,\s*(\d+)>\s*kAllTitles", title_h)
    if not version or not titles:
        raise RuntimeError("cannot read kCoreContractVersion or kAllTitles from the core headers")
    return int(version.group(1)), int(titles.group(1))


def ruleset_constants(root: Path = REPO_ROOT) -> tuple[int, int, int]:
    """(kResolvedRulesetVersion, kMaxCanonicalRulesetBytes, kMaxCanonicalCount) from ruleset.h."""
    text = (root / "core/include/mpt/core/ruleset.h").read_text(encoding="utf-8")
    values = []
    for name in ("kResolvedRulesetVersion", "kMaxCanonicalRulesetBytes", "kMaxCanonicalCount"):
        found = re.search(name + r"\s*=\s*([\d' *]+);", text)
        if not found:
            raise RuntimeError(f"cannot read {name} from core/include/mpt/core/ruleset.h")
        value = 1
        for factor in found.group(1).replace("'", "").split("*"):
            value *= int(factor)
        values.append(value)
    return values[0], values[1], values[2]


# The value forms of core/src/canonical_io.h.
_INT = rb"(?:0|-?[1-9][0-9]{0,17})"
_ID = rb'"[a-z0-9_.]{1,128}"'
_BOOL = rb"(?:true|false)"
_SEATS = rb"\[" + _INT + rb"(?:," + _INT + rb"){3}\]"
_OPTION = _ID + rb":(?:" + _BOOL + rb"|" + _INT + rb'|"[a-z0-9_.]{1,64}")'


def _field(name: bytes, value: bytes) -> bytes:
    return rb'(?:"' + name + rb'":(?P<' + name + rb">" + value + rb"),)?"


# Unset fields are left out, and so are an empty pool and empty title options.
_RULESET = re.compile(
    rb"\{" + _field(b"board", _ID) + _field(b"bonus_stars", _BOOL) + rb'"format":"mpt\.resolved_ruleset",'
    + _field(b"minigame_pool", rb"\[" + _ID + rb"(?:," + _ID + rb")*\]") + _field(b"minigame_time_limit_frames", _INT)
    + rb'"seed":"[0-9a-f]{16}",' + _field(b"star_cost", _INT) + _field(b"starting_coins", _INT)
    + _field(b"starting_coins_per_seat", _SEATS) + _field(b"starting_stars", _INT)
    + _field(b"starting_stars_per_seat", _SEATS) + rb'"title":"(?P<title>[a-z0-9_.]{1,128})",'
    + _field(b"title_options", rb"\{" + _OPTION + rb"(?:," + _OPTION + rb")*\}") + _field(b"turn_count", _INT)
    + rb'"version":(?P<version>' + _INT + rb")\}")

_SNAKE = r"[a-z](?:_?[a-z0-9])*"  # ContentId::parse: no leading digit, "__" or trailing "_"


def ruleset_problem(data: bytes, title: int, title_count: int) -> str | None:
    """None if `data` is a canonical resolved ruleset for title number `title` (0 is mp1)."""
    version, max_bytes, max_count = ruleset_constants()
    if len(data) > max_bytes:
        return "resolved ruleset is too large"
    m = _RULESET.fullmatch(data)
    if not m:
        return "resolved ruleset is malformed or not in canonical form"
    if int(m["version"]) != version:
        return "unsupported resolved ruleset version"
    name = m["title"].decode("ascii")
    if name not in {f"mp{i + 1}" for i in range(title_count)}:
        return "resolved ruleset names an unknown title"
    if name != f"mp{title + 1}":
        return f"the ruleset is for {name}, the replay is mp{title + 1}"

    def ids_ok(ids: list[str], kind: str) -> bool:
        return all(re.fullmatch(rf"{name}\.{kind}\.{_SNAKE}", i) for i in ids)

    def sorted_unique(ids: list[str]) -> bool:
        return all(a < b for a, b in zip(ids, ids[1:]))

    if m["board"] and not ids_ok([json.loads(m["board"])], "board"):
        return "board is not a board of the ruleset's title"
    pool = json.loads(m["minigame_pool"] or b"[]")
    if not ids_ok(pool, "minigame"):
        return "minigame pool holds an ID that is not a minigame of the ruleset's title"
    if not sorted_unique(pool):
        return "minigame pool is not sorted without duplicates"
    # Pairs, not a dict: a dict would hide a repeated key.
    options = [k for k, _ in json.loads(m["title_options"] or b"{}", object_pairs_hook=list)]
    if not ids_ok(options, "option"):
        return "a title option key is not an option of the ruleset's title"
    if not sorted_unique(options):
        return "title options are not sorted without duplicates"

    for field, low in [("minigame_time_limit_frames", 1), ("turn_count", 1), ("star_cost", 0),
                       ("starting_coins", 0), ("starting_stars", 0)]:
        if m[field] and not low <= int(m[field]) <= max_count:
            return f"{field} is out of range"
    for field in ("starting_coins", "starting_stars"):
        if not m[field + "_per_seat"]:
            continue
        seats = json.loads(m[field + "_per_seat"])
        if m[field]:
            return f"{field} is set both for all seats and per seat"
        if not all(0 <= v <= max_count for v in seats):
            return f"per-seat {field} is out of range"
        if len(set(seats)) == 1:
            return f"per-seat {field} is equal, which is the all-seats value"
    return None


class _Truncated(Exception):
    pass


class _Reader:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.at = 0

    def remaining(self) -> int:
        return len(self.data) - self.at

    def take(self, n: int, field: str) -> bytes:
        if self.remaining() < n:
            raise _Truncated(field)
        out = self.data[self.at:self.at + n]
        self.at += n
        return out

    def u8(self, field: str) -> int:
        return self.take(1, field)[0]

    def u32(self, field: str) -> int:
        return struct.unpack("<I", self.take(4, field))[0]

    def u64(self, field: str) -> int:
        return struct.unpack("<Q", self.take(8, field))[0]


def validate(data: bytes, fixture: bool = True, constants: tuple[int, int] | None = None) -> str | None:
    """Returns None if `data` is a valid replay, else the first problem.

    fixture=False is the general strict parse (decode_replay). fixture=True adds the
    committed-fixture rule (validate_replay_fixture): no embedded save media, v1 only with a
    ruleset, maximal runs, and a checkpoint at every multiple of the interval and nowhere else.
    """
    contract_version, title_count = constants or core_constants()
    r = _Reader(data)
    try:
        if r.take(4, "the magic") != MAGIC:
            return "not an .mptr file"
        format_version = r.u32("format_version")
        if format_version not in (FORMAT_V0, FORMAT_V1):
            return f"unsupported format_version {format_version}"
        recorded = r.u32("core_contract_version")
        if recorded != contract_version:
            return f"recorded with core contract {recorded}, this build is {contract_version}"
        title = r.u8("title")
        if title >= title_count:
            return f"unknown title {title}"
        r.take(32, "dump_sha256")
        r.u64("seed")
        media_digest = r.take(32, "save_media_sha256")

        embedded_length = r.u32("save_media_embedded length")
        embedded = r.take(embedded_length, "save_media_embedded")
        if embedded_length:
            if media_digest == BLANK_DIGEST:
                return "embedded save media in a replay of blank media"
            if hashlib.sha256(embedded).digest() != media_digest:
                return "embedded save media does not match its digest"
            if embedded_length < 4:
                return "embedded save media is shorter than its 4-byte version"

        ruleset_length = r.u32("ruleset length")
        if format_version == FORMAT_V0:
            if ruleset_length:
                return "a ruleset is not supported in format v0"
        else:
            if ruleset_length > ruleset_constants()[1]:
                return "the ruleset is too large"
            ruleset = r.take(ruleset_length, "the ruleset")
            ruleset_digest = r.take(32, "ruleset_sha256")
            if not ruleset_length:
                if ruleset_digest != BLANK_DIGEST:
                    return "a ruleset digest without a ruleset"
            elif hashlib.sha256(ruleset).digest() != ruleset_digest:
                return "the ruleset does not match its digest"
            elif problem := ruleset_problem(ruleset, title, title_count):
                return problem
        frame_count = r.u64("frame_count")
        interval = r.u32("checkpoint_interval")
        if interval == 0:
            return "checkpoint_interval is 0"

        runs: list[tuple[int, bytes]] = []
        frames = 0
        while frames < frame_count:
            if r.remaining() < RUN_BYTES:
                raise _Truncated("the input runs")
            length = r.u32("an input run")
            if length == 0:
                return "an input run of length 0"
            if length > frame_count - frames:
                return "the input runs exceed frame_count"
            runs.append((length, r.take(RUN_BYTES - 4, "an input run")))
            frames += length

        count = r.u32("the checkpoint count")
        if r.remaining() // CHECKPOINT_BYTES < count:
            raise _Truncated("the checkpoints")
        previous = None
        checkpoint_frames = []
        for _ in range(count):
            frame = r.u64("a checkpoint")
            r.u64("a checkpoint")
            r.u64("a checkpoint")
            if frame == 0 or frame % interval != 0:
                return f"checkpoint frame {frame} is not a positive multiple of {interval}"
            if previous is not None and frame <= previous:
                return f"checkpoint frame {frame} does not increase"
            if frame > frame_count:
                return f"checkpoint frame {frame} is past the last frame {frame_count}"
            previous = frame
            checkpoint_frames.append(frame)
        if r.remaining():
            return f"{r.remaining()} trailing bytes"
    except _Truncated as e:
        return f"file ends inside {e.args[0]}"

    if not fixture:
        return None
    if embedded_length:
        return "embedded save media is not allowed in a committed fixture (it is user data)"
    if format_version == FORMAT_V1 and not ruleset_length:
        return "format v1 without a ruleset (not canonical)"
    for i in range(1, len(runs)):
        if runs[i][1] == runs[i - 1][1] and runs[i - 1][0] != U32_MAX:
            return f"input runs {i - 1} and {i} carry the same pads (not canonical)"
    expected = frame_count // interval
    if len(checkpoint_frames) != expected:
        return (f"{len(checkpoint_frames)} checkpoints, a canonical replay has {expected} "
                f"(one at every multiple of {interval})")
    return None


def from_hex_text(text: str) -> bytes:
    """Bytes from a .mptr.hex golden: hex pairs, with '#' comment lines ignored."""
    return bytes.fromhex(" ".join(line for line in text.splitlines() if line.strip() and not line.startswith("#")))


def strip_embedded_media(data: bytes) -> bytes:
    """The same replay with its embedded save image removed (the digest stays)."""
    length = struct.unpack_from("<I", data, OFFSET_EMBEDDED_LENGTH)[0]
    start = OFFSET_EMBEDDED_LENGTH + 4
    return data[:OFFSET_EMBEDDED_LENGTH] + struct.pack("<I", 0) + data[start + length:]
