"""Local Windows release configuration, installation and observations.

Importing this module needs only Python's standard library. Checks never create a
Vulkan instance or run inference. Game/Steam process ownership belongs to the
launcher; this module never starts or kills either one.
"""
from __future__ import annotations

from collections import deque
import base64
from dataclasses import dataclass, field, replace
from datetime import datetime, timezone
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path
import platform
import queue
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time


SCHEMA_VERSION = 1
OWNER_NAME = ".windows-wizard-owner.json"
LIBRARIES = ("libxmx.dll", "libnr_image.dll", "libnr_alloc.dll", "nr_inproc.dll")
SHADERS = frozenset((
    "attention.spv", "attention_rows.spv", "ffn_fused.spv", "gemm_batched.spv",
    "gemm_coopmat.spv", "gemm_resident.spv", "gemm_staged.spv", "gemm_staged32.spv",
    "gemm_staged32_deep.spv", "gemm_staged_wide.spv", "gemm_tiled.spv",
    "global_attention.spv", "half_probe.spv", "history.spv", "resident.spv",
    "window_attention.spv", "window_block.spv", "image_preprocess.spv",
    "image_compose.spv", "image_stats.spv", "image_history.spv",
))
SOURCE_DIRS = ("engine", "ipc", "daemon", "layer", "ref", "cli")
# The layer the game's own architecture loads; the daemon and its libraries are always x64.
LAYERS = {"x64": "nr_layer.dll", "x86": "nr_layer32.dll"}
# DXVK as its release lays it out, x64/ and x32/, and the files it puts beside a game.
DXVK_DIRS = {"x64": "x64", "x86": "x32"}
DXVK_FILES = ("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")
# Beside every game as vulkan-1.dll: it gives the game NR's environment however the game is
# started (nr_vulkan_proxy.c), from ENV_FILE in the installation.
PROXIES = {"x64": "nr_vulkan_proxy.dll", "x86": "nr_vulkan_proxy32.dll"}
PROXY_NAME = "vulkan-1.dll"
ENV_FILE = "nr-env.txt"
# The variables set_pacing rewrites in ENV_FILE (Profile.nr_async, nr_every, gpu_image_path,
# preset, change_metric and compute_backend), and the most presents one network frame
# may cover in the window. XMX_PREFER_TILED is kept here as 0 so any older nr-env.txt clears it.
PACING = ("NR_LAYER_LIVE", "NR_LAYER_ASYNC", "NR_GPU_IMAGE", "NR_GPU_TRANSPORT", "NR_GPU_ONLY",
          "NR_PRESET", "NR_CHANGE_METRIC", "XMX_PREFER_TILED", "XMX_OPENCL")
MAX_EVERY = 4
# Compute backends offered in setup and the in-game panel, mapping to XMX_OPENCL=0|1|fast.
BACKENDS = ("vulkan", "opencl", "opencl-fast")
BACKEND_OPENCL_ENV = {"vulkan": "0", "opencl": "1", "opencl-fast": "fast"}
# The networks nvngx_dlssnr.dll carries, which NR_PRESET picks (notes/phase72-preset-b.md): A, the
# original, and B, the faster one, from 310.9.16.0 on. Each one's logical weights, and their count.
PRESETS = {"A": ("work/mlxw/dlssnr-logical.safetensors", 649),
           "B": ("work/mlxw/dlssnr-b-logical.safetensors", 281)}
PRESET_B_SINCE = (310, 9, 16, 0)
# Where the proxy lists the folders the game was started in, for DXVK's first log there.
START_FOLDERS = "start-folders.txt"
# In the game's dlss-nr folder: what NR put beside the game, and the game's own files it set
# aside to do so, which Remove NR puts back.
GAME_FILES = "game-files.json"
GAME_BACKUP = "game-backup"
# DirectX 12, through the game's own XeSS (src/xess/nr_xess.c): NR's libxess.dll, XESS_PROXY in a
# release, goes in front of the game's, which stays beside it as XESS_ORIGINAL. It reads
# XESS_SETTINGS there, and from the ENV_FILE named in them starts the daemon, as the layer does in a
# Vulkan game; the trigger in it turns NR on and off. It writes XESS_LOG beside itself.
XESS_PROXY = "nr_xess.dll"
XESS_NAME = "libxess.dll"
# How deep under the game's executable `xess_libraries` looks for it where no known place has it.
XESS_DEPTH = 4
XESS_ORIGINAL = "libxess_nr_orig.dll"
XESS_SETTINGS = "nr-xess.txt"
XESS_LOG = "nr-xess.log"
# The XeSS versions the proxy has run in a game: Hogwarts Legacy's 2.0.2.53 (2026-10-28 and -30),
# and OptiScaler 0.9.4's 2.0.2.68 (2026-11-05).
TESTED_XESS = ("2.0.2",)
# DirectX 12 through FSR 3.1, for a game with no XeSS (src/xess/nr_ffx.c): NR's
# amd_fidelityfx_dx12.dll, FFX_PROXY in a release, goes in front of the FidelityFX API's DLL the
# game loads, which stays beside it under its name with _nr_orig before .dll (`ffx_original`). It
# reads XESS_SETTINGS and writes XESS_LOG beside itself, as NR's libxess.dll does. The FidelityFX
# SDK 1.1's name first, then SDK 2.0's loader, which keeps the upscaler in a DLL of its own.
FFX_PROXY = "nr_ffx.dll"
FFX_NAMES = ("amd_fidelityfx_dx12.dll", "amd_fidelityfx_loader_dx12.dll")
# The FidelityFX API versions the proxy has run in a game: Hogwarts Legacy's 1.0.1.41314.
TESTED_FFX = ("1.0.1",)
# Which of a DirectX 12 game's upscalers NR stands in front of (`_d3d12_target`): "auto" takes
# XeSS where the game has it, which an Arc runs on its matrix units, else FSR 3.1, and OptiScaler's
# custom upscaler where OptiScaler is set to one; "xess" or "fsr" takes that one, the custom
# upscaler counting as FSR.
UPSCALERS = ("auto", "xess", "fsr")
# OptiScaler (github.com/optiscaler/OptiScaler) takes a DirectX 12 game's DLSS, FSR or XeSS and
# upscales with XeSS unless its OptiScaler.ini says otherwise, from the libxess.dll it loads
# (issue #38). NR's goes in front of that one, so NR runs after OptiScaler's XeSS, whichever
# upscaler the game itself offers. OptiScaler's own menu opens on Insert, as NR's panel does,
# unless its ShortcutKey names another key.
OPTISCALER_INI = "OptiScaler.ini"
OPTISCALER_FOLDER = "OptiScaler"
OPTISCALER_ON_INSERT = ("auto", "", "0x2d", "45")
# OptiScaler v10's custom upscalers (#53): a FidelityFX API upscaler's DLL in custom\<name>\ffx
# under OptiScaler's own folder, chosen by Dx12Upscaler=<name>, the folder's name in any case, where
# <name> is none of OptiScaler's own upscalers (OPTISCALER_UPSCALERS, which it reads first). It
# takes FFX_CUSTOM_NAME there, else the first .dll the folder lists, and calls it by the FidelityFX
# API's names, as a game calls its amd_fidelityfx_dx12.dll. Its hooks take over any DLL whose name
# ends in a FidelityFX SDK name, from any folder, so NR's could not load the upscaler's under that
# name from a folder of its own: NR's takes the DLL's place and name, and the upscaler's stays
# beside it under `ffx_original`'s, as a game's FidelityFX DLL does; its other files stay as they
# are (XMX-SR's fsr-original.dll and nvngx_dlss.dll).
OPTISCALER_CUSTOM = ("custom", "ffx")
FFX_CUSTOM_NAME = "amd_fidelityfx_upscaler_dx12.dll"
OPTISCALER_UPSCALERS = ("auto", "xess", "xess_12", "fsr21", "fsr21_12", "fsr22", "fsr22_12", "ffx", "ffx_12",
                        "fsr31", "fsr31_12", "dlss", "dlss_12", "dlssd")
# OptiScaler v10's ASI plugin (src/dx12/nr_opti.c, Plugin API v3): dlss-nr.asi goes into
# OptiScaler's plugins folder (default OptiScaler\plugins\) and keeps NR's settings, log and
# upscaler DLL copies in a folder of its stem beside it (dlss-nr\). Registers "NR + XeSS" and
# "NR + FSR" and an NR tab in OptiScaler's menu without renaming any DLL of the game or OptiScaler.
OPTI_PLUGIN = "dlss-nr.asi"
OPTI_PLUGIN_DIR = "dlss-nr"
OPTI_PLUGIN_UPSCALERS = ("nr + xess", "nr + fsr")
OPTI_PLUGIN_COPIES = ("libxess_nr_orig.dll", "amd_fidelityfx_upscaler_dx12_nr_orig.dll")
OPTI_DLL_NAMES = ("dxgi.dll", "winmm.dll", "d3d12.dll", "dbghelp.dll", "version.dll",
                  "wininet.dll", "winhttp.dll", "nvngx.dll", "optiscaler.dll")
RUNTIME_MODULES = (
    "src/daemon/nr_daemon.py", "src/daemon/nr_alloc.py", "src/ipc/nr_pipe.py",
    "src/daemon/nr_paths.py", "src/daemon/nr_knobs.py", "src/ref/nr_frame.py",
    "src/daemon/nr_daemon_owner.py", "src/ipc/nr_gpu_transport.py",
    "src/ref/nr_model.py", "src/ref/nr_topology.py", "src/ref/nr_image.py",
    "src/ref/image_io.py",
    "src/engine/xmx.py", "src/engine/xmxres.py", "scripts/get_weights.py", "scripts/unpack_preset.py",
    "src/engine/gpu_image_pipeline.py", "src/engine/gpu_image_preprocess.py",
    "src/engine/gpu_image_compose.py", "src/engine/gpu_image_stats.py", "src/engine/gpu_image_history.py",
    "work/mlx-dlss/python/mlxdlss/features.py",
    "work/mlx-dlss/python/mlxdlss/tools/extract_dlssnr_weights.py",
    "work/mlx-dlss/python/mlxdlss/tools/unpack_dlssnr_weights.py",
    "LICENSE", "NOTICE", "work/mlx-dlss/LICENSE",
)
MAX_OUTPUT = 256 * 1024
MAX_LOG_READ = 1024 * 1024
MAX_LOG_TAIL = 64 * 1024
_LOG_STATES = {}
_LOG_LOCK = threading.Lock()


@dataclass
class Profile:
    root: Path
    python: Path
    game_exe: Path
    dll: Path | None = None
    api: str = "vulkan"
    game_args: list[str] = field(default_factory=list)
    disable_fossilize: bool = True
    launch_mode: str = "direct"
    steam_app_id: str = ""
    # How frames go through the network, read by the layer when the game starts:
    # NR_LAYER_ASYNC, the network working while the game draws its next frame, and
    # NR_LAYER_LIVE, every how many presents one goes through it.
    nr_async: bool = False
    nr_every: int = 1
    # Frames kept on the GPU from capture to the screen: on unless turned off, since 0.0.2 (the
    # owner, 2026-10-31). Where a game cannot keep them there, NR takes its usual path (issue #17).
    gpu_image_path: bool = True
    # The network, NR_PRESET: one of PRESETS, read by the daemon when the game starts it.
    preset: str = "A"
    # For DirectX 12, the upscaler NR stands in front of: one of UPSCALERS. The setup window sends
    # none, so "auto"; a request may name one, for a game with both.
    upscaler: str = "auto"
    # **Whether the corner window draws the two frame-time graphs.** 1 by default, which is what a
    # counter in a corner looks best with: the number without the shape behind it says the last
    # second averaged 14 ms and never says whether it stuttered. The panel always draws them; this
    # is the corner alone, and it reaches the panel as `menu_graphs` in the settings file rather
    # than through the environment - see `write_settings` below.
    menu_graphs: int = 1
    # Where the frame counter goes: 0 the panel alone, 1-4 the four corners. Written as
    # `menu_counter` in the settings file, read by the panel like `menu_graphs` above.
    #
    # **Zero, matching the panel's own default** (`load_settings`: absent means the panel alone,
    # because "a counter nobody asked for must not appear over a game"). This was 1, which made a
    # fresh install disagree with itself: the window said "top right corner" while the panel -
    # which is what actually draws - said panel-only, and the first touch of the window wrote 1
    # and put a counter over a game nobody had asked to see it over.
    menu_counter: int = 0
    # NR_CHANGE_METRIC: how much NR changed each frame, in the daemon's log, for players' reports.
    # Off unless asked for (the owner, 2026-11-15): 0.3 ms of a 1280x720 frame, 1-1.5 at 1920x1080.
    change_metric: bool = False
    # XMX_OPENCL: compute backend ("vulkan", "opencl" bit-exact Xe2, or "opencl-fast" no-e4m3 Xe2).
    # OpenCL modes load OpenCL.dll at runtime and fall back cleanly to Vulkan if unsupported.
    compute_backend: str = "vulkan"
    # For DirectX 12, the experimental speed-up: the network answers every other frame at most and
    # its change is carried along the game's motion to the frames between (XESS_SETTINGS' `cache=`,
    # src/xess/nr_xess.c). Off unless chosen.
    nr_cache: bool = False
    # With the speed-up, each new answer of the network faded in over the frames until the next
    # (`cache_fade=1`), where it otherwise replaces the last at once: fine detail pulses less, and
    # most of the speed-up goes (Hogwarts Legacy, 1920x1080, every other frame: 16.7 frames a
    # second against 18.8, and 16.2 with the network on every frame). A choice of its own, off
    # unless chosen (the owner, 2026-11-20).
    nr_cache_fade: bool = False
    # For DirectX 12, decoupled non-blocking shrink-async (`async=0|1`, `async_max_lag=N`).
    nr_dx12_async: bool = False
    nr_dx12_async_lag: int = 2
    # For DirectX 12, run work/nr_inproc.dll inside the game process instead of spawning nr_daemon.exe.
    nr_dx12_inproc: bool = True

    def __post_init__(self):
        self.root = Path(self.root).expanduser().resolve()
        self.python = Path(self.python).expanduser().resolve()
        self.game_exe = Path(self.game_exe).expanduser().resolve()
        self.dll = Path(self.dll).expanduser().resolve() if self.dll else None
        self.game_args = list(self.game_args)

    def to_dict(self):
        return {"root": str(self.root), "python": str(self.python),
                "game_exe": str(self.game_exe), "dll": str(self.dll) if self.dll else None,
                "api": self.api, "game_args": list(self.game_args),
                "disable_fossilize": self.disable_fossilize,
                "launch_mode": self.launch_mode, "steam_app_id": self.steam_app_id,
                "nr_async": self.nr_async, "nr_every": self.nr_every,
                "gpu_image_path": self.gpu_image_path, "preset": self.preset,
                "upscaler": self.upscaler, "change_metric": self.change_metric,
                "compute_backend": self.compute_backend,
                "menu_graphs": self.menu_graphs, "menu_counter": self.menu_counter,
                "nr_cache": self.nr_cache, "nr_cache_fade": self.nr_cache_fade,
                "nr_dx12_async": self.nr_dx12_async,
                "nr_dx12_async_lag": self.nr_dx12_async_lag,
                "nr_dx12_inproc": self.nr_dx12_inproc}

    @classmethod
    def from_dict(cls, values):
        if not isinstance(values, dict):
            raise ValueError("Profile must be a JSON object")
        arguments = values.get("game_args", [])
        if not isinstance(arguments, list) or any(not isinstance(arg, str) for arg in arguments):
            raise ValueError("game_args must be a list of strings")
        fossilize = values.get("disable_fossilize", True)
        if not isinstance(fossilize, bool):
            raise ValueError("disable_fossilize must be a boolean")
        pipelined = values.get("nr_async", False)
        if not isinstance(pipelined, bool):
            raise ValueError("nr_async must be a boolean")
        gpu_image_path = values.get("gpu_image_path", True)
        if not isinstance(gpu_image_path, bool):
            raise ValueError("gpu_image_path must be a boolean")
        every = values.get("nr_every", 1)
        if isinstance(every, bool) or not isinstance(every, int) or not 1 <= every <= MAX_EVERY:
            raise ValueError(f"nr_every must be a whole number from 1 to {MAX_EVERY}")
        # A profile from before the presets ran A, the only network there was.
        preset = values.get("preset", "A")
        if not isinstance(preset, str) or preset not in PRESETS:
            raise ValueError("preset must be one of " + ", ".join(PRESETS))
        upscaler = values.get("upscaler") or "auto"
        if not isinstance(upscaler, str) or upscaler not in UPSCALERS:
            raise ValueError("upscaler must be one of " + ", ".join(UPSCALERS))
        # A profile from before the checkbox measured nothing: off.
        change_metric = values.get("change_metric", False)
        if not isinstance(change_metric, bool):
            raise ValueError("change_metric must be a boolean")
        # Compute backend: "vulkan", "opencl", or "opencl-fast". Legacy profiles carried a boolean
        # `opencl_xe2` (and deprecated `prefer_tiled`, ignored here so older profiles still load).
        if "compute_backend" in values:
            compute_backend = values["compute_backend"]
            if not isinstance(compute_backend, str) or compute_backend not in BACKENDS:
                raise ValueError("compute_backend must be one of " + ", ".join(BACKENDS))
        else:
            opencl_xe2 = values.get("opencl_xe2", False)
            if not isinstance(opencl_xe2, bool):
                raise ValueError("opencl_xe2 must be a boolean")
            compute_backend = "opencl" if opencl_xe2 else "vulkan"
        # The panel's two preferences, which `to_dict` writes and this must read back: a
        # profile that carried them and came back through a pacing save used to return
        # with the defaults, so `discover` handed the window a stale counter place.
        graphs = values.get("menu_graphs", 1)
        if isinstance(graphs, bool) or not isinstance(graphs, int) or graphs not in (0, 1):
            raise ValueError("menu_graphs must be 0 or 1")
        # **Zero when absent, matching the panel.** Every profile written before this key
        # existed says nothing about a corner, and `load_settings` in the panel reads a missing
        # `menu_counter` as "the panel alone" - so a default of 1 here made the window say "top
        # left" over a panel that was drawing nothing, and the first click on either new
        # checkbox wrote that 1 into the file: a counter over the game nobody asked for.
        counter = values.get("menu_counter", 0)
        if isinstance(counter, bool) or not isinstance(counter, int) or not 0 <= counter <= 4:
            raise ValueError("menu_counter must be a whole number from 0 to 4")
        cached = values.get("nr_cache", False)
        if not isinstance(cached, bool):
            raise ValueError("nr_cache must be a boolean")
        # A profile from before the choice faded nothing in: the proxy's own default since then.
        faded = values.get("nr_cache_fade", False)
        if not isinstance(faded, bool):
            raise ValueError("nr_cache_fade must be a boolean")
        dx12_async = values.get("nr_dx12_async", False)
        if not isinstance(dx12_async, bool):
            raise ValueError("nr_dx12_async must be a boolean")
        dx12_async_lag = values.get("nr_dx12_async_lag", 2)
        if isinstance(dx12_async_lag, bool) or not isinstance(dx12_async_lag, int) or not 0 <= dx12_async_lag <= 32:
            raise ValueError("nr_dx12_async_lag must be a whole number from 0 to 32")
        dx12_inproc = values.get("nr_dx12_inproc", True)
        if not isinstance(dx12_inproc, bool):
            raise ValueError("nr_dx12_inproc must be a boolean")
        return cls(root=Path(values.get("root") or Path(__file__).resolve().parents[2]),
                   python=Path(values.get("python") or sys.executable),
                   game_exe=Path(values.get("game_exe") or "."),
                   dll=Path(values["dll"]) if values.get("dll") else None,
                   api=values.get("api", "vulkan"), game_args=arguments,
                   disable_fossilize=fossilize, launch_mode=values.get("launch_mode", "direct"),
                   steam_app_id=str(values.get("steam_app_id") or ""),
                   nr_async=pipelined, nr_every=every, gpu_image_path=gpu_image_path,
                   preset=preset, upscaler=upscaler, change_metric=change_metric,
                   compute_backend=compute_backend,
                   menu_graphs=graphs, menu_counter=counter, nr_cache=cached,
                   nr_cache_fade=faded, nr_dx12_async=dx12_async,
                   nr_dx12_async_lag=dx12_async_lag, nr_dx12_inproc=dx12_inproc)


def profile_path(root):
    return Path(root) / "work/windows-profile.json"


def _read_json(path, limit=1024 * 1024):
    with Path(path).open("rb") as handle:
        raw = handle.read(limit + 1)
    if len(raw) > limit:
        raise ValueError(f"JSON file is too large: {path}")
    return json.loads(raw.decode("utf-8-sig"))


