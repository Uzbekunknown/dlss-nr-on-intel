#!/usr/bin/env python3
"""GPU-shared decoupled async NR in nr_layer (`NR_LAYER_GPU_ASYNC=1`).

Exercises `nr_layer_async` + `layer_async.spv` inside a real `vkQueuePresentKHR`
via `work/test_present` against a live private `work/nr_daemon`:
  - verifies `flow=1` and `flow=0` paths launch, harvest, and apply cached NR edits;
  - verifies `NR_LAYER_GPU_ASYNC_CADENCE` and `NR_LAYER_GPU_ASYNC_INTERVAL_MS` parsing;
  - verifies present-thread submission stays non-blocking (`avg_submit < 5 ms`);
  - verifies clean teardown while a background RPC may still be in flight;
  - verifies `NR_LAYER_GPU_ASYNC=0` leaves the default synchronous GPU path untouched;
  - runs Khronos Validation + Synchronization Validation when installed (`NR_TEST_VALIDATION`
    defaults to auto-enable here when the validation layer manifest is present).
"""
from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
BINARY = ROOT / "work" / "test_present"
DAEMON = ROOT / "work" / "nr_daemon"
LAYER = ROOT / "work" / "layer-check"
WEIGHTS_B = ROOT / "work" / "mlxw" / "dlssnr-b-logical.safetensors"
SPV = ROOT / "work" / "layer_async.spv"

VALIDATION_DIRS = ("/usr/share/vulkan/explicit_layer.d",
                   "/usr/local/share/vulkan/explicit_layer.d")
VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation"
SUMMARY_RE = re.compile(
    r"\[nr_layer\] gpu-async summary: (\d+)x(\d+) flow=(\d+) cadence=(\d+) "
    r"interval=(\d+)ms presents=(\d+) applied=(\d+) launches=(\d+) harvests=(\d+) "
    r"avg_submit=([0-9.]+) ms avg_net=([0-9.]+) ms(?: copy_q=(-?\d+))?"
)
FAILURES = []


def check(name, ok, detail=""):
    print(f"  [{'ok  ' if ok else 'FAIL'}] {name}{'  ' + detail if detail else ''}", flush=True)
    if not ok:
        FAILURES.append(name)


def validation_dir():
    for d in VALIDATION_DIRS:
        if pathlib.Path(d, "VkLayer_khronos_validation.json").exists():
            return d
    return None


def validation_issues(text):
    seen = {}
    for line in (text or "").splitlines():
        m = re.search(r"Validation (?:Error|Warning): \[ ([A-Za-z0-9_-]+) \]", line)
        if m:
            seen[m.group(1)] = seen.get(m.group(1), 0) + 1
    return seen


