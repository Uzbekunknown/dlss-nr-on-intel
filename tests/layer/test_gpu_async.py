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

import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time
import uuid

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


def run_windows():
    fixture = ROOT / "work" / "test_gpu_present.exe"
    layer = ROOT / "work" / "nr_layer.dll"
    daemon_exe = ROOT / "work" / "nr_daemon.exe"
    missing = [str(p) for p in (fixture, layer, daemon_exe, WEIGHTS_B, SPV) if not p.exists()]
    if missing:
        print("skip: missing prerequisites: " + ", ".join(missing))
        return 77

    sdk = os.environ.get("VULKAN_SDK", "")
    val_manifest = pathlib.Path(sdk) / "Bin" / "VkLayer_khronos_validation.json" if sdk else None
    use_val = bool(val_manifest and val_manifest.is_file() and os.environ.get("NR_TEST_VALIDATION", "1") != "0")

    print("test_gpu_async: GPU-shared decoupled async NR in nr_layer (Windows)", flush=True)
    with tempfile.TemporaryDirectory(prefix="nr-gpu-async-win-") as td_s:
        td = pathlib.Path(td_s)
        endpoint = "\\\\.\\pipe\\nr-gpu-async-" + uuid.uuid4().hex
        settings = td / "nr_settings.json"
        settings.write_text(json.dumps({
            "render_scale": 0.4, "min_extent": 128, "profile": "standard", "temporal": 0.0,
        }), encoding="utf-8")
        dlog = td / "daemon.log"
        denv = {k: v for k, v in os.environ.items() if not k.upper().startswith(("NR_", "XMX_", "VK_"))}
        denv.update(NR_ROOT=str(ROOT), NR_GPU_IMAGE="1", NR_GPU_TRANSPORT="1", NR_INPUT_FP16="1",
                    NR_LAYER_SPAWNED=str(os.getpid()))
        if os.environ.get("XMX_OPENCL"):
            denv["XMX_OPENCL"] = os.environ["XMX_OPENCL"]
        log_fh = dlog.open("w", encoding="utf-8")
        daemon = subprocess.Popen(
            [str(daemon_exe), "--socket", endpoint, "--root", str(ROOT), "--settings", str(settings),
             "--preset", "B", "--render-scale", "0.4", "--min-extent", "128"],
            cwd=str(ROOT), env=denv, stdin=subprocess.DEVNULL, stdout=log_fh, stderr=subprocess.STDOUT,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        try:
            deadline = time.monotonic() + 45.0
            while time.monotonic() < deadline:
                if daemon.poll() is not None:
                    raise RuntimeError(f"nr_daemon exited early ({daemon.returncode}):\n"
                                       f"{dlog.read_text(encoding='utf-8', errors='replace')}")
                if "listening on " + endpoint in dlog.read_text(encoding="utf-8", errors="replace"):
                    break
                time.sleep(0.05)
            else:
                raise TimeoutError("nr_daemon did not become ready within 45s")

            manifest = td / "VkLayer_dlss_nr.json"
            manifest.write_text(json.dumps({
                "file_format_version": "1.0.0",
                "layer": {
                    "name": "VK_LAYER_dlssnr_intel", "type": "GLOBAL",
                    "library_path": str(layer), "api_version": "1.3.0",
                    "implementation_version": "1", "description": "GPU async layer check",
                },
            }), encoding="utf-8")
            trigger = td / "trigger"
            trigger.touch()

            def run_win(frames, pause_ms, ext1="640x360", ext2="800x450", extra=None, validate=False):
                env = {k: v for k, v in os.environ.items()
                       if not k.upper().startswith(("NR_", "XMX_", "VK_"))
                       and k.upper() not in ("ENABLE_NR_LAYER", "DISABLE_NR_LAYER")}
                lpaths = [str(manifest)]
                if validate and val_manifest and val_manifest.is_file():
                    lpaths.append(str(val_manifest))
                env.update(
                    NR_ROOT=str(ROOT), NR_LAYER_SOCKET=endpoint, NR_LAYER_TRIGGER=str(trigger),
                    NR_LAYER_LIVE="1", NR_LAYER_ASYNC="0", NR_LAYER_UI_MASK="0", NR_LAYER_SPAWN="0",
                    NR_GPU_IMAGE="1", NR_GPU_TRANSPORT="1", NR_INPUT_FP16="1",
                    VK_LAYER_PATH=os.pathsep.join(lpaths), VK_INSTANCE_LAYERS="VK_LAYER_dlssnr_intel",
                    ENABLE_NR_LAYER="1", DISABLE_VK_LAYER_VALVE_steam_fossilize_1="1",
                    DISABLE_VK_LAYER_VALVE_steam_overlay_1="1", VK_LOADER_DEBUG="error,warn",
                )
                if extra:
                    env.update(extra)
                cmd = [str(fixture), "--frames", str(frames), "--pause-ms", str(pause_ms),
                       "--extent", ext1, "--resize-extent", ext2]
                if validate:
                    cmd.append("--sync-validation")
                return subprocess.run(cmd, cwd=str(ROOT), env=env, capture_output=True, text=True,
                                      encoding="utf-8", errors="replace", timeout=120)

            def win_val_errors(stderr_text):
                return [l for l in (stderr_text or "").splitlines()
                        if l.startswith("validation ERROR:") and "Failed to open dynamic library" not in l]

            def parse_all_summaries(stderr_text):
                out = []
                for m in SUMMARY_RE.finditer(stderr_text or ""):
                    out.append({
                        "w": int(m.group(1)), "h": int(m.group(2)),
                        "flow": int(m.group(3)), "cadence": int(m.group(4)),
                        "interval_ms": int(m.group(5)),
                        "presents": int(m.group(6)), "applied": int(m.group(7)),
                        "launches": int(m.group(8)), "harvests": int(m.group(9)),
                        "avg_submit": float(m.group(10)), "avg_net": float(m.group(11)),
                        "copy_q": int(m.group(12)) if m.group(12) is not None else -1,
                    })
                return out

            r_sync = run_win(6, 5, extra={"NR_LAYER_GPU_ASYNC": "0"}, validate=use_val)
            check("sync baseline presents cleanly without async",
                  r_sync.returncode == 0 and parse_summary(r_sync.stderr) is None,
                  f"rc={r_sync.returncode}")

            r_f1 = run_win(
                24, 15,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "1",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "2"},
                validate=use_val,
            )
            s1_list = parse_all_summaries(r_f1.stderr)
            check("async flow=1 presents across swapchain resize and logs summaries",
                  r_f1.returncode == 0 and len(s1_list) == 2,
                  f"rc={r_f1.returncode} summaries={len(s1_list)}")
            if len(s1_list) == 2:
                check("async flow=1 launches, harvests, and applies on both extents",
                      all(s["flow"] == 1 and s["cadence"] == 2 and s["launches"] >= 2
                          and s["harvests"] >= 2 and s["applied"] >= 10 for s in s1_list),
                      str([(s["w"], s["h"], s["applied"], s["launches"], s["harvests"], s["copy_q"])
                           for s in s1_list]))
                check("async flow=1 present submit stays non-blocking (< 5 ms)",
                      all(s["avg_submit"] < 5.0 for s in s1_list),
                      str([round(s["avg_submit"], 2) for s in s1_list]))
            if use_val:
                errs = win_val_errors(r_f1.stderr)
                check("Khronos validation + sync validation (flow=1, resize): 0 errors",
                      "synchronization_validation=on" in r_f1.stdout and len(errs) == 0,
                      f"sync_on={'synchronization_validation=on' in r_f1.stdout} errs={len(errs)}")

            r_f0 = run_win(
                20, 15,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "0",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "1", "NR_LAYER_GPU_ASYNC_INTERVAL_MS": "30",
                       "NR_LAYER_GPU_ASYNC_COPY_QUEUE": "0"},
                validate=use_val,
            )
            s0_list = parse_all_summaries(r_f0.stderr)
            check("async flow=0 + interval=30ms + copy_q=-1 runs and harvests",
                  r_f0.returncode == 0 and len(s0_list) == 2
                  and all(s["flow"] == 0 and s["interval_ms"] == 30 and s["copy_q"] == -1
                          and s["harvests"] >= 1 and s["applied"] >= 1 for s in s0_list),
                  f"rc={r_f0.returncode} summaries={s0_list}")
            if use_val:
                errs0 = win_val_errors(r_f0.stderr)
                check("Khronos validation + sync validation (flow=0, copy_q=-1): 0 errors",
                      "synchronization_validation=on" in r_f0.stdout and len(errs0) == 0,
                      f"errs={len(errs0)}")

            r_short = run_win(
                2, 0,
                extra={"NR_LAYER_GPU_ASYNC": "1", "NR_LAYER_GPU_ASYNC_FLOW": "1",
                       "NR_LAYER_GPU_ASYNC_CADENCE": "1"},
                validate=use_val,
            )
            ss_list = parse_all_summaries(r_short.stderr)
            check("clean teardown while background RPC is in flight",
                  r_short.returncode == 0 and len(ss_list) == 2
                  and all(s["launches"] >= 1 for s in ss_list),
                  f"rc={r_short.returncode} summaries={ss_list}")
        finally:
            daemon.terminate()
            try:
                daemon.wait(timeout=10)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait(timeout=5)
            log_fh.close()

    if FAILURES:
        print(f"\n{len(FAILURES)} FAILED: " + ", ".join(FAILURES), flush=True)
        return 1
    print("\nall gpu-async layer checks passed (Windows)", flush=True)
    return 0


def main():
    if os.name == "nt":
        return run_windows()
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