def _atomic_json(path, values):
    """Replace `path` with `values`, retrying the rename while another process holds it.

    On Windows `Path.replace` is MoveFileEx(REPLACE_EXISTING), which fails with
    WinError 5 - permission denied, not "busy" - while any other process has the
    destination open without FILE_SHARE_DELETE. That is the normal state here: the
    layer's bridge reads the settings file, the daemon polls it, and a person may
    have it open in an editor. Linux's rename(2) never fails for a reader, which is
    why this only shows up on Windows.

    Three tries, 50 ms apart: long enough to outlast one daemon poll, short enough
    that a genuinely held file is reported rather than hung on. The message names
    the cause, because "WinError 5" beside a settings slider says nothing about the
    editor the user forgot.
    """
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(prefix=".nr-json-", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as handle:
            json.dump(values, handle, ensure_ascii=False, indent=2)
            handle.write("\n")
        for attempt in range(3):
            try:
                Path(temporary).replace(path)
                return
            except PermissionError:
                if attempt == 2:
                    raise PermissionError(
                        f"{path} is open in another program; close it and try again") from None
                time.sleep(0.05)
    finally:
        Path(temporary).unlink(missing_ok=True)


def _runtime_knobs():
    """Read the same standard-library-only catalogue used by Linux nr-panel.

    The backend lives in src/tools in a checkout and in scripts in a release.
    Neither location needs NumPy, a selected game or a running daemon to describe
    the controls. Keep the panel's normal slider ranges distinct from the wider
    ranges accepted by the daemon, so existing advanced values survive a refresh.
    """
    here = Path(__file__).resolve().parent
    candidates = (here.parent / "src/daemon/nr_knobs.py", here.parents[1] / "src/daemon/nr_knobs.py")
    source = next((path for path in candidates if path.is_file()), None)
    if source is None:
        raise ValueError("The release is missing its runtime control catalogue")
    spec = importlib.util.spec_from_file_location("_nr_windows_knobs", source)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    knobs = []
    per_knob_choices = getattr(module, "CHOICES", {})
    for knob in module.KNOBS:
        high = {"min_extent": 4096.0, "release": 255.0}.get(knob.name, knob.high)
        choices = None
        if knob.kind == "choice":
            # `profile` is the profile table; `weights` names a model. One map in the catalogue
            # keeps both the wizard and the panel reading the same list.
            choices = list(per_knob_choices.get(knob.name, module.PROFILES))
        knobs.append({"name": knob.name, "label": knob.label, "kind": knob.kind,
                      "low": knob.low, "high": knob.high, "step": knob.step,
                      "default": knob.default, "summary": knob.summary, "detail": knob.detail,
                      "runtime_low": knob.low, "runtime_high": high,
                      "choices": choices})
    return knobs


def settings_path(root):
    """Only the settings belonging to this release, never an inherited NR_ROOT."""
    root = Path(root).expanduser().resolve()
    if not root.is_dir():
        raise ValueError("The release root does not exist")
    work = root / "work"
    path = work / "nr_settings.json"
    if (work.is_symlink() or getattr(work, "is_junction", lambda: False)()
            or (work.exists() and not work.is_dir())
            or _canonical(work) != _canonical(root) + "/work"):
        raise ValueError("The release work directory is not an owned regular directory")
    if path.is_symlink() or (path.exists() and not path.is_file()):
        raise ValueError("The release settings path is not an owned regular file")
    return path


def _settings_document(root):
    path = settings_path(root)
    values = _read_json(path) if path.exists() else {}
    if not isinstance(values, dict):
        raise ValueError("Settings must be a JSON object")
    return path, values


def _validated_settings(values, knobs):
    effective = {}
    for knob in knobs:
        name = knob["name"]
        value = values.get(name, knob["default"])
        if knob["kind"] == "choice":
            # None is the unset choice, not a wrong one: `weights` defaults to "follow the
            # installer's network choice" (`NR_PRESET`), which no single name spells. A value
            # that IS given must still be one of the choices.
            if value is not None and value not in knob["choices"]:
                raise ValueError(f"{name} must be one of {', '.join(knob['choices'])}")
        else:
            if isinstance(value, bool):
                raise ValueError(f"{name} must be a number, not a boolean")
            try:
                value = float(value)
            except (TypeError, ValueError, OverflowError):
                raise ValueError(f"{name} must be a finite number") from None
            if not math.isfinite(value) or not knob["runtime_low"] <= value <= knob["runtime_high"]:
                raise ValueError(f"{name} must be between {knob['runtime_low']:g} and {knob['runtime_high']:g}")
        effective[name] = value
    return effective


def _settings_result(path, values, knobs):
    effective = _validated_settings(values, knobs)
    return {"ok": True, "error": None, "path": str(path), "settings": effective,
            "knobs": knobs, "defaults": {knob["name"]: knob["default"] for knob in knobs},
            "explicit_keys": [knob["name"] for knob in knobs if knob["name"] in values],
            "warnings": [], "apply": "next_frame", "game_restart_required": False,
            "processing_confirmed": False}


def get_settings(root):
    """Describe validated saved values; this is not a daemon acknowledgement."""
    path, values = _settings_document(root)
    result = _settings_result(path, values, _runtime_knobs())
    # The networks this release can measure, by name, so the window's speed-test chooser can
    # offer what is here and grey what is not. Root-scoped like the rest of the settings, and
    # read from the same check everything else uses - a second copy of "is this a whole model"
    # is how the two would start disagreeing about whether B can be run.
    result["presets"] = {name: _weights_state_file(Path(root) / PRESETS[name][0])["ready"]
                         for name in PRESETS}
    return result


def save_settings(root, changes):
    """Merge only changed controls with the latest document and replace atomically.

    Unknown existing keys belong to other tools and are retained. A settings save
    does not install a game, save a launch profile, start NR or change its trigger.
    """
    if not isinstance(changes, dict):
        raise ValueError("Settings changes must be a JSON object")
    knobs = _runtime_knobs()
    known = {knob["name"] for knob in knobs}
    unknown = set(changes) - known
    if unknown:
        raise ValueError("Unknown runtime controls: " + ", ".join(sorted(unknown)))
    path, values = _settings_document(root)
    values.update(changes)
    effective = _validated_settings(values, knobs)
    # Store numbers as numbers even when an existing command-line tool supplied
    # a numeric string; never write bool, NaN or Infinity for a runtime control.
    for name in changes:
        values[name] = effective[name]
    if changes:
        _atomic_json(path, values)
    return _settings_result(path, values, knobs)


def reset_settings(root, names=None):
    """Write explicit daemon defaults so a live daemon really changes its values.

    Deleting a key cannot reset a running daemon: Settings.refresh deliberately
    keeps its previous value when that key is absent from the next document.
    """
    knobs = _runtime_knobs()
    defaults = {knob["name"]: knob["default"] for knob in knobs}
    if names is None:
        names = list(defaults)
    if not isinstance(names, list) or any(not isinstance(name, str) for name in names):
        raise ValueError("Reset controls must be a list of names")
    unknown = set(names) - defaults.keys()
    if unknown:
        raise ValueError("Unknown runtime controls: " + ", ".join(sorted(unknown)))
    return save_settings(root, {name: defaults[name] for name in names})


# The panel's own preferences, which are in the settings file but are not runtime knobs: the
# daemon never reads them, so they do not go through `save_settings` and its knob table. The
# setup window offers one of them - whether the corner counter draws the frame graphs - because
# a player setting up a game has no panel open to change it in. The panel writes the same key
# when the row is used, so the two cannot disagree: one file, one meaning, whoever wrote it last.
PANEL_PREFERENCES = {"menu_graphs": (0, 1), "menu_counter": (0, 4)}


def save_panel_preferences(root, changes):
    """Merge panel preferences into the settings document, leaving every other key as it was.

    Separate from `save_settings` on purpose. That one validates against the knob table and
    refuses anything it does not know - correctly, because a knob name that is not there is a
    caller's mistake. These keys are not knobs: `menu_counter` and `menu_graphs` are read by the
    panel in the game's process, and a daemon never looks at them.

    An unknown key is refused here too, and a value is checked against its range, so a typo in
    the window fails at the window rather than writing a key nothing reads.
    """
    if not isinstance(changes, dict):
        raise ValueError("Panel preferences must be a JSON object")
    unknown = set(changes) - set(PANEL_PREFERENCES)
    if unknown:
        raise ValueError("Unknown panel preferences: " + ", ".join(sorted(unknown)))
    for name, value in changes.items():
        if isinstance(value, bool) or not isinstance(value, int):
            raise ValueError(f"{name} must be an integer")
        low, high = PANEL_PREFERENCES[name]
        if not low <= value <= high:
            raise ValueError(f"{name} must be between {low} and {high}")
    path, values = _settings_document(root)
    values.update(changes)
    _atomic_json(path, values)
    return {"ok": True, "error": None, "path": str(path), "panel": dict(changes)}


def load_profile(root, adopt=False):
    """The saved profile, with what was changed in a DirectX 12 game since (`_follow_game`). `adopt`,
    for the window as it opens, saves that as setup's own word: what the window shows is what its next
    change is measured against, and a choice it moves back is a change. The game's file stays as it is."""
    path = profile_path(root)
    if not path.exists():
        return None
    profile = Profile.from_dict(_read_json(path))
    if _canonical(profile.root) != _canonical(root):
        raise ValueError("Saved profile belongs to a different release root")
    followed, edits = _follow_game(profile)
    if adopt and followed != profile:
        try:
            save_profile(followed)
            _rewrite_choice_lines(followed, edits, game=False)
        except (OSError, ValueError):
            pass   # said again at the next look
    return followed


def save_profile(profile):
    # A Steam configuration an earlier setup left does not hold the profile: its wrapper
    # starts the game from a snapshot of its own (windows_launch._ensure_steam_profile).
    _atomic_json(profile_path(profile.root), profile.to_dict())
    return {"ok": True, "error": None, "path": str(profile_path(profile.root)),
            "profile": profile.to_dict()}


def _canonical(path):
    return os.path.normcase(str(Path(path).resolve())).replace("\\", "/").rstrip("/")


def installed_path(profile):
    return profile.game_exe.parent / "dlss-nr"


def _clean_environment():
    values = {key: value for key, value in os.environ.items()
              if not key.upper().startswith(("NR_", "XMX_", "VK_"))
              and key.upper() not in ("ENABLE_NR_LAYER", "DISABLE_NR_LAYER")}
    # A release's compatibility choice is explicit; other Steam layers retain
    # their normal implicit-loader configuration, including the overlay.
    values.pop("DISABLE_VK_LAYER_VALVE_steam_fossilize_1", None)
    return values


def layer_environment(profile):
    """NR's own variables: what a launch adds to the environment, and what the proxy sets."""
    token = hashlib.sha256(_canonical(profile.root).encode("utf-8")).hexdigest()[:8]
    work = profile.root / "work"
    values = {
        "NR_ROOT": str(profile.root), "NR_PYTHON": str(profile.python),
        # Both proxies keep the script as a fallback if the release lacks the x64 executable.
        "NR_DAEMON_NATIVE": "0" if os.environ.get("NR_DAEMON_NATIVE") == "0" else "1",
        "NR_DAEMON": str(profile.root / "src/daemon/nr_daemon.py"),
        "NR_SETTINGS": str(work / "nr_settings.json"),
        "NR_LAYER_LOG": str(work / "nr_daemon.log"),
        "NR_LAYER_TRIGGER": str(work / "nr_trigger"),
        "NR_LAYER_SOCKET": rf"\\.\pipe\nr_windows_{token}",
        "NR_LAYER_SPAWN": "1", "NR_KEEP_BLOCKS": "1",
        # The manifest itself, not its folder: the loader reads every .json in a folder it is
        # given, and warned that the installation's own records are not layer manifests.
        "ENABLE_NR_LAYER": "1", "VK_LAYER_PATH": str(installed_path(profile) / "VkLayer_dlss_nr.json"),
        "VK_INSTANCE_LAYERS": "VK_LAYER_dlssnr_intel",
        "PYTHONUTF8": "1", "PYTHONDONTWRITEBYTECODE": "1",
        # DXVK logs into the folder the game was started in unless told otherwise. Through
        # the proxy its first log still goes there (_remove_dxvk_logs).
        "DXVK_LOG_PATH": str(work / "logs"),
    }
    if profile.disable_fossilize:
        values["DISABLE_VK_LAYER_VALVE_steam_fossilize_1"] = "1"
    gpu = profile.gpu_image_path
    # The GPU image path's shared transport takes every frame, in step with the game, and
    # stands aside otherwise (issue #17). With it on, the profile's asynchronous mode and
    # every Nth frame wait, kept for when it is off. Said either way, so an NR_LAYER_ASYNC
    # the game inherits cannot decide it.
    values["NR_LAYER_ASYNC"] = "1" if profile.nr_async and not gpu else "0"
    values["NR_LAYER_LIVE"] = "1" if gpu else str(profile.nr_every)
    # Explicit zeroes also clear the option when rewriting an installed profile. Never
    # strict: where a game cannot keep its frames on the GPU (a Vulkan 1.0 instance, say),
    # NR takes its usual path and the layer's line in the log says why, where the strict
    # mode left the game's frame alone and said nothing a user could see (issue #17).
    values["NR_GPU_IMAGE"] = "1" if gpu else "0"
    values["NR_GPU_TRANSPORT"] = "1" if gpu else "0"
    values["NR_GPU_ONLY"] = "0"
    # The daemon the layer starts inherits it from the game's process.
    values["NR_PRESET"] = profile.preset
    # Said either way, as the pacing is, so a value the game inherits cannot decide it.
    values["NR_CHANGE_METRIC"] = "1" if profile.change_metric else "0"
    # Always keep XMX_PREFER_TILED=0 so any inherited value or older nr-env.txt does not slow Arc.
    values["XMX_PREFER_TILED"] = "0"
    values["XMX_OPENCL"] = BACKEND_OPENCL_ENV.get(profile.compute_backend, "0")
    return values


def runtime_env(profile):
    values = _clean_environment()
    values.update(layer_environment(profile))
    return values


def _hidden_options():
    return {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}


def _python_tool(python, script, *arguments):
    """The command for one of the release's own Python scripts, whose output `_run` reads as UTF-8.
    -I keeps the PC's PYTHON* variables out, PYTHONUTF8 among them, so -X utf8 says it here: by
    itself Python writes a pipe in Windows' ANSI code page, in which get_weights.py's dash came
    back as U+FFFD (#58's report), and a character the code page lacks, in a path it prints,
    would stop the script as one stopped the window's list of games (issue #55)."""
    return [python, "-I", "-X", "utf8", script, *arguments]


def _run(command, timeout=10, env=None, emit=None, cwd=None):
    """Capture both bounded streams, emitting progress without shell expansion."""
    command = [str(value) for value in command]
    result = {"command": command, "returncode": None, "stdout": "", "stderr": "",
              "output": "", "timed_out": False}
    try:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, env=env or _clean_environment(),
                                   cwd=cwd, **_hidden_options())
    except OSError as error:
        result["stderr"] = result["output"] = str(error)
        return result
    events = queue.Queue(maxsize=256)

    def read_stream(name, handle):
        try:
            while True:
                chunk = handle.read1(4096)
                if not chunk:
                    break
                events.put((name, chunk))
        finally:
            handle.close()
            events.put((name, None))

    threads = [threading.Thread(target=read_stream, args=(name, handle), daemon=True)
               for name, handle in (("stdout", process.stdout), ("stderr", process.stderr))]
    for worker in threads:
        worker.start()
    chunks = {"stdout": bytearray(), "stderr": bytearray()}
    completed = set()
    deadline = time.monotonic() + timeout
    while len(completed) < 2:
        if result["timed_out"] and time.monotonic() > deadline + 2:
            break
        remaining = deadline - time.monotonic()
        if remaining <= 0 and not result["timed_out"]:
            result["timed_out"] = True
            if process.poll() is None:
                process.kill()  # only the subprocess this invocation created
        try:
            name, chunk = events.get(timeout=0.1)
        except queue.Empty:
            if result["timed_out"] and time.monotonic() > deadline + 2:
                break
            continue
        if chunk is None:
            completed.add(name)
            continue
        room = MAX_OUTPUT - len(chunks[name])
        if room > 0:
            chunks[name].extend(chunk[:room])
        if emit:
            try:
                emit(chunk.decode("utf-8", errors="replace"))
            except Exception:
                pass  # a UI progress callback must not abandon a running child
    try:
        result["returncode"] = process.wait(timeout=2)
    except subprocess.TimeoutExpired:
        process.kill()
        result["returncode"] = process.wait(timeout=2)
    for name, content in chunks.items():
        result[name] = bytes(content).decode("utf-8", errors="replace")
    result["output"] = result["stdout"] + result["stderr"]
    if result["timed_out"]:
        result["output"] += f"\nCommand timed out after {timeout:g}s"
    return result


_PYTHON_PROBE = """
import ctypes, importlib, json, os, struct, sys, sysconfig
result = {'platform': sys.platform, 'os_name': os.name, 'bits': struct.calcsize('P') * 8,
          'executable': sys.executable, 'version': sys.version.split()[0],
          'abi_platform': sysconfig.get_platform(),
          'native_apis': hasattr(ctypes, 'WinDLL') and hasattr(os, 'add_dll_directory'),
          'base_prefix': sys.base_prefix, 'packages': {}, 'package_errors': {}}
for name in ('numpy', 'safetensors'):
    try:
        module = importlib.import_module(name)
        result['packages'][name] = getattr(module, '__version__', 'present')
    except Exception as error:
        result['package_errors'][name] = str(error)
print(json.dumps(result))
"""


def _python_info(python, timeout=30):
    # Long enough for numpy's first import, while Windows' scanner reads its 30 MB OpenBLAS for
    # the first time: at 4 s a fresh environment failed Python, its packages and the DLLs at
    # once (issue #12), and the same Python answered at once a minute later.
    got = _run([python, "-I", "-c", _PYTHON_PROBE], timeout=timeout)
    try:
        value = json.loads(got["stdout"].strip().splitlines()[-1])
    except (ValueError, IndexError):
        value = {}
    value["probe_ok"] = got["returncode"] == 0 and not got["timed_out"]
    value["output"] = got["output"]
    if not value["probe_ok"]:
        value["probe_error"] = (f"no answer in {timeout} s" if got["timed_out"]
                                else got["output"].strip()[-300:] or f"exit code {got['returncode']}")
    return value


def _native_python(info):
    return bool(info.get("probe_ok") and info.get("platform") == "win32"
                and info.get("os_name") == "nt" and info.get("bits") == 64
                and info.get("abi_platform") == "win-amd64" and info.get("native_apis"))


def pe_architecture(path):
    """Read PE headers only; no executable or vendor DLL is loaded here."""
    try:
        with Path(path).open("rb") as handle:
            dos = handle.read(64)
            if len(dos) != 64 or dos[:2] != b"MZ":
                return None
            offset = struct.unpack_from("<I", dos, 60)[0]
            if not 64 <= offset <= 1024 * 1024:
                return None
            handle.seek(offset)
            header = handle.read(26)
        if len(header) != 26 or header[:4] != b"PE\0\0":
            return None
        machine = struct.unpack_from("<H", header, 4)[0]
        magic = struct.unpack_from("<H", header, 24)[0]
        if machine == 0x8664 and magic == 0x20B:
            return "x64"
        if machine == 0x14C and magic == 0x10B:
            return "x86"
        return f"machine-0x{machine:x}"
    except OSError:
        return None


def _opens(path):
    """Whether a file can be opened for reading; a stand-in replaces this in the tests."""
    try:
        with Path(path).open("rb"):
            return True
    except OSError:
        return False


def game_architecture(path):
    """The game's architecture as `pe_architecture` reads it, and x64 for a game the Xbox app or
    the Microsoft Store keeps locked (#55): its executable cannot be opened at all, the
    `MicrosoftGame.config` of a GDK game stands in a folder above it, and the GDK on PC is 64-bit
    alone."""
    arch = pe_architecture(path)
    if arch is not None or not Path(path).is_file() or _opens(path):
        return arch
    parents = list(Path(path).parents)[:6]
    return "x64" if any((folder / "MicrosoftGame.config").is_file() for folder in parents) else None


