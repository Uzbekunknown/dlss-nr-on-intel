#!/usr/bin/env python3
"""`make test`: every check once, the ones that open no device in parallel beside the GPU's.

`make test` used to run its checks one after another, so a run kept one core busy while the
others waited. Most checks open no device at all - the tools, the CPU reference, the
protocol mocks - and need not wait for the ones that do. Each check here has a kind:

- `cpu`    no device, and its own temporary files and sockets: a pool of --jobs workers,
           running beside the GPU queue.
- `gpu`    opens the Vulkan device (libxmx, the layer, the probe): the GPU
           queue, --gpu-jobs at a time. One unless asked, as `make test` always held the
           device and CTest still does: several processes on the iGPU share its memory.
- `heavy`  a `gpu` check that loads the whole network or starts a daemon: alone on the GPU
           queue, whatever --gpu-jobs says.
- `alone`  nothing else may run beside it: a timing gate, a check that reads the process
           list, a test that moves the focus. These run last, one by one.

A check that is not sure of its kind is `gpu` or `alone`, never `cpu`. The GPU queue keeps
the order below, which is the order `make test` had; the pool starts the longest first, by
the times the last run left in work/test-times.json.

Each check's output goes to work/test-logs/. The terminal gets one line a check, the end of a
failing check's output, and a summary that names every failure, every skip and the slowest
checks: a run used to print 100 KB, which whoever ran it, a person or an agent, had to take in
to learn that everything passed. --verbose prints every check's output whole when it ends, as
`make test` did. A failure does not stop the run (--fail-fast does).

The second memory mode changes only what opens the device: `XMX_STAGING=1 make test-gpu`
runs the `gpu` and `heavy` checks and nothing else.

GitHub's machines run the `cpu` checks of every commit pushed to `newnr` or `ci`
(.github/workflows/checks.yml). Most of them read only the tree, so their result is the same
on any machine; the ones marked `here` check what this machine has and GitHub's does not: the
weights (test_nr_model.py's graph checks), or a library or fixture built here by this
machine's compiler. When GitHub's run of the exact commit checked out here, on this system,
passed its cpu checks, and the tree holds no change beside that commit, the others are not run
again: the summary says so and names the run. `gh` asks; without it, or without a passing run,
every check runs here. --here runs them here whatever GitHub says, and -k always does.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / "work"
LOGS = WORK / "test-logs"
TIMES = WORK / "test-times.json"
WINDOWS = os.name == "nt"
KINDS = ("cpu", "gpu", "heavy", "alone")
SKIPPED = 77            # the exit code CTest's SKIP_RETURN_CODE also reads as a skip
FAILURE_TAIL = 40       # lines of a failing check's output the terminal gets without --verbose


@dataclass
class Check:
    name: str
    argv: list
    kind: str
    cwd: Path = ROOT
    expect: str | None = None      # passes when the output holds this, as `| grep -q` did
    system: str | None = None      # "windows" or "posix" for one system's checks only
    here: bool = False             # checks this machine's own: the weights, or what it built


def binary(path):
    found = ROOT / path
    if WINDOWS and not found.exists():
        found = found.with_suffix(".exe")
    return str(found)


def py(script, *args, kind, system=None, here=False):
    return Check(" ".join((script, *args)), [sys.executable, str(ROOT / script), *args], kind,
                 system=system, here=here)


def exe(path, kind, system=None):
    """A fixture built here: what it runs is this machine's compiler's output."""
    return Check(path, [binary(path)], kind, system=system, here=True)


# The order is `make test`'s before this file, with CTest's two checks that `make test` lacked
# (the present's negative control and the daemon's view of the settings files) beside theirs.
CHECKS = [
    py("tests/engine/test_ffn_batch.py", "--gpu", kind="gpu"),
    py("tests/engine/test_device_pick.py", kind="gpu"),
    py("tests/engine/test_gemm_contract.py", kind="gpu"),
    py("tests/engine/test_denorm.py", kind="gpu"),
    py("tests/engine/test_input_fp16.py", kind="heavy"),
    py("tests/engine/test_compact_head.py", kind="heavy"),
    # The probe's network half once, short: network B at 640x360, two frames, through the
    # probe's own launch of src/cli/gpu_report_network.py (test_gpu_report_network.py checks it).
    Check("work/coopmat_probe: NR's kernels run here",
          [binary("work/coopmat_probe"), "--networks", "B", "--fields", "640x360", "--frames", "2",
           "--warm", "1", "--no-compare", "--no-profile"], "gpu",
          cwd=WORK, expect="NR's kernels (float16 8x16x16 at subgroup 32): run here"),
    exe("work/test_soft_cursor", "alone", system="windows"),
    exe("work/test_focus_gate", "alone", system="windows"),
    exe("work/test_settings_writer", "alone", system="windows"),
    exe("work/test_menu_hints", "alone", system="windows"),
    exe("work/test_input_guard", "alone", system="windows"),
    py("tests/daemon/test_daemon.py", kind="heavy"),
    py("tests/daemon/test_daemon_owner.py", kind="cpu"),
    py("tests/daemon/test_gpu_only.py", kind="cpu"),
    exe("work/test_daemon_c", "cpu"),
    py("tests/daemon/test_daemon_c.py", kind="heavy"),
    py("tests/ipc/test_gpu_transport.py", kind="cpu"),
    exe("work/test_gpu_rpc_linux", "cpu", system="posix"),
    # The GPU transport's export and import between two processes, Linux's descriptors; Windows' runs
    # in CTest's opt-in GPU smoke (gpu_win32_interop).
    py("tests/ipc/test_gpu_interop.py", kind="gpu", system="posix"),
    exe("work/test_surface_policy", "cpu"),
    # Built only with the layer's own build (CMake's NR_BUILD_LAYER), which MSVC's leaves out.
    exe("work/test_transfer_resources", "cpu", system="posix"),
    exe("work/test_settled", "cpu", system="posix"),
    exe("work/test_menu_rows", "alone", system="windows"),
    py("tests/overlay/test_menu_rows.py", kind="alone", system="windows"),
    exe("work/test_menu_persist", "alone", system="windows"),
    py("tests/layer/test_ui_mask.py", kind="heavy", system="posix"),
    py("tests/layer/test_present.py", kind="heavy", system="posix"),
    py("tests/layer/test_present.py", "--negative-control", kind="heavy", system="posix"),
    py("tests/layer/test_gpu_async.py", kind="heavy", system="posix"),
    py("tests/layer/test_temporal.py", kind="heavy"),
    py("tests/layer/test_toggle.py", kind="heavy"),
    py("tests/layer/test_panel.py", kind="alone"),     # reads the process list for daemons
    py("tests/daemon/test_spawn_exit.py", kind="cpu"),
    py("tests/daemon/test_settings_live.py", kind="cpu"),
    py("tests/layer/test_ui_resize.py", kind="cpu"),
    py("tests/checks/publish_check.py", kind="cpu"),
    py("tests/checks/claims_check.py", kind="cpu"),
    py("tests/checks/build_check.py", kind="cpu"),
    py("tests/packaging/test_release.py", kind="cpu"),
    py("tests/packaging/test_setup_proxy.py", kind="cpu"),
    py("tests/packaging/test_player_reports.py", kind="cpu"),
    # The Windows setup's own suites. They skip what needs Windows.
    py("tests/packaging/test_windows_wizard.py", kind="cpu"),
    py("tests/packaging/test_windows_launch.py", kind="cpu"),
    py("tests/packaging/test_windows_controls.py", kind="cpu"),
    py("tests/packaging/test_windows_wizard_bridge.py", kind="cpu"),
    py("tests/packaging/test_game_library.py", kind="cpu"),
    py("tests/packaging/test_nr_weights.py", kind="cpu"),
    py("tests/packaging/test_windows_setup.py", kind="alone"),   # runs the real installer on Windows
    py("tools/bench/frame_profile.py", "--tables", kind="cpu"),
    py("tests/engine/test_window_block.py", kind="gpu"),
    py("tests/engine/test_global_attention.py", kind="gpu"),
    py("tests/engine/test_gemm_residual.py", kind="gpu"),
    py("tests/engine/test_window_residual.py", kind="gpu"),
    py("tests/engine/test_window_attention.py", kind="gpu"),
    py("tests/engine/test_gemm_qkv.py", kind="gpu"),
    py("tests/engine/test_glue.py", kind="gpu"),
    py("tests/engine/test_ffn_fused.py", kind="gpu"),
    py("tests/engine/test_staged_partial.py", kind="gpu"),
    py("tests/engine/test_staged32.py", kind="gpu"),
    py("tests/engine/test_staged_packed.py", kind="gpu"),
    py("tests/engine/test_gemm_e4m3.py", kind="gpu"),
    py("tests/engine/test_gemm_by_column.py", kind="gpu"),
    py("tests/engine/test_prefer_tiled.py", kind="gpu"),
    py("tests/engine/test_gpu_report_network.py", kind="gpu"),
    py("tests/engine/test_epilogue.py", kind="gpu"),
    py("tests/engine/test_specialization.py", kind="gpu"),
    py("tests/engine/test_softmax_pack.py", kind="gpu"),
    py("tests/engine/test_qkv_fusion.py", kind="gpu"),
    py("tests/engine/test_scratch_arena.py", kind="heavy"),
    py("tests/engine/test_graph.py", kind="gpu"),
    py("tests/engine/test_frame_execution.py", kind="heavy"),
    py("tests/engine/test_image_preprocess.py", kind="gpu"),
    py("tests/engine/test_image_compose.py", kind="gpu"),
    py("tests/engine/test_image_stats.py", kind="gpu"),
    py("tests/engine/test_image_history.py", kind="gpu"),
    py("tests/engine/test_image_pipeline.py", "--full-model", kind="heavy"),
    py("tests/engine/test_resident.py", kind="heavy"),
    exe("work/test_weights_c", "cpu"),
    py("tests/engine/test_weights_c.py", kind="heavy"),
    exe("work/test_net_c", "cpu"),
    py("tests/engine/test_net_c.py", kind="heavy"),
    exe("work/test_image_c", "cpu"),
    py("tests/engine/test_image_c.py", kind="heavy"),
    py("tests/engine/test_opencl_xe2.py", kind="heavy"),
    py("tests/ref/test_frame_cache.py", kind="cpu"),
    # libnr_image as this machine built it, against NumPy; without it, NumPy alone.
    py("tests/ref/test_native_image.py", kind="cpu", here=True),
    py("tests/ref/test_topology.py", kind="cpu"),
    # The graph checks need the logical weights; without them, the rest alone.
    py("tests/ref/test_nr_model.py", kind="cpu", here=True),
    # With the weights, the network on the device (ResidentBackend); without them, a skip.
    py("tests/ref/test_temporal_controls.py", kind="heavy"),
    py("tests/ref/test_dump_raw.py", kind="alone"),    # a timing gate: an idle machine
    py("tests/ref/test_dump_geometry.py", kind="cpu"),
]


def shown(path):
    """A path as the repository names it, when it is in the repository."""
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def log_name(check):
    return re.sub(r"[^A-Za-z0-9._-]+", "_", check.name).strip("_") + ".log"


class Run:
    def __init__(self, args, times, total):
        self.args = args
        self.times = times
        self.total = total
        self.lock = threading.Lock()
        self.results = []                  # (check, status, seconds, log path)
        self.stopping = threading.Event()  # start nothing more: a failure under --fail-fast
        self.interrupted = threading.Event()  # a Ctrl-C: what ends now is not a result
        self.children = set()

    def run(self, check):
        """One check, its output into its log; the children stay in the terminal's process
        group, so a Ctrl-C reaches them and their daemons as it did under `make`."""
        if self.stopping.is_set():
            return
        log = LOGS / log_name(check)
        started = time.monotonic()
        code = None
        with open(log, "wb") as out:
            try:
                child = subprocess.Popen(check.argv, cwd=check.cwd,
                                         env=dict(os.environ, PYTHONUNBUFFERED="1"),
                                         stdin=subprocess.DEVNULL, stdout=out,
                                         stderr=subprocess.STDOUT)
            except OSError as error:
                out.write(f"could not start: {error}\n".encode())
            else:
                with self.lock:
                    self.children.add(child)
                try:
                    code = child.wait(timeout=self.args.timeout)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
                    out.write(f"\nkilled after {self.args.timeout:g} s\n".encode())
                    code = None
                finally:
                    with self.lock:
                        self.children.discard(child)
        seconds = time.monotonic() - started
        if self.interrupted.is_set():
            return                         # neither a result nor a time
        text = log.read_text(encoding="utf-8", errors="replace")
        if check.expect is not None:
            status = "PASS" if check.expect in text else "FAIL"
        else:
            status = {0: "PASS", SKIPPED: "SKIP"}.get(code, "FAIL")
        with self.lock:
            self.results.append((check, status, seconds, log))
            self.times[check.name] = round(seconds, 2)
            if self.args.verbose or status == "FAIL":
                lines = text.splitlines()
                cut = 0 if self.args.verbose else max(0, len(lines) - FAILURE_TAIL)
                print(f"\n----- {check.name} ({check.kind}) -----", flush=True)
                if cut:
                    print(f"... the last {FAILURE_TAIL} of {len(lines)} lines; "
                          f"the whole log: {shown(log)}")
                if lines:
                    print("\n".join(lines[cut:]), flush=True)
            exit_note = f"   (exit {code})" if status == "FAIL" and code is not None else ""
            print(f"[{len(self.results)}/{self.total}] {status} {seconds:6.1f} s  "
                  f"{check.kind:5}  {check.name}{exit_note}", flush=True)
        if status == "FAIL" and self.args.fail_fast:
            self.stopping.set()

    def gpu_queue(self, checks, width):
        """In the list's order, `width` at a time; a heavy check waits for the device to be
        free and holds all of it."""
        state = threading.Condition()
        running = [0]

        def body(check, slots):
            try:
                self.run(check)
            finally:
                with state:
                    running[0] -= slots
                    state.notify_all()

        threads = []
        for check in checks:
            slots = width if check.kind == "heavy" else 1
            with state:
                while running[0] + slots > width and not self.stopping.is_set():
                    state.wait(0.5)
                if self.stopping.is_set():
                    break
                running[0] += slots
            thread = threading.Thread(target=body, args=(check, slots), daemon=True)
            thread.start()
            threads.append(thread)
        for thread in threads:
            thread.join()

    def stop(self):
        self.interrupted.set()
        self.stopping.set()
        with self.lock:
            children = list(self.children)
        for child in children:
            try:
                child.kill()
            except OSError:
                pass


def default_jobs():
    configured = os.environ.get("NR_TEST_JOBS")
    if configured:
        return max(1, int(configured))
    return max(1, min(4, (os.cpu_count() or 2) - 1))


def execute(run, checks, args, times):
    if args.serial:
        for check in checks:
            run.run(check)
        return
    pool_checks = [c for c in checks if c.kind == "cpu"]
    # Longest first, by the last run's times; a check with no time yet goes first.
    pool_checks.sort(key=lambda c: -times.get(c.name, float("inf")))
    gpu_checks = [c for c in checks if c.kind in ("gpu", "heavy")]
    alone_checks = [c for c in checks if c.kind == "alone"]
    print(f"{len(checks)} checks: {len(pool_checks)} cpu in a pool of {args.jobs}, "
          f"{len(gpu_checks)} on the GPU queue {max(1, args.gpu_jobs)} at a time, "
          f"{len(alone_checks)} alone at the end. Logs in {shown(LOGS)}/",
          flush=True)
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs))
    gpu = threading.Thread(target=run.gpu_queue, args=(gpu_checks, max(1, args.gpu_jobs)),
                           daemon=True)
    try:
        futures = [pool.submit(run.run, check) for check in pool_checks]
        gpu.start()
        while gpu.is_alive():
            gpu.join(0.5)                  # a join with a timeout lets a Ctrl-C through
        for future in futures:
            while not future.done():
                time.sleep(0.2)
            future.result()
    except KeyboardInterrupt:
        run.stop()
        pool.shutdown(wait=False, cancel_futures=True)
        raise
    pool.shutdown(wait=True)
    for check in alone_checks:
        run.run(check)


GITHUB_WORKFLOW = "checks.yml"                  # .github/workflows/checks.yml
GITHUB_JOB = {"posix": "Linux", "windows": "Windows"}   # each job's name starts so
GITHUB_STEP = "run_tests.py --only cpu"         # and its step for the cpu checks holds this


def github_passed(system):
    """(run, commit) for a run of the workflow on GitHub that passed this system's cpu checks
    on the commit checked out here, or (None, why not). Only a clean tree counts, and only a run
    from a push or started by hand: a pull request's run tests a merge, not the commit."""
    def ask(*argv):
        try:
            done = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.TimeoutExpired):
            return None
        return done.stdout if done.returncode == 0 else None

    commit = (ask("git", "rev-parse", "HEAD") or "").strip()
    status = ask("git", "status", "--porcelain")
    if not commit or status is None:
        return None, "git cannot say which commit this is"
    if status.strip():
        return None, "the tree has changes beside its commit"
    listed = ask("gh", "run", "list", "--commit", commit, "--workflow", GITHUB_WORKFLOW,
                 "--json", "databaseId,event,status", "--limit", "20")
    if listed is None:
        return None, "gh could not ask GitHub"
    try:
        runs = json.loads(listed)
    except ValueError:
        return None, "gh's answer was not JSON"
    for found in runs:
        if found.get("event") not in ("push", "workflow_dispatch"):
            continue
        if found.get("status") != "completed":
            continue
        viewed = ask("gh", "run", "view", str(found["databaseId"]), "--json", "jobs")
        try:
            jobs = json.loads(viewed)["jobs"] if viewed else []
        except (ValueError, KeyError):
            continue
        for job in jobs:
            if not job.get("name", "").startswith(GITHUB_JOB[system]):
                continue
            if any(GITHUB_STEP in step.get("name", "") and step.get("conclusion") == "success"
                   for step in job.get("steps", [])):
                return (found["databaseId"], commit), None
    return None, f"GitHub has no passing run of {commit[:7]} on {GITHUB_JOB[system]}"


