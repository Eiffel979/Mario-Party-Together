"""Runs the recovery model (net/tests/test_recovery_model.cpp) over many seeds (P2-70, O2 and O3).

    python tests/net/recovery_seeds.py --exe build/ci-linux/net/mpt_net_lockstep_tests --seeds 0-1000

The seeds a to b - 1 are cut into chunks, and --jobs processes work through them. Every failing seed
is printed with the command that repeats it. A chunk that crashes or hangs names no seed, so its
seeds are then run one at a time to find it. A chunk that ran no seeds is a failure too: the test
case may have been renamed, or MPT_RECOVERY_MODEL_SEEDS may no longer be read.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

SEEDS_VARIABLE = "MPT_RECOVERY_MODEL_SEEDS"
TEST_CASE = "--test-case=recovery_model*"
SUMMARY = re.compile(r"^recovery model: (\d+) seeds, (\d+) failed", re.MULTILINE)
FAILED = re.compile(r"^recovery model FAILED seed (\d+) .*(?:\n  .*)*", re.MULTILINE)


def parse_range(text: str) -> range:
    found = re.fullmatch(r"(\d+)-(\d+)", text)
    if not found or int(found[1]) >= int(found[2]):
        raise argparse.ArgumentTypeError(f"'{text}' is not a-b with a < b (runs a to b - 1)")
    return range(int(found[1]), int(found[2]))


def positive(text: str) -> int:
    if not text.isdecimal() or int(text) == 0:
        raise argparse.ArgumentTypeError(f"'{text}' is not a positive number")
    return int(text)


def run_once(command: list[str], seeds: range, timeout: float) -> tuple[dict[int, str], str | None]:
    """({failing seed: what it printed}, None), or ({}, problem) if the run says nothing about its seeds."""
    env = {**os.environ, SEEDS_VARIABLE: f"{seeds.start}-{seeds.stop}"}
    try:
        done = subprocess.run([*command, TEST_CASE], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              timeout=timeout)
    except subprocess.TimeoutExpired:
        return {}, f"no result after {timeout:g} s"
    output = done.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
    failures = {int(m[1]): m[0] for m in FAILED.finditer(output)}
    summary = SUMMARY.search(output)
    if not summary:
        return {}, f"exit code {done.returncode} without a summary line\n{output[-2000:]}"
    if (int(summary[1]), int(summary[2])) != (len(seeds), len(failures)) or (done.returncode == 0) != (not failures):
        return {}, f"exit code {done.returncode} does not fit the output for {len(seeds)} seeds\n{output[-2000:]}"
    return failures, None


def run_chunk(command: list[str], seeds: range, timeout: float) -> dict[int, str]:
    failures, problem = run_once(command, seeds, timeout)
    if problem is None:
        return failures
    if len(seeds) == 1:
        return {seeds.start: f"seed {seeds.start}: {problem}"}
    for seed in seeds:
        failures.update(run_chunk(command, range(seed, seed + 1), timeout))
    # Every seed passes alone, but not together: report the chunk under its first seed.
    return failures or {seeds.start: f"seeds {seeds.start}-{seeds.stop} fail only when run together: {problem}"}


def repeat_commands(exe: str, seed: int) -> str:
    value = f"{seed}-{seed + 1}"
    return (f"  repeat (bash):       {SEEDS_VARIABLE}={value} \"{exe}\" \"{TEST_CASE}\"\n"
            f"  repeat (PowerShell): $env:{SEEDS_VARIABLE}='{value}'; & \"{exe}\" \"{TEST_CASE}\"")


def run(command: list[str], seeds: range, chunk: int, jobs: int, timeout: float) -> dict[int, str]:
    chunks = [range(a, min(a + chunk, seeds.stop)) for a in range(seeds.start, seeds.stop, chunk)]
    failures: dict[int, str] = {}
    with ThreadPoolExecutor(jobs) as pool:
        for result in pool.map(lambda c: run_chunk(command, c, timeout), chunks):
            failures.update(result)
    return dict(sorted(failures.items()))


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", required=True, help="the built mpt_net_lockstep_tests")
    parser.add_argument("--seeds", required=True, type=parse_range, help="a-b, runs a to b - 1")
    parser.add_argument("--chunk", type=positive, default=25, help="seeds per process (default 25)")
    parser.add_argument("--jobs", type=positive, default=4, help="processes at once (default 4)")
    parser.add_argument("--timeout", type=positive, default=120, help="seconds per process (default 120)")
    args = parser.parse_args(argv)
    if not os.path.isfile(args.exe):
        parser.error(f"{args.exe} does not exist")

    start = time.monotonic()
    failures = run([os.path.abspath(args.exe)], args.seeds, args.chunk, args.jobs, args.timeout)
    for seed, text in failures.items():
        print(f"{text}\n{repeat_commands(args.exe, seed)}\n")
    if failures:
        print("Repeat with the same compiler and build type: a seed may play another session in another build.")
    print(f"recovery seeds {args.seeds.start}-{args.seeds.stop}: {len(args.seeds)} seeds, {len(failures)} failed, "
          f"{time.monotonic() - start:.0f} s")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