def _pe_layout(read):
    """A PE file's data directory `index` as an address, or None, and a file offset for an address;
    None when it is not a PE file this reads. `read(offset, size)` reads the file."""
    dos = read(0, 64)
    if len(dos) != 64 or dos[:2] != b"MZ":
        return None
    pe = struct.unpack_from("<I", dos, 60)[0]
    header = read(pe, 24)
    if len(header) != 24 or header[:4] != b"PE\0\0":
        return None
    count = struct.unpack_from("<H", header, 6)[0]
    optional_size = struct.unpack_from("<H", header, 20)[0]
    optional = read(pe + 24, optional_size)
    # The data directories follow NumberOfRvaAndSizes: at 96 in PE32, at 112 in PE32+.
    first = {0x10B: 96, 0x20B: 112}.get(struct.unpack_from("<H", optional, 0)[0] if len(optional) >= 2 else 0)
    if first is None or len(optional) < first:
        return None
    directories = struct.unpack_from("<I", optional, first - 4)[0]
    table = read(pe + 24 + optional_size, 40 * count)
    # Each section's VirtualSize, VirtualAddress, SizeOfRawData and PointerToRawData.
    sections = [struct.unpack_from("<IIII", table, 40 * index + 8) for index in range(len(table) // 40)]

    def directory(index):
        if directories <= index or len(optional) < first + 8 * index + 8:
            return None
        return struct.unpack_from("<I", optional, first + 8 * index)[0] or None

    def offset(rva):
        for size, address, raw_size, raw in sections:
            if address <= rva < address + max(size, raw_size):
                return raw + rva - address
        return None

    return directory, offset


def pe_exports(path):
    """The names a DLL exports, read from its headers and export table alone; None when it is not
    a PE file this reads."""
    try:
        with Path(path).open("rb") as handle:
            def read(offset, size):
                handle.seek(offset)
                return handle.read(size)

            layout = _pe_layout(read)
            if layout is None:
                return None
            directory, offset = layout
            rva = directory(0)
            start = offset(rva) if rva else None
            if start is None:
                return set()
            # The export directory: NumberOfNames at 24, AddressOfNames at 32.
            table = read(start, 40)
            if len(table) != 40:
                return None
            count, names = struct.unpack_from("<I", table, 24)[0], offset(struct.unpack_from("<I", table, 32)[0])
            if names is None or count > 65536:
                return None
            exported = set()
            for (name,) in struct.iter_unpack("<I", read(names, 4 * count)):
                at = offset(name)
                if at is not None:
                    exported.add(read(at, 260).split(b"\0", 1)[0].decode("ascii", "replace"))
            return exported
    except (OSError, struct.error):
        return None


def pe_imports(path):
    """The DLLs an executable names in its import and delay-load tables, in lower case, read from
    its headers and those tables alone; None when it is not a PE file this reads."""
    try:
        with Path(path).open("rb") as handle:
            def read(offset, size):
                handle.seek(offset)
                return handle.read(size)

            layout = _pe_layout(read)
            if layout is None:
                return None
            directory, offset = layout
            names = []
            # Directory 1, imports: 20 bytes an entry, the name's address at 12. Directory 13,
            # delay-loaded: 32 bytes, at 4. Each list ends with an entry of zeros.
            for index, entry, at in ((1, 20, 12), (13, 32, 4)):
                rva = directory(index)
                start = offset(rva) if rva else None
                for number in range(4096 if start is not None else 0):
                    data = read(start + entry * number, entry)
                    if len(data) != entry or not any(data):
                        break
                    name = offset(struct.unpack_from("<I", data, at)[0])
                    if name is not None:
                        names.append(read(name, 260).split(b"\0", 1)[0].decode("ascii", "replace").lower())
            return names
    except (OSError, struct.error):
        return None


def _mentions(path, needles):
    """Whether a file holds any of `needles`, searched through a mapping rather than read in."""
    import mmap
    try:
        with Path(path).open("rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as data:
            return any(data.find(needle) >= 0 for needle in needles)
    except (OSError, ValueError):
        return False


# How an executable that loads the Vulkan loader by name, as Unreal's do, spells it.
VULKAN_NAMES = tuple(spelling.encode(codec) for spelling in ("vulkan-1", "VULKAN-1", "Vulkan-1")
                     for codec in ("ascii", "utf-16-le"))


def _vulkan_elsewhere(game_exe):
    """For a Vulkan game: None when its executable loads vulkan-1.dll itself, by import or by name;
    else the executables beside it that import it, perhaps none.

    The proxy acts only in the executable setup names, and some games draw with Vulkan in
    another: Steam starts DOOM's DOOMx64.exe, which draws with OpenGL and starts DOOMx64vk.exe
    for Vulkan. Chosen in setup, it gives a game without NR, and nothing said why."""
    imports = pe_imports(game_exe)
    if imports is None or "vulkan-1.dll" in imports or _mentions(game_exe, VULKAN_NAMES):
        return None
    return sorted(path.name for path in Path(game_exe).parent.glob("*.exe")
                  if path.name.lower() != Path(game_exe).name.lower()
                  and "vulkan-1.dll" in (pe_imports(path) or ()))


def xess_libraries(game_exe):
    """Each libxess.dll the game ships, the one beside its executable first.

    Unreal's games keep XeSS in a plug-in, under the project's Plugins or the engine's, from an
    executable in <game>\\<project>\\Binaries\\Win64: Hogwarts Legacy's is in
    Engine\\Plugins\\Runtime\\Intel\\XeSS\\Binaries\\ThirdParty\\Win64. Others keep it in a folder
    of their own under the executable's (NBA 2K27, issue #27), so where neither place has one, the
    folders under the executable's are looked in, XESS_DEPTH deep, NR's own installation apart: it
    holds the game's DLL set aside."""
    return _game_libraries(game_exe, (XESS_NAME,))


def ffx_libraries(game_exe):
    """Each FidelityFX API DLL the game ships (FFX_NAMES), those beside its executable first, looked
    for where `xess_libraries` looks: Hogwarts Legacy keeps amd_fidelityfx_dx12.dll beside its own."""
    return _game_libraries(game_exe, FFX_NAMES)


def _game_libraries(game_exe, names):
    folder = Path(game_exe).parent
    found = [folder / name for name in names if (folder / name).is_file()]
    if folder.name.lower() == "win64" and folder.parent.name.lower() == "binaries":
        project = folder.parent.parent
        for root in (project / "Plugins", project.parent / "Engine" / "Plugins"):
            for path, _, files in os.walk(root):
                found += [Path(path) / name for name in files if name.lower() in names]
    if not found:
        for path, folders, files in os.walk(folder):
            here = Path(path)
            depth = len(here.relative_to(folder).parts)
            folders[:] = [] if depth >= XESS_DEPTH else [
                name for name in folders if not (depth == 0 and name.lower() == "dlss-nr")]
            found += [here / name for name in files if name.lower() in names]
    return found


def ffx_original(name):
    """The name the game's own FidelityFX DLL keeps beside NR's: amd_fidelityfx_dx12_nr_orig.dll for
    amd_fidelityfx_dx12.dll, the name nr_ffx.c loads it by."""
    return name[:-len(".dll")] + "_nr_orig.dll"


def _ini_values(path):
    """An INI file's values by section and key, both in lower case, the last line winning; lines
    starting with ';' or '#' are comments. None when it cannot be read."""
    try:
        text = Path(path).read_text(encoding="utf-8-sig", errors="replace")
    except OSError:
        return None
    values, section = {}, ""
    for line in (raw.strip() for raw in text.splitlines()):
        if not line or line[0] in ";#":
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip().lower()
            continue
        key, equals, value = line.partition("=")
        if equals:
            values.setdefault(section, {})[key.strip().lower()] = value.strip()
    return values


def _optiscaler_plugin_api(folder, own):
    """Whether an OptiScaler DLL beside the game supports Plugin API v3 (`RegisterProvider`).

    OptiScaler 0.9.x lacks the plugin SDK; early v10 builds lack `RegisterProvider`. Inspecting the
    DLL's bytes works identically on Windows and Linux without loading any third-party code."""
    candidates = [_listed(folder, name) for name in OPTI_DLL_NAMES]
    if _canonical(own) != _canonical(folder):
        candidates.append(_listed(own, "OptiScaler.dll"))
    for path in candidates:
        if path.is_file() and _mentions(path, (b"OptiPluginInit",)) \
                and _mentions(path, (b"RegisterProvider", b"Registering provider")):
            return True
    return False


def optiscaler(game_exe):
    """OptiScaler beside the game's executable, as its OptiScaler.ini sets it up: None when there is
    none, else {"ini", "folder": its own, "xess": the libxess.dll it loads or None, "ffx": its
    amd_fidelityfx_upscaler_dx12.dll or None, "upscaler", "custom": the custom upscaler it is set
    to (`_optiscaler_custom`) or None, "menu_key", "plugin_api": True for OptiScaler v10 API v3,
    "plugins_dir": where ASI plugins go, "load_asi": whether LoadAsiPlugins is enabled}.

    OptiScaler 0.9 looks for XeSS (`XeSSProxy::InitXeSS`, `Util::LoadProxyLibrary`) in the file or
    folder its [Libraries] XeSSPath names; then in its own folder, which is OptiDllPath when set,
    else an `OptiScaler` folder beside the executable when there is one, else the executable's;
    then by name alone, which finds the executable's first. v10 keeps its custom upscalers and
    ASI plugins under that folder of its own too (OPTISCALER_CUSTOM, [Plugins] Path)."""
    folder = Path(game_exe).parent
    ini = next((path for path in (folder / OPTISCALER_INI, folder / OPTISCALER_FOLDER / OPTISCALER_INI)
                if path.is_file()), None)
    values = _ini_values(ini) if ini else None
    if values is None:
        return None
    libraries = values.get("libraries", {})

    def named(key, section=libraries):
        value = section.get(key, "auto")
        if not value or value.lower() == "auto":
            return None
        path = Path(value)
        return path if path.is_absolute() else folder / path

    candidates = []
    chosen = named("xesspath")
    if chosen is not None:
        candidates.append(chosen / XESS_NAME if chosen.is_dir() else chosen)
    own = named("optidllpath") or folder / OPTISCALER_FOLDER
    own = own if own.is_dir() else folder
    candidates += [own / XESS_NAME, folder / XESS_NAME]
    ffx_candidates = []
    chosen_ffx = named("ffxdx12srpath")
    if chosen_ffx is not None:
        ffx_candidates.append(chosen_ffx / FFX_CUSTOM_NAME if chosen_ffx.is_dir() else chosen_ffx)
    ffx_candidates += [own / FFX_CUSTOM_NAME, folder / FFX_CUSTOM_NAME]
    plugins_section = values.get("plugins", {})
    chosen_plugins = named("path", plugins_section)
    plugins_dir = chosen_plugins if chosen_plugins is not None and chosen_plugins.is_dir() else _listed(own, "plugins")
    load_asi = plugins_section.get("loadasiplugins", "auto").lower() not in ("false", "0")
    upscaler = values.get("upscalers", {}).get("dx12upscaler", "auto") or "auto"
    known_upscalers = (*OPTISCALER_UPSCALERS, *OPTI_PLUGIN_UPSCALERS)
    return {"ini": ini, "folder": own, "xess": next((path for path in candidates if path.is_file()), None),
            "ffx": next((path for path in ffx_candidates if path.is_file()), None),
            "upscaler": upscaler.lower(),
            "custom": None if upscaler.lower() in known_upscalers else _optiscaler_custom(own, upscaler),
            "menu_key": values.get("menu", {}).get("shortcutkey", "auto").lower(),
            "plugin_api": _optiscaler_plugin_api(folder, own),
            "plugins_dir": plugins_dir, "load_asi": load_asi}


def _listed(folder, name):
    """`folder / name` as `folder` spells it: OptiScaler, and Windows, find a folder's entry by its
    name in any case. Spelled `name`'s way when there is none, or `folder` cannot be read."""
    try:
        with os.scandir(folder) as entries:
            for entry in entries:
                if entry.name.lower() == name.lower():
                    return Path(folder) / entry.name
    except OSError:
        pass
    return Path(folder) / name


def _optiscaler_custom(own, name):
    """OptiScaler's custom upscaler `name`, in its own folder `own`: {"name": as its folder spells it,
    "folder": its custom\\<name>\\ffx, where OptiScaler looks for it whether or not it is there,
    "dll": the DLL OptiScaler takes from that folder (FFX_CUSTOM_NAME, else the first .dll listed,
    in the order Windows lists the folder, as OptiScaler takes it), or None when it holds none}.
    None for a name that is no folder's."""
    if Path(name).name != name or name in (".", ".."):
        return None
    root = _listed(own, OPTISCALER_CUSTOM[0])
    upscaler = _listed(root, name)
    folder = _listed(upscaler, OPTISCALER_CUSTOM[1])
    try:
        with os.scandir(folder) as entries:
            names = [entry.name for entry in entries]
    except OSError:
        names = []
    dll = next((entry for entry in names if entry.lower() == FFX_CUSTOM_NAME), None) \
        or next((entry for entry in names if len(entry) > 4 and entry.lower().endswith(".dll")), None)
    return {"name": upscaler.name, "folder": folder, "dll": dll}


def _custom_upscaler(folder):
    """The name of OptiScaler's custom upscaler whose folder `folder` is, custom\\<name>\\ffx (any
    case), else None: what an installation's record says NR went in front of."""
    folder = Path(folder)
    if folder.name.lower() == OPTISCALER_CUSTOM[1] and folder.parent.parent.name.lower() == OPTISCALER_CUSTOM[0]:
        return folder.parent.name
    return None


def _optiscaler_menu(opti):
    """What to say of OptiScaler's menu key: it opens on Insert, as NR's panel does, unless
    ShortcutKey names another."""
    if opti["menu_key"] not in OPTISCALER_ON_INSERT:
        return ""
    return ("; OptiScaler's menu opens on Insert, as NR's panel does: set ShortcutKey in "
            f"{opti['ini']} to another key, such as 0x23 (End)")


def _xess_placed(record, profile):
    """The folder NR's libxess.dll went into, by an installation's record, or None. The record names
    the folder only where it is not the executable's (`_place_game_files`), as for OptiScaler's
    XeSS or a game's own kept beside the executable."""
    entry = record["files"].get(XESS_NAME, {})
    if not entry.get("placed"):
        return None
    return Path(entry["folder"]) if entry.get("folder") else Path(profile.game_exe).parent


def _xess_original(profile, folder, record, stage=None):
    """The game's own libxess.dll (`_upscaler_original`)."""
    return _upscaler_original(profile, folder, XESS_NAME, record, stage)


def _upscaler_original(profile, folder, name, record, stage=None):
    """The game's own upscaler DLL `name`, libxess.dll or a FidelityFX one: in its folder until NR's
    takes its place, then set aside in the installation, or in its stage while one is being made."""
    entry = record["files"].get(name, {})
    if entry.get("placed") and entry.get("backup"):
        return Path(stage or installed_path(profile)) / GAME_BACKUP / name
    return folder / name


def _ffx_placed(record, profile):
    """Where NR's FidelityFX DLL went, by an installation's record: (its folder, the name it took),
    or None. The name is one of FFX_NAMES, or a custom upscaler's (`_upscaler_names`)."""
    names = _upscaler_names(record["files"])
    for name, entry in record["files"].items():
        if name in names and name.lower() != XESS_NAME and entry.get("placed"):
            return (Path(entry["folder"]) if entry.get("folder") else Path(profile.game_exe).parent), name
    return None


def _upscaler_names(names):
    """Which of `names`, files an installation placed or is to place, are upscaler DLLs of the
    game's that NR's takes the place of: libxess.dll, a FidelityFX one (FFX_NAMES), or the DLL of
    OptiScaler's custom upscaler, which may have any name and is known by its copy under
    `ffx_original`'s name beside it."""
    names = set(names)
    return {name for name in names if name.lower() == XESS_NAME or name.lower() in FFX_NAMES
            or (name.lower().endswith(".dll") and ffx_original(name) in names)}


def _opti_plugin_placed(record, profile):
    """The plugins folder NR's dlss-nr.asi went into, by an installation's record, or None."""
    entry = record["files"].get(OPTI_PLUGIN, {})
    if not entry.get("placed"):
        return None
    return Path(entry["folder"]) if entry.get("folder") else Path(profile.game_exe).parent


def _upscaler_placed(record, profile):
    """(The folder, the name) of the game's upscaler DLL an installation put NR's in place of, or None."""
    folder = _xess_placed(record, profile)
    return (folder, XESS_NAME) if folder is not None else _ffx_placed(record, profile)


def _opti_plugin_check(profile, record=None):
    """Whether NR can install as an OptiScaler v10 ASI plugin (`dlss-nr.asi`): (plugins folder,
    what it is), or (None, why not)."""
    if game_architecture(profile.game_exe) != "x64":
        return None, "DirectX 12 through OptiScaler's plugin is for 64-bit games"
    try:
        record = record or _game_record(installed_path(profile))
    except (OSError, ValueError) as error:
        return None, str(error)
    placed = _opti_plugin_placed(record, profile)
    opti = optiscaler(profile.game_exe)
    if opti is None:
        return None, (f"NR is installed as an OptiScaler plugin in {placed}, and {OPTISCALER_INI} is missing: "
                      "Remove NR, or restore OptiScaler")
    if not placed and not opti["plugin_api"]:
        return None, "OptiScaler beside this game does not support Plugin API v3"
    if not opti["load_asi"]:
        return None, (f"OptiScaler has ASI plugins disabled (LoadAsiPlugins=false in {opti['ini']}): "
                      "set LoadAsiPlugins=auto or true there, then Check again")
    if opti["custom"] is not None:
        return None, (f"NR is installed as an OptiScaler plugin, and OptiScaler upscales this game with its "
                      f"custom upscaler {opti['custom']['name']} (Dx12Upscaler in {opti['ini']}): choose "
                      "\"NR + XeSS\" or \"NR + FSR\" in OptiScaler's menu, or Remove NR, then Install NR again "
                      f"to run NR after {opti['custom']['name']}")
    folder = placed or opti["plugins_dir"]
    ours = profile.root / OPTI_PLUGIN
    if not ours.is_file():
        return None, f"This release has no {OPTI_PLUGIN}, NR's OptiScaler plugin"
    if pe_architecture(ours) != "x64":
        return None, f"{ours} is not a 64-bit OptiScaler plugin"
    available = []
    if opti["xess"] is not None:
        available.append("\"NR + XeSS\"")
    if opti["ffx"] is not None:
        available.append("\"NR + FSR\"")
    if not available:
        return None, (f"OptiScaler has neither {XESS_NAME} nor {FFX_CUSTOM_NAME} in {opti['folder']}: "
                      "keep OptiScaler's upscaler DLLs beside it, then Check again")
    detail = (f"OptiScaler v10 plugin ({OPTI_PLUGIN}) in {folder}: registers {' and '.join(available)} "
              "and an NR tab in OptiScaler's menu; no DLL is renamed")
    if opti["upscaler"] in OPTI_PLUGIN_UPSCALERS:
        detail += f"; OptiScaler is set to {opti['upscaler']}"
    else:
        detail += "; choose one of them in OptiScaler's menu (Insert)"
    return folder, detail


def _xess_check(profile, record=None):
    """Whether NR can go in front of the game's XeSS: (its folder, what it is), or (None, why not).

    NR's libxess.dll must export every name the game's does, since the game may call any of them; a
    game's older XeSS exports fewer, and the ones it lacks answer XESS_RESULT_ERROR_NOT_IMPLEMENTED.
    With OptiScaler beside the game, the XeSS is the one OptiScaler loads (`optiscaler`)."""
    if game_architecture(profile.game_exe) != "x64":
        return None, "DirectX 12 through XeSS is for 64-bit games"
    try:
        record = record or _game_record(installed_path(profile))
    except (OSError, ValueError) as error:
        return None, str(error)
    opti = optiscaler(profile.game_exe)
    if opti is not None and opti["upscaler"] not in ("auto", "xess"):
        if opti["custom"] is None:
            fix = ("NR runs after OptiScaler's XeSS or a custom upscaler of its: set Dx12Upscaler=xess there, "
                   f"or to the name of a custom upscaler's folder in {_listed(opti['folder'], OPTISCALER_CUSTOM[0])}")
        elif _xess_placed(record, profile) is not None:
            fix = ("NR is in front of XeSS: set Dx12Upscaler=xess there, or Remove NR, then Install NR again "
                   f"to run NR after {opti['custom']['name']}")
        else:
            fix = "NR runs after OptiScaler's XeSS: set Dx12Upscaler=xess there"
        return None, (f"OptiScaler upscales this game with {opti['upscaler']} (Dx12Upscaler in {opti['ini']}), "
                      f"and {fix}")
    folder = _xess_placed(record, profile)
    if folder is None and opti is not None:
        if opti["xess"] is None:
            return None, ("OptiScaler is beside the game, with no libxess.dll where it loads XeSS from: put the "
                          "libxess.dll that comes with OptiScaler beside it, then Check again")
        if opti["xess"].name.lower() != XESS_NAME:
            return None, (f"OptiScaler loads XeSS from {opti['xess']} (XeSSPath in {opti['ini']}), a file NR's "
                          f"{XESS_NAME} cannot stand in for: name its folder there, or leave XeSSPath=auto")
        folder = opti["xess"].parent
    if folder is None:
        found = xess_libraries(profile.game_exe)
        if not found:
            return None, ("No libxess.dll in the game's folders. NR reaches a DirectX 12 game through the "
                          "game's own XeSS, and this one has none, or keeps it where setup does not look")
        if len(found) > 1 and found[0].parent != profile.game_exe.parent:
            return None, "Several libxess.dll, none beside the game: " + ", ".join(map(str, found))
        folder = found[0].parent
    original, ours = _xess_original(profile, folder, record), profile.root / XESS_PROXY
    if not original.is_file():
        return None, f"{original} is missing; the game's file check (Steam's, or its launcher's) restores it"
    if ours.is_file() and original.stat().st_size == ours.stat().st_size and _sha256(original) == _sha256(ours):
        return None, (f"{folder / XESS_NAME} is NR's, from an installation setup has no record of. Restore "
                      "the game's own with its file check (Steam's, or its launcher's), then Install NR")
    theirs, provided = pe_exports(original), pe_exports(ours) if ours.is_file() else None
    if not theirs or provided is None or pe_architecture(original) != "x64":
        return None, f"{original} is not a 64-bit XeSS library setup can read"
    version = _file_version(original) or "of unknown version"
    missing = sorted(theirs - provided)
    if missing:
        return None, (f"This game's XeSS, {version}, has functions NR's does not: " + ", ".join(missing[:8])
                      + ("..." if len(missing) > 8 else ""))
    tested = any(version.startswith(prefix + ".") for prefix in TESTED_XESS)
    detail = f"XeSS {version} in {folder}"
    if opti is not None:
        detail += ", which OptiScaler loads: NR runs after OptiScaler's XeSS" + _optiscaler_menu(opti)
    return folder, detail + ("" if tested else f"; NR has run with XeSS {', '.join(TESTED_XESS)}")


def _ffx_check(profile, record=None):
    """Whether NR can go in front of the game's FSR 3.1, or of OptiScaler's custom upscaler: ((its
    folder, the DLL's name), what it is), or (None, why not).

    The FidelityFX API is five functions, which NR's amd_fidelityfx_dx12.dll exports, and every one
    of the game's DLL must be among them, as for XeSS. One without ffxDispatch is not the API. With
    OptiScaler set to a custom upscaler (`optiscaler`), the DLL is that upscaler's, which OptiScaler
    calls by the same names, and the same holds for it."""
    if game_architecture(profile.game_exe) != "x64":
        return None, "DirectX 12 through FSR 3.1 is for 64-bit games"
    try:
        record = record or _game_record(installed_path(profile))
    except (OSError, ValueError) as error:
        return None, str(error)
    opti = optiscaler(profile.game_exe)
    custom = opti["custom"] if opti else None
    placed = _ffx_placed(record, profile)
    if placed is None and custom is not None:
        if custom["dll"] is None:
            return None, (f"OptiScaler upscales this game with {custom['name']} (Dx12Upscaler in {opti['ini']}), "
                          f"a custom upscaler with no DLL in {custom['folder']}, where OptiScaler looks for it: put "
                          "the upscaler there, or set Dx12Upscaler=xess, then Check again")
        placed = custom["folder"], custom["dll"]
    if placed is None:
        found = ffx_libraries(profile.game_exe)
        if not found:
            return None, ("No amd_fidelityfx_dx12.dll in the game's folders. NR reaches FSR 3.1 through the "
                          "FidelityFX API's DLL; FSR 2 and 3.0 are built into their games, with none")
        if len(found) > 1 and found[0].parent != profile.game_exe.parent:
            return None, "Several FidelityFX DLLs, none beside the game: " + ", ".join(map(str, found))
        placed = found[0].parent, found[0].name
    folder, name = placed
    # An installation's record names the custom upscaler NR went in front of by its folder. One
    # OptiScaler no longer upscales with, or the game's own FSR where OptiScaler now upscales with
    # a custom one, would leave NR without frames.
    kind = _custom_upscaler(folder)
    if kind is not None and (custom is None or custom["folder"] != folder):
        return None, (f"NR is in front of OptiScaler's custom upscaler {kind}, in {folder}, which OptiScaler no "
                      f"longer upscales this game with: set its Dx12Upscaler={kind} again, or Remove NR, then "
                      "Install NR again")
    if kind is None and custom is not None:
        return None, (f"NR is in front of the game's FSR 3.1, in {folder}, and OptiScaler upscales this game with "
                      f"its custom upscaler {custom['name']} (Dx12Upscaler in {opti['ini']}): Remove NR, then "
                      "Install NR again to run NR after it")
    restore = ("put the custom upscaler's own DLL back there" if kind
               else "the game's file check (Steam's, or its launcher's) restores it")
    original, ours = _upscaler_original(profile, folder, name, record), profile.root / FFX_PROXY
    if not original.is_file():
        return None, f"{original} is missing; {restore}"
    if not ours.is_file():
        return None, f"This release has no {FFX_PROXY}, NR's FidelityFX DLL"
    if original.stat().st_size == ours.stat().st_size and _sha256(original) == _sha256(ours):
        return None, (f"{folder / name} is NR's, from an installation setup has no record of. "
                      + ("Put the custom upscaler's own DLL back there" if kind
                         else "Restore the game's own with its file check (Steam's, or its launcher's)")
                      + ", then Install NR")
    theirs, provided = pe_exports(original), pe_exports(ours)
    if not theirs or provided is None or pe_architecture(original) != "x64":
        return None, f"{original} is not a 64-bit FidelityFX library setup can read"
    known = _file_version(original)
    version = known or "of unknown version"
    if "ffxDispatch" not in theirs:
        return None, (f"{original}, {version}, exports no ffxDispatch: it is not "
                      + ("a FidelityFX API upscaler" if kind else "FSR 3.1's FidelityFX API"))
    missing = sorted(theirs - provided)
    if missing:
        return None, ((f"OptiScaler's custom upscaler {kind}" if kind else "This game's FidelityFX DLL")
                      + f", {version}, has functions NR's does not: "
                      + ", ".join(missing[:8]) + ("..." if len(missing) > 8 else ""))
    if kind:
        return (folder, name), (f"OptiScaler's custom upscaler {kind} in {folder}: NR runs after it. Its {name}"
                                + (f" {known}" if known else "") + f" stays beside NR's as {ffx_original(name)}"
                                + _optiscaler_menu(opti))
    tested = any(version.startswith(prefix + ".") for prefix in TESTED_FFX)
    return (folder, name), (f"FSR 3.1, FidelityFX {version} in {folder}: NR runs while the game upscales "
                            "with FSR" + ("" if tested else f"; NR has run with FidelityFX {', '.join(TESTED_FFX)}"))


def _d3d12_target(profile, record=None):
    """Which of a DirectX 12 game's upscalers NR stands in front of: ({"upscaler": "opti-plugin",
    "xess" or "fsr", "folder", "name": the file NR places, "original": the name the game's keeps
    beside NR's (None for the plugin), "proxy": NR's file in the release, "custom": the name of
    OptiScaler's custom upscaler when the DLL is its, else None}, what it is), or (None, why not).

    By the profile's `upscaler`. "auto" keeps the one an installation placed; else, where OptiScaler
    is set to a custom upscaler, that one, a FidelityFX DLL and so "fsr" here; else OptiScaler v10's
    ASI plugin where OptiScaler supports Plugin API v3; else XeSS where the game has it or OptiScaler
    0.9 is beside it, else FSR 3.1; and a game whose XeSS NR cannot stand in front of gets FSR 3.1
    where it can, XeSS's reason said."""
    if game_architecture(profile.game_exe) != "x64":
        return None, "DirectX 12 through XeSS or FSR 3.1 is for 64-bit games"
    try:
        record = record or _game_record(installed_path(profile))
    except (OSError, ValueError) as error:
        return None, str(error)

    def plugin():
        folder, detail = _opti_plugin_check(profile, record)
        target = {"upscaler": "opti-plugin", "folder": folder, "name": OPTI_PLUGIN, "original": None,
                  "proxy": OPTI_PLUGIN, "custom": None}
        return (target if folder is not None else None), detail

    def xess():
        folder, detail = _xess_check(profile, record)
        target = {"upscaler": "xess", "folder": folder, "name": XESS_NAME, "original": XESS_ORIGINAL,
                  "proxy": XESS_PROXY, "custom": None}
        return (target if folder is not None else None), detail

    def fsr():
        found, detail = _ffx_check(profile, record)
        if found is None:
            return None, detail
        folder, name = found
        return {"upscaler": "fsr", "folder": folder, "name": name, "original": ffx_original(name),
                "proxy": FFX_PROXY, "custom": _custom_upscaler(folder)}, detail

    opti = optiscaler(profile.game_exe)
    custom = opti["custom"] if opti else None
    if profile.upscaler == "xess":
        return xess()
    if profile.upscaler == "fsr":
        if opti is not None and custom is None:
            return None, ("OptiScaler is beside the game, and NR runs after the XeSS it upscales with: "
                          "leave the upscaler to setup")
        return fsr()
    if _opti_plugin_placed(record, profile) is not None:
        return plugin()
    if _xess_placed(record, profile) is not None:
        return xess()
    if _ffx_placed(record, profile) is not None or custom is not None:
        return fsr()
    if opti is not None and opti["plugin_api"]:
        return plugin()
    target, why = xess()
    if target is not None or opti is not None:
        return target, why
    other, detail = fsr()
    has_xess = bool(xess_libraries(profile.game_exe))
    if other is not None:
        return other, detail + (f"; not XeSS: {why}" if has_xess else "")
    if has_xess:
        return None, why
    if ffx_libraries(profile.game_exe):
        return None, detail
    return None, ("No libxess.dll or amd_fidelityfx_dx12.dll in the game's folders. NR reaches a DirectX 12 "
                  "game through its own XeSS or FSR 3.1, and this one has neither, or keeps them where "
                  "setup does not look")


def bundled_python(root):
    """The interpreter a Windows release carries in `python\\` (scripts/fetch_python.py), if any."""
    if root is None:
        return None
    path = Path(root) / "python" / "python.exe"
    return path if path.is_file() else None


def discover_python(root=None):
    """The release's own Python first, then native CPython over the MinGW toolchain, within a
    ten-second budget.

    The release's own is asked before the budget starts and given the time a first numpy import
    takes while Windows' scanner reads it (`_python_info`): it is the one a player has, and at the
    two seconds each other candidate gets, a fresh one could be passed over. NR_PYTHON, when set
    and usable, stays ahead of it, as a developer's choice."""
    bundled = bundled_python(root)
    own = str(bundled.resolve()) if bundled is not None and _native_python(_python_info(bundled)) else None
    found = _discover_others(skip=own)
    if own:
        override = os.environ.get("NR_PYTHON")
        first = found and override and _canonical(found[0]) == _canonical(override)
        found.insert(1 if first else 0, own)
    return found


def _discover_others(skip=None):
    deadline = time.monotonic() + 9.5
    candidates = [os.environ.get("NR_PYTHON"), sys.executable]
    for name in ("python", "python3"):
        candidates.append(shutil.which(name))
    launcher = shutil.which("py")
    if launcher:
        got = _run([launcher, "-0p"], timeout=2)
        for line in got["stdout"].splitlines():
            match = re.search(r"([A-Za-z]:[\\/].*\.exe)\s*$", line)
            if match:
                candidates.append(match.group(1).strip().strip('"'))
    if os.name == "nt":
        try:
            import winreg
            for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
                try:
                    with winreg.OpenKey(hive, r"Software\Python\PythonCore") as versions:
                        for index in range(winreg.QueryInfoKey(versions)[0]):
                            name = winreg.EnumKey(versions, index)
                            try:
                                with winreg.OpenKey(versions, name + r"\InstallPath") as key:
                                    candidates.append(str(winreg.QueryValue(key, None)) + "\\python.exe")
                            except OSError:
                                continue
                except OSError:
                    continue
        except ImportError:
            pass
    existing = {}
    for value in candidates:
        if value and Path(value).is_file() and pe_architecture(value) == "x64":
            existing.setdefault(_canonical(value), str(Path(value).resolve()))
    ordered = sorted(existing.values(), key=lambda value: (
        any(word in value.lower() for word in ("msys", "mingw", "cygwin")),
        _canonical(value) != _canonical(os.environ.get("NR_PYTHON") or sys.executable),
        value.lower()))
    found = []
    for value in ordered:
        if skip and _canonical(value) == _canonical(skip):
            continue
        remaining = deadline - time.monotonic()
        if remaining < 0.2:
            break
        if _native_python(_python_info(value, timeout=min(2, remaining))):
            found.append(value)
    return found


def _shader_names(root):
    """Every shader the installed runtime has to carry, from the sources that name them.

    `src/gpu` was the whole list, and that left the panel's two shaders out: `menu.spv` and
    `menu_rgb10a2.spv` are named in `src/layer/nr_menu.c` and nowhere else. A release carried
    them - `scripts/build_release.py` scans `src/layer` whole for exactly this reason - but an
    install copied only this list, so the game got a layer whose menu could not load its shader
    and silently drew nothing. The log said it plainly: "no settings menu: the menu's shader was
    not found beside the layer", and INS did nothing.

    `src/layer` is scanned whole rather than by filename, as the release builder does, so a
    shader named in the layer's own sources cannot be forgotten here again.
    """
    names = set(SHADERS)
    sources = ["src/engine/libxmx.c", "src/engine/xmx.py", "src/engine/xmxres.py"]
    for subdir in ("layer", "daemon", "ipc", "overlay"):
        directory = root / "src" / subdir
        if directory.is_dir():
            for ext in ("*.c", "*.h"):
                sources += [str(path.relative_to(root)).replace("\\", "/")
                            for path in sorted(directory.glob(ext))]
    for name in sources:
        path = root / name
        if path.is_file():
            names.update(re.findall(r"([A-Za-z0-9_]+\.spv)", path.read_text(encoding="utf-8")))
    return sorted(names)


def _weights_state(profile, preset="A"):
    relative, count = PRESETS[preset]
    return _weights_state_file(profile.root / relative, count)


def _weights_state_file(path, count=None):
    """Whether one logical weights file is a whole model, and how much of one it is.

    `count` is the tensor count the model must have; left out, either preset's count is
    accepted, which is what a caller who only has the path needs. One function because the
    release-wide answer (which networks can be measured) and the installed answer (which the
    game runs) must not disagree - a second copy of this check is how they would."""
    path = Path(path)
    wanted = [count] if count is not None else [expected for _, expected in PRESETS.values()]
    try:
        with path.open("rb") as handle:
            size_bytes = handle.read(8)
            if len(size_bytes) != 8:
                raise ValueError("missing safetensors header")
            length = int.from_bytes(size_bytes, "little")
            if not 2 <= length <= 16 * 1024 * 1024:
                raise ValueError("invalid safetensors header length")
            header = json.loads(handle.read(length))
        data_size = path.stat().st_size - 8 - length
        tensors = {key: value for key, value in header.items() if key != "__metadata__"}
        if len(tensors) not in wanted or data_size < 0:
            raise ValueError(f"expected {wanted[0] if len(wanted) == 1 else ' or '.join(map(str, wanted))} "
                             f"logical tensors")
        for value in tensors.values():
            offsets = value.get("data_offsets", [])
            if (len(offsets) != 2 or not all(isinstance(v, int) for v in offsets)
                    or not 0 <= offsets[0] <= offsets[1] <= data_size):
                raise ValueError("invalid tensor data offsets")
        return {"ready": True, "path": str(path), "detail": f"{len(tensors)} local logical tensors"}
    except (OSError, ValueError, TypeError, AttributeError) as error:
        return {"ready": False, "path": str(path), "detail": str(error)}


def _presets_ready(profile):
    """The networks this release has weights for, by name: those the window offers."""
    return {name: _weights_state(profile, name)["ready"] for name in PRESETS}


def _installation_owner(path):
    """The owner record of the installation in `path`, a game's dlss-nr folder: the release root
    that made it and the executable it is for. None where there is none of this schema."""
    try:
        owner = _read_json(Path(path) / OWNER_NAME, limit=16 * 1024)
    except (OSError, ValueError):
        return None
    if not isinstance(owner, dict) or owner.get("schema_version") != SCHEMA_VERSION:
        return None
    return {key: value for key, value in owner.items() if isinstance(value, (str, int))}


def _owned_installation(profile, adopt=False):
    """Whether this release may change the game's installation: one it made, and with `adopt`, for
    Install NR and Remove NR, one another release made for the same executable. A player's next
    release goes into a folder of its own, and the old one is often deleted: without this the game
    kept an installation whose daemon, weights and Python were gone, and no release could update it
    or take it out. Turning NR on or off, and pacing, stay with the release that made it."""
    path = installed_path(profile)
    if not path.exists():
        return True, "New game-local installation"
    if path.is_symlink() or getattr(path, "is_junction", lambda: False)():
        return False, "Installation directory cannot be a link or junction"
    if not path.is_dir():
        return False, "A file blocks the installation directory"
    owner = _installation_owner(path)
    if owner is not None and _canonical(owner.get("root", "")) == _canonical(profile.root):
        return True, "Owned by this release"
    if owner is not None and owner.get("game_exe"):
        if _canonical(owner["game_exe"]) != _canonical(profile.game_exe):
            return False, (f"NR in this folder is for {Path(owner['game_exe']).name}: choose that executable, "
                           "or take NR out of it with Remove NR first")
        if adopt:
            return True, (f"Installed by another release, from {owner.get('root') or 'a folder not named'}: "
                          "Install NR puts this release's files in")
    return False, "Existing dlss-nr directory is not owned by this release"


# What an installation's copy of the runtime leaves out, as `_copy_runtime` copies it.
RUNTIME_IGNORE = ("__pycache__", "*.pyc", "*.safetensors", "nvngx_dlssnr.dll", ".git")


def _runtime_sources(root, arch):
    """What `_copy_runtime` copies from the release at `root` into a game's installation, by the
    path there: the Python sources, the layer, the libraries and the shaders."""
    root = Path(root)
    ignored = shutil.ignore_patterns(*RUNTIME_IGNORE)
    sources = {}

    def walk(base, prefix):
        for folder, names, files in os.walk(base):
            skipped = ignored(folder, names + files)
            names[:] = sorted(name for name in names if name not in skipped)
            relative = Path(folder).relative_to(base)
            for name in files:
                if name not in skipped:
                    sources[(Path(prefix) / relative / name).as_posix()] = Path(folder) / name

    for name in SOURCE_DIRS:
        walk(root / "src" / name, "src/" + name)
    walk(root / "work" / "mlx-dlss", "work/mlx-dlss")
    sources[LAYERS[arch]] = root / LAYERS[arch]
    for name in (*LIBRARIES, *_shader_names(root)):
        sources["work/" + name] = root / "work" / name
    return sources


def _hashed(path, hashes):
    key = os.path.normcase(str(path))
    if key not in hashes:
        hashes[key] = _sha256(path)
    return hashes[key]


def _same_content(source, copy, hashes):
    """Whether `copy` has `source`'s bytes: the size and time `shutil.copy2` keeps, else the hash."""
    try:
        first, second = os.stat(source), os.stat(copy)
    except OSError:
        return False
    if first.st_size != second.st_size:
        return False
    return first.st_mtime_ns == second.st_mtime_ns or _hashed(source, hashes) == _hashed(copy, hashes)


def _placed_release_file(root, arch, name, names):
    """The release's file an installation placed beside the game as `name`; None for the game's own
    copies it set aside and for NR's settings."""
    lower = name.lower()
    if lower == PROXY_NAME:
        return Path(root) / PROXIES[arch]
    if lower in DXVK_FILES:
        return Path(root) / "dxvk" / DXVK_DIRS[arch] / lower
    if lower == OPTI_PLUGIN:
        return Path(root) / OPTI_PLUGIN
    if name in _upscaler_names(names):
        return Path(root) / (XESS_PROXY if lower == XESS_NAME else FFX_PROXY)
    return None


def _installed_api(names):
    """The API an installation was made for, from the files it placed."""
    placed = {name.lower() for name in names}
    if OPTI_PLUGIN in placed or _upscaler_names(names):
        return "d3d12"
    if placed & set(DXVK_FILES):
        return "dxvk"
    return "vulkan" if PROXY_NAME in placed else None


def _release_version(root):
    try:
        value = _read_json(Path(root) / "release-metadata.json", limit=64 * 1024)
    except (OSError, ValueError):
        return None
    return value.get("version") if isinstance(value, dict) and isinstance(value.get("version"), str) else None


def installation_state(root, path, hashes=None):
    """NR's installation in `path`, a game's dlss-nr folder, against the release at `root`: None
    where there is none, else {"own", "release_root", "release_found", "version", "exe", "api",
    "current", "changed"}. `current` when every file it copied and placed is this release's, byte
    for byte, and the release that made it is still there; `changed` names the first that is not.
    `hashes` keeps hashes across the games of one look."""
    path, root = Path(path), Path(root)
    owner = _installation_owner(path)
    if owner is None:
        return None
    hashes = {} if hashes is None else hashes
    try:
        record = _game_record(path)
    except (OSError, ValueError):
        record = {"files": {}, "arch": None}
    named = Path(owner["root"]) if owner.get("root") else None
    found = named is not None and named.is_dir()
    arch = record.get("arch") if record.get("arch") in LAYERS else \
        "x86" if (path / LAYERS["x86"]).is_file() else "x64"
    changed = []
    if not found:
        # Its daemon, weights and Python went with that folder.
        changed.append(str(named) if named else OWNER_NAME)
    else:
        key = ("runtime", os.path.normcase(str(root)), arch)
        if key not in hashes:
            hashes[key] = _runtime_sources(root, arch)
        # A file the release itself lacks is the runtime check's to say, not an update's.
        changed += [relative for relative, source in hashes[key].items()
                    if source.is_file() and not _same_content(source, path / relative, hashes)][:1]
    if not changed:
        names = list(record["files"])
        for name, entry in record["files"].items():
            source = _placed_release_file(root, arch, name, names)
            if entry.get("placed") and source is not None and (
                    not source.is_file() or entry.get("sha256") != _hashed(source, hashes)):
                changed.append(name)
                break
    version = owner.get("version") or (_release_version(named) if found else None)
    return {"own": named is not None and _canonical(named) == _canonical(root),
            "release_root": str(named) if named else None, "release_found": found,
            "version": version if isinstance(version, str) else None, "exe": owner.get("game_exe"),
            "api": _installed_api(record["files"]), "current": not changed, "changed": changed}


def _writable(folder):
    """Whether setup can make and remove a file in `folder`: Windows' rights, not the read-only
    flag `os.access` reads."""
    try:
        handle, name = tempfile.mkstemp(prefix=".nr-write-check-", dir=folder)
    except OSError:
        return False
    os.close(handle)
    try:
        os.unlink(name)
    except OSError:
        pass
    return True


ANTICHEAT = {"easyanticheat": "eac", "start_protected_game.exe": "eac", "easyanticheat_x64.dll": "eac",
             "easyanticheat_eos.dll": "eac", "battleye": "battleye", "beclient_x64.dll": "battleye",
             "beclient.dll": "battleye"}


def anticheat(game_exe):
    """The anti-cheat a game ships, "eac" or "battleye", beside its executable or up to three folders
    above it, where Unreal's games keep it."""
    kinds = set()
    for folder in [Path(game_exe).parent, *list(Path(game_exe).parent.parents)[:3]]:
        try:
            names = {entry.name.lower() for entry in os.scandir(folder)}
        except OSError:
            continue
        kinds |= {kind for name, kind in ANTICHEAT.items() if name in names}
    return sorted(kinds)


VC_REDIST = "https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist"
# What the speed test measured, for Save report: src/bench/speed_test.py's result, with the PC.
SPEED_TEST = "work/speed-test.json"
# The DLLs the tests here extracted weights from, by version: 310.8.0.0 (notes/CLAUDE.md, Phase 0),
# and 310.9.16.0, whose preset A is 310.8.0.0's byte for byte (notes/phase72-preset-b.md).
TESTED_DLLS = {"310.8.0.0": "e16bcf15e16e13f527491cdf7845b2fe6521a738d8f7c9c721866a8496e1fc8e",
               "310.9.16.0": "2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f"}
WEIGHTS_LOG = "work/logs/get-weights.log"


def _file_version(path):
    """The file version Windows' Properties shows, from the version resource, or None.

    GetFileVersionInfoW maps the file as data; no code in it runs."""
    if os.name != "nt" or not path or not Path(path).is_file():
        return None
    import ctypes
    from ctypes import wintypes
    version = ctypes.WinDLL("version")
    version.GetFileVersionInfoSizeW.argtypes = (wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD))
    version.GetFileVersionInfoW.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p)
    version.VerQueryValueW.argtypes = (ctypes.c_void_p, wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_void_p),
                                       ctypes.POINTER(wintypes.UINT))
    size = version.GetFileVersionInfoSizeW(str(path), None)
    if not size:
        return None
    data = ctypes.create_string_buffer(size)
    pointer, length = ctypes.c_void_p(), wintypes.UINT()
    if (not version.GetFileVersionInfoW(str(path), 0, size, data)
            or not version.VerQueryValueW(data, "\\", ctypes.byref(pointer), ctypes.byref(length))
            or length.value < 52):
        return None
    # VS_FIXEDFILEINFO: its signature, the structure's version, then the file's as two DWORDs.
    fixed = ctypes.cast(pointer, ctypes.POINTER(wintypes.DWORD * 4)).contents
    if fixed[0] != 0xFEEF04BD:
        return None
    return f"{fixed[2] >> 16}.{fixed[2] & 0xFFFF}.{fixed[3] >> 16}.{fixed[3] & 0xFFFF}"