def interrupted(*_):
    raise KeyboardInterrupt


def main():
    parser = argparse.ArgumentParser(
        description="Run make test's checks: the cpu ones in a pool beside the GPU queue.")
    parser.add_argument("--only", help="comma-separated kinds: cpu, gpu (with heavy), heavy, "
                                       "alone")
    parser.add_argument("-k", action="append", default=[], metavar="TEXT",
                        help="only the checks whose name holds TEXT (repeatable)")
    parser.add_argument("--jobs", type=int, default=default_jobs(),
                        help="the cpu pool's size (NR_TEST_JOBS; default the cores less one, "
                             "at most 4)")
    parser.add_argument("--gpu-jobs", type=int,
                        default=int(os.environ.get("NR_TEST_GPU_JOBS", "1")),
                        help="light gpu checks at once (NR_TEST_GPU_JOBS; default 1)")
    parser.add_argument("--serial", action="store_true",
                        help="everything one at a time in the list's order, as make test was")
    parser.add_argument("--fail-fast", action="store_true", help="start nothing after a failure")
    parser.add_argument("--timeout", type=float, default=None, help="seconds a check may take")
    parser.add_argument("--here", action="store_true",
                        help="run the cpu checks here even where GitHub's run of this commit "
                             "passed them")
    parser.add_argument("--list", action="store_true", help="print the checks and their kinds")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="print every check's output whole when it ends; without it, one "
                             "line a check and the end of a failing one's output. Every log is "
                             "in work/test-logs either way")
    args = parser.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")

    system = "windows" if WINDOWS else "posix"
    checks = [c for c in CHECKS if c.system in (None, system)]
    if args.only:
        wanted = set()
        for kind in args.only.split(","):
            kind = kind.strip()
            if kind not in KINDS:
                parser.error(f"unknown kind {kind!r}; the kinds are {', '.join(KINDS)}")
            wanted |= {"gpu", "heavy"} if kind == "gpu" else {kind}
        checks = [c for c in checks if c.kind in wanted]
    if args.k:
        checks = [c for c in checks if any(text in c.name for text in args.k)]

    try:
        times = json.loads(TIMES.read_text())
    except (OSError, ValueError):
        times = {}

    if args.list:
        for c in checks:
            last = times.get(c.name)
            took = f"{last:6.1f} s" if last is not None else "       -"
            print(f"{c.kind:5}  {took}  {c.name}{'   (here)' if c.here else ''}")
        return 0
    if not checks:
        print("no checks selected")
        return 1

    on_github = []
    github = None
    elsewhere = [c for c in checks if c.kind == "cpu" and not c.here]
    if elsewhere and not args.here and not args.k:
        github, why = github_passed(system)
        if github:
            on_github = elsewhere
            skipped_ids = {id(c) for c in on_github}
            checks = [c for c in checks if id(c) not in skipped_ids]
            print(f"{len(on_github)} cpu checks passed on GitHub for {github[1][:7]} "
                  f"(run {github[0]}): not run again here; --here runs them", flush=True)
        else:
            print(f"the cpu checks run here: {why}", flush=True)
    github_note = (f"; {len(on_github)} more passed on GitHub (run {github[0]})"
                   if on_github else "")
    if not checks:
        print(f"\n===== nothing to run here{github_note} =====")
        return 0

    LOGS.mkdir(parents=True, exist_ok=True)
    if not WINDOWS:
        signal.signal(signal.SIGTERM, interrupted)
    run = Run(args, times, len(checks))
    started = time.monotonic()
    try:
        execute(run, checks, args, times)
    except KeyboardInterrupt:
        run.stop()
        print("\ninterrupted", flush=True)
        return 130
    finally:
        try:
            TIMES.write_text(json.dumps(dict(sorted(run.times.items())), indent=1) + "\n")
        except OSError:
            pass

    wall = time.monotonic() - started
    counts = {s: sum(1 for r in run.results if r[1] == s) for s in ("PASS", "SKIP", "FAIL")}
    not_run = len(checks) - len(run.results)
    print(f"\n===== {len(run.results)} checks in {int(wall // 60)} min {wall % 60:.0f} s: "
          f"{counts['PASS']} passed, {counts['SKIP']} skipped, {counts['FAIL']} failed"
          + (f", {not_run} not started" if not_run else "") + github_note + " =====")
    slowest = sorted(run.results, key=lambda r: -r[2])[:5]
    print("slowest: " + ", ".join(f"{c.name} {s:.0f} s" for c, _, s, _ in slowest))
    for c, status, _, log in run.results:
        if status == "SKIP":
            print(f"SKIPPED {c.name}   log: {shown(log)}")
    for c, status, _, log in run.results:
        if status == "FAIL":
            print(f"FAILED  {c.name}   log: {shown(log)}")
    return 1 if counts["FAIL"] or not_run else 0


if __name__ == "__main__":
    sys.exit(main())
