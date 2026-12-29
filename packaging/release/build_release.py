#!/usr/bin/env python3
"""Assemble the built runtime for setup.sh/setup.bat, without model weights.

Both deploy scripts call this so Windows and Linux use the same completeness
checks. This copies an existing build; it does not compile or extract weights.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE_DIRS = ("engine", "ipc", "daemon", "layer", "ref", "cli")
WINDOWS_UI = ("NR-Setup.cmd", "windows-wizard.ps1")
# Linux's two commands at a release's top (packaging/linux/): nr-setup prepares the Python, the
# weights and the layer's manifests once; nr-run is what a game's Steam launch option runs.
LINUX_TOOLS = ("nr-setup", "nr-run")
# ... and the three controls from src/cli, linked at the top where the quick start names them.
LINUX_CONTROLS = ("nr-toggle", "nr-panel", "nr-ctl")
# The 64- and 32-bit layers, kept in work/ where src/layer/prepare_layer.py looks for them.
LINUX_LAYERS = ("libnr_layer.so", "libnr_layer32.so")
# The daemon in C, which nr-run starts unless NR_DAEMON_NATIVE=0: in work/ beside libxmx.so, which
# it finds there ($ORIGIN). The Python daemon stays in the release, for a system it does not run on.
LINUX_DAEMON = "nr_daemon"
WINDOWS_DAEMON = "nr_daemon.exe"
LINUX_QUICKSTART = "docs/LINUX-QUICKSTART.md"
WINDOWS_TOOLS = ("windows_wizard.py", "windows_wizard_core.py", "windows_launch.py", "game_library.py")
# Preset B's weights out of a 310.9.16 or later DLL, beside A's (packaging/release/get_weights.py).
UNPACK_PRESET = "packaging/release/unpack_preset.py"
PROXIES = ("nr_vulkan_proxy.dll", "nr_vulkan_proxy32.dll")
# DirectX 12 through the game's own XeSS: src/xess/build_xess.bat builds this libxess.dll, which
# the setup window puts in front of a game's, and a release carries it as nr_xess.dll.
XESS_PROXY = ("work/xess/libxess.dll", "nr_xess.dll")
# ... and through FSR 3.1 where a game has no XeSS: the same proxy with FidelityFX's exports
# (src/xess/nr_ffx.c), which setup puts in front of the game's amd_fidelityfx_dx12.dll.
FFX_PROXY = ("work/xess/amd_fidelityfx_dx12.dll", "nr_ffx.dll")
# ... and as an OptiScaler v10 ASI plugin (src/dx12/nr_opti.c): registers "NR + XeSS" and
# "NR + FSR" and a tab in OptiScaler's menu, without renaming any DLL of the game or OptiScaler.
OPTI_PLUGIN = ("work/xess/dlss-nr.asi", "dlss-nr.asi")
# The panel in a DirectX 12 game finds DXGI's Present with this, in a process of its own; the proxy
# runs it from the release's root (NR_ROOT), beside nr_xess.dll (src/xess/nr_present_probe.c).
XESS_PROBE = ("work/xess/nr_present_probe.exe", "nr_present_probe.exe")
# The GPU report (src/probe/coopmat_probe.c): what a GPU's matrix units do, checked and timed,
# for an Arc A-series owner to send in. It reads coopmat_bench8.spv and coopmat_bench16.spv
# from work\ beside it, which required_shaders() adds since no runtime source names them.
GPU_PROBE = ("work/coopmat_probe.exe", "nr_gpu_probe.exe")
# DXVK for DirectX 8-11 games, from scripts/fetch_dxvk.py: the setup window puts it beside them.
DXVK = tuple(f"work/dxvk/{directory}/{name}" for directory in ("x64", "x32")
             for name in ("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"))
DXVK_INFO = ("work/dxvk/LICENSE", "work/dxvk/VERSION")
# The interpreter a Windows release runs on, from scripts/fetch_python.py: python.org's embeddable
# CPython with numpy and safetensors beside it, so a player installs no Python and setup downloads
# no packages. Copied whole as `python\`; these are what must be there, licences included.
PYTHON_RUNTIME = "work/python"
PYTHON_FILES = ("python.exe", "NR-PYTHON.json", "LICENSE.txt",
                "Lib/site-packages/numpy/__init__.py", "Lib/site-packages/safetensors/__init__.py")
# Licences that must travel with the package, as (source in this checkout, path in a release).
# `src/gpu/publish.glsl` and `src/bench/e4m3_probe.comp` both cite `licenses/rdna3-e4m3-MIT.txt`
# by that path, and those two files ARE shipped - a release without it therefore points at
# nothing. ImGui is linked into the layer, so its MIT notice travels with the binaries built on
# it; a release carries no source tree, so NOTICE's `third_party/imgui/` wording is not a path
# inside the package. nr_xess.dll and nr_ffx.dll carry the cut adapted from DLSSNR-AMD, and
# nr_ffx.dll the FidelityFX API's types after AMD's headers, the notices NOTICE names for them.
LICENCES = (("licenses/rdna3-e4m3-MIT.txt", "licenses/rdna3-e4m3-MIT.txt"),
            ("third_party/imgui/LICENSE.txt", "licenses/imgui-MIT.txt"),
            ("third_party/optiscaler/LICENSE", "licenses/optiscaler-plugin-MIT.txt"),
            ("licenses/dlssnr-amd-MIT.txt", "licenses/dlssnr-amd-MIT.txt"),
            ("licenses/fidelityfx-sdk-MIT.txt", "licenses/fidelityfx-sdk-MIT.txt"))
# A stub left where a fetch should have put a real file. `work/dxvk` and `work/mlx-dlss/LICENSE`
# are populated by scripts/fetch_dxvk.py and scripts/get_weights.py; a tree where those did not
# run carries short text files instead, which pass an is_file() check and would be packaged as
# a release whose DXVK cannot load and whose third-party licence is not that licence.
PLACEHOLDER = b"placeholder"
IGNORE = shutil.ignore_patterns(
    ".git", ".venv", "__pycache__", "*.pyc", "*.pyo", "*.o", "*.obj",
    "*.lib", "*.exp", "*.dll", "*.exe", "*.so*", "*.spv", "*.safetensors",
    "*.bin", "*.npy", "*.npz", "*.ptx", "*.cubin", "*.fatbin", "*.png",
    "*.jpg", "*.jpeg", "*.webp", "*.mp4", "*.webm", "*.pt", "*.pth",
    "*.onnx", "*.gguf", "*.dylib", "*.sys", "*.bmp", "*.gif", "*.7z",
    "*.zip", "*.zst", "*.tar", "*.gz",
)


def required_shaders(root: Path, platform: str = "windows") -> set[str]:
    """Use the filenames the runtime loads, plus the daemon's startup probe.

    Every source that NAMES a shader is scanned, not just the graph's. The list used to be the
    three GPU files only, and that missed the menu: `menu.spv` and `menu_rgb10a2.spv` are named in
    `src/layer/nr_menu.c`, which nothing looked at. A release therefore carried the layer and the
    graph's shaders, and not the panel's - so the in-game menu could not load its shader and
    silently did not draw, with the file it wanted simply absent from the package.

    `src/layer` is scanned whole rather than by filename, so a shader named in the layer's own
    sources cannot be forgotten again.

    Except the menu's own sources on Linux. The in-game panel is built for Windows alone
    (CMakeLists.txt's `nr_menu_objects`), so a Linux build makes no `menu.spv`, and a Linux
    release that asked for it could not be assembled at all - which went unseen from 12-01, when
    the panel left Linux's build, until the Linux release was assembled again on 12-07.
    """
    names = {"half_probe.spv", "coopmat_bench8.spv", "coopmat_bench16.spv"}
    sources = ["src/engine/libxmx.c", "src/engine/xmx.py", "src/engine/xmxres.py"]
    scan_dirs = [root / "src" / "layer", root / "src" / "daemon", root / "src" / "ipc"]
    if platform == "windows":
        scan_dirs.append(root / "src" / "overlay")
    for directory in scan_dirs:
        if directory.is_dir():
            for ext in ("*.c", "*.h"):
                sources += [str(p.relative_to(root)).replace("\\", "/")
                            for p in sorted(directory.glob(ext))]
    for source in sources:
        path = root / source
        if path.is_file():
            names.update(re.findall(r"([A-Za-z0-9_]+\.spv)",
                                    path.read_text(encoding="utf-8", errors="replace")))
    return names


def placeholders(root: Path, files: list[Path]) -> list[str]:
    """The named files that are a fetch stub rather than what they claim to be.

    A release is assembled from `work/`, which is git-ignored and filled by scripts: the DXVK
    DLLs by `scripts/fetch_dxvk.py`, the MLX-DLSS licence by `scripts/get_weights.py`. When one
    of those has not run, the tree holds a few dozen bytes of text naming the script that should
    have written it. That is a file, so a presence check passes, and the release ships a
    `dxvk/d3d11.dll` no game can load and a third-party licence that is not one. Compare the
    bytes instead: the stubs are the only files here that start with "placeholder".
    """
    stubs = []
    for path in files:
        try:
            with path.open("rb") as handle:
                if handle.read(len(PLACEHOLDER)).lower() == PLACEHOLDER:
                    stubs.append(str(path.relative_to(root)))
        except OSError:
            continue
    return stubs


def release_mode(mode: int) -> int:
    """The permission bits a release gives an entry of `mode`: 0755 to a folder or to a file
    with any execute bit, 0644 to any other file.

    `copytree` and `copy2` carry the checkout's own modes along, so a folder there that anyone
    may write to stayed so in the Linux archive (`src/engine/opencl/`, 0777), where an
    extraction by root keeps it.
    """
    return 0o755 if stat.S_ISDIR(mode) or mode & 0o111 else 0o644


def source_commit(root: Path) -> str | None:
    """Identify this source checkout without borrowing an ancestor's HEAD.

    Git discovers repositories above its working directory. An extracted source
    tree nested in another checkout therefore needs an explicit top-level check.
    Query Git itself so linked worktrees with a .git file remain supported.
    """
    try:
        version = subprocess.run(
            ["git", "-C", str(root), "rev-parse", "--show-toplevel", "HEAD"],
            capture_output=True, text=True, encoding="utf-8", timeout=3)
        values = version.stdout.splitlines()
        if version.returncode != 0 or len(values) != 2:
            return None
        top, commit = values
        if Path(top).resolve() != root.resolve():
            return None
        if not re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", commit):
            return None
        return commit
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return None


def assemble(root: Path, target: Path, platform: str) -> Path:
    root, target = root.resolve(), target.resolve()
    if platform not in ("linux", "windows"):
        raise ValueError(f"Unsupported platform: {platform}")
    # Never merge a release with stale weights, builds or user files.
    if target.exists() and (not target.is_dir() or any(target.iterdir())):
        raise ValueError(f"Release destination must be new or empty: {target}")
    for source in (root / "src", root / "work", root / "packaging", root / "tools", root / "tests"):
        if target == source or source in target.parents or target in source.parents:
            raise ValueError(f"Release destination overlaps source files: {target}")

    windows = platform == "windows"
    layers = ("nr_layer.dll",) if windows else LINUX_LAYERS
    libraries = ("libxmx.dll", "libnr_image.dll", "libnr_alloc.dll", "nr_inproc.dll") if windows else (
        "libxmx.so", "libnr_image.so")
    shaders = required_shaders(root, platform)
    package = root / "work/mlx-dlss/python/mlxdlss"
    files = [root / "work" / name for name in (*layers, *libraries, *sorted(shaders))]
    daemon = WINDOWS_DAEMON if windows else LINUX_DAEMON
    files.append(root / "work" / daemon)
    files += [
        root / "src/daemon/nr_daemon.py", root / "src/daemon/nr_knobs.py", root / "src/ref/nr_frame.py",
        # Which weight model an install has lives in one table; the daemon and the installer both
        # import it, so a release without it installs weights and then cannot load them.
        root / "src/ref/nr_weight_models.py", root / "packaging/release/nr_weights.py",
        root / "src/layer/VkLayer_dlss_nr.json", root / "packaging/release/get_weights.py",
        root / UNPACK_PRESET, root / "docs/WEIGHTS.md", root / "LICENSE", root / "NOTICE",
        # The release's number, which the setup window shows and compares with GitHub's latest.
        root / "VERSION",
        root / "work/mlx-dlss/LICENSE", package / "features.py",
        package / "tools/extract_dlssnr_weights.py",
        package / "tools/unpack_dlssnr_weights.py",
    ]
    if not windows:
        files += [root / "packaging/linux" / name for name in LINUX_TOOLS]
        files += [root / "src/cli" / name for name in LINUX_CONTROLS]
        files.append(root / LINUX_QUICKSTART)
    if windows:
        files += [root / "packaging/linux/setup.sh", root / "packaging/windows/setup.bat",
                  root / "docs/RELEASE-QUICKSTART.md"]
        files.append(root / "work/NR-Setup.exe")
        # Its icon, which packaging/windows/make_icon.ps1 draws beside it, for the setup window as well.
        files.append(root / "work/nr-setup.ico")
        # The layer a 32-bit game loads; the daemon stays 64-bit.
        files.append(root / "work/nr_layer32.dll")
        # vulkan-1.dll beside each game, which gives it NR's environment however it starts.
        files += [root / "work" / name for name in PROXIES]
        files.append(root / XESS_PROXY[0])
        files.append(root / FFX_PROXY[0])
        files.append(root / OPTI_PLUGIN[0])
        files.append(root / XESS_PROBE[0])
        files.append(root / GPU_PROBE[0])
        files += [root / name for name in (*DXVK, *DXVK_INFO)]
        files += [root / PYTHON_RUNTIME / name for name in PYTHON_FILES]
        files += [root / "packaging/windows" / name for name in WINDOWS_UI]
        files += [root / "packaging/windows" / name for name in WINDOWS_TOOLS]
    missing = [str(path.relative_to(root)) for path in files if not path.is_file()]
    missing += [source for source, _ in LICENCES if not (root / source).is_file()]
    if missing:
        raise ValueError("Incomplete build; missing: " + ", ".join(missing))
    stubs = placeholders(root, files)
    if stubs:
        raise ValueError("Fetch these first - they are still placeholder stubs: " + ", ".join(stubs))

    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".nr-release-", dir=target.parent) as room:
        stage = Path(room) / "payload"
        (stage / "work").mkdir(parents=True)
        (stage / "scripts").mkdir()
        for name in SOURCE_DIRS:
            src_dir = root / "src" / name
            if src_dir.is_dir():
                shutil.copytree(src_dir, stage / "src" / name, ignore=IGNORE)
        if windows and (root / "src" / "overlay").is_dir():
            shutil.copytree(root / "src" / "overlay", stage / "src" / "overlay", ignore=IGNORE)
        # Runtime + extractor only, without the upstream checkout's .git or assets.
        shutil.copytree(package, stage / "work/mlx-dlss/python/mlxdlss", ignore=IGNORE)
        shutil.copy2(root / "work/mlx-dlss/LICENSE", stage / "work/mlx-dlss/LICENSE")
        if windows:
            shutil.copy2(root / "work/nr_layer.dll", stage / "nr_layer.dll")
        for name in ((*libraries, *sorted(shaders)) if windows else
                     (*LINUX_LAYERS, *libraries, *sorted(shaders))):
            shutil.copy2(root / "work" / name, stage / "work" / name)
        shutil.copy2(root / "work" / daemon, stage / "work" / daemon)
        if not windows:
            (stage / "work" / LINUX_DAEMON).chmod(0o755)
        (stage / "work/nr_settings.json").write_text(
            json.dumps({"render_scale": 0.4, "min_extent": 320}) + "\n", encoding="utf-8")
        if windows:
            shutil.copy2(root / "src/layer/VkLayer_dlss_nr.json", stage / "VkLayer_dlss_nr.json")
        shutil.copy2(root / "packaging/release/get_weights.py", stage / "scripts/get_weights.py")
        shutil.copy2(root / UNPACK_PRESET, stage / "scripts/unpack_preset.py")
        shutil.copy2(root / "packaging/release/nr_weights.py", stage / "scripts/nr_weights.py")
        # The weight architecture doc, beside the quick start a release already carries.
        shutil.copy2(root / "docs/WEIGHTS.md", stage / "WEIGHTS.md")
        if not windows:
            for name in LINUX_TOOLS:
                shutil.copy2(root / "packaging/linux" / name, stage / name)
                (stage / name).chmod(0o755)
            # Links, not copies: each finds nr_paths via its real file, and a link keeps one copy.
            for name in LINUX_CONTROLS:
                target_link = stage / name
                try:
                    target_link.symlink_to(Path("src/cli") / name)
                except OSError:
                    if os.name != "nt":
                        raise
                    shutil.copy2(root / "src/cli" / name, target_link)
        if windows:
            shutil.copy2(root / "packaging/linux/setup.sh", stage / "setup.sh")
            shutil.copy2(root / "packaging/windows/setup.bat", stage / "setup.bat")
            shutil.copy2(root / "work/NR-Setup.exe", stage / "NR-Setup.exe")
            shutil.copy2(root / "work/nr-setup.ico", stage / "nr-setup.ico")
            shutil.copy2(root / "work/nr_layer32.dll", stage / "nr_layer32.dll")
            for name in PROXIES:
                shutil.copy2(root / "work" / name, stage / name)
            shutil.copy2(root / XESS_PROXY[0], stage / XESS_PROXY[1])
            shutil.copy2(root / FFX_PROXY[0], stage / FFX_PROXY[1])
            shutil.copy2(root / OPTI_PLUGIN[0], stage / OPTI_PLUGIN[1])
            shutil.copy2(root / XESS_PROBE[0], stage / XESS_PROBE[1])
            shutil.copy2(root / GPU_PROBE[0], stage / GPU_PROBE[1])
            for name in (*DXVK, *DXVK_INFO):
                destination = stage / "dxvk" / Path(name).relative_to("work/dxvk")
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(root / name, destination)
            for name in WINDOWS_UI:
                shutil.copy2(root / "packaging/windows" / name, stage / name)
            for name in WINDOWS_TOOLS:
                shutil.copy2(root / "packaging/windows" / name, stage / "scripts" / name)
            shutil.copytree(root / PYTHON_RUNTIME, stage / "python",
                            ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
        runtime = (json.loads((root / PYTHON_RUNTIME / "NR-PYTHON.json").read_text(encoding="utf-8"))
                   if windows else None)
        # Bug reports from a prebuilt package do not require an installed Git.
        commit = source_commit(root)
        (stage / "release-metadata.json").write_text(
            json.dumps({"schema_version": 1, "version": (root / "VERSION").read_text(encoding="utf-8").strip(),
                        "source_commit": commit,
                        "platform": platform, "windows_wizard": windows,
                        "dxvk": (root / "work/dxvk/VERSION").read_text(encoding="utf-8").strip()
                        if windows else None,
                        "python": runtime["python"] if runtime else None,
                        "python_packages": runtime["packages"] if runtime else None}, indent=2) + "\n",
            encoding="utf-8")
        if windows:
            (stage / "setup.sh").chmod(0o755)
        for name in ("LICENSE", "NOTICE"):
            shutil.copy2(root / name, stage / name)
        # Beside LICENSE and NOTICE, so a package carries every notice its binaries and sources
        # point at - `src/gpu/publish.glsl` names `licenses/rdna3-e4m3-MIT.txt` from inside the
        # release, and the layer links ImGui.
        for source, destination in LICENCES:
            path = stage / destination
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(root / source, path)
        shutil.copy2(root / ("docs/RELEASE-QUICKSTART.md" if windows else LINUX_QUICKSTART),
                     stage / "README.md")
        if os.name != "nt":                      # NTFS keeps no group or other bits
            for path in (stage, *stage.rglob("*")):
                if not path.is_symlink():
                    path.chmod(release_mode(path.stat().st_mode))
        # All copying succeeds before the destination becomes a release. rmdir refuses
        # to remove a destination another process filled while we were assembling.
        if target.exists():
            target.rmdir()
        stage.rename(target)
    return target


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="new or empty release directory")
    parser.add_argument("--platform", choices=("linux", "windows"),
                        default="windows" if os.name == "nt" else "linux")
    args = parser.parse_args()
    try:
        target = assemble(ROOT, args.output, args.platform)
    except (OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 3
    print(f"Done. Release folder: {target}")
    print("No model weights or NVIDIA DLL included. Read README.md and run the setup script.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