def _carries_preset_b(path):
    """Whether the user's DLL is one that carries preset B: 310.9.16.0 or later, by its version."""
    version = _file_version(path)
    try:
        return version is not None and tuple(map(int, version.split("."))) >= PRESET_B_SINCE
    except ValueError:
        return False


def _dll_info(path):
    """The user's DLL as a report gives it: its version and whether it is the one tested."""
    if not path or not Path(path).is_file():
        return {"present": False}
    digest = _sha256(path)
    return {"present": True, "size": Path(path).stat().st_size, "version": _file_version(path),
            "sha256": digest, "tested": digest in TESTED_DLLS.values()}


def _load_dependencies(profile, timeout=30):
    # libnr_image.dll's one dependency outside Windows is VCOMP140.DLL, MSVC's OpenMP, which
    # the Visual C++ Redistributable installs: asked for by name, so its absence says so.
    code = """
import ctypes, json, os, sys
paths = json.loads(sys.argv[1]); result = {'loaded': [], 'failures': {}}
handles = [os.add_dll_directory(os.path.dirname(path)) for path in paths]
for path in ['vulkan-1.dll'] + paths:
    try:
        ctypes.WinDLL(path)
        result['loaded'].append(path)
    except OSError as error:
        result['failures'][path] = str(error)
if result['failures']:
    try:
        ctypes.WinDLL('vcomp140.dll')
    except OSError:
        result['failures']['VCOMP140.DLL'] = 'missing'
print(json.dumps(result))
"""
    got = _run([profile.python, "-I", "-c", code,
                json.dumps([str(profile.root / "work" / name) for name in LIBRARIES])], timeout=timeout)
    try:
        result = json.loads(got["stdout"].strip().splitlines()[-1])
    except (ValueError, IndexError):
        result = {"failures": {"dependency_probe": f"no answer in {timeout} s" if got["timed_out"]
                               else got["output"] or "No probe output"}}
    if "VCOMP140.DLL" in result.get("failures", {}):
        result["failures"]["VCOMP140.DLL"] = "missing: install the Microsoft Visual C++ x64 Redistributable, " + VC_REDIST
    result["ok"] = got["returncode"] == 0 and not got["timed_out"] and not result.get("failures")
    return result