def start_daemon(sock):
    settings = str(pathlib.Path(sock).parent / "nr_settings.json")
    proc = subprocess.Popen(
        [str(DAEMON), "--socket", sock, "--settings", settings, "--root", str(ROOT),
         "--preset", "B", "--render-scale", "0.4", "--temporal", "0", "--quiet"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    deadline = time.monotonic() + 30.0
    while time.monotonic() < deadline:
        if os.path.exists(sock):
            return proc
        if proc.poll() is not None:
            raise RuntimeError(f"nr_daemon exited early ({proc.returncode}): {proc.stderr.read()}")
        time.sleep(0.05)
    proc.terminate()
    raise TimeoutError("nr_daemon did not create its socket within 30s")


def run_present(sock, rounds, extent="640x360", stall=40, extra=None, validate=False):
    env = dict(os.environ,
               VK_LAYER_PATH=str(LAYER),
               ENABLE_NR_LAYER="1",
               NR_LAYER_SOCKET=sock,
               NR_LAYER_LIVE="1",
               NR_GPU_TRANSPORT="1",
               NR_TEST_PRESENT_EXTENT=extent,
               NR_TEST_STALL=str(stall),
               NR_TEST_PRESENT_QUEUE="same")
    for k in ("NR_LAYER_TRIGGER", "NR_TEST_NO_LAYER", "NR_LAYER_ASYNC",
              "NR_LAYER_GPU_ASYNC", "NR_LAYER_GPU_ASYNC_CADENCE",
              "NR_LAYER_GPU_ASYNC_INTERVAL_MS", "NR_LAYER_GPU_ASYNC_FLOW",
              "NR_LAYER_GPU_ASYNC_COPY_QUEUE", "NR_TEST_CLAIM_COPY_QUEUE"):
        env.pop(k, None)
    if extra:
        env.update(extra)
    if validate:
        vdir = validation_dir()
        if vdir:
            env["VK_LAYER_PATH"] = os.pathsep.join([env["VK_LAYER_PATH"], vdir])
            env["VK_LOADER_LAYERS_ENABLE"] = VALIDATION_LAYER
            env["VK_LAYER_VALIDATE_SYNC"] = "1"
            env["NR_TEST_TRANSFER_USAGE"] = "1"
    return subprocess.run([str(BINARY), str(rounds)], capture_output=True, text=True,
                          env=env, timeout=120)


def parse_summary(stderr):
    m = SUMMARY_RE.search(stderr or "")
    if not m:
        return None
    return {
        "w": int(m.group(1)), "h": int(m.group(2)),
        "flow": int(m.group(3)), "cadence": int(m.group(4)),
        "interval_ms": int(m.group(5)),
        "presents": int(m.group(6)), "applied": int(m.group(7)),
        "launches": int(m.group(8)), "harvests": int(m.group(9)),
        "avg_submit": float(m.group(10)), "avg_net": float(m.group(11)),
        "copy_q": int(m.group(12)) if m.group(12) is not None else -1,
    }


def main():
    if os.name == "nt":
        print("skip: Linux GPU-shared async present test")
        return 77
    missing = [str(p) for p in (BINARY, DAEMON, LAYER / "VkLayer_dlss_nr.json", WEIGHTS_B, SPV)
               if not p.exists()]
    if missing:
        print("skip: missing prerequisites: " + ", ".join(missing))
        return 77

    print("test_gpu_async: GPU-shared decoupled async NR in nr_layer", flush=True)
    with tempfile.TemporaryDirectory(prefix="nr-gpu-async-") as td:
        sock = str(pathlib.Path(td) / "nr.sock")
        daemon = start_daemon(sock)
        try:
            # 1. Warmup + default sync path check (NR_LAYER_GPU_ASYNC=0 stays sync).
            r_sync = run_present(sock, rounds=3, stall=10, extra={"NR_LAYER_GPU_ASYNC": "0"})
            check("sync baseline presents cleanly without async",
                  r_sync.returncode == 0 and parse_summary(r_sync.stderr) is None,
                  f"rc={r_sync.returncode}")

            # 2. Async with optical flow (flow=1, cadence=2) + Khronos sync validation if present.
            vdir = validation_dir()
            r_f1 = run_present(
                sock, rounds=25, stall=1500,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "1",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "2"},
                validate=(vdir is not None and os.environ.get("NR_TEST_VALIDATION", "1") != "0"),
            )
            s1 = parse_summary(r_f1.stderr)
            check("async flow=1 presents and logs summary",
                  r_f1.returncode == 0 and s1 is not None,
                  f"rc={r_f1.returncode}")
            if s1:
                check("async flow=1 launches, harvests, and applies",
                      s1["flow"] == 1 and s1["cadence"] == 2
                      and s1["launches"] >= 2 and s1["harvests"] >= 2 and s1["applied"] >= 10,
                      f"presents={s1['presents']} applied={s1['applied']} "
                      f"launches={s1['launches']} harvests={s1['harvests']}")
                check("async flow=1 present submit stays non-blocking (< 5 ms)",
                      s1["avg_submit"] < 5.0,
                      f"avg_submit={s1['avg_submit']:.2f} ms avg_net={s1['avg_net']:.2f} ms")
            if vdir and os.environ.get("NR_TEST_VALIDATION", "1") != "0":
                issues = validation_issues(r_f1.stderr)
                check("Khronos validation + sync validation (flow=1): 0 issues",
                      len(issues) == 0, str(issues) if issues else "clean")

            # 3. Shared copy queue (app claims sole transfer queue, like VKD3D-Proton) + validation.
            r_sh = run_present(
                sock, rounds=20, stall=1500,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "1",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "1", "NR_TEST_CLAIM_COPY_QUEUE": "1"},
                validate=(vdir is not None and os.environ.get("NR_TEST_VALIDATION", "1") != "0"),
            )
            ssh = parse_summary(r_sh.stderr)
            check("async shared copy queue (VKD3D-like) runs and harvests",
                  r_sh.returncode == 0 and ssh is not None
                  and ssh["harvests"] >= 2 and ssh["applied"] >= 5,
                  f"rc={r_sh.returncode} copy_q={ssh['copy_q'] if ssh else '?'} "
                  f"shared={'(shared)' in (r_sh.stderr or '')}")
            if vdir and os.environ.get("NR_TEST_VALIDATION", "1") != "0":
                issues_sh = validation_issues(r_sh.stderr)
                check("Khronos validation + sync validation (shared copy_q): 0 issues",
                      len(issues_sh) == 0, str(issues_sh) if issues_sh else "clean")

            # 4. Async without flow and with copy_queue disabled (flow=0, interval=30ms, copy_q=-1) + validation.
            r_f0 = run_present(
                sock, rounds=20, stall=1500,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "0",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "1", "NR_LAYER_GPU_ASYNC_INTERVAL_MS": "30",
                       "NR_LAYER_GPU_ASYNC_COPY_QUEUE": "0"},
                validate=(vdir is not None and os.environ.get("NR_TEST_VALIDATION", "1") != "0"),
            )
            s0 = parse_summary(r_f0.stderr)
            check("async flow=0 + interval=30ms + copy_q=-1 runs and harvests",
                  r_f0.returncode == 0 and s0 is not None
                  and s0["flow"] == 0 and s0["interval_ms"] == 30 and s0["copy_q"] == -1
                  and s0["harvests"] >= 1 and s0["applied"] >= 1,
                  f"rc={r_f0.returncode} summary={s0}")
            if vdir and os.environ.get("NR_TEST_VALIDATION", "1") != "0":
                issues0 = validation_issues(r_f0.stderr)
                check("Khronos validation + sync validation (flow=0, copy_q=-1): 0 issues",
                      len(issues0) == 0, str(issues0) if issues0 else "clean")

            # 5. Short burst teardown while background RPC is in flight.
            r_short = run_present(
                sock, rounds=2, stall=0,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "1",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "1"},
            )
            ss = parse_summary(r_short.stderr)
            check("clean teardown while background RPC is in flight",
                  r_short.returncode == 0 and ss is not None and ss["launches"] >= 1,
                  f"rc={r_short.returncode} summary={ss}")
        finally:
            daemon.terminate()
            try:
                daemon.wait(timeout=10)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait(timeout=5)

    if FAILURES:
        print(f"\n{len(FAILURES)} FAILED: " + ", ".join(FAILURES), flush=True)
        return 1
    print("\nall gpu-async layer checks passed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