def validate(profile):
    checks = []
    # What would keep NR from the game without stopping an installation; the window words each
    # by its name, with `values` in its sentence.
    warnings = []

    def check(name, ok, detail):
        checks.append({"name": name, "ok": bool(ok), "detail": str(detail)})

    def warn(name, detail, *values):
        warnings.append({"name": name, "detail": str(detail), "values": [str(value) for value in values]})

    check("release_root", profile.root.is_dir() and str(profile.root).isascii(),
          "The permanent release root must exist and use an ASCII path")
    check("api", profile.api in ("vulkan", "dxvk", "d3d12"),
          "Native Vulkan, DirectX 8-11 through DXVK, or DirectX 12 through the game's own XeSS or FSR 3.1")
    check("launch_mode", profile.launch_mode in ("direct", "steam") and (
        profile.launch_mode != "steam" or not profile.steam_app_id or profile.steam_app_id.isdecimal()),
        "Direct launch, or Steam with an optional numeric app ID; blank uses autodetection")
    check("python_file", profile.python.is_file(), profile.python)
    info = _python_info(profile.python) if profile.python.is_file() else {}
    check("python_native_x64", _native_python(info),
          "This Python did not answer: " + info["probe_error"] if info.get("probe_error")
          else f"{info.get('platform', 'unknown')} / {info.get('bits', '?')} bit; {info.get('version', '')}")
    check("python_packages", not info.get("package_errors") and all(
        name in info.get("packages", {}) for name in ("numpy", "safetensors")),
        info.get("package_errors") or info.get("packages") or "NumPy and safetensors are required")
    arch = game_architecture(profile.game_exe) if profile.game_exe.is_file() else None
    check("game_architecture", arch in LAYERS,
          f"{profile.game_exe}: {arch or 'not a PE executable'}; 64-bit and 32-bit games are supported")
    layer = LAYERS.get(arch, LAYERS["x64"])
    proxy = PROXIES.get(arch, PROXIES["x64"])
    shader_names = _shader_names(profile.root)
    required = [layer, proxy, *RUNTIME_MODULES, *["work/" + name for name in (*LIBRARIES, *shader_names)]]
    # For DirectX 12, NR's DLL for the upscaler it goes in front of, XeSS's where none is chosen yet.
    target, target_detail = _d3d12_target(profile) if profile.api == "d3d12" else (None, "")
    d3d12_proxy = target["proxy"] if target else XESS_PROXY
    if profile.api == "d3d12":
        required.append(d3d12_proxy)
    missing = [name for name in required if not (profile.root / name).is_file()]
    missing.extend("src/" + name for name in SOURCE_DIRS if not (profile.root / "src" / name).is_dir())
    check("runtime_files", not missing, "Missing: " + ", ".join(missing) if missing else "Complete local release runtime and extractors")
    bad_arch = ["work/" + value for value in LIBRARIES if pe_architecture(profile.root / "work" / value) != "x64"]
    for name in (layer, proxy):
        if arch in LAYERS and (profile.root / name).is_file() and pe_architecture(profile.root / name) != arch:
            bad_arch.append(name)
    if profile.api == "d3d12" and (profile.root / d3d12_proxy).is_file() \
            and pe_architecture(profile.root / d3d12_proxy) != "x64":
        bad_arch.append(d3d12_proxy)
    check("runtime_architecture", not bad_arch, "Wrong architecture: " + ", ".join(bad_arch) if bad_arch
          else f"Native libraries are x64; {layer} and {proxy} for this {arch or 'unidentified'} game")
    dependency = _load_dependencies(profile) if _native_python(info) and not bad_arch else {"ok": False, "failures": {"probe": "Requires native x64 Python and x64 runtime"}}
    failures = dependency.get("failures") or {}
    check("runtime_dependencies", dependency.get("ok"),
          "; ".join(f"{Path(name).name}: {why}" for name, why in failures.items())
          or "Vulkan loader and native DLL dependencies load; no GPU work performed")
    weights = _weights_state(profile)
    dll_ok = bool(profile.dll and profile.dll.is_file() and profile.dll.name.lower() == "nvngx_dlssnr.dll"
                  and pe_architecture(profile.dll) == "x64")
    if weights["ready"]:
        model_detail = weights["detail"]
    elif dll_ok:
        version = _file_version(profile.dll)
        model_detail = (f"Install extracts the weights from {profile.dll}, version {version or 'unknown'}"
                        + ("" if version in TESTED_DLLS else f"; tested with {' and '.join(TESTED_DLLS)}"))
    else:
        model_detail = "Supply your own x64 nvngx_dlssnr.dll or 649-tensor local logical weights"
    check("local_model_input", weights["ready"] or dll_ok, model_detail)
    # Preset B runs on weights of its own, which Install takes out of a DLL that carries them.
    if profile.preset == "B":
        own = _weights_state(profile, "B")
        offered = dll_ok and _carries_preset_b(profile.dll)
        check("preset", own["ready"] or offered,
              "Preset B: " + own["detail"] if own["ready"]
              else f"Install extracts preset B from {profile.dll}" if offered
              else "Preset B needs nvngx_dlssnr.dll 310.9.16.0 or later"
              + (f"; this one is {_file_version(profile.dll) or 'of unknown version'}" if dll_ok else ""))
    else:
        check("preset", profile.preset == "A", f"Preset {profile.preset}, the original network")
    owns, detail = _owned_installation(profile, adopt=True)
    check("installation_target", owns, detail)
    state = installation_state(profile.root, installed_path(profile)) if owns else None
    if state is not None and not state["current"]:
        # Said before Install NR, which puts this release's files in.
        named = state["version"] or (Path(state["release_root"]).name if state["release_root"] else "?")
        warn("nr_update", f"NR in this game came from another release ({named}): Install NR puts this "
             "release's files in", named)
    for name in ("windows-profile.json", "nr_settings.json", "nr_trigger"):
        path = profile.root / "work" / name
        check("state_path_" + name, not path.exists() or (path.is_file() and not path.is_symlink()), path)
    settings_path = profile.root / "work/nr_settings.json"
    try:
        settings_ok = not settings_path.exists() or isinstance(_read_json(settings_path), dict)
    except (OSError, ValueError):
        settings_ok = False
    check("settings_format", settings_ok, "Existing settings must be a JSON object")
    template = profile.root / "VkLayer_dlss_nr.json"
    if not template.is_file():
        template = profile.root / "src/layer/VkLayer_dlss_nr.json"
    try:
        manifest = _read_json(template)
        manifest_ok = isinstance(manifest.get("layer"), dict) and manifest["layer"].get("name") == "VK_LAYER_dlssnr_intel"
    except (OSError, ValueError, AttributeError):
        manifest_ok = False
    check("manifest", manifest_ok, "A valid layer manifest must be present before installation")
    if profile.api == "dxvk":
        folder = profile.root / "dxvk" / DXVK_DIRS.get(arch, "x64")
        wrong = [name for name in DXVK_FILES if pe_architecture(folder / name) != arch]
        check("dxvk_files", arch in LAYERS and not wrong,
              f"DXVK for this {arch} game, from {folder}" if arch in LAYERS and not wrong
              else "The release's DXVK is missing or of another architecture: " + ", ".join(wrong))
    if profile.api == "d3d12":
        # Named for XeSS, the first upscaler NR went in front of; FSR 3.1 and OptiScaler's plugin are said here too.
        check("xess_library", target is not None, target_detail)
        if target is not None and target["custom"]:
            # Said in the window, not only in the details: setup renames that upscaler's DLL, and
            # NR gets frames only while OptiScaler upscales with it.
            warn("optiscaler_custom", f"OptiScaler's custom upscaler {target['custom']} in {target['folder']}: "
                 "NR runs after it while OptiScaler upscales with it", target["custom"], target["folder"])
        elif target is not None and target["upscaler"] == "opti-plugin":
            opti = optiscaler(profile.game_exe)
            if opti is None or opti["upscaler"] not in OPTI_PLUGIN_UPSCALERS:
                warn("optiscaler_plugin",
                     f"OptiScaler plugin in {target['folder']}: choose \"NR + XeSS\" or \"NR + FSR\" in "
                     "OptiScaler's menu (Insert), and adjust NR on its NR tab", target["folder"])
    files_ok, files_detail, aside = _game_files_plan(profile, arch)
    check("game_files", files_ok, files_detail)
    # Where Install NR writes, before it writes: the game's folder, and for DirectX 12 the folder of
    # the upscaler or OptiScaler plugins folder (or its nearest existing parent if not created yet).
    game_folder = profile.game_exe.parent
    if game_folder.is_dir():
        def existing_dir(path):
            for candidate in (Path(path), *Path(path).parents):
                if candidate.is_dir():
                    return candidate
            return Path(path)

        folders = [game_folder] + ([existing_dir(target["folder"])] if target is not None else [])
        refused = [str(folder) for folder in dict.fromkeys(folders) if folder.is_dir() and not _writable(folder)]
        check("game_folder_writable", not refused, "Windows does not let setup write into " + ", ".join(refused)
              if refused else "Setup can write beside the game")
        if arch in LAYERS:
            needed = sum(source.stat().st_size for source in _runtime_sources(profile.root, arch).values()
                         if source.is_file()) + 64 * 1024 * 1024
            try:
                free = shutil.disk_usage(game_folder).free
            except OSError:
                free = None
            check("game_disk_space", free is None or free >= needed,
                  f"{needed // 2 ** 20} MB needed beside the game, "
                  + (f"{free // 2 ** 20} MB free" if free is not None else "free space unknown"))
    cheats = anticheat(profile.game_exe)
    if cheats:
        named = ", ".join({"eac": "EasyAntiCheat", "battleye": "BattlEye"}[kind] for kind in cheats)
        warn("anticheat", f"The game carries {named}: in online play it may block NR or flag the account. "
             "Play with NR offline", named)
    if profile.api == "vulkan" and arch in LAYERS:
        others = _vulkan_elsewhere(profile.game_exe)
        name = profile.game_exe.name
        if others:
            warn("vulkan_executable_other", f"{name} does not load the Vulkan loader itself, and NR reaches only "
                 f"the executable chosen here. {', '.join(others)} beside it does: if the game draws with "
                 "Vulkan there, choose that", name, ", ".join(others))
        elif others is not None:
            warn("vulkan_executable", f"{name} does not load the Vulkan loader itself, and NR reaches only the "
                 "executable chosen here. If the game draws with Vulkan in another one, choose that", name)
    # This window's level is what Launch game gives, and with UAC off what every program has.
    if _high(_integrity()):
        if _uac_enabled() is False:
            warn("uac_off", "UAC is off, so Windows runs every program as administrator, and NR cannot reach "
                 "a game that runs so. NR needs UAC on, as Windows has it by default")
        else:
            warn("window_elevated", "This window runs as administrator, and so does a game started with "
                 "Launch game: NR cannot reach a game that runs so. Start the game, and Steam or the "
                 "launcher that starts it, without administrator rights")
    ok = all(item["ok"] for item in checks)
    # What Install NR would do, for the window to say before it does it.
    plan = {"destination": str(installed_path(profile)), "aside": aside,
            "update": None if state is None or state["current"] else {
                "version": state["version"], "release_root": state["release_root"],
                "release_found": state["release_found"]}}
    return {"ok": ok, "error": None if ok else "Preflight checks failed", "checks": checks,
            "warnings": warnings, "python_info": info, "weights": weights, "presets": _presets_ready(profile),
            "runtime_dependencies": dependency, "plan": plan}


def ensure_dependencies(profile, emit=None):
    info = _python_info(profile.python)
    if not _native_python(info):
        return {"ok": False, "error": "Choose native x64 Windows Python before preparing dependencies", "output": info.get("output", "")}
    packages = info.get("packages", {})
    if not info.get("package_errors") and all(name in packages for name in ("numpy", "safetensors")):
        # Nothing to prepare. The release's own Python comes with both (scripts/fetch_python.py),
        # and so may one the player chose; and the embeddable package has no venv module to make
        # an environment from.
        return {"ok": True, "error": None, "python": str(profile.python), "profile": profile.to_dict(),
                "output": (f"{profile.python} already has numpy {packages['numpy']} and "
                           f"safetensors {packages['safetensors']}\n"), "commands": []}
    directory = profile.root / "work/windows-python"
    interpreter = directory / "Scripts/python.exe"
    commands = []
    try:
        if directory.exists() and (directory.is_symlink() or not (directory / "pyvenv.cfg").is_file()):
            raise ValueError("Existing windows-python directory is not a local Python virtual environment")
        if not interpreter.is_file():
            directory.parent.mkdir(parents=True, exist_ok=True)
            if emit:
                emit("Creating release-local Python environment\n")
            got = _run([profile.python, "-I", "-m", "venv", str(directory)], timeout=120, emit=emit)
            commands.append(got)
            if got["returncode"] != 0 or got["timed_out"]:
                raise RuntimeError("Could not create the local virtual environment")
        if emit:
            emit("Installing NumPy and safetensors into the local environment\n")
        got = _run([interpreter, "-I", "-m", "pip", "install", "--disable-pip-version-check",
                    "--only-binary=:all:", "numpy", "safetensors"], timeout=600, emit=emit)
        commands.append(got)
        if got["returncode"] != 0 or got["timed_out"]:
            raise RuntimeError("Dependency installation failed; the global interpreter was not modified")
        chosen = replace(profile, python=interpreter)
        chosen_info = _python_info(chosen.python)
        if (not _native_python(chosen_info) or chosen_info.get("package_errors")
                or not all(name in chosen_info.get("packages", {}) for name in ("numpy", "safetensors"))):
            raise RuntimeError("The local interpreter did not pass its dependency checks")
        return {"ok": True, "error": None, "python": str(chosen.python),
                "profile": chosen.to_dict(), "output": "\n".join(value["output"] for value in commands),
                "commands": commands}
    except (OSError, ValueError, RuntimeError) as error:
        return {"ok": False, "error": str(error), "output": "\n".join(value["output"] for value in commands), "commands": commands}


def _copy_runtime(profile, stage, destination):
    ignore = shutil.ignore_patterns(*RUNTIME_IGNORE)
    for name in SOURCE_DIRS:
        shutil.copytree(profile.root / "src" / name, stage / "src" / name,
                        dirs_exist_ok=True, ignore=ignore)
    shutil.copytree(profile.root / "work/mlx-dlss", stage / "work/mlx-dlss",
                    dirs_exist_ok=True, ignore=ignore)
    arch = game_architecture(profile.game_exe)
    layer = LAYERS[arch]
    shutil.copy2(profile.root / layer, stage / layer)
    for name in (*LIBRARIES, *_shader_names(profile.root)):
        shutil.copy2(profile.root / "work" / name, stage / "work" / name)
    template = profile.root / "VkLayer_dlss_nr.json"
    if not template.is_file():
        template = profile.root / "src/layer/VkLayer_dlss_nr.json"
    manifest = _read_json(template)
    manifest["layer"]["library_path"] = str(destination / layer)
    manifest["layer"]["library_arch"] = "64" if arch == "x64" else "32"
    _atomic_json(stage / "VkLayer_dlss_nr.json", manifest)
    # The release's version too, which the list of games shows once this folder is gone.
    owner = {"schema_version": SCHEMA_VERSION, "root": str(profile.root), "game_exe": str(profile.game_exe)}
    version = _release_version(profile.root)
    if version:
        owner["version"] = version
    _atomic_json(stage / OWNER_NAME, owner)


def _sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def _dxvk_logs(profile):
    """The logs DXVK writes into the folder a game was started in, without DXVK_LOG_PATH."""
    return [f"{profile.game_exe.stem}_{Path(module).stem}.log" for module in DXVK_FILES]


DXVK_LOG_PART = 8 * 1024
# NR's DirectX 12 log may end in the stacks of a frozen game's threads (nr_xess_watch.h).
XESS_LOG_PART = 48 * 1024


def _dxvk_log_report(profile):
    """This game's DXVK logs, for Save report, wherever NR's launches leave them: the release's
    work/logs, the game's folder and the folders the proxy saw it started in. Whether DXVK drew
    the game at all is in them; a report without them could not tell (issue #12). Each log
    whole, or its first and last DXVK_LOG_PART: the start names the GPU and the device."""
    if profile.api != "dxvk":
        return []
    folders = [profile.root / "work/logs", profile.game_exe.parent]
    try:
        started = installed_path(profile) / START_FOLDERS
        if started.is_file():
            folders += [Path(line.strip()) for line in
                        started.read_text(encoding="utf-8", errors="replace").splitlines() if line.strip()]
    except OSError:
        pass
    logs, seen = [], set()
    for folder in folders:
        for name in _dxvk_logs(profile):
            path = folder / name
            try:
                if not path.is_absolute() or path.is_symlink() or not path.is_file() or _canonical(path) in seen:
                    continue
                seen.add(_canonical(path))
                logs.append(_log_part(path))
            except OSError:
                continue
    return logs


def _log_part(path, part=DXVK_LOG_PART):
    """A log for Save report: whole, or its first and last `part` bytes."""
    stat = path.stat()
    with path.open("rb") as handle:
        if stat.st_size <= 2 * part:
            text = handle.read(2 * part)
        else:
            text = handle.read(part)
            handle.seek(stat.st_size - part)
            text += b"\n[...]\n" + handle.read(part)
    return {"path": str(path), "size": stat.st_size,
            "modified_utc": datetime.fromtimestamp(stat.st_mtime, timezone.utc).isoformat(),
            "text": text.decode("utf-8", errors="replace")}


def _xess_log_report(profile):
    """NR's DirectX 12 log, for Save report: the `nr-xess.log` NR's libxess.dll, FidelityFX DLL or
    OptiScaler plugin writes beside itself. Whether the game's upscaler reached NR at all, and why
    a frame was turned down, is there and nowhere else (issue #58); and where a game's threads stood
    when it froze as NR came on (#63). Whole, or its first and last XESS_LOG_PART; None without an
    installation."""
    if profile.api != "d3d12":
        return None
    try:
        record = _game_record(installed_path(profile))
        plugin_dir = _opti_plugin_placed(record, profile)
        if plugin_dir is not None:
            path = plugin_dir / OPTI_PLUGIN_DIR / XESS_LOG
        else:
            placed = _upscaler_placed(record, profile)
            path = placed[0] / XESS_LOG if placed else None
        if path is None or path.is_symlink() or not path.is_file():
            return None
        return _log_part(path, XESS_LOG_PART)
    except (OSError, ValueError, AttributeError, TypeError):
        return None


def _game_record(folder):
    """What NR put beside the game, from an installation folder (or its stage)."""
    path = Path(folder) / GAME_FILES
    if not path.exists():
        return {"schema_version": SCHEMA_VERSION, "arch": None, "files": {}}
    record = _read_json(path, limit=64 * 1024)
    if not isinstance(record, dict) or not isinstance(record.get("files"), dict):
        raise ValueError(f"{path} is not a record of placed game files")
    return record


def _game_sources(profile, arch, stage=None):
    """What goes into the game's folders, by name: (source, the folder it goes into).

    Beside the executable, the proxy for every Vulkan or DirectX 8-11 game, and DXVK for DirectX 8-11.
    For DirectX 12, in the folder of the game's upscaler, XeSS, FSR 3.1 or OptiScaler's custom one
    (`_d3d12_target`): a copy of its DLL under another name, NR's in its place, and NR's settings for
    it, which install writes into `stage` first."""
    game = profile.game_exe.parent
    if profile.api == "d3d12":
        record = _game_record(stage or installed_path(profile))
        target, detail = _d3d12_target(profile, record)
        if target is None:
            raise ValueError(detail)
        folder, name = target["folder"], target["name"]
        if target["upscaler"] == "opti-plugin":
            return {OPTI_PLUGIN: (profile.root / OPTI_PLUGIN, folder),
                    XESS_SETTINGS: (Path(stage or installed_path(profile)) / XESS_SETTINGS,
                                    folder / OPTI_PLUGIN_DIR)}
        # The copy first, while the game's own is still where it was.
        return {target["original"]: (_upscaler_original(profile, folder, name, record, stage), folder),
                name: (profile.root / target["proxy"], folder),
                XESS_SETTINGS: (Path(stage or installed_path(profile)) / XESS_SETTINGS, folder)}
    sources = {PROXY_NAME: (profile.root / PROXIES[arch], game)}
    if profile.api == "dxvk":
        folder = profile.root / "dxvk" / DXVK_DIRS[arch]
        sources.update((name, (folder / name, game)) for name in DXVK_FILES)
    return sources


def _game_target(profile, name, entry):
    """Where a file NR placed went: its record's folder, or beside the game."""
    return (Path(entry["folder"]) if entry.get("folder") else profile.game_exe.parent) / name


def _game_files_check(profile, arch):
    """Whether installing may touch the game's folder, its detail, and which of the game's files it
    would set aside."""
    ok, detail, _ = _game_files_plan(profile, arch)
    return ok, detail


def _game_files_plan(profile, arch):
    try:
        record = _game_record(installed_path(profile))
    except (OSError, ValueError) as error:
        return False, str(error), []
    if arch not in LAYERS:
        return True, "Nothing is put beside the game", []
    try:
        sources = _game_sources(profile, arch)
    except (OSError, ValueError) as error:
        return False, str(error), []
    placed = [name for name, entry in record["files"].items() if entry.get("placed")]
    # An installation from before the proxy has fewer files placed, and gains it; one with
    # DXVK's files placed for DirectX cannot become a Vulkan one without Remove NR first.
    if placed and (not set(placed) <= set(sources) or record.get("arch") != arch):
        return False, "Remove NR from this game before changing its graphics API, upscaler or executable", []
    aside = []
    upscalers = _upscaler_names(sources)
    for name, (source, folder) in sources.items():
        target = folder / name
        entry = record["files"].get(name, {})
        if target.is_symlink() or (target.exists() and not target.is_file()):
            return False, f"{target} is not a regular file", []
        if name in upscalers and entry.get("placed") and target.is_file() \
                and _sha256(target) != entry.get("sha256"):
            who = "The game has" if _custom_upscaler(folder) is None else "A new copy of the custom upscaler has"
            return False, f"{who} replaced NR's {name}, in an update most likely: Remove NR, then Install NR again", []
        if target.is_file() and not entry.get("placed") and source.is_file() \
                and _sha256(target) != _sha256(source) \
                and not (name == XESS_SETTINGS and _wrote_by_setup(target)):
            aside.append(name)
    return True, ("Set aside, and put back by Remove NR: " + ", ".join(aside) if aside
                  else "No file of the game's is replaced"), aside


def _place_game_files(profile, arch, folder):
    """Put the proxy, and DXVK for DirectX 8-11, beside the game, or NR's libxess.dll in front of
    the game's for DirectX 12 (_game_sources), each step recorded in `folder`'s GAME_FILES first.

    A file of the same name that NR did not put there is moved into `folder`'s GAME_BACKUP
    and comes back with Remove NR; an identical copy someone else put there is left alone.
    `folder` is the installation's stage, in the game's own folder, so every move is a
    rename. Returns what was done, for _undo_game_files; undoes its own part if it fails."""
    game = profile.game_exe.parent
    folder = Path(folder)
    record = _game_record(folder)
    record["arch"] = arch
    if "logs_before" not in record:
        # DXVK's logs already beside the game stay when NR is removed; only later ones go.
        record["logs_before"] = [name for name in _dxvk_logs(profile) if (game / name).exists()]
    # And in the folders the game is started in, those written before this.
    record.setdefault("installed_time", time.time())
    files = record["files"]
    done = []
    try:
        for name, (source, place) in _game_sources(profile, arch, folder).items():
            place.mkdir(parents=True, exist_ok=True)
            target = place / name
            ours = _sha256(source)
            entry = files.get(name, {})
            if target.is_symlink() or (target.exists() and not target.is_file()):
                raise ValueError(f"{target} is not a regular file")
            if target.is_file():
                current = _sha256(target)
                if current == ours:
                    if not entry.get("placed"):
                        files[name] = {"placed": False, "sha256": ours}
                        _atomic_json(folder / GAME_FILES, record)
                    continue
                if (entry.get("placed") and current == entry.get("sha256")) or \
                        (name == XESS_SETTINGS and (entry.get("placed") or _wrote_by_setup(target))):
                    # NR's own copy from an earlier release: kept aside until this one commits. Its
                    # settings are NR's own whatever was changed in them (`_follow_game`).
                    undo = folder / ".undo"
                    undo.mkdir(exist_ok=True)
                    os.replace(target, undo / name)
                    done.append((name, "replaced", dict(entry), target))
                else:
                    backup = folder / GAME_BACKUP
                    backup.mkdir(exist_ok=True)
                    if (backup / name).exists():
                        raise ValueError(f"{backup / name} already holds a set-aside file")
                    os.replace(target, backup / name)
                    entry = {"backup": True, "previous_sha256": current}
                    done.append((name, "set-aside", None, target))
            else:
                done.append((name, "added", None, target))
            temporary = place / (name + ".dlss-nr-new")
            shutil.copy2(source, temporary)
            os.replace(temporary, target)
            files[name] = {"placed": True, "sha256": ours, "backup": bool(entry.get("backup")),
                           "previous_sha256": entry.get("previous_sha256")}
            if place != game:
                files[name]["folder"] = str(place)
            _atomic_json(folder / GAME_FILES, record)
    except BaseException:
        _undo_game_files(profile, folder, done)
        raise
    return done


def _write_proxy_environment(profile, stage, destination):
    """ENV_FILE, which the proxy reads in the game's process: the layer's environment, the game
    it is for, where to record a launch, and the game's own loader if one was set aside."""
    lines = ["# Read by vulkan-1.dll beside the game (nr_vulkan_proxy.c) in the game's own process."
             if profile.api != "d3d12" else
             "# Read by NR's libxess.dll, FidelityFX DLL or OptiScaler plugin "
             "(src/dx12/nr_xess.c, nr_ffx.c, nr_opti.c), in the game's process.",
             "NR_GAME_EXE=" + str(profile.game_exe),
             "NR_LAUNCH_STATE=" + str(profile.root / "work/windows-wizard/launch-state.json")]
    if _game_record(stage)["files"].get(PROXY_NAME, {}).get("backup"):
        lines.append("NR_REAL_VULKAN=" + str(destination / GAME_BACKUP / PROXY_NAME))
    lines += [f"{name}={value}" for name, value in layer_environment(profile).items()]
    (stage / ENV_FILE).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


# XESS_SETTINGS' lines that follow a choice in the window.
CHOICE_KEYS = ("inproc", "cache", "cache_fade", "async", "async_max_lag")
# ... and those that say where the release and its daemon are: setup's alone.
PLACE_KEYS = ("pipe", "env")
XESS_HEADER = "# Read by NR's "


def _cache_lines(profile):
    """XESS_SETTINGS' lines for the experimental speed-up: the network on every other frame at
    most, or on every frame; and whether each new answer is faded in (`nr_cache_fade`)."""
    return ["cache=2" if profile.nr_cache and not profile.nr_dx12_async else "cache=0",
            "cache_fade=1" if profile.nr_cache_fade and not profile.nr_dx12_async else "cache_fade=0"]


def _async_lines(profile):
    """XESS_SETTINGS' lines for DX12 non-blocking shrink-async mode and bounded max-lag yield."""
    return ["async=1" if profile.nr_dx12_async else "async=0",
            f"async_max_lag={profile.nr_dx12_async_lag}"]


def _choice_lines(profile):
    """XESS_SETTINGS' lines for the window's choices: whether the network runs in the game's own
    process, the speed-up and async mode."""
    return [f"inproc={1 if profile.nr_dx12_inproc else 0}"] + _cache_lines(profile) + _async_lines(profile)


def _write_xess_settings(profile, stage, destination, edits=None):
    """XESS_SETTINGS, which NR's libxess.dll, amd_fidelityfx_dx12.dll or OptiScaler plugin reads
    beside it: NR after the upscaler, on its output, the daemon's pipe, the ENV_FILE to start the
    daemon from, whose trigger turns NR on and off, and the window's choices (`_choice_lines`).
    `edits`, the lines changed in the game since setup wrote them (`_follow_game`), stay changed."""
    lines = [XESS_HEADER + "libxess.dll, FidelityFX DLL or OptiScaler plugin beside it "
             "(src/dx12/nr_xess.c, nr_ffx.c, nr_opti.c); Install NR writes it.",
             "mode=after", "pipe=" + layer_environment(profile)["NR_LAYER_SOCKET"],
             "env=" + str(destination / ENV_FILE)] + _choice_lines(profile)
    edits = dict(edits or {})
    lines = [f"{key}={edits.pop(key)}" if equals and not line.startswith("#") and key in edits else line
             for line in lines for key, equals, _ in [line.partition("=")]]
    lines += [f"{key}={value}" for key, value in edits.items()]
    (stage / XESS_SETTINGS).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def _xess_values(path):
    """An XESS_SETTINGS' keys and values as the proxy reads them (nr_xess.c, read_settings): the last
    line of a key counts."""
    values = {}
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        key, equals, value = line.partition("=")
        if equals and not line.startswith("#"):
            values[key] = value
    return values


def _wrote_by_setup(path):
    """Whether an XESS_SETTINGS is setup's, of this release or an earlier one, by its first line."""
    try:
        with Path(path).open("rb") as handle:
            return handle.read(256).startswith(XESS_HEADER.encode("utf-8"))
    except OSError:
        return False


def _whole(text):
    """A setting's number as the proxy takes it, atoi's."""
    found = re.match(r"\s*[+-]?\d+", text or "")
    return int(found.group()) if found else 0


def _follow_game(profile):
    """The profile with what was changed in the game since setup wrote it, and the changed lines.

    OptiScaler's NR tab keeps async mode in the game's XESS_SETTINGS, and players edit it by hand, as
    one did to run Shadow of the Tomb Raider (`mode=before`, #66). Setup took neither for its own file:
    Update NR put async mode off again and set the changed file aside as the game's, the next update
    found one set aside already and failed, and Remove NR refused.

    What setup wrote is the installation's copy. A line changed in the game since is kept, unless the
    window's choice for it has moved too, which is the later of the two."""
    if profile.api != "d3d12":
        return profile, {}
    folder = installed_path(profile)
    try:
        entry = _game_record(folder)["files"].get(XESS_SETTINGS)
        if not isinstance(entry, dict) or not entry.get("placed"):
            return profile, {}
        wrote, now = _xess_values(folder / XESS_SETTINGS), _xess_values(_game_target(profile, XESS_SETTINGS, entry))
    except (OSError, ValueError):
        return profile, {}
    asked = dict(line.split("=", 1) for line in _choice_lines(profile))
    moved = {key for key in asked if key in wrote and asked[key] != wrote[key]}
    edits = {key: value for key, value in now.items()
             if key not in PLACE_KEYS and key not in moved and wrote.get(key) != value}
    # The two modes that exclude each other: the one the window has just turned on stands.
    if "cache" in moved and _whole(asked["cache"]) >= 2:
        edits.pop("async", None)
    if "async" in moved and _whole(asked["async"]) >= 1:
        edits.pop("cache", None)
    values = {**asked, **edits}
    return replace(profile, nr_dx12_inproc=_whole(values["inproc"]) != 0,
                   nr_cache=_whole(values["cache"]) >= 2, nr_cache_fade=_whole(values["cache_fade"]) != 0,
                   nr_dx12_async=_whole(values["async"]) >= 1,
                   nr_dx12_async_lag=min(max(_whole(values["async_max_lag"]), 0), 32)), edits


def _rewrite_choice_lines(profile, edits=None, game=True):
    """The window's choices in XESS_SETTINGS where NR's DirectX 12 DLL reads them, beside the game's
    upscaler, and in the installation's copy: the DLL reads the file again while the game runs, so the
    speed-up and async mode change within a second, and where the network runs at the next start.
    Every other line is kept as it was, and each file is replaced whole, as `_rewrite_pacing_lines`
    replaces ENV_FILE. `edits` as `_write_xess_settings` takes them; without `game`, the installation's
    copy alone. Returns how many were written."""
    folder = installed_path(profile)
    record = _game_record(folder)
    entry = record["files"].get(XESS_SETTINGS)
    placed = _game_target(profile, XESS_SETTINGS, entry) if isinstance(entry, dict) else None
    lines = [f"{key}={(edits or {}).get(key, value)}" for key, value in
             (line.split("=", 1) for line in _choice_lines(profile))]
    written = 0
    for path in (folder / XESS_SETTINGS, placed if game else None):
        if path is None or not path.is_file():
            continue
        kept = [line for line in path.read_text(encoding="utf-8").splitlines()
                if line.split("=", 1)[0].strip() not in CHOICE_KEYS]
        temporary = path.with_name(path.name + ".new")
        temporary.write_text("\n".join(kept + lines) + "\n", encoding="utf-8", newline="\n")
        os.replace(temporary, path)
        written += 1
        if path == placed and entry.get("placed"):
            entry["sha256"] = _sha256(path)
            _atomic_json(folder / GAME_FILES, record)
    return written


def _undo_game_files(profile, folder, done):
    """Reverse _place_game_files' steps, last first, with the record where `folder` now is."""
    folder = Path(folder)
    for name, kind, entry, target in reversed(done):
        target.unlink(missing_ok=True)
        if kind == "added" and target.parent.name.lower() == OPTI_PLUGIN_DIR:
            try:
                target.parent.rmdir()
            except OSError:
                pass
        if kind == "set-aside" and (folder / GAME_BACKUP / name).is_file():
            os.replace(folder / GAME_BACKUP / name, target)
        elif kind == "replaced" and (folder / ".undo" / name).is_file():
            os.replace(folder / ".undo" / name, target)
    try:
        record = _game_record(folder)
        for name, kind, entry, _ in done:
            if kind == "replaced" and entry:
                record["files"][name] = entry
            else:
                record["files"].pop(name, None)
        _atomic_json(folder / GAME_FILES, record)
    except (OSError, ValueError):
        pass


def uninstall(profile, emit=None):
    """Take NR out of the game's folder: the files it put there go, the game's own come back."""
    allowed, detail = _install_process_guard(profile)
    if not allowed:
        return {"ok": False, "error": detail}
    destination = installed_path(profile)
    if not destination.exists():
        return {"ok": True, "error": None, "removed": False, "detail": "NR is not installed beside this game"}
    owns, detail = _owned_installation(profile, adopt=True)
    if not owns:
        return {"ok": False, "error": detail}
    # Launch options an earlier setup gave Steam would go on starting the game through a
    # wrapper whose layer is gone, and the game would not start. The bridge returns them first.
    steam = profile.root / "work/windows-wizard/steam-backup.json"
    if steam.exists():
        try:
            pending = not _read_json(steam, limit=64 * 1024).get("restored")
        except (OSError, ValueError, AttributeError):
            pending = True
        if pending:
            return {"ok": False, "error": "Restore Steam's launch options before removing NR"}
    kept, lost, updated = [], [], []
    try:
        record = _game_record(destination)
        placed_any = any(entry.get("placed") for entry in record["files"].values())
        opti_plugin = _opti_plugin_placed(record, profile)
        upscaler = _upscaler_placed(record, profile)
        upscalers = _upscaler_names(record["files"])
        for name in sorted(record["files"]):
            entry = record["files"][name]
            if entry.get("placed"):
                target = _game_target(profile, name, entry)
                if name in upscalers and target.is_file() and _sha256(target) != entry.get("sha256"):
                    # The game put its own back over NR's, in an update: it stays, and the one set
                    # aside, which it replaces, goes with the installation.
                    updated.append(name)
                    del record["files"][name]
                    _atomic_json(destination / GAME_FILES, record)
                    continue
                if name != XESS_SETTINGS and target.is_file() and _sha256(target) != entry.get("sha256"):
                    kept.append(name)
                    continue
                # NR's settings go whatever was changed in them, in OptiScaler's NR tab or by hand.
                target.unlink(missing_ok=True)
                backup = destination / GAME_BACKUP / name
                if name == XESS_SETTINGS and _wrote_by_setup(backup):
                    pass   # an earlier setup took NR's own changed settings for the game's
                elif entry.get("backup") and backup.is_file():
                    os.replace(backup, target)
                    if emit:
                        emit(f"Put back the game's own {name}\n")
                elif entry.get("backup"):
                    lost.append(name)
            del record["files"][name]
            _atomic_json(destination / GAME_FILES, record)
        if placed_any:
            _remove_dxvk_logs(profile, destination, record)
        if upscaler and not kept:
            (upscaler[0] / XESS_LOG).unlink(missing_ok=True)
        if opti_plugin and not kept:
            nr_dir = opti_plugin / OPTI_PLUGIN_DIR
            for leftover in (XESS_LOG, XESS_SETTINGS + ".tmp", *OPTI_PLUGIN_COPIES):
                (nr_dir / leftover).unlink(missing_ok=True)
            try:
                nr_dir.rmdir()
            except OSError:
                pass
        if kept:
            return {"ok": False, "error": "Changed since NR put them there, so left as they are: "
                    + ", ".join(kept) + ". The dlss-nr folder keeps the game's originals.", "kept": kept}
        shutil.rmtree(destination)
        (profile.root / "work" / "nr_trigger").unlink(missing_ok=True)
    except (OSError, ValueError) as error:
        return {"ok": False, "error": str(error)}
    if emit:
        emit("NR removed from the game\n")
    result = {"ok": True, "error": None, "removed": True, "trigger_exists": False}
    if updated:
        result["updated_by_game"] = updated
    if lost:
        # The set-aside copies were deleted from dlss-nr by hand; Steam's file check restores them.
        result["missing_originals"] = lost
    return result


def _remove_dxvk_logs(profile, destination, record):
    """The logs NR's DXVK wrote into the game's folders.

    DXVK logs into the folder the game was started in, as <game>_<module>.log, until
    DXVK_LOG_PATH is set. The proxy sets it when DXVK loads vulkan-1.dll, after DXVK's first
    log is open, and lists that folder in START_FOLDERS. Beside the executable, the logs that
    were there before NR stay; in the other folders, those last written before it."""
    game = profile.game_exe.parent
    for name in _dxvk_logs(profile):
        if name not in record.get("logs_before", []):
            (game / name).unlink(missing_ok=True)
    since = record.get("installed_time")
    started = destination / START_FOLDERS
    if not isinstance(since, (int, float)) or not started.is_file():
        return
    for line in started.read_text(encoding="utf-8", errors="replace").splitlines():
        folder = Path(line.strip())
        # A folder that cannot be reached keeps its log, not NR.
        try:
            if not folder.is_absolute() or _canonical(folder) == _canonical(game):
                continue
            for name in _dxvk_logs(profile):
                log = folder / name
                # A file's time can be coarser than this clock: 2 s on FAT.
                if log.is_file() and not log.is_symlink() and log.stat().st_mtime >= since - 2:
                    log.unlink()
        except OSError:
            continue


def _process_snapshot():
    if os.name != "nt":
        raise ValueError("Windows process inspection is required before installation")
    executable = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    script = "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); $ErrorActionPreference='Stop'; @(Get-CimInstance Win32_Process | Select-Object ProcessId,Name,ExecutablePath) | ConvertTo-Json -Compress"
    got = _run([executable, "-NoProfile", "-NonInteractive", "-Command", script], timeout=4)
    if got["returncode"] != 0 or got["timed_out"]:
        raise ValueError("Could not safely inspect running games: " + got["output"])
    parsed = json.loads(got["stdout"] or "[]")
    return parsed if isinstance(parsed, list) else [parsed]


def _running_executable(pid):
    """The executable of the process `pid` while it is still running, else None.

    One handle and two queries. The status check runs every 5 s while the window is in
    front, and the whole WMI process list it used to take cost 0.45 s of CPU each time, in
    a PowerShell started for it, while the game played."""
    if os.name != "nt":
        raise ValueError("Windows process inspection is required")
    if not isinstance(pid, int) or isinstance(pid, bool) or pid <= 0:
        return None
    import ctypes
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel32.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
    kernel32.QueryFullProcessImageNameW.argtypes = (
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD))
    kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    try:
        code = wintypes.DWORD()
        if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)) or code.value != 259:  # STILL_ACTIVE
            return None
        size = wintypes.DWORD(32768)
        name = ctypes.create_unicode_buffer(size.value)
        if not kernel32.QueryFullProcessImageNameW(handle, 0, name, ctypes.byref(size)):
            return None
        return name.value
    finally:
        kernel32.CloseHandle(handle)


# SECURITY_MANDATORY_HIGH_RID. From this integrity level up, Windows' Vulkan loader ignores
# VK_LAYER_PATH, and HKCU's layers with it (Vulkan-Loader's is_high_integrity): a game run as
# administrator, or any program with UAC off, gets the proxy's variables and never NR's layer.
HIGH_INTEGRITY = 0x3000


def _high(level):
    return isinstance(level, int) and not isinstance(level, bool) and level >= HIGH_INTEGRITY


def _integrity():
    """This process's mandatory integrity level, as the proxy records a game's: 0x2000 medium,
    0x3000 high. None off Windows or when the token cannot be read."""
    if os.name != "nt":
        return None
    import ctypes
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32")
    advapi32 = ctypes.WinDLL("advapi32")
    kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
    advapi32.OpenProcessToken.argtypes = (wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE))
    advapi32.GetTokenInformation.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD,
                                             ctypes.POINTER(wintypes.DWORD))
    advapi32.GetSidSubAuthorityCount.restype = ctypes.POINTER(ctypes.c_ubyte)
    advapi32.GetSidSubAuthorityCount.argtypes = (ctypes.c_void_p,)
    advapi32.GetSidSubAuthority.restype = ctypes.POINTER(wintypes.DWORD)
    advapi32.GetSidSubAuthority.argtypes = (ctypes.c_void_p, wintypes.DWORD)
    token = wintypes.HANDLE()
    if not advapi32.OpenProcessToken(kernel32.GetCurrentProcess(), 0x0008, ctypes.byref(token)):  # TOKEN_QUERY
        return None
    try:
        # TOKEN_MANDATORY_LABEL, then its SID; the level is the SID's last part.
        label, size = ctypes.create_string_buffer(128), wintypes.DWORD()
        if not advapi32.GetTokenInformation(token, 25, label, 128, ctypes.byref(size)):  # TokenIntegrityLevel
            return None
        sid = ctypes.cast(label, ctypes.POINTER(ctypes.c_void_p))[0]
        count = advapi32.GetSidSubAuthorityCount(sid)[0]
        return int(advapi32.GetSidSubAuthority(sid, count - 1)[0]) if count else None
    finally:
        kernel32.CloseHandle(token)


def _uac_enabled():
    """Whether User Account Control is on; with it off an administrator's every program runs
    elevated. None off Windows or when the policy cannot be read."""
    if os.name != "nt":
        return None
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r"SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System") as key:
            return bool(winreg.QueryValueEx(key, "EnableLUA")[0])
    except FileNotFoundError:
        return True  # Windows' default
    except OSError:
        return None


def _launch_state(profile):
    path = profile.root / "work/windows-wizard/launch-state.json"
    if not path.exists():
        return {}
    value = _read_json(path, limit=128 * 1024)
    if not isinstance(value, dict):
        raise ValueError("Launch state must be a JSON object")
    return value


def _install_process_guard(profile):
    try:
        processes = _process_snapshot()
        state = _launch_state(profile)
        game_directory = _canonical(profile.game_exe.parent)
        for process in processes:
            executable = process.get("ExecutablePath")
            if executable and _canonical(executable).startswith(game_directory + "/"):
                return False, "Close the selected game before changing its installation"
            if not executable and str(process.get("Name", "")).casefold() == profile.game_exe.name.casefold():
                return False, "A matching game process could not be inspected; close it before installation"
            if state.get("pid") == process.get("ProcessId") and state.get("game_exe") and executable:
                if _canonical(executable) == _canonical(state["game_exe"]):
                    return False, "Another game is still using this release; close it before installation"
        return True, "No selected or release-owned game is running"
    except (OSError, ValueError, TypeError) as error:
        return False, str(error)


def install(profile, emit=None):
    allowed, detail = _install_process_guard(profile)
    if not allowed:
        return {"ok": False, "error": detail}
    checked = validate(profile)
    failed = {item["name"] for item in checked["checks"] if not item["ok"]}
    if failed == {"python_packages"}:
        prepared = ensure_dependencies(profile, emit=emit)
        if not prepared["ok"]:
            return prepared
        profile = Profile.from_dict(prepared["profile"])
        checked = validate(profile)
    if not checked["ok"]:
        return checked
    commands = []
    preset_b_before = _weights_state(profile, "B")["ready"]

    def keep_log():
        # Kept for Save report: the window shows it only until the next action (issue #12).
        try:
            (profile.root / "work/logs").mkdir(parents=True, exist_ok=True)
            (profile.root / WEIGHTS_LOG).write_text("\n".join(value["output"] for value in commands),
                                                    encoding="utf-8")
        except OSError:
            pass

    if not checked["weights"]["ready"]:
        if emit:
            emit("Extracting logical weights from your local NVIDIA DLL\n")
        extracted = _run(_python_tool(profile.python, str(profile.root / "scripts/get_weights.py"),
                                      profile.dll, "--work-dir", str(profile.root / "work")),
                         timeout=900, cwd=profile.root, emit=emit)
        commands.append(extracted)
        keep_log()
        if extracted["returncode"] != 0 or extracted["timed_out"] or not _weights_state(profile)["ready"]:
            version = _file_version(profile.dll)
            return {"ok": False, "error": "Weight extraction failed or did not produce 649 logical tensors, "
                    f"from nvngx_dlssnr.dll version {version or 'unknown'} (tested: {', '.join(TESTED_DLLS)}). "
                    "The extractor's output is in Check details and in Save report.",
                    "commands": commands, "output": extracted["output"]}
    # Preset B beside A, from a DLL that carries it, whichever network the profile runs: the
    # window then offers both.
    preset_b_failed = None
    if profile.dll and _carries_preset_b(profile.dll) and not _weights_state(profile, "B")["ready"]:
        if emit:
            emit("Extracting preset B's logical weights from your local NVIDIA DLL\n")
        target = profile.root / PRESETS["B"][0]
        # The unpacker writes no file over another: a new name, then the weights' own.
        fresh = target.with_name(target.name + ".new")
        fresh.unlink(missing_ok=True)
        unpacker = profile.root / "scripts/unpack_preset.py"
        if not unpacker.is_file():
            unpacker = profile.root / "packaging/release/unpack_preset.py"
        extracted = _run(_python_tool(profile.python, str(unpacker),
                                      profile.dll, fresh), timeout=900, cwd=profile.root, emit=emit)
        commands.append(extracted)
        keep_log()
        if extracted["returncode"] == 0 and not extracted["timed_out"] and fresh.is_file():
            os.replace(fresh, target)
        fresh.unlink(missing_ok=True)
        if not _weights_state(profile, "B")["ready"]:
            preset_b_failed = (f"Preset B's extraction failed, from nvngx_dlssnr.dll version "
                               f"{_file_version(profile.dll) or 'unknown'}. The extractor's output is in "
                               "Check details and in Save report.")
            if profile.preset == "B":
                return {"ok": False, "error": preset_b_failed, "commands": commands,
                        "output": extracted["output"]}
    # B is the faster network and the first choice where a release has it: the installation that
    # brings it runs it, whether get_weights.py took it out beside A or unpack_preset.py after.
    # Before that the window could offer only A; from then on, its Network decides (the owner,
    # 2026-10-31).
    if not preset_b_before and profile.preset == "A" and _weights_state(profile, "B")["ready"]:
        profile = replace(profile, preset="B")
    # Recheck every input and destination after extraction, before any game write.
    checked = validate(profile)
    if not checked["ok"]:
        return checked
    allowed, detail = _install_process_guard(profile)
    if not allowed:
        return {"ok": False, "error": detail}
    # What was changed in the game stays: this writes the file it was changed in anew.
    profile, edits = _follow_game(profile)
    if edits and emit:
        emit(f"Kept as changed in the game's {XESS_SETTINGS}: "
             + ", ".join(f"{key}={value}" for key, value in sorted(edits.items())) + "\n")
    destination = installed_path(profile)
    stage = backup = None
    committed = False
    work = profile.root / "work"
    state_files = [profile_path(profile.root), work / "nr_settings.json", work / "nr_trigger"]
    saved = {}
    placed = []
    try:
        saved = {path: path.read_bytes() if path.exists() else None for path in state_files}
        stage = Path(tempfile.mkdtemp(prefix=".dlss-nr-stage-", dir=destination.parent))
        if destination.exists():
            shutil.copytree(destination, stage, dirs_exist_ok=True)
        _copy_runtime(profile, stage, destination)
        if profile.api == "d3d12":
            _write_xess_settings(profile, stage, destination, edits)
        placed = _place_game_files(profile, game_architecture(profile.game_exe), stage)
        if edits:
            # The installation's copy holds setup's own words, the window's choices among them, so that
            # the next update still tells a line the player changed.
            _write_xess_settings(profile, stage, destination,
                                 {key: value for key, value in edits.items() if key in CHOICE_KEYS})
        _write_proxy_environment(profile, stage, destination)
        # What the game's process writes into: DXVK's logs, and the proxy's launch record,
        # for which it makes no folder.
        (work / "logs").mkdir(parents=True, exist_ok=True)
        (work / "windows-wizard").mkdir(parents=True, exist_ok=True)
        allowed, detail = _install_process_guard(profile)
        if not allowed:
            raise ValueError(detail)
        owns, detail = _owned_installation(profile, adopt=True)
        if not owns:
            raise ValueError(detail)
        if destination.exists():
            backup = Path(tempfile.mkdtemp(prefix=".dlss-nr-backup-", dir=destination.parent))
            backup.rmdir()
            destination.rename(backup)
        stage.rename(destination)
        stage = None
        committed = True
        settings = {}
        if saved[work / "nr_settings.json"]:
            settings = json.loads(saved[work / "nr_settings.json"].decode("utf-8-sig"))
            if not isinstance(settings, dict):
                raise ValueError("Settings must be a JSON object")
        settings.setdefault("render_scale", 0.4)
        settings.setdefault("min_extent", 320)
        _atomic_json(work / "nr_settings.json", settings)
        (work / "nr_trigger").unlink(missing_ok=True)
        save_profile(profile)
    except (OSError, ValueError, TypeError, KeyError) as error:
        if placed:
            _undo_game_files(profile, destination if committed else stage, placed)
        if committed:
            shutil.rmtree(destination)
        if backup and backup.exists():
            backup.rename(destination)
            backup = None
        if committed:
            for path, content in saved.items():
                if content is None:
                    path.unlink(missing_ok=True)
                else:
                    path.write_bytes(content)
        return {"ok": False, "error": str(error), "commands": commands}
    finally:
        if stage and stage.exists():
            shutil.rmtree(stage)
    if backup and backup.exists():
        shutil.rmtree(backup)
    shutil.rmtree(destination / ".undo", ignore_errors=True)
    if emit:
        emit("Installation complete; the effect is off\n")
    warnings = list(checked["warnings"])
    if preset_b_failed:
        # Preset A, which the profile runs, is there: the installation stands without B.
        warnings.append({"name": "preset_b_extraction", "detail": preset_b_failed,
                         "values": [_file_version(profile.dll) or "unknown"]})
    return {"ok": True, "error": None, "installed": str(destination), "root": str(profile.root),
            "profile": profile.to_dict(), "commands": commands, "trigger_exists": False,
            "warnings": warnings, "presets": _presets_ready(profile),
            # The window runs the speed test after a first installation, once.
            "speed_test_due": not (profile.root / SPEED_TEST).is_file()}


def _rewrite_pacing_lines(path, wanted):
    """ENV_FILE with `wanted`'s pacing lines replaced in place, every other line byte-identical.

    Why not regenerate the file: it carries `NR_GAME_EXE`, `NR_LAUNCH_STATE` and, when the game's
    own loader was set aside, `NR_REAL_VULKAN` - the installation, in other words, which a
    regenerated file would have to reconstruct and would get wrong the moment any of them moved.
    `nr_menu_bridge.c:write_pacing` makes the same trade for the same reason and its comment says
    so. So the pacing lines are dropped and re-appended from `wanted`, and nothing else is
    touched - not the comment, not the blank lines, not the order of what is left.

    Written through a temporary beside it and `os.replace`d, so a crash mid-write leaves the
    original intact rather than half a file. The worst case is "the last writer won", never a torn
    environment.
    """
    text = path.read_text(encoding="utf-8")
    kept = [line for line in text.splitlines()
            if line.split("=", 1)[0].strip() not in PACING]
    kept += [f"{name}={wanted[name]}" for name in PACING if name in wanted]
    temporary = path.with_name(path.name + ".new")
    temporary.write_text("\n".join(kept) + "\n", encoding="utf-8", newline="\n")
    os.replace(temporary, path)


def set_pacing(profile):
    """Keep frame pacing and the GPU path in the profile AND in the game's env file.

    **Both, and this is a reversal of an earlier decision.** The file used to be the in-game
    panel's alone, on the reasoning that two writers for one file need ordering and none existed:
    a change made in the panel and then any pacing save here reverted it silently, because this
    window wrote from a profile the panel had never touched. That was measured here - the file said
    `NR_GPU_IMAGE=1 NR_LAYER_ASYNC=0 NR_LAYER_LIVE=1` while the profile still said
    `gpu_image_path=false nr_async=true nr_every=4`, so the window's checkbox and the panel's row
    were describing different settings with equal confidence.

    What that decision cost, which the maintainer found: this function returned `applied: true` and
    the window said the change takes effect at the next start, while the file it was describing was
    never written - so the layer kept reading the OLD values until Install NR ran again. `applied`
    was a fact about the installation existing, dressed up as a fact about the write.

    Writing both is now safe, because the panel keeps the profile in step: it writes the file and
    then `write_profile_pacing` (`nr_menu_bridge.c`) folds the same three values into
    `windows-profile.json`, which is where this window reads from. So the window writes the file
    from a profile the panel has already brought up to date, and neither can silently revert the
    other. The lost-update that motivated the earlier decision needed the window's profile to be
    OLDER than the panel's last write, and it no longer can be.

    The residual case, recorded rather than ignored: both sides read-modify-write with no lock, so
    a panel write landing in the same instant as this one loses. The panel re-reads the file on
    every open and refresh, so what it then shows is what the window wrote - consistent, not
    silently wrong - and the atomic replace means the file is never half-written.

    `applied` keeps its meaning and now earns it: the installation exists, the file is ours to
    write, and the change reaches the game at its next start.
    """
    if profile.preset != "A" and not _weights_state(profile, profile.preset)["ready"]:
        # A daemon started for it would find no weights and end, and the game run without NR.
        return {"ok": False, "error": f"Preset {profile.preset}'s weights are not in this release: "
                "Install NR with nvngx_dlssnr.dll 310.9.16.0 or later to take them out of it",
                "presets": _presets_ready(profile)}
    # DirectX 12's own choices may have moved in the game's file, in OptiScaler's NR tab.
    profile, edits = _follow_game(profile)
    save_profile(profile)
    folder = installed_path(profile)
    owns, _ = _owned_installation(profile)
    env_file = folder / ENV_FILE
    applied = owns and (folder / OWNER_NAME).is_file() and env_file.is_file()
    if applied:
        try:
            _rewrite_pacing_lines(env_file, layer_environment(profile))
            if profile.api == "d3d12":
                _rewrite_choice_lines(profile, edits)
        except OSError as exc:
            # The profile is already saved, so the window is not lying about what it holds; what
            # failed is telling the game. Say so rather than reporting a success that will not
            # arrive - which is the exact shape of the bug being fixed here.
            return {"ok": True, "error": None, "applied": False, "profile": profile.to_dict(),
                    "presets": _presets_ready(profile), "write_error": str(exc)}
    live = applied and profile.api == "d3d12" and _preview_preset(profile)
    return {"ok": True, "error": None, "applied": bool(applied), "live": bool(live), "profile": profile.to_dict(),
            "presets": _presets_ready(profile)}


def _preview_preset(profile):
    """In a DirectX 12 game that runs, the network now, as the in-game panel changes it in a Vulkan one.

    The daemon takes `preset` from its settings' preview while the process named in it runs
    (nr_daemon.Settings.refresh), and swaps the network between two frames. The game's process is the
    one the daemon ends with; once it has ended the preview is nobody's, and the next start reads
    NR_PRESET, which set_pacing has just written. A DirectX 12 game has no panel of its own whose
    preview this could overwrite."""
    target = _canonical(profile.game_exe)
    try:
        pid = next((item.get("ProcessId") for item in _process_snapshot()
                    if item.get("ExecutablePath") and _canonical(item["ExecutablePath"]) == target), None)
    except ValueError:
        return False
    if not isinstance(pid, int) or pid <= 0:
        return False
    try:
        _atomic_json(Path(layer_environment(profile)["NR_SETTINGS"] + ".live"),
                     {"menu_pid": pid, "menu_confirmed": 0, "preset": profile.preset})
    except OSError:
        return False
    return True


def set_effect(profile, enabled):
    owns, detail = _owned_installation(profile)
    if not owns or not (installed_path(profile) / OWNER_NAME).is_file():
        return {"ok": False, "error": detail if not owns else "Install this profile before toggling its effect"}
    trigger = Path(runtime_env(profile)["NR_LAYER_TRIGGER"])
    try:
        launch = _launch_state(profile)
        if launch.get("game_exe") and _canonical(launch["game_exe"]) != _canonical(profile.game_exe):
            if _running_executable(launch.get("pid")):
                raise ValueError("The active game uses another profile; select it before changing its effect")
        if trigger.is_symlink() or (trigger.exists() and not trigger.is_file()):
            raise ValueError("The release trigger path is not an owned regular file")
        if enabled:
            trigger.parent.mkdir(parents=True, exist_ok=True)
            trigger.touch()
        else:
            trigger.unlink(missing_ok=True)
        result = {"ok": True, "error": None, "trigger_exists": bool(enabled),
                  "trigger": str(trigger), "processing_confirmed": False,
                  "detail": "Trigger changed; fresh processed frames must confirm processing"}
        # Both read the record vulkan-1.dll makes at a launch; in a DirectX 12 game NR's libxess.dll
        # takes the trigger whenever the game started, and needs no administrator's loader.
        if enabled and profile.api != "d3d12" and _game_running_without_nr(profile, launch):
            result.update(warning="game_without_nr",
                          detail="The game is running without NR's layer: it was started before NR "
                                 "was installed, or it does not load the Vulkan loader from its own "
                                 "folder. Restart it; if that does not help, use Launch game.")
        elif enabled and profile.api != "d3d12" and _elevated_game(profile, launch):
            uac = _uac_enabled()
            result.update(warning="game_elevated", uac_enabled=uac,
                          detail="The game runs as administrator, where Windows' Vulkan loader ignores "
                                 "where NR's layer is. " + (
                                     "UAC is off, so every program runs so: NR needs UAC on." if uac is False
                                     else "Start it without administrator rights, and Steam or the "
                                          "launcher that starts it too."))
        return result
    except (OSError, ValueError) as error:
        return {"ok": False, "error": str(error)}


def _game_running_without_nr(profile, launch):
    """Whether the selected game runs without NR's layer: a process of it that no launch names.

    One started before NR was installed is such a process, and so is a game that loads Windows'
    own vulkan-1.dll by its path, past the proxy. Switching the effect on changes nothing in
    it. One process list, taken only when the effect is switched on, not by the status check
    that runs every 5 s."""
    target = _canonical(profile.game_exe)
    if launch.get("game_exe") and _canonical(launch["game_exe"]) == target and launch.get("exit_code") is None:
        running = _running_executable(launch.get("pid"))
        if running and _canonical(running) == target:
            return False
    try:
        processes = _process_snapshot()
    except ValueError:
        return False
    return any(item.get("ExecutablePath") and _canonical(item["ExecutablePath"]) == target
               for item in processes)


def _elevated_game(profile, launch):
    """Whether the launch the proxy recorded is this profile's game, still running, at High
    integrity or above, where NR's layer never loads (HIGH_INTEGRITY)."""
    if not _high(launch.get("integrity")) or not launch.get("game_exe") \
            or _canonical(launch["game_exe"]) != _canonical(profile.game_exe):
        return False
    running = _running_executable(launch.get("pid"))
    return bool(running) and _canonical(running) == _canonical(profile.game_exe)


def _new_log_state(complete=True):
    return {"offset": 0, "pending": b"", "identity": None, "prefix": None,
            "processed": 0, "rejected": 0, "errors": 0, "error_tail": deque(maxlen=30),
            "last_frame": None, "network_shape": None, "half_probe": None, "shape_probe": None,
            "allocator": False,
            "model_ready": None, "session": 0, "counts_complete": complete,
            "daemon_session": None, "gpu_fallbacks": []}


def _parse_log_line(state, line):
    if line.startswith("daemon session "):
        try:
            session = json.loads(line[len("daemon session "):])
        except (ValueError, TypeError):
            session = None
        if isinstance(session, dict):
            previous_session = state["session"]
            for name, value in _new_log_state().items():
                if name not in ("offset", "pending", "identity", "prefix"):
                    state[name] = value
            state["session"] = previous_session + 1
            state["daemon_session"] = session
    if line.startswith("half rounding:"):
        previous_session = state["session"]
        for name, value in _new_log_state().items():
            if name not in ("offset", "pending", "identity", "prefix", "daemon_session"):
                state[name] = value
        state["session"] = previous_session + 1
        state["half_probe"] = {"checked": "NOT CHECKED" not in line, "ok": None, "detail": line}
    if "half_round uses" in line and state["half_probe"]:
        state["half_probe"]["detail"] += "\n" + line
    # NR's matrix shape (nr_daemon.check_device, issue #48): a line when it holds or is not
    # checked; where it fails, the daemon stops with its FAIL line instead (below).
    if line.startswith("matrix shape:"):
        checked = "NOT CHECKED" not in line
        state["shape_probe"] = {"checked": checked, "ok": True if checked else None, "detail": line}
    if line.startswith("model ready"):
        if state["model_ready"]:
            previous_session = state["session"]
            for name, value in _new_log_state().items():
                if name not in ("offset", "pending", "identity", "prefix", "daemon_session"):
                    state[name] = value
            state["session"] = previous_session + 1
        state["model_ready"] = line
        if (state["half_probe"] and state["half_probe"]["checked"]
                and state["half_probe"]["ok"] is None):
            state["half_probe"]["ok"] = True
    if "keeping NumPy's large blocks" in line:
        state["allocator"] = True
    # The daemon's reasons, and the layer's, which it writes into the same log.
    if line.startswith(("GPU image fallback:", "GPU shared transport fallback:",
                        "[nr_layer] GPU transport fallback:", "[nr_layer] GPU-only:")):
        state["gpu_fallbacks"] = (state["gpu_fallbacks"] + [line[:1000]])[-30:]
    if line.startswith("frame rejected/failed") or "unsupported VkFormat" in line:
        state["rejected"] += 1
    if any(word in line for word in ("frame rejected/failed", "GPU lost", "Traceback", "FAIL:", "ERROR", "unsupported VkFormat")):
        state["errors"] += 1
        state["error_tail"].append(line[:500])
        if line.startswith("FAIL:") and "matrix shape" in line:
            state["shape_probe"] = {"checked": True, "ok": False, "detail": line}
        elif line.startswith("FAIL:") and state["half_probe"]:
            state["half_probe"]["ok"] = False
    match = re.match(r"^(\d+)x(\d+)\s+\S+\s+in\s+(\d+(?:\.\d+)?)s\s+change\s+(\S+)", line)
    if match:
        state["processed"] += 1
        network = re.search(r"\bnetwork (\d+)x(\d+)", line)
        state["network_shape"] = [int(value) for value in network.groups()] if network else None
        state["last_frame"] = {"width": int(match[1]), "height": int(match[2]),
                               "seconds": float(match[3]), "change": match[4], "line": line[:1000]}
        transport = re.search(r"\btransport=([a-z0-9-]+)\b", line)
        image = re.search(r"\bimage prep=(\d+(?:\.\d+)?)ms compose=(\d+(?:\.\d+)?)ms", line)
        if transport:
            state["last_frame"]["transport"] = transport[1]
        if image:
            state["last_frame"].update(prep_ms=float(image[1]), compose_ms=float(image[2]))
        if transport and transport[1] == "gpu-shared-d3d12":
            timing = re.search(r"\bready_wait=(\d+(?:\.\d+)?)ms work=(\d+(?:\.\d+)?)ms\b", line)
            if timing:
                state["last_frame"].update(ready_wait_ms=float(timing[1]), work_ms=float(timing[2]))
        if match[4].lower() in ("nan", "inf", "-inf"):
            state["errors"] += 1
            state["error_tail"].append("Non-finite image change: " + line[:400])


def status(profile):
    log = Path(runtime_env(profile)["NR_LAYER_LOG"])
    key = _canonical(log)
    observer = profile.root / "work/windows-wizard/status-observer.json"
    try:
        launch = _launch_state(profile)
    except (OSError, ValueError):
        launch = {}
    matching_launch = bool(launch.get("root") and launch.get("game_exe")
                           and _canonical(launch["root"]) == _canonical(profile.root)
                           and _canonical(launch["game_exe"]) == _canonical(profile.game_exe))
    context = {"root": _canonical(profile.root), "game_exe": _canonical(profile.game_exe),
               "pid": launch.get("pid") if matching_launch else None,
               "started_utc": launch.get("started_utc") if matching_launch else None,
               "start_offset": launch.get("daemon_start_bytes", 0) if matching_launch else 0}
    if not isinstance(context["start_offset"], int) or context["start_offset"] < 0:
        context["start_offset"] = 0
    context_key = hashlib.sha256(json.dumps(context, sort_keys=True).encode("utf-8")).hexdigest()
    with _LOG_LOCK:
        state = _LOG_STATES.get(key)
        if state is None:
            try:
                saved = _read_json(observer, limit=256 * 1024)
                if saved.get("schema_version") == SCHEMA_VERSION and saved.get("context_key") == context_key:
                    state = saved["state"]
                    for name, value in _new_log_state().items():
                        state.setdefault(name, value)
                    state["pending"] = base64.b64decode(state["pending"])
                    state["prefix"] = bytes.fromhex(state["prefix"]) if state["prefix"] is not None else None
                    state["identity"] = tuple(state["identity"]) if state["identity"] else None
                    state["error_tail"] = deque(state["error_tail"], maxlen=30)
            except (OSError, ValueError, TypeError, KeyError):
                state = None
        if state is None or state.get("context_key") != context_key:
            state = _new_log_state()
            state["offset"] = context["start_offset"]
            state["context_key"] = context_key
        _LOG_STATES[key] = state
        initial = state["identity"] is None
        fresh_processed = 0
        mtime = None
        try:
            stat = log.stat()
            mtime = stat.st_mtime
            with log.open("rb") as handle:
                prefix = handle.read(64)
                identity = (stat.st_dev, stat.st_ino)
                # A short file's first 64 bytes legitimately grow. Only a changed
                # existing prefix, replaced file or truncation starts a new log.
                prefix_changed = state["prefix"] is not None and not prefix.startswith(state["prefix"])
                if (state["identity"] is not None and identity != state["identity"]) or stat.st_size < state["offset"] or prefix_changed:
                    state = _new_log_state(complete=stat.st_size <= MAX_LOG_READ)
                    state["context_key"] = context_key
                    _LOG_STATES[key] = state
                    initial = True
                offset = state["offset"]
                if stat.st_size - offset > MAX_LOG_READ:
                    offset = stat.st_size - MAX_LOG_READ
                    state["counts_complete"] = False
                    state["pending"] = b""
                handle.seek(offset)
                content = handle.read(min(MAX_LOG_READ, max(0, stat.st_size - offset)))
                consumed = handle.tell()
            if offset and offset != state["offset"]:
                content = content.split(b"\n", 1)[-1]
            before = state["processed"]
            content = state["pending"] + content
            lines = content.split(b"\n")
            state["pending"] = lines.pop()
            for line in lines:
                _parse_log_line(state, line.decode("utf-8", errors="replace").rstrip("\r"))
            # First observation after an authenticated launch may contain its
            # first frames. An unassociated historical log cannot confirm them.
            fresh_processed = max(0, state["processed"] - before) if not initial or matching_launch else 0
            state.update(offset=consumed, identity=identity, prefix=prefix, context_key=context_key)
        except FileNotFoundError:
            state = _new_log_state()
            state["context_key"] = context_key
            _LOG_STATES[key] = state
        except OSError as error:
            return {"ok": False, "error": str(error), "log_path": str(log)}
        result = {name: value for name, value in state.items()
                  if name not in ("offset", "pending", "identity", "prefix", "error_tail", "context_key")}
        result.update(ok=True, error=None, error_tail=list(state["error_tail"]),
                      trigger_exists=Path(runtime_env(profile)["NR_LAYER_TRIGGER"]).is_file(),
                      log_path=str(log), log_mtime=mtime, fresh_processed=fresh_processed,
                      processing_observed=state["processed"] > 0,
                      game_connected=None)
        persisted = dict(state, pending=base64.b64encode(state["pending"]).decode("ascii"),
                         prefix=state["prefix"].hex() if state["prefix"] is not None else None,
                         identity=list(state["identity"]) if state["identity"] else None,
                         error_tail=list(state["error_tail"]))
        try:
            _atomic_json(observer, {"schema_version": SCHEMA_VERSION, "context_key": context_key,
                                    "state": persisted})
        except OSError as error:
            result["observer_error"] = str(error)
    active = False
    process_error = None
    if matching_launch and isinstance(launch.get("pid"), int) and launch.get("exit_code") is None:
        try:
            running = _running_executable(launch["pid"])
            active = bool(running) and _canonical(running) == _canonical(profile.game_exe)
        except (OSError, ValueError):
            process_error = "The launch PID could not be verified"
    if profile.api == "d3d12" and not active:
        # vulkan-1.dll makes the launch record, and a DirectX 12 game has none: frames the daemon
        # answered since the last look, seconds ago, say the game runs with NR.
        active = bool(fresh_processed > 0 and mtime is not None and time.time() - mtime < 10)
    # The game's integrity level, from the proxy's record: as administrator NR cannot reach it.
    level = launch.get("integrity") if matching_launch else None
    elevated = bool(active and _high(level))
    result.update(launch=context, active_game=active,
                  game_integrity=level if isinstance(level, int) and not isinstance(level, bool) else None,
                  game_elevated=elevated, uac_enabled=_uac_enabled() if elevated else None,
                  fresh_frames=bool(active and fresh_processed > 0 and mtime is not None
                                    and time.time() - mtime < 10),
                  speed_test=_speed_summary(profile), presets=_presets_ready(profile))
    if process_error:
        result["process_observation_error"] = process_error
    return result


def _speed_summary(profile):
    """The last speed test as the window shows it: the GPU, when, and for each size and render
    scale the network's own time for a frame and the round trip a game waits for."""
    try:
        measured = _read_json(profile.root / SPEED_TEST, limit=256 * 1024)
        return {"device": measured.get("device"), "created_utc": measured.get("created_utc"),
                "preset": measured.get("preset"), "path": measured.get("path"),
                "backend": measured.get("backend"),
                "networks": [{"preset": item.get("preset"), "backend": item.get("backend")}
                             for item in measured.get("networks", []) if isinstance(item, dict)],
                "cases": [{name: case.get(name) for name in ("preset", "width", "height", "render_scale", "network_ms",
                                                             "network_fps", "round_trip_ms", "round_trip_fps")}
                          for case in measured.get("cases", [])]}
    except (OSError, ValueError, AttributeError, TypeError):
        return None


def _daemon_answering(profile):
    """Whether this release's daemon is up: its pipe is listed, which asks nothing of it."""
    if os.name != "nt":
        return False
    name = runtime_env(profile)["NR_LAYER_SOCKET"].rsplit("\\", 1)[-1]
    try:
        return name in os.listdir("\\\\.\\pipe\\")
    except OSError:
        return False


def speed_test(profile, emit=None, preset=None):
    """NR's own speed on this PC, the daemon alone with no game, at the settings a release starts
    at and along the path the profile's games take (on the GPU with setup's GPU path, over the
    daemon's pipe without it; since 2026-12-01, before which it always took the pipe):
    src/bench/speed_test.py with the release's Python. Kept in SPEED_TEST, with the PC, for
    Save report, so testers' reports say what each GPU does at its best.

    `preset` is the network to measure, A or B. Left out, as the window's button leaves it, every
    network this release carries is measured, A first: a tester's report then says what the GPU
    does with both, and the network a GAME runs stays the one the settings chose. Each case keeps
    the network it was measured on, so a report cannot be read as the other one (issue #23's
    named neither: the daemon's line had changed under the test's reading of it)."""
    if preset is None:
        wanted = [name for name in PRESETS if _weights_state(profile, name)["ready"]]
        if not wanted:
            return {"ok": False, "error": "Install NR first: the speed test runs the model it extracts"}
    elif not isinstance(preset, str) or preset not in PRESETS:
        return {"ok": False, "error": "Measure which network? " + " or ".join(PRESETS)}
    elif not _weights_state(profile, preset)["ready"]:
        if preset == "A":
            # The original network is the one Install NR always extracts: without it nothing
            # here can run, and the sentence says what to do rather than naming a choice.
            return {"ok": False, "error": "Install NR first: the speed test runs the model it extracts"}
        return {"ok": False, "error": f"Network {preset}'s weights are not in this release: "
                                      "install them first, or measure A",
                "presets": _presets_ready(profile)}
    else:
        wanted = [preset]
    script = profile.root / "src/cli/speed_test.py"
    if not script.is_file():
        return {"ok": False, "error": f"This release has no speed test: {script} is missing"}
    try:
        launch = _launch_state(profile)
    except (OSError, ValueError):
        launch = {}
    if launch.get("game_exe") and launch.get("exit_code") is None and _running_executable(launch.get("pid")):
        return {"ok": False, "error": "Close the game first: the speed test needs the GPU to itself"}
    if _daemon_answering(profile):
        return {"ok": False, "error": "NR's daemon still runs for a game that is closing; try again in a moment"}
    run = profile.root / "work/windows-wizard/speed-test-run.json"
    runs, cases = [], []
    # Benchmark the profile's kernel choices without enabling any game layers or proxies.
    choices = layer_environment(profile)
    env = _clean_environment()
    for key in ("XMX_OPENCL", "XMX_PREFER_TILED", "NR_DAEMON_NATIVE"):
        env[key] = choices[key]
    for name in wanted:
        if emit:
            emit(f"Measuring NR's network {name} on this GPU, without a game\n")
        run.unlink(missing_ok=True)
        # The path a game's frames take: on the GPU where setup's GPU path keeps them there
        # (layer_environment), over the daemon's pipe where it is off.
        got = _run(_python_tool(profile.python, script, "--root", profile.root, "--json", run,
                                "--preset", name, "--path", "gpu" if profile.gpu_image_path else "pipe"),
                   timeout=900, emit=emit, cwd=profile.root, env=env)
        try:
            measured = _read_json(run, limit=256 * 1024)
        except (OSError, ValueError):
            measured = {}
        if got["timed_out"] or not measured.get("ok"):
            why = measured.get("error") or ("no answer in 900 s" if got["timed_out"]
                                            else got["output"].strip()[-300:] or f"exit code {got['returncode']}")
            return {"ok": False, "error": f"The speed test of network {name} did not finish: " + why,
                    "speed_test": measured or None}
        # A driver can fall back to Vulkan even when OpenCL was requested. If speed_test.py did not
        # already record the active backend directly, infer it from libxmx's stderr line.
        if not measured.get("backend"):
            stderr_text = got.get("stderr", "")
            if "OpenCL Xe2 backend active" in stderr_text:
                measured["backend"] = "opencl-fast" if "fast/no-e4m3" in stderr_text else "opencl"
            else:
                measured["backend"] = "vulkan"
        runs.append(measured)
        cases += [dict(case, preset=name) for case in measured.get("cases", [])]
    try:
        release = _read_json(profile.root / "release-metadata.json", limit=64 * 1024)
    except (OSError, ValueError):
        release = None
    # What each daemon said it ran beside what it was asked for: the two differ only if NR_PRESET
    # stopped reaching it, which is how a report would come to name the wrong network.
    networks = [{"preset": name, "reported": measured.get("preset"), "blocks": measured.get("blocks"),
                 "model_ready_s": measured.get("model_ready_s"), "memory": measured.get("memory"),
                 "warm": measured.get("warm"), "backend": measured.get("backend")}
                for name, measured in zip(wanted, runs)]
    result = dict(runs[0], preset=", ".join(wanted), cases=cases, networks=networks,
                  schema_version=SCHEMA_VERSION, created_utc=datetime.now(timezone.utc).isoformat(),
                  release=release, system=_system_metadata(),
                  compute_backend_requested=profile.compute_backend,
                  opencl_requested=profile.compute_backend != "vulkan")
    _atomic_json(profile.root / SPEED_TEST, result)
    return {"ok": True, "error": None, "speed_test": result}


def _system_metadata():
    values = {"platform": platform.platform(), "system": platform.system(),
              "release": platform.release(), "version": platform.version(), "gpu": []}
    if os.name != "nt":
        return values
    script = """
$null = [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$ErrorActionPreference = 'Stop'
$os = Get-CimInstance Win32_OperatingSystem | Select-Object Caption,Version,BuildNumber,OSArchitecture
$gpu = @(Get-CimInstance Win32_VideoController | Select-Object Name,DriverVersion,DriverDate,PNPDeviceID)
$cpu = Get-CimInstance Win32_Processor | Select-Object -First 1 Name,NumberOfCores,NumberOfLogicalProcessors,MaxClockSpeed
$memory = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory
# BatteryStatus 1 is on battery, 2 on mains: a laptop on battery is slower.
$battery = @(Get-CimInstance Win32_Battery | Select-Object BatteryStatus,EstimatedChargeRemaining)
@{windows=$os;gpu=$gpu;cpu=$cpu;memory_bytes=$memory;battery=$battery} | ConvertTo-Json -Depth 5 -Compress
"""
    command = "powershell.exe"
    system_root = os.environ.get("SystemRoot")
    if system_root:
        command = str(Path(system_root) / "System32/WindowsPowerShell/v1.0/powershell.exe")
    got = _run([command, "-NoProfile", "-NonInteractive", "-Command", script], timeout=8)
    try:
        if got["returncode"] == 0:
            values.update(json.loads(got["stdout"]))
        else:
            values["hardware_query_error"] = got["output"]
    except ValueError:
        values["hardware_query_error"] = got["output"]
    return values


def _layer_timing_report(profile):
    """Include existing opt-in measurements; exporting never enables profiling.

    Read a bounded tail only. A partial first line, malformed record or an
    unfinished final line cannot be mistaken for a frame measurement.
    """
    path = profile.root / "work/logs/layer-timing.jsonl"
    if not path.is_file():
        return None
    try:
        with path.open("rb") as handle:
            size = path.stat().st_size
            start = max(0, size - MAX_LOG_TAIL)
            handle.seek(start)
            content = handle.read(MAX_LOG_TAIL)
        lines = content.split(b"\n")
        lines.pop()  # only newline-terminated records
        if start:
            lines = lines[1:]
        records = []
        malformed = 0
        for line in lines:
            try:
                record = json.loads(line.decode("utf-8"))
            except (ValueError, UnicodeError):
                malformed += 1
                continue
            if isinstance(record, dict):
                records.append(record)
            else:
                malformed += 1
        return {"path": str(path), "records": records[-128:], "size": size,
                "truncated": bool(start or len(records) > 128),
                "malformed_records": malformed,
                "note": "Opt-in layer measurements; not game FPS. Records may cover multiple launches."}
    except OSError as error:
        return {"path": str(path), "records": [], "error": str(error)}


def export_report(profile, destination):
    destination = Path(destination)
    if destination.is_dir():
        destination /= "nr-windows-report-" + datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S") + ".json"
    if destination.suffix.lower() != ".json":
        return {"ok": False, "error": "Report destination must be a JSON file"}
    try:
        observation = status(profile)
        log = Path(runtime_env(profile)["NR_LAYER_LOG"])
        tail = ""
        if log.is_file():
            with log.open("rb") as handle:
                handle.seek(max(0, log.stat().st_size - MAX_LOG_TAIL))
                tail = handle.read(MAX_LOG_TAIL).decode("utf-8", errors="replace")
        metadata = None
        metadata_error = None
        path = profile.root / "release-metadata.json"
        if path.is_file():
            try:
                metadata = _read_json(path, limit=64 * 1024)
            except (OSError, ValueError) as error:
                metadata_error = str(error)
        try:
            settings = _read_json(profile.root / "work/nr_settings.json")
            settings_error = None
        except (OSError, ValueError) as error:
            settings = None
            settings_error = str(error)
        # What Check says, so a report of a failed installation names the item that failed; the
        # DLL's version, and what the weight extractor said last (issue #12).
        try:
            checked = validate(profile)
            checks, warnings = checked["checks"], checked["warnings"]
        except (OSError, ValueError) as error:
            checks, warnings = [{"name": "validate", "ok": False, "detail": str(error)}], []
        weights_log = profile.root / WEIGHTS_LOG
        weights_tail = (weights_log.read_bytes()[-MAX_LOG_TAIL:].decode("utf-8", errors="replace")
                        if weights_log.is_file() else "")
        # Whether a game runs elevated is in the status, from the proxy's record; this window's
        # own level is what Launch game gives, and with UAC off what every program has.
        level = _integrity()
        elevation = {"window_integrity": level, "window_elevated": _high(level), "uac_enabled": _uac_enabled()}
        # The speed test, whole: what NR does at its best on this PC, gathered from testers' reports.
        try:
            speed = _read_json(profile.root / SPEED_TEST, limit=256 * 1024)
        except (OSError, ValueError):
            speed = None
        report = {"schema_version": SCHEMA_VERSION, "created_utc": datetime.now(timezone.utc).isoformat(),
                  "release": metadata, "release_metadata_error": metadata_error,
                  "root": str(profile.root), "profile": profile.to_dict(),
                  "system": _system_metadata(), "python": _python_info(profile.python),
                  "checks": checks, "warnings": warnings, "elevation": elevation,
                  "dll": _dll_info(profile.dll), "weights_log_tail": weights_tail,
                  "settings": settings, "settings_error": settings_error,
                  "status": observation, "daemon_log_tail": tail, "dxvk_logs": _dxvk_log_report(profile),
                  "nr_xess_log": _xess_log_report(profile),
                  "layer_timings": _layer_timing_report(profile),
                  "speed_test": speed,
                  "note": "Daemon timings and observed frame counts are not game FPS. No DLL or weights are included."}
        _atomic_json(destination, report)
        return {"ok": True, "error": None, "path": str(destination)}
    except (OSError, ValueError) as error:
        return {"ok": False, "error": str(error)}
