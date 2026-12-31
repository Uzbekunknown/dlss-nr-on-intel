"""CPU-only release fixtures; no game, Steam, vendor weights or GPU execution."""
from dataclasses import replace
import ast
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "packaging" / "windows"))
import windows_wizard_core as core


def write_pe(path, x64=True, suffix=b""):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    data = bytearray(90)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 60, 64)
    data[64:68] = b"PE\0\0"
    struct.pack_into("<H", data, 68, 0x8664 if x64 else 0x14C)
    struct.pack_into("<H", data, 88, 0x20B if x64 else 0x10B)
    path.write_bytes(data + suffix)
    return path


def write_pe_importing(path, imports=(), delayed=(), x64=True, text=b""):
    """A PE whose import and delay-load tables name `imports` and `delayed`, in one section with
    `text` after them."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    first = 112 if x64 else 96  # the data directories, after NumberOfRvaAndSizes
    optional = bytearray(first + 16 * 8)
    struct.pack_into("<H", optional, 0, 0x20B if x64 else 0x10B)
    struct.pack_into("<I", optional, first - 4, 16)
    base, raw = 0x1000, 0x400
    names_at = 20 * (len(imports) + 1) + 32 * (len(delayed) + 1)
    entries, delay_entries, names = bytearray(), bytearray(), bytearray()
    for name in imports:
        entries += struct.pack("<5I", 0, 0, 0, base + names_at + len(names), 0)
        names += name.encode("ascii") + b"\0"
    for name in delayed:
        delay_entries += struct.pack("<8I", 1, base + names_at + len(names), 0, 0, 0, 0, 0, 0)
        names += name.encode("ascii") + b"\0"
    section = bytes(entries) + bytes(20) + bytes(delay_entries) + bytes(32) + bytes(names) + text
    if imports:
        struct.pack_into("<II", optional, first + 8 * 1, base, 20 * (len(imports) + 1))
    if delayed:
        struct.pack_into("<II", optional, first + 8 * 13, base + 20 * (len(imports) + 1), 32 * (len(delayed) + 1))
    dos = bytearray(64)
    dos[:2] = b"MZ"
    struct.pack_into("<I", dos, 60, 64)
    coff = bytearray(24)
    coff[:4] = b"PE\0\0"
    struct.pack_into("<HH", coff, 4, 0x8664 if x64 else 0x14C, 1)
    struct.pack_into("<H", coff, 20, len(optional))
    table = bytearray(40)
    table[:6] = b".rdata"
    struct.pack_into("<IIII", table, 8, len(section), base, len(section), raw)
    data = bytes(dos + coff + optional + table)
    path.write_bytes(data + bytes(raw - len(data)) + section)
    return path


def write_pe_exporting(path, exports, suffix=b""):
    """An x64 PE whose export table names `exports`, as a libxess.dll's does, with `suffix` after it."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    optional = bytearray(112 + 16 * 8)
    struct.pack_into("<H", optional, 0, 0x20B)
    struct.pack_into("<I", optional, 108, 16)
    base, raw = 0x1000, 0x400
    pointers, strings = bytearray(), bytearray()
    for name in exports:
        pointers += struct.pack("<I", base + 40 + 4 * len(exports) + len(strings))
        strings += name.encode("ascii") + b"\0"
    # The export directory: NumberOfNames at 24, AddressOfNames at 32.
    directory = struct.pack("<IIHHIIIIIII", 0, 0, 0, 0, 0, 1, len(exports), len(exports), 0, base + 40, 0)
    section = directory + bytes(pointers) + bytes(strings) + suffix
    struct.pack_into("<II", optional, 112, base, 40)
    dos = bytearray(64)
    dos[:2] = b"MZ"
    struct.pack_into("<I", dos, 60, 64)
    coff = bytearray(24)
    coff[:4] = b"PE\0\0"
    struct.pack_into("<HH", coff, 4, 0x8664, 1)
    struct.pack_into("<H", coff, 20, len(optional))
    table = bytearray(40)
    table[:6] = b".rdata"
    struct.pack_into("<IIII", table, 8, len(section), base, len(section), raw)
    data = bytes(dos + coff + optional + table)
    path.write_bytes(data + bytes(raw - len(data)) + section)
    return path


XESS_EXPORTS = ("xessD3D12CreateContext", "xessD3D12Init", "xessD3D12Execute", "xessGetVersion",
                "xessSetVelocityScale", "xessSetJitterScale", "xessDestroyContext")
# The FidelityFX API's five, which AMD's amd_fidelityfx_dx12.dll and NR's nr_ffx.dll export.
FFX_EXPORTS = ("ffxConfigure", "ffxCreateContext", "ffxDestroyContext", "ffxDispatch", "ffxQuery")


def write_weights(path, count=649):
    """Format-only zero-sized tensors; deliberately contain no real weights."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    header = json.dumps({f"fixture_{n}": {"dtype": "F16", "shape": [0],
                                         "data_offsets": [0, 0]} for n in range(count)}).encode()
    path.write_bytes(len(header).to_bytes(8, "little") + header)


def python_info(**changes):
    result = {"probe_ok": True, "platform": "win32", "os_name": "nt", "bits": 64,
              "abi_platform": "win-amd64", "native_apis": True, "version": "3.12.10",
              "packages": {"numpy": "fixture", "safetensors": "fixture"},
              "package_errors": {}, "output": ""}
    result.update(changes)
    return result


class WizardFixture(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="nr wizard (fixture) ")
        self.addCleanup(self.temporary.cleanup)
        # Resolved, as the wizard resolves what it is given: a TEMP in 8.3 form
        # (C:\Users\NAME~1\...) otherwise compares unequal to the same file's long name.
        self.base = Path(self.temporary.name).resolve()
        self.root = self.base / "release (candidate)"
        self.root.mkdir()
        for relative in core.RUNTIME_MODULES:
            path = self.root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("# release fixture\n", encoding="utf-8")
        for directory in core.SOURCE_DIRS:
            (self.root / "src" / directory).mkdir(parents=True, exist_ok=True)
        write_pe(self.root / "nr_layer.dll")
        write_pe(self.root / "nr_layer32.dll", x64=False)
        write_pe(self.root / "nr_vulkan_proxy.dll", suffix=b"proxy x64")
        write_pe(self.root / "nr_vulkan_proxy32.dll", x64=False, suffix=b"proxy x32")
        for directory, x64 in (("x64", True), ("x32", False)):
            for name in core.DXVK_FILES:
                write_pe(self.root / "dxvk" / directory / name, x64=x64, suffix=f"DXVK {directory} {name}".encode())
        for name in core.LIBRARIES:
            write_pe(self.root / "work" / name)
        for name in core.SHADERS:
            (self.root / "work" / name).write_bytes(b"SPIR-V fixture")
        core._atomic_json(self.root / "VkLayer_dlss_nr.json", {
            "file_format_version": "1.0.0", "layer": {"name": "VK_LAYER_dlssnr_intel",
            "type": "GLOBAL", "library_path": "nr_layer.dll", "api_version": "1.3.0"}})
        self.game = write_pe(self.base / "game (test)" / "selected.exe")
        self.python = write_pe(self.base / "Python (selected)" / "python.exe")
        self.profile = core.Profile(self.root, self.python, self.game)
        self.weights = self.root / "work/mlxw/dlssnr-logical.safetensors"
        write_weights(self.weights)
        self.native = patch.object(core, "_python_info", return_value=python_info()).start()
        self.deps = patch.object(core, "_load_dependencies", return_value={"ok": True, "failures": {}}).start()
        self.processes = patch.object(core, "_process_snapshot", return_value=[]).start()
        self.running = patch.object(core, "_running_executable", return_value=None).start()
        # The window's own level and UAC as Windows has them by default, whoever runs the tests.
        self.integrity = patch.object(core, "_integrity", return_value=0x2000).start()
        self.uac = patch.object(core, "_uac_enabled", return_value=True).start()
        self.addCleanup(patch.stopall)
        core._LOG_STATES.clear()
        self.addCleanup(core._LOG_STATES.clear)

    def checks(self, profile=None):
        return {item["name"]: item for item in core.validate(profile or self.profile)["checks"]}

    def own(self, profile=None):
        profile = profile or self.profile
        directory = core.installed_path(profile)
        directory.mkdir(parents=True, exist_ok=True)
        core._atomic_json(directory / core.OWNER_NAME, {"schema_version": 1, "root": str(profile.root)})
        # This release's runtime in it, as Install NR copies it: an installation without it reads as
        # one another release made.
        for relative, source in core._runtime_sources(profile.root, "x64").items():
            if source.is_file():
                (directory / relative).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source, directory / relative)
        return directory

    def launch_state(self, profile=None, pid=123, offset=0, started="fixture-session"):
        profile = profile or self.profile
        core._atomic_json(profile.root / "work/windows-wizard/launch-state.json", {
            "root": str(profile.root), "game_exe": str(profile.game_exe), "pid": pid,
            "daemon_start_bytes": offset, "started_utc": started, "exit_code": None})
        self.processes.return_value = [{"ProcessId": pid, "ExecutablePath": str(profile.game_exe)}]
        self.running.side_effect = lambda value, pid=pid, path=str(profile.game_exe): path if value == pid else None

    def test_profile_defaults_round_trip_and_paths(self):
        minimal = core.Profile.from_dict({"root": str(self.root), "python": str(self.python),
                                         "game_exe": str(self.game)})
        self.assertEqual(minimal.api, "vulkan")
        self.assertEqual(minimal.game_args, [])
        self.assertIsNone(minimal.dll)
        self.assertEqual(core.Profile.from_dict(minimal.to_dict()), minimal)
        self.assertTrue(core.save_profile(minimal)["ok"])
        self.assertEqual(core.load_profile(self.root), minimal)

    def test_steam_blank_app_id_allows_autodetection_and_invalid_id_is_rejected(self):
        for app_id, expected in (("", True), ("379720", True), ("DOOM", False), ("379720 extra", False)):
            with self.subTest(app_id=app_id):
                profile = replace(self.profile, launch_mode="steam", steam_app_id=app_id)
                result = core.validate(profile)
                self.assertEqual(result["ok"], expected)
                self.assertEqual(self.checks(profile)["launch_mode"]["ok"], expected)
        profile = replace(self.profile, launch_mode="steam", steam_app_id="")
        result = core.install(profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual(core.load_profile(self.root).steam_app_id, "")

    def test_runtime_env_same_python_unique_pipe_and_clean_inherited_layers(self):
        with patch.dict(os.environ, {"NR_ROOT": "stale", "NR_PYTHON": "stale", "XMX_TEST": "1",
                                     "VK_LAYER_PATH": "stale", "VK_DEVICE_LAYERS": "stale",
                                     "DISABLE_NR_LAYER": "1", "SteamAppId": "2280"}):
            env = core.runtime_env(self.profile)
        self.assertEqual(env["NR_PYTHON"], str(self.python))
        self.assertEqual(env["NR_ROOT"], str(self.root))
        self.assertEqual(env["NR_DAEMON"], str(self.root / "src/daemon/nr_daemon.py"))
        self.assertEqual(env["NR_SETTINGS"], str(self.root / "work/nr_settings.json"))
        self.assertEqual(env["NR_LAYER_TRIGGER"], str(self.root / "work/nr_trigger"))
        self.assertEqual({key.upper(): value for key, value in env.items()}["STEAMAPPID"], "2280")
        for name in ("XMX_TEST", "VK_DEVICE_LAYERS", "DISABLE_NR_LAYER"):
            self.assertNotIn(name, env)
        # The manifest itself: given the folder, the loader read the installation's records too.
        self.assertEqual(env["VK_LAYER_PATH"], str(self.game.parent / "dlss-nr" / "VkLayer_dlss_nr.json"))
        self.assertNotEqual(env["NR_LAYER_SOCKET"], core.runtime_env(replace(self.profile, root=self.base / "other"))["NR_LAYER_SOCKET"])
        self.assertEqual(env["NR_LAYER_SOCKET"], core.runtime_env(self.profile)["NR_LAYER_SOCKET"])
        self.assertNotIn("DISABLE_VK_LAYER_VALVE_steam_overlay_1", env)
        self.assertNotIn("DISABLE_VK_LAYER_VALVE_steam_fossilize_1", core.runtime_env(replace(self.profile, disable_fossilize=False)))

    def test_daemon_defaults_to_native_and_keeps_a_python_override(self):
        with patch.dict(os.environ):
            os.environ.pop("NR_DAEMON_NATIVE", None)
            self.assertEqual(core.runtime_env(self.profile)["NR_DAEMON_NATIVE"], "1")
            os.environ["NR_DAEMON_NATIVE"] = "0"
            self.assertTrue(core.install(self.profile)["ok"])
            lines = (core.installed_path(self.profile) / core.ENV_FILE).read_text().splitlines()
            self.assertIn("NR_DAEMON_NATIVE=0", lines)
            self.assertIn("NR_DAEMON=" + str(self.root / "src/daemon/nr_daemon.py"), lines)

    def test_32bit_game_accepted_and_other_machines_and_32bit_python_rejected(self):
        write_pe(self.game, x64=False)
        self.assertTrue(self.checks()["game_architecture"]["ok"])
        arm64 = bytearray(write_pe(self.game).read_bytes())
        struct.pack_into("<H", arm64, 68, 0xAA64)
        self.game.write_bytes(bytes(arm64))
        self.assertFalse(self.checks()["game_architecture"]["ok"])
        write_pe(self.game)
        self.native.return_value = python_info(bits=32, abi_platform="win32")
        self.assertFalse(self.checks()["python_native_x64"]["ok"])
        self.assertFalse(core.install(self.profile)["ok"])
        self.assertFalse(core.installed_path(self.profile).exists())

    def test_mingw_abi_or_missing_native_apis_are_rejected(self):
        for change in ({"abi_platform": "mingw_x86_64"}, {"native_apis": False}):
            with self.subTest(change=change):
                self.native.return_value = python_info(**change)
                self.assertFalse(self.checks()["python_native_x64"]["ok"])

    def test_discovery_excludes_mingw_even_when_inherited_nr_python(self):
        mingw = write_pe(self.base / "mingw Python" / "python.exe")
        self.native.side_effect = lambda candidate, **kwargs: python_info(abi_platform="mingw_x86_64") if Path(candidate) == mingw else python_info()
        with patch.dict(os.environ, {"NR_PYTHON": str(mingw)}), patch.object(core.sys, "executable", str(self.python)), patch.object(core.shutil, "which", return_value=None):
            found = core.discover_python()
        self.assertIn(str(self.python), found)
        self.assertNotIn(str(mingw), found)

    def test_every_runtime_shader_and_allocator_must_be_regular_file(self):
        for relative in ("work/gemm_staged.spv", "work/half_probe.spv", "work/libnr_alloc.dll"):
            with self.subTest(relative=relative):
                path = self.root / relative
                original = path.read_bytes()
                path.unlink()
                path.mkdir()
                self.assertFalse(self.checks()["runtime_files"]["ok"])
                self.assertFalse(core.install(self.profile)["ok"])
                self.assertFalse(core.installed_path(self.profile).exists())
                path.rmdir()
                path.write_bytes(original)

    def test_loader_or_runtime_dependency_failure_is_preflight_failure(self):
        self.deps.return_value = {"ok": False, "failures": {"vulkan-1.dll": "missing loader"}}
        result = core.install(self.profile)
        self.assertFalse(result["ok"])
        self.assertFalse(core.installed_path(self.profile).exists())
        self.assertIn("missing loader", self.checks()["runtime_dependencies"]["detail"])

    def test_source_directory_missing_is_rejected_before_game_staging(self):
        (self.root / "src/cli").rmdir()
        self.assertFalse(self.checks()["runtime_files"]["ok"])
        with patch.object(core.tempfile, "mkdtemp", side_effect=AssertionError("No game writes after failed preflight")):
            self.assertFalse(core.install(self.profile)["ok"])

    def test_dxvk_comes_from_the_release_for_the_games_architecture(self):
        profile = replace(self.profile, api="dxvk")
        self.assertTrue(self.checks(profile)["dxvk_files"]["ok"])
        write_pe(self.root / "dxvk/x64/dxgi.dll", x64=False)
        self.assertFalse(self.checks(profile)["dxvk_files"]["ok"])
        write_pe(self.game, x64=False)
        self.assertTrue(self.checks(profile)["dxvk_files"]["ok"])

    def test_dxvk_install_sets_the_games_files_aside_and_remove_puts_them_back(self):
        profile = replace(self.profile, api="dxvk")
        game = self.game.parent
        (game / "dxgi.dll").write_bytes(b"the game's own proxy")
        shutil.copy2(self.root / "dxvk/x64/d3d9.dll", game / "d3d9.dll")  # someone's identical copy
        (game / f"{self.game.stem}_d3d9.log").write_text("that DXVK's own log")
        self.assertIn("dxgi.dll", self.checks(profile)["game_files"]["detail"])
        result = core.install(profile)
        self.assertTrue(result["ok"], result)
        for name in core.DXVK_FILES:
            self.assertEqual((game / name).read_bytes(), (self.root / "dxvk/x64" / name).read_bytes())
        installed = core.installed_path(profile)
        self.assertEqual((installed / core.GAME_BACKUP / "dxgi.dll").read_bytes(), b"the game's own proxy")
        manifest = json.loads((installed / "VkLayer_dlss_nr.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["layer"]["library_arch"], "64")
        self.assertEqual(Path(core.runtime_env(profile)["DXVK_LOG_PATH"]), self.root / "work/logs")
        # Installed again, the game's original is still the one set aside, once.
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((installed / core.GAME_BACKUP / "dxgi.dll").read_bytes(), b"the game's own proxy")
        self.assertFalse((installed / ".undo").exists())
        (game / f"{self.game.stem}_dxgi.log").write_text("a DXVK log from a launch outside NR")
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual((game / "dxgi.dll").read_bytes(), b"the game's own proxy")
        self.assertEqual((game / "d3d9.dll").read_bytes(), (self.root / "dxvk/x64/d3d9.dll").read_bytes())
        for name in ("d3d8.dll", "d3d10core.dll", "d3d11.dll", f"{self.game.stem}_dxgi.log"):
            self.assertFalse((game / name).exists(), name)
        self.assertFalse(installed.exists())
        self.assertEqual((game / f"{self.game.stem}_d3d9.log").read_text(), "that DXVK's own log")
        self.assertEqual(sorted(path.name for path in game.iterdir()),
                         sorted(["d3d9.dll", "dxgi.dll", self.game.name, f"{self.game.stem}_d3d9.log"]))

    def test_dxvk_placement_failure_puts_the_games_files_back(self):
        profile = replace(self.profile, api="dxvk")
        game = self.game.parent
        (game / "dxgi.dll").write_bytes(b"original")
        copy = shutil.copy2

        def failing(source, target, *args, **kwargs):
            if Path(source).name == "dxgi.dll":
                raise OSError("disk full")
            return copy(source, target, *args, **kwargs)
        with patch.object(core.shutil, "copy2", side_effect=failing):
            self.assertFalse(core.install(profile)["ok"])
        self.assertEqual(sorted(path.name for path in game.iterdir()), ["dxgi.dll", self.game.name])
        self.assertEqual((game / "dxgi.dll").read_bytes(), b"original")

    def test_late_failure_after_dxvk_commit_puts_the_games_files_back(self):
        profile = replace(self.profile, api="dxvk")
        game = self.game.parent
        (game / "dxgi.dll").write_bytes(b"original")
        with patch.object(core, "save_profile", side_effect=OSError("profile write failed")):
            self.assertFalse(core.install(profile)["ok"])
        self.assertEqual(sorted(path.name for path in game.iterdir()), ["dxgi.dll", self.game.name])
        self.assertEqual((game / "dxgi.dll").read_bytes(), b"original")

    def test_32bit_game_gets_the_32bit_layer_and_dxvk(self):
        write_pe(self.game, x64=False)
        profile = replace(self.profile, api="dxvk")
        self.assertTrue(core.install(profile)["ok"])
        installed = core.installed_path(profile)
        manifest = json.loads((installed / "VkLayer_dlss_nr.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["layer"]["library_arch"], "32")
        self.assertEqual(Path(manifest["layer"]["library_path"]), installed / "nr_layer32.dll")
        self.assertEqual(core.pe_architecture(installed / "nr_layer32.dll"), "x86")
        self.assertEqual((self.game.parent / "d3d9.dll").read_bytes(), (self.root / "dxvk/x32/d3d9.dll").read_bytes())
        self.assertEqual((self.game.parent / core.PROXY_NAME).read_bytes(),
                         (self.root / "nr_vulkan_proxy32.dll").read_bytes())

    def test_every_game_gets_the_proxy_and_its_environment(self):
        game = self.game.parent
        result = core.install(self.profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual((game / core.PROXY_NAME).read_bytes(), (self.root / "nr_vulkan_proxy.dll").read_bytes())
        installed = core.installed_path(self.profile)
        lines = (installed / core.ENV_FILE).read_text(encoding="utf-8").splitlines()
        values = dict(line.split("=", 1) for line in lines if "=" in line and not line.startswith("#"))
        self.assertEqual(Path(values["NR_GAME_EXE"]), self.game)
        self.assertEqual(Path(values["NR_LAUNCH_STATE"]), self.root / "work/windows-wizard/launch-state.json")
        # The proxy makes no folder for its record: without one, status never saw the game.
        self.assertTrue((self.root / "work/windows-wizard").is_dir())
        self.assertNotIn("NR_REAL_VULKAN", values)
        for name, value in core.layer_environment(self.profile).items():
            self.assertEqual(values[name], value, name)
        self.assertTrue(core.uninstall(self.profile)["ok"])
        self.assertEqual(sorted(path.name for path in game.iterdir()), [self.game.name])

    def unreal_game(self):
        """A DirectX 12 game laid out as Unreal's are, Hogwarts Legacy's among them: the executable
        in Binaries\\Win64 under the project, XeSS in a plug-in under the engine. NR's libxess.dll in
        the release exports more than the game's older one does."""
        top = self.base / "Unreal game (test)"
        exe = write_pe(top / "Project" / "Binaries" / "Win64" / "Project-Win64-Shipping.exe")
        xess = top / "Engine" / "Plugins" / "Runtime" / "Intel" / "XeSS" / "Binaries" / "ThirdParty" / "Win64"
        write_pe_exporting(xess / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"Intel's XeSS")
        write_pe_exporting(self.root / core.XESS_PROXY, XESS_EXPORTS, suffix=b"NR's proxy")
        return replace(self.profile, api="d3d12", game_exe=exe), xess

    def test_d3d12_puts_nrs_libxess_in_front_of_the_games_and_remove_puts_it_back(self):
        profile, xess = self.unreal_game()
        intel = (xess / core.XESS_NAME).read_bytes()
        checks = self.checks(profile)
        self.assertTrue(checks["xess_library"]["ok"], checks["xess_library"])
        self.assertIn(str(xess), checks["xess_library"]["detail"])
        self.assertIn(core.XESS_NAME, checks["game_files"]["detail"])
        result = core.install(profile)
        self.assertTrue(result["ok"], result)
        installed = core.installed_path(profile)
        self.assertEqual((xess / core.XESS_NAME).read_bytes(), (self.root / core.XESS_PROXY).read_bytes())
        self.assertEqual((xess / core.XESS_ORIGINAL).read_bytes(), intel)
        self.assertEqual((installed / core.GAME_BACKUP / core.XESS_NAME).read_bytes(), intel)
        # Nothing for Vulkan beside the executable: a DirectX 12 game does not load the loader.
        self.assertFalse((profile.game_exe.parent / core.PROXY_NAME).exists())
        settings = (xess / core.XESS_SETTINGS).read_text(encoding="utf-8").splitlines()
        self.assertIn("mode=after", settings)
        self.assertIn("pipe=" + core.layer_environment(profile)["NR_LAYER_SOCKET"], settings)
        self.assertIn("env=" + str(installed / core.ENV_FILE), settings)
        lines = (installed / core.ENV_FILE).read_text(encoding="utf-8").splitlines()
        self.assertIn("nr_xess.c", lines[0])
        values = dict(line.split("=", 1) for line in lines if "=" in line and not line.startswith("#"))
        for name in ("NR_PYTHON", "NR_DAEMON", "NR_DAEMON_NATIVE", "NR_ROOT", "NR_SETTINGS", "NR_LAYER_LOG", "NR_LAYER_TRIGGER"):
            self.assertEqual(values[name], core.layer_environment(profile)[name], name)
        # Installed again, the game's own is still the one set aside, once, and copied beside NR's.
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((installed / core.GAME_BACKUP / core.XESS_NAME).read_bytes(), intel)
        self.assertEqual((xess / core.XESS_ORIGINAL).read_bytes(), intel)
        self.assertFalse((installed / ".undo").exists())
        # The trigger turns NR on in the game whenever it started: no launch record to warn about.
        self.processes.return_value = [{"ProcessId": 4321, "ExecutablePath": str(profile.game_exe)}]
        toggled = core.set_effect(profile, True)
        self.assertTrue(toggled["ok"] and toggled["trigger_exists"], toggled)
        self.assertNotIn("warning", toggled)
        self.processes.return_value = []   # Remove NR waits for the game to close
        (xess / core.XESS_LOG).write_text("what NR's libxess.dll said in the game\n")
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual(sorted(path.name for path in xess.iterdir()), [core.XESS_NAME])
        self.assertEqual((xess / core.XESS_NAME).read_bytes(), intel)
        self.assertFalse(installed.exists())

    def test_d3d12_finds_an_xess_kept_in_a_folder_under_the_executable(self):
        # NBA 2K27 keeps its libxess.dll in a folder of its own under the executable's (issue #27).
        top = self.base / "Subfolder game (test)"
        exe = write_pe(top / "Game.exe")
        xess = top / "bin" / "xess"
        write_pe_exporting(xess / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"Intel's XeSS")
        write_pe_exporting(self.root / core.XESS_PROXY, XESS_EXPORTS, suffix=b"NR's proxy")
        intel = (xess / core.XESS_NAME).read_bytes()
        profile = replace(self.profile, api="d3d12", game_exe=exe)
        checks = self.checks(profile)
        self.assertTrue(checks["xess_library"]["ok"], checks["xess_library"])
        self.assertIn(str(xess), checks["xess_library"]["detail"])
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((xess / core.XESS_NAME).read_bytes(), (self.root / core.XESS_PROXY).read_bytes())
        # NR's installation, beside the executable, holds the game's copy set aside: no second XeSS.
        self.assertTrue((core.installed_path(profile) / core.GAME_BACKUP / core.XESS_NAME).is_file())
        self.assertEqual(core.xess_libraries(exe), [xess / core.XESS_NAME])
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertEqual((xess / core.XESS_NAME).read_bytes(), intel)
        # Deeper than XESS_DEPTH is not looked in.
        deep = self.base / "Deep game (test)"
        write_pe_exporting(deep.joinpath(*"abcde") / core.XESS_NAME, XESS_EXPORTS)
        self.assertEqual(core.xess_libraries(write_pe(deep / "Game.exe")), [])

    def optiscaler_beside(self, exe, ini="", folder=None):
        """OptiScaler as its package lays it out beside a game's executable (issue #38): its DLL as
        dxgi.dll, its OptiScaler.ini, and the libxess.dll it comes with, in `folder` when given."""
        here = Path(exe).parent
        (here / "dxgi.dll").write_bytes(b"OptiScaler")
        (here / core.OPTISCALER_INI).write_text("[Upscalers]\nDx12Upscaler=auto\n" + ini, encoding="utf-8")
        xess = folder or here
        write_pe_exporting(xess / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"OptiScaler's XeSS")
        return xess

    def test_d3d12_follows_optiscalers_xess(self):
        # Hogwarts Legacy as run on 2026-11-05: XeSS in the engine's plug-in, OptiScaler beside the
        # executable with its own XeSS, which it upscales with whichever upscaler the game uses.
        profile, plugin = self.unreal_game()
        games = (plugin / core.XESS_NAME).read_bytes()
        opti = self.optiscaler_beside(profile.game_exe)
        theirs = (opti / core.XESS_NAME).read_bytes()
        detail = self.checks(profile)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        self.assertIn(f"in {opti},", detail["detail"])
        self.assertIn("OptiScaler loads", detail["detail"])
        self.assertIn("ShortcutKey", detail["detail"])   # its menu on Insert, as NR's panel is
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((opti / core.XESS_NAME).read_bytes(), (self.root / core.XESS_PROXY).read_bytes())
        self.assertEqual((opti / core.XESS_ORIGINAL).read_bytes(), theirs)
        self.assertEqual((plugin / core.XESS_NAME).read_bytes(), games)
        # Installed beside the executable, the record names no folder; Check still knows NR's.
        detail = self.checks(profile)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        (opti / core.XESS_LOG).write_text("what NR's libxess.dll said in the game\n")
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertEqual((opti / core.XESS_NAME).read_bytes(), theirs)
        self.assertFalse((opti / core.XESS_ORIGINAL).exists())
        self.assertFalse((opti / core.XESS_LOG).exists())

    def test_d3d12_takes_the_xess_optiscaler_loads(self):
        top = self.base / "OptiScaler game (test)"
        exe = write_pe(top / "Game.exe")
        write_pe_exporting(self.root / core.XESS_PROXY, XESS_EXPORTS, suffix=b"NR's proxy")
        profile = replace(self.profile, api="d3d12", game_exe=exe)
        ini = top / core.OPTISCALER_INI
        # Its own folder beside the executable, and its menu moved off Insert.
        own = self.optiscaler_beside(exe, "[Menu]\nShortcutKey=0x23\n", folder=top / core.OPTISCALER_FOLDER)
        detail = self.checks(profile)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        self.assertIn(f"in {own},", detail["detail"])
        self.assertNotIn("ShortcutKey", detail["detail"])
        # A folder of the player's, named by XeSSPath.
        chosen = top / "xess-2.0"
        write_pe_exporting(chosen / core.XESS_NAME, XESS_EXPORTS[:-1])
        ini.write_text(f"[Libraries]\nXeSSPath={chosen}\n", encoding="utf-8")
        self.assertIn(f"in {chosen},", self.checks(profile)["xess_library"]["detail"])
        # Set to upscale with FSR, OptiScaler would never call XeSS: Check says what to change.
        ini.write_text("[Upscalers]\nDx12Upscaler=fsr31\n", encoding="utf-8")
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("Dx12Upscaler=xess", detail["detail"])
        # No libxess.dll where OptiScaler looks for it.
        ini.write_text("[Upscalers]\nDx12Upscaler=xess\n", encoding="utf-8")
        (own / core.XESS_NAME).unlink()
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("comes with OptiScaler", detail["detail"])
        # Without OptiScaler, the game's folders are searched as before.
        ini.unlink()
        self.assertIn(f"in {chosen}", self.checks(profile)["xess_library"]["detail"])

    def test_d3d12_network_changes_in_the_running_game(self):
        profile, _ = self.unreal_game()
        write_weights(self.root / core.PRESETS["B"][0], count=core.PRESETS["B"][1])
        self.assertTrue(core.install(profile)["ok"])
        preview = Path(core.layer_environment(profile)["NR_SETTINGS"] + ".live")
        # Not running: the next start takes it, from nr-env.txt, and no preview is left for one.
        result = core.set_pacing(replace(profile, preset="B"))
        self.assertTrue(result["applied"] and not result["live"], result)
        self.assertFalse(preview.exists())
        # Running: the daemon is told now, by the game's process, as the panel tells it.
        self.processes.return_value = [{"ProcessId": 4321, "ExecutablePath": str(profile.game_exe)}]
        result = core.set_pacing(replace(profile, preset="A"))
        self.assertTrue(result["applied"] and result["live"], result)
        self.assertEqual(json.loads(preview.read_text(encoding="utf-8")),
                         {"menu_pid": 4321, "menu_confirmed": 0, "preset": "A"})
        lines = (core.installed_path(profile) / core.ENV_FILE).read_text(encoding="utf-8").splitlines()
        self.assertIn("NR_PRESET=A", lines)
        # A Vulkan game's panel keeps its own preview: the window does not write over it.
        vulkan = replace(self.profile, preset="B")
        preview.unlink()
        self.processes.return_value = []
        self.assertTrue(core.install(vulkan)["ok"])
        self.processes.return_value = [{"ProcessId": 99, "ExecutablePath": str(self.game)}]
        self.assertFalse(core.set_pacing(vulkan)["live"])
        self.assertFalse(preview.exists())

    def test_d3d12_speed_up_reaches_the_settings_beside_the_upscaler(self):
        profile, xess = self.unreal_game()
        self.assertTrue(core.install(profile)["ok"])
        placed, copy = xess / core.XESS_SETTINGS, core.installed_path(profile) / core.XESS_SETTINGS
        # Off unless chosen, and said so: NR on every frame.
        self.assertIn("cache=0", placed.read_text(encoding="utf-8").splitlines())
        before = [line for line in placed.read_text(encoding="utf-8").splitlines() if not line.startswith("cache=")]
        # Chosen in the window: both copies say it, every other line as it was, once each.
        result = core.set_pacing(replace(profile, nr_cache=True))
        self.assertTrue(result["applied"] and result["profile"]["nr_cache"], result)
        for path in (placed, copy):
            lines = path.read_text(encoding="utf-8").splitlines()
            self.assertEqual([line for line in lines if line.startswith("cache=")], ["cache=2"], path)
            self.assertEqual([line for line in lines if not line.startswith("cache=")], before, path)
        self.assertTrue(core.load_profile(self.root).nr_cache)
        # And off again.
        core.set_pacing(replace(profile, nr_cache=False))
        self.assertIn("cache=0", placed.read_text(encoding="utf-8").splitlines())
        self.assertNotIn("cache=2", placed.read_text(encoding="utf-8").splitlines())
        # A profile from before it has it off; one that is not a boolean is refused.
        values = profile.to_dict()
        del values["nr_cache"]
        self.assertFalse(core.Profile.from_dict(values).nr_cache)
        with self.assertRaises(ValueError):
            core.Profile.from_dict(dict(values, nr_cache="yes"))

    def test_d3d12_speed_ups_fade_is_a_choice_of_its_own_and_remove_takes_the_rewritten_file(self):
        CACHE_KEYS = ("cache", "cache_fade")
        profile, xess = self.unreal_game()
        self.assertTrue(core.install(profile)["ok"])
        placed, copy = xess / core.XESS_SETTINGS, core.installed_path(profile) / core.XESS_SETTINGS
        # Off unless chosen, and written either way, so the proxy reads the choice and not its default.
        self.assertIn("cache_fade=0", placed.read_text(encoding="utf-8").splitlines())
        others = [line for line in placed.read_text(encoding="utf-8").splitlines()
                  if line.split("=", 1)[0] not in CACHE_KEYS]
        for cache, fade in ((True, False), (True, True), (False, True), (False, False)):
            core.set_pacing(replace(profile, nr_cache=cache, nr_cache_fade=fade))
            for path in (placed, copy):
                lines = path.read_text(encoding="utf-8").splitlines()
                self.assertEqual([line for line in lines if line.split("=", 1)[0] in CACHE_KEYS],
                                 ["cache=2" if cache else "cache=0", "cache_fade=1" if fade else "cache_fade=0"],
                                 (path, cache, fade))
                self.assertEqual([line for line in lines if line.split("=", 1)[0] not in CACHE_KEYS],
                                 others, path)
            self.assertEqual(core.load_profile(self.root).nr_cache_fade, fade)
        # The checkbox clicked after Install NR rewrote the file beside the upscaler: Remove NR
        # takes it all the same, where it used to leave it and the dlss-nr folder as "changed".
        core.set_pacing(replace(profile, nr_cache=True, nr_cache_fade=False))
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertFalse(placed.exists())
        self.assertFalse(core.installed_path(profile).exists())
        # A hand edit is the player's: it stays through the window's changes and Update NR. Remove NR
        # takes the file all the same: it is NR's own, and one line changed in it kept all of NR in the
        # game (as `mode=before` would have in Shadow of the Tomb Raider, #66).
        self.assertTrue(core.install(profile)["ok"])
        text = placed.read_text(encoding="utf-8").replace("mode=after", "mode=before")
        placed.write_text(text + "strength=0.5\n", encoding="utf-8")
        self.assertTrue(core.set_pacing(replace(profile, nr_cache=True))["applied"])
        for step in range(4):
            self.assertEqual({key: value for key, value in core._xess_values(placed).items()
                              if key in ("mode", "strength", "cache")},
                             {"mode": "before", "strength": "0.5", "cache": "2"}, step)
            self.assertEqual(core._xess_values(copy)["mode"], "after")
            events = []
            updated = core.install(replace(profile, nr_cache=True), emit=events.append)
            self.assertTrue(updated["ok"], updated)
            self.assertTrue(any("mode=before, strength=0.5" in line for line in events), events)
            self.assertFalse((core.installed_path(profile) / core.GAME_BACKUP / core.XESS_SETTINGS).exists())
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertFalse(placed.exists())
        self.assertFalse(core.installed_path(profile).exists())
        self.assertTrue(core.install(profile)["ok"])
        self.assertIn("mode=after", placed.read_text(encoding="utf-8").splitlines())
        self.assertTrue(core.uninstall(profile)["ok"])
        # A profile from before it fades nothing in; one that is not a boolean is refused.
        values = profile.to_dict()
        del values["nr_cache_fade"]
        self.assertFalse(core.Profile.from_dict(values).nr_cache_fade)
        with self.assertRaises(ValueError):
            core.Profile.from_dict(dict(values, nr_cache_fade=1))

    def test_d3d12_async_lines_validation_mutual_exclusion_and_uninstall(self):
        profile, xess = self.unreal_game()
        self.assertTrue(core.install(profile)["ok"])
        placed, copy = xess / core.XESS_SETTINGS, core.installed_path(profile) / core.XESS_SETTINGS
        lines = placed.read_text(encoding="utf-8").splitlines()
        self.assertIn("inproc=1", lines)
        self.assertIn("async=0", lines)
        self.assertIn("async_max_lag=2", lines)
        # Enabling DX12 async writes async=1, chosen lag, and forces cache=0/cache_fade=0.
        result = core.set_pacing(replace(profile, nr_dx12_async=True, nr_dx12_async_lag=1,
                                         nr_cache=True, nr_cache_fade=True))
        self.assertTrue(result["applied"] and result["profile"]["nr_dx12_async"], result)
        for path in (placed, copy):
            got = path.read_text(encoding="utf-8").splitlines()
            self.assertIn("async=1", got, path)
            self.assertIn("async_max_lag=1", got, path)
            self.assertIn("cache=0", got, path)
            self.assertIn("cache_fade=0", got, path)
        loaded = core.load_profile(self.root)
        self.assertTrue(loaded.nr_dx12_async)
        self.assertEqual(loaded.nr_dx12_async_lag, 1)
        # Uninstall still cleanly removes the rewritten nr-xess.txt.
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertFalse(placed.exists())
        # Defaults for older profiles and strict validation.
        values = profile.to_dict()
        del values["nr_dx12_async"]
        del values["nr_dx12_async_lag"]
        old = core.Profile.from_dict(values)
        self.assertFalse(old.nr_dx12_async)
        self.assertEqual(old.nr_dx12_async_lag, 2)
        for bad in (True, -1, 33, "2"):
            with self.assertRaises(ValueError):
                core.Profile.from_dict(dict(values, nr_dx12_async_lag=bad))
        with self.assertRaises(ValueError):
            core.Profile.from_dict(dict(values, nr_dx12_async="yes"))

    def in_the_tab(self, path, **values):
        """OptiScaler's NR tab changes async mode: nr_opti.c, write_xess_setting."""
        lines = path.read_text(encoding="utf-8").splitlines()
        for key, value in values.items():
            self.assertTrue(any(line.startswith(key + "=") for line in lines))
            lines = [f"{key}={value}" if line.startswith(key + "=") else line for line in lines]
        path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")

    def said(self, path):
        return {key: value for key, value in core._xess_values(path).items() if key in core.CHOICE_KEYS}

    def test_d3d12_async_mode_changed_in_the_game_stays_and_never_blocks_setup(self):
        profile, own = self.opti_plugin_game()
        nr_dir = own / "plugins" / core.OPTI_PLUGIN_DIR
        placed, copy = nr_dir / core.XESS_SETTINGS, core.installed_path(profile) / core.XESS_SETTINGS
        self.assertTrue(core.install(profile)["ok"])
        for name in core.OPTI_PLUGIN_COPIES:
            (nr_dir / name).write_bytes(b"a copy nr_opti.c made")
        # The window opens on what the game runs, not on what it saved last.
        self.in_the_tab(placed, **{"async": 1, "async_max_lag": 3})
        before = placed.read_bytes()
        opened = core.load_profile(self.root, adopt=True)
        self.assertEqual((opened.nr_dx12_async, opened.nr_dx12_async_lag), (True, 3))
        self.assertEqual(placed.read_bytes(), before)
        self.assertEqual(self.said(copy), self.said(placed))
        # Shown on, it is turned off by one click, and on again by the next.
        for wanted in (False, True):
            result = core.set_pacing(replace(opened, nr_dx12_async=wanted))
            self.assertEqual((result["profile"]["nr_dx12_async"], self.said(placed)["async"]), (wanted, str(int(wanted))))
        core.set_pacing(replace(opened, nr_dx12_async=False, nr_dx12_async_lag=2))
        self.in_the_tab(placed, **{"async": 1, "async_max_lag": 3})
        # A window open since before the change shows it off and saves something else: it stays on.
        result = core.set_pacing(replace(profile, change_metric=True))
        self.assertTrue(result["applied"] and result["profile"]["nr_dx12_async"], result)
        self.assertEqual(result["profile"]["nr_dx12_async_lag"], 3)
        self.assertEqual(self.said(placed), self.said(copy))
        self.assertEqual((self.said(placed)["async"], self.said(placed)["async_max_lag"]), ("1", "3"))
        # Update NR, twice, from that same window: neither fails, and nothing of NR's is "the game's".
        for lag in (1, 4):
            self.in_the_tab(placed, async_max_lag=lag)
            self.assertEqual(core.validate(profile)["plan"]["aside"], [])
            result = core.install(replace(core.load_profile(self.root), nr_dx12_async_lag=3))
            self.assertTrue(result["ok"], result)
            self.assertEqual((result["profile"]["nr_dx12_async"], result["profile"]["nr_dx12_async_lag"]), (True, lag))
            self.assertEqual((self.said(placed)["async"], self.said(placed)["async_max_lag"]), ("1", str(lag)))
            self.assertFalse((core.installed_path(profile) / core.GAME_BACKUP).exists())
            profile = replace(profile, nr_dx12_async=True, nr_dx12_async_lag=lag)
            core.set_pacing(replace(profile, nr_dx12_async_lag=3))
        # What the window changes is the later choice, whatever the tab said before it.
        self.in_the_tab(placed, async_max_lag=2)
        core.set_pacing(replace(profile, nr_dx12_async=False, nr_dx12_async_lag=3))
        self.assertEqual((self.said(placed)["async"], self.said(placed)["async_max_lag"]), ("0", "2"))
        self.in_the_tab(placed, **{"async": 1})
        result = core.set_pacing(replace(profile, nr_dx12_async=False, nr_cache=True))
        self.assertEqual((self.said(placed)["async"], self.said(placed)["cache"]), ("0", "2"))
        self.assertFalse(result["profile"]["nr_dx12_async"])
        # The tab turns async on over the speed-up, and says cache=0 with it.
        self.in_the_tab(placed, **{"cache": 0, "async": 1})
        loaded = core.load_profile(self.root)
        self.assertEqual((loaded.nr_dx12_async, loaded.nr_cache), (True, False))
        # Remove NR takes all of it: the plugin, its settings, its log and the DLL copies.
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual(sorted(path.name for path in own.rglob("*") if path.is_file()),
                         sorted([core.XESS_NAME, core.FFX_CUSTOM_NAME]))
        self.assertFalse(nr_dir.exists() or core.installed_path(profile).exists())

    def test_d3d12_nrs_settings_set_aside_as_the_games_by_an_earlier_setup_go_with_nr(self):
        profile, xess = self.unreal_game()
        placed = xess / core.XESS_SETTINGS
        self.assertTrue(core.install(profile)["ok"])
        folder = core.installed_path(profile)
        # As 0.0.9 left them after Update NR over a hand edit.
        (folder / core.GAME_BACKUP).mkdir(exist_ok=True)
        shutil.copy2(placed, folder / core.GAME_BACKUP / core.XESS_SETTINGS)
        record = core._game_record(folder)
        record["files"][core.XESS_SETTINGS]["backup"] = True
        core._atomic_json(folder / core.GAME_FILES, record)
        self.in_the_tab(placed, mode="before")
        self.assertTrue(core.install(profile)["ok"])
        self.assertIn("mode=before", placed.read_text(encoding="utf-8").splitlines())
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"] and "missing_originals" not in removed, removed)
        self.assertEqual(sorted(path.name for path in xess.iterdir()), [core.XESS_NAME])
        # Left beside the game with no record of it, setup's own file is not the game's either ...
        placed.write_text(core.XESS_HEADER + "an earlier release\nmode=after\n", encoding="utf-8")
        self.assertNotIn(core.XESS_SETTINGS, core.validate(profile)["plan"]["aside"])
        self.assertTrue(core.install(profile)["ok"])
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertFalse(placed.exists())
        # ... and one setup never wrote is set aside, and comes back.
        placed.write_text("mode=carry\n", encoding="utf-8")
        self.assertTrue(core.install(profile)["ok"])
        self.assertTrue((folder / core.GAME_BACKUP / core.XESS_SETTINGS).is_file())
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertEqual(placed.read_text(encoding="utf-8"), "mode=carry\n")

    def test_d3d12_where_the_network_runs_is_a_choice(self):
        profile, xess = self.unreal_game()
        placed, copy = xess / core.XESS_SETTINGS, core.installed_path(profile) / core.XESS_SETTINGS
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual(self.said(placed)["inproc"], "1")
        for inside in (False, True):
            result = core.set_pacing(replace(profile, nr_dx12_inproc=inside))
            self.assertTrue(result["applied"], result)
            for path in (placed, copy):
                self.assertEqual(self.said(path)["inproc"], "1" if inside else "0")
            self.assertEqual(core.load_profile(self.root).nr_dx12_inproc, inside)
        self.in_the_tab(placed, inproc=0)
        self.assertFalse(core.load_profile(self.root).nr_dx12_inproc)
        self.assertFalse(core.install(profile)["profile"]["nr_dx12_inproc"])
        self.assertEqual(self.said(placed)["inproc"], "0")
        self.assertTrue(core.uninstall(profile)["ok"])

    def test_d3d12_takes_only_an_xess_nrs_libxess_can_stand_in_front_of(self):
        profile, xess = self.unreal_game()
        write_pe(self.game, x64=False)
        self.assertFalse(self.checks(replace(profile, game_exe=self.game))["xess_library"]["ok"])
        (xess / core.XESS_NAME).unlink()
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("No libxess.dll", detail["detail"])
        # A newer XeSS, with a function NR's does not carry, which the game may call.
        write_pe_exporting(xess / core.XESS_NAME, (*XESS_EXPORTS, "xessD3D12GetNewThing"))
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("xessD3D12GetNewThing", detail["detail"])
        # NR's own in the game's place, with no record of it: set aside, it would load itself.
        shutil.copy2(self.root / core.XESS_PROXY, xess / core.XESS_NAME)
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("is NR's", detail["detail"])
        self.assertFalse(core.install(profile)["ok"])
        self.assertEqual(sorted(path.name for path in xess.iterdir()), [core.XESS_NAME])

    def test_d3d12_game_update_over_nrs_libxess_stays_and_remove_takes_the_rest(self):
        profile, xess = self.unreal_game()
        self.assertTrue(core.install(profile)["ok"])
        write_pe_exporting(xess / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"Intel's XeSS, updated")
        detail = self.checks(profile)["game_files"]
        self.assertFalse(detail["ok"])
        self.assertIn("Remove NR, then Install NR", detail["detail"])
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual(removed["updated_by_game"], [core.XESS_NAME])
        self.assertEqual(sorted(path.name for path in xess.iterdir()), [core.XESS_NAME])
        self.assertTrue((xess / core.XESS_NAME).read_bytes().endswith(b"updated"))
        self.assertFalse(core.installed_path(profile).exists())
        self.assertTrue(core.install(profile)["ok"])
        self.assertTrue((xess / core.XESS_ORIGINAL).read_bytes().endswith(b"updated"))

    def fsr_game(self, name="amd_fidelityfx_dx12.dll", with_xess=False):
        """A DirectX 12 game laid out as Hogwarts Legacy is, FSR 3.1's FidelityFX DLL beside the
        executable in the project's Binaries\\Win64; XeSS in its plug-in too when `with_xess`. A release
        carries NR's DLL for both."""
        top = self.base / "Upscaled game (test)"
        exe = write_pe(top / "Project" / "Binaries" / "Win64" / "Project-Win64-Shipping.exe")
        write_pe_exporting(exe.parent / name, FFX_EXPORTS, suffix=b"AMD's FidelityFX")
        write_pe_exporting(self.root / core.FFX_PROXY, FFX_EXPORTS, suffix=b"NR's FSR proxy")
        write_pe_exporting(self.root / core.XESS_PROXY, XESS_EXPORTS, suffix=b"NR's proxy")
        if with_xess:
            xess = top / "Engine" / "Plugins" / "Runtime" / "Intel" / "XeSS" / "Binaries" / "ThirdParty" / "Win64"
            write_pe_exporting(xess / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"Intel's XeSS")
        return replace(self.profile, api="d3d12", game_exe=exe), exe.parent

    def test_d3d12_without_xess_puts_nrs_fidelityfx_dll_in_front_of_fsr_and_remove_puts_it_back(self):
        profile, folder = self.fsr_game()
        name = "amd_fidelityfx_dx12.dll"
        amd = (folder / name).read_bytes()
        before = sorted(path.name for path in folder.iterdir())
        checks = self.checks(profile)
        self.assertTrue(checks["xess_library"]["ok"], checks["xess_library"])
        self.assertIn("FSR 3.1", checks["xess_library"]["detail"])
        self.assertIn(str(folder), checks["xess_library"]["detail"])
        self.assertTrue(checks["runtime_files"]["ok"], checks["runtime_files"])
        self.assertIn(name, checks["game_files"]["detail"])
        result = core.install(profile)
        self.assertTrue(result["ok"], result)
        installed = core.installed_path(profile)
        self.assertEqual((folder / name).read_bytes(), (self.root / core.FFX_PROXY).read_bytes())
        self.assertEqual((folder / core.ffx_original(name)).read_bytes(), amd)
        self.assertEqual(core.ffx_original(name), "amd_fidelityfx_dx12_nr_orig.dll")
        self.assertEqual((installed / core.GAME_BACKUP / name).read_bytes(), amd)
        self.assertFalse((folder / core.XESS_NAME).exists())
        self.assertFalse((folder / core.PROXY_NAME).exists())
        settings = (folder / core.XESS_SETTINGS).read_text(encoding="utf-8").splitlines()
        self.assertIn("mode=after", settings)
        self.assertIn("pipe=" + core.layer_environment(profile)["NR_LAYER_SOCKET"], settings)
        self.assertIn("env=" + str(installed / core.ENV_FILE), settings)
        self.assertIn("nr_ffx.c", settings[0])
        lines = (installed / core.ENV_FILE).read_text(encoding="utf-8").splitlines()
        self.assertIn("nr_xess.c", lines[0])
        # Installed again: the game's own is still the one set aside, once.
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((installed / core.GAME_BACKUP / name).read_bytes(), amd)
        self.assertEqual((folder / core.ffx_original(name)).read_bytes(), amd)
        self.processes.return_value = []
        (folder / core.XESS_LOG).write_text("what NR's amd_fidelityfx_dx12.dll said in the game\n")
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual(sorted(path.name for path in folder.iterdir()), before)
        self.assertEqual((folder / name).read_bytes(), amd)
        self.assertFalse(installed.exists())

    def test_d3d12_takes_xess_where_the_game_has_both_and_fsr_when_asked(self):
        profile, folder = self.fsr_game(with_xess=True)
        name = "amd_fidelityfx_dx12.dll"
        amd = (folder / name).read_bytes()
        detail = self.checks(profile)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        self.assertIn("XeSS", detail["detail"])
        self.assertNotIn("FSR", detail["detail"])
        chosen = replace(profile, upscaler="fsr")
        self.assertEqual(core.Profile.from_dict(chosen.to_dict()), chosen)
        with self.assertRaises(ValueError):
            core.Profile.from_dict({**chosen.to_dict(), "upscaler": "dlss"})
        detail = self.checks(chosen)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        self.assertIn("FSR 3.1", detail["detail"])
        self.assertTrue(core.install(chosen)["ok"])
        self.assertEqual((folder / name).read_bytes(), (self.root / core.FFX_PROXY).read_bytes())
        xess = profile.game_exe.parents[3] / "Engine" / "Plugins" / "Runtime" / "Intel" / "XeSS" / "Binaries" \
            / "ThirdParty" / "Win64"
        self.assertEqual(sorted(path.name for path in xess.iterdir()), [core.XESS_NAME])
        # Installed, "auto" keeps the upscaler the installation went in front of; XeSS asked for
        # needs Remove NR first.
        self.assertIn("FSR 3.1", self.checks(profile)["xess_library"]["detail"])
        detail = self.checks(replace(profile, upscaler="xess"))["game_files"]
        self.assertFalse(detail["ok"])
        self.assertIn("Remove NR", detail["detail"])
        self.processes.return_value = []
        self.assertTrue(core.uninstall(chosen)["ok"])
        self.assertEqual((folder / name).read_bytes(), amd)
        self.assertFalse((folder / core.ffx_original(name)).exists())

    def test_d3d12_takes_only_a_fidelityfx_dll_nrs_can_stand_in_front_of(self):
        profile, folder = self.fsr_game()
        name = "amd_fidelityfx_dx12.dll"
        # One with a function NR's does not export, which the game may call.
        write_pe_exporting(folder / name, (*FFX_EXPORTS, "ffxGetNewThing"))
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("ffxGetNewThing", detail["detail"])
        # One that is no FidelityFX API at all.
        write_pe_exporting(folder / name, ("SomethingElse",))
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("ffxDispatch", detail["detail"])
        # NR's own in the game's place, with no record of it.
        shutil.copy2(self.root / core.FFX_PROXY, folder / name)
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("is NR's", detail["detail"])
        self.assertFalse(core.install(profile)["ok"])
        # None at all, and no XeSS either.
        (folder / name).unlink()
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("No libxess.dll or amd_fidelityfx_dx12.dll", detail["detail"])
        # The FidelityFX SDK 2.0's loader takes the same place, its own name kept for the original.
        loader = "amd_fidelityfx_loader_dx12.dll"
        write_pe_exporting(folder / loader, FFX_EXPORTS, suffix=b"AMD's loader")
        self.assertEqual(core.ffx_libraries(profile.game_exe), [folder / loader])
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((folder / loader).read_bytes(), (self.root / core.FFX_PROXY).read_bytes())
        self.assertTrue((folder / "amd_fidelityfx_loader_dx12_nr_orig.dll").read_bytes().endswith(b"AMD's loader"))
        self.processes.return_value = []
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertTrue((folder / loader).read_bytes().endswith(b"AMD's loader"))
        # The release without NR's FidelityFX DLL says so.
        (self.root / core.FFX_PROXY).unlink()
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn(core.FFX_PROXY, detail["detail"])

    def custom_upscaler_game(self):
        """A DirectX 12 game with OptiScaler v10 beside it, set to a custom upscaler laid out as
        XMX-SR's guide lays it out (#53): its DLL in OptiScaler\\custom\\xmxsr\\ffx, beside the files
        it loads itself, with OptiScaler's own libxess.dll and FidelityFX DLL in its folder. The ini
        spells the name otherwise than its folder, and the kind's folder is FFX: OptiScaler finds
        both in any case, and so must setup on a file system that does not."""
        top = self.base / "Custom upscaler game (test)"
        exe = write_pe(top / "Game.exe")
        own = top / core.OPTISCALER_FOLDER
        (top / "dxgi.dll").write_bytes(b"OptiScaler")
        (top / core.OPTISCALER_INI).write_text("[Upscalers]\nDx12Upscaler=XMXSR\n[Menu]\nShortcutKey=0x23\n",
                                               encoding="utf-8")
        write_pe_exporting(own / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"OptiScaler's XeSS")
        write_pe_exporting(own / core.FFX_CUSTOM_NAME, FFX_EXPORTS, suffix=b"OptiScaler's own FidelityFX")
        folder = own / "custom" / "xmxsr" / "FFX"
        write_pe_exporting(folder / core.FFX_CUSTOM_NAME, FFX_EXPORTS, suffix=b"XMX-SR")
        write_pe_exporting(folder / "fsr-original.dll", FFX_EXPORTS, suffix=b"AMD's SDK 2.4 upscaler")
        write_pe(folder / "nvngx_dlss.dll", suffix=b"NVIDIA's DLSS")
        (folder / "xmxsr.ini").write_text("[XMX]\n", encoding="utf-8")
        write_pe_exporting(self.root / core.FFX_PROXY, FFX_EXPORTS, suffix=b"NR's FSR proxy")
        write_pe_exporting(self.root / core.XESS_PROXY, XESS_EXPORTS, suffix=b"NR's proxy")
        return replace(self.profile, api="d3d12", game_exe=exe), folder

    def test_d3d12_goes_in_front_of_optiscalers_custom_upscaler_and_remove_puts_it_back(self):
        # OptiScaler's hooks take any DLL named as a FidelityFX one, so NR's cannot load XMX-SR's
        # by its name from a folder of its own: NR's takes its place and name, and XMX-SR's stays
        # beside it under ffx_original's, its other files where they were.
        profile, folder = self.custom_upscaler_game()
        name, original = core.FFX_CUSTOM_NAME, "amd_fidelityfx_upscaler_dx12_nr_orig.dll"
        self.assertEqual(core.ffx_original(name), original)
        xmx = (folder / name).read_bytes()
        own = profile.game_exe.parent / core.OPTISCALER_FOLDER
        before = {path.name: path.read_bytes() for path in folder.iterdir()}
        opti_files = {path.name: path.read_bytes() for path in own.iterdir() if path.is_file()}
        target, _ = core._d3d12_target(profile)
        self.assertEqual(target, {"upscaler": "fsr", "folder": folder, "name": name, "original": original,
                                  "proxy": core.FFX_PROXY, "custom": "xmxsr"})
        checked = core.validate(profile)
        checks = {item["name"]: item for item in checked["checks"]}
        self.assertTrue(checks["xess_library"]["ok"], checks["xess_library"])
        detail = checks["xess_library"]["detail"]
        self.assertIn(f"OptiScaler's custom upscaler xmxsr in {folder}: NR runs after it", detail)
        self.assertIn(original, detail)
        self.assertNotIn("ShortcutKey", detail)   # its menu is on End here
        self.assertTrue(checks["runtime_files"]["ok"], checks["runtime_files"])
        self.assertIn(name, checks["game_files"]["detail"])
        # Said in the window too, in its own words, in each of its four languages.
        self.assertEqual([(item["name"], item["values"]) for item in checked["warnings"]],
                         [("optiscaler_custom", ["xmxsr", str(folder)])])
        window = (Path(core.__file__).resolve().parent
                  / "windows-wizard.ps1").read_text(encoding="utf-8")
        self.assertEqual(window.count("'Warn.optiscaler_custom'="), 4)
        result = core.install(profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual([item["name"] for item in result["warnings"]], ["optiscaler_custom"])
        installed = core.installed_path(profile)
        self.assertEqual((folder / name).read_bytes(), (self.root / core.FFX_PROXY).read_bytes())
        self.assertEqual((folder / original).read_bytes(), xmx)
        self.assertEqual((installed / core.GAME_BACKUP / name).read_bytes(), xmx)
        for other in ("fsr-original.dll", "nvngx_dlss.dll", "xmxsr.ini"):
            self.assertEqual((folder / other).read_bytes(), before[other], other)
        self.assertEqual({path.name: path.read_bytes() for path in own.iterdir() if path.is_file()}, opti_files)
        self.assertFalse((profile.game_exe.parent / core.PROXY_NAME).exists())
        settings = (folder / core.XESS_SETTINGS).read_text(encoding="utf-8").splitlines()
        self.assertIn("mode=after", settings)
        self.assertIn("pipe=" + core.layer_environment(profile)["NR_LAYER_SOCKET"], settings)
        self.assertIn("env=" + str(installed / core.ENV_FILE), settings)
        # Installed, Check goes by the record and says the same; installed again, XMX-SR's DLL is
        # still the one set aside, once.
        detail = self.checks(profile)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        self.assertIn("OptiScaler's custom upscaler xmxsr", detail["detail"])
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((installed / core.GAME_BACKUP / name).read_bytes(), xmx)
        self.assertEqual((folder / original).read_bytes(), xmx)
        self.assertFalse((installed / ".undo").exists())
        (folder / core.XESS_LOG).write_text("what NR's DLL said in the game\n")
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual({path.name: path.read_bytes() for path in folder.iterdir()}, before)
        self.assertFalse(installed.exists())

    def test_d3d12_takes_only_a_custom_upscaler_nrs_dll_can_stand_in_front_of(self):
        profile, folder = self.custom_upscaler_game()
        name = core.FFX_CUSTOM_NAME
        ini = profile.game_exe.parent / core.OPTISCALER_INI
        # One with a function NR's DLL does not export: OptiScaler's plug-in entry, which NR's
        # carries once it hands it on.
        write_pe_exporting(folder / name, (*FFX_EXPORTS, "OptiPluginInit"), suffix=b"XMX-SR")
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("OptiScaler's custom upscaler xmxsr", detail["detail"])
        self.assertIn("OptiPluginInit", detail["detail"])
        write_pe_exporting(self.root / core.FFX_PROXY, (*FFX_EXPORTS, "OptiPluginInit"), suffix=b"NR's FSR proxy")
        detail = self.checks(profile)["xess_library"]
        self.assertTrue(detail["ok"], detail)
        # One that is no FidelityFX API upscaler.
        write_pe_exporting(folder / name, ("OptiPluginInit",))
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("ffxDispatch", detail["detail"])
        # NR's own in its place, with no record of it.
        shutil.copy2(self.root / core.FFX_PROXY, folder / name)
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("is NR's", detail["detail"])
        self.assertIn("custom upscaler's own DLL", detail["detail"])
        self.assertFalse(core.install(profile)["ok"])
        # Without the standard name, the first .dll the folder lists, here its only one: NR's takes
        # that name, and Remove NR knows it by the copy beside it.
        for path in folder.iterdir():
            path.unlink()
        write_pe_exporting(folder / "XmxSr.dll", FFX_EXPORTS, suffix=b"XMX-SR by another name")
        (folder / "xmxsr.ini").write_text("[XMX]\n", encoding="utf-8")
        target, _ = core._d3d12_target(profile)
        self.assertEqual((target["name"], target["original"]), ("XmxSr.dll", "XmxSr_nr_orig.dll"))
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((folder / "XmxSr.dll").read_bytes(), (self.root / core.FFX_PROXY).read_bytes())
        self.assertTrue((folder / "XmxSr_nr_orig.dll").read_bytes().endswith(b"by another name"))
        # A new copy of the upscaler over NR's: Check says so, and Remove NR leaves it.
        write_pe_exporting(folder / "XmxSr.dll", FFX_EXPORTS, suffix=b"XMX-SR, updated")
        detail = self.checks(profile)["game_files"]
        self.assertFalse(detail["ok"])
        self.assertIn("A new copy of the custom upscaler has replaced NR's XmxSr.dll", detail["detail"])
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual(removed["updated_by_game"], ["XmxSr.dll"])
        self.assertEqual(sorted(path.name for path in folder.iterdir()), ["XmxSr.dll", "xmxsr.ini"])
        self.assertTrue((folder / "XmxSr.dll").read_bytes().endswith(b"updated"))
        self.assertFalse(core.installed_path(profile).exists())
        # A name with no DLL where OptiScaler would look for it: Check names the folder.
        custom = folder.parents[1]
        ini.write_text("[Upscalers]\nDx12Upscaler=fsr4x\n", encoding="utf-8")
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn(f"no DLL in {custom / 'fsr4x' / 'ffx'}", detail["detail"])
        # One of OptiScaler's own upscalers comes before a custom one of its name.
        write_pe_exporting(custom / "fsr31" / "ffx" / name, FFX_EXPORTS)
        ini.write_text("[Upscalers]\nDx12Upscaler=fsr31\n", encoding="utf-8")
        self.assertIsNone(core.optiscaler(profile.game_exe)["custom"])
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("Dx12Upscaler=xess", detail["detail"])
        self.assertIn(f"custom upscaler's folder in {custom}", detail["detail"])

    def test_d3d12_says_when_optiscaler_no_longer_upscales_with_the_one_nr_is_in_front_of(self):
        profile, folder = self.custom_upscaler_game()
        ini = profile.game_exe.parent / core.OPTISCALER_INI
        own = profile.game_exe.parent / core.OPTISCALER_FOLDER
        xmx = (folder / core.FFX_CUSTOM_NAME).read_bytes()
        self.assertTrue(core.install(profile)["ok"])
        # OptiScaler set to its XeSS again, in its menu or its ini: NR would get no frame.
        ini.write_text("[Upscalers]\nDx12Upscaler=xess\n", encoding="utf-8")
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("Dx12Upscaler=xmxsr", detail["detail"])
        self.assertIn("Remove NR, then Install NR", detail["detail"])
        # Remove NR puts XMX-SR's DLL back all the same, and Install NR then takes OptiScaler's XeSS.
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertEqual((folder / core.FFX_CUSTOM_NAME).read_bytes(), xmx)
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((own / core.XESS_NAME).read_bytes(), (self.root / core.XESS_PROXY).read_bytes())
        self.assertEqual((folder / core.FFX_CUSTOM_NAME).read_bytes(), xmx)
        # And set to the custom upscaler after that.
        ini.write_text("[Upscalers]\nDx12Upscaler=XMXSR\n", encoding="utf-8")
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("Install NR again to run NR after xmxsr", detail["detail"])
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertEqual(core._d3d12_target(profile)[0]["custom"], "xmxsr")
        # Asked for by name: XeSS needs OptiScaler set to it, and FSR's kind takes the custom one.
        detail = self.checks(replace(profile, upscaler="xess"))["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("Dx12Upscaler=xess", detail["detail"])
        self.assertEqual(core._d3d12_target(replace(profile, upscaler="fsr"))[0]["folder"], folder)
        # In the folder OptiDllPath names, with OptiScaler's menu on Insert, as NR's panel is.
        elsewhere = profile.game_exe.parent / "Opti files"
        shutil.copytree(own / "custom", elsewhere / "custom")
        shutil.rmtree(own / "custom")
        ini.write_text(f"[Upscalers]\nDx12Upscaler=xmxsr\n[Libraries]\nOptiDllPath={elsewhere}\n", encoding="utf-8")
        target, detail = core._d3d12_target(profile)
        self.assertEqual(target["folder"], elsewhere / "custom" / "xmxsr" / "FFX")
        self.assertIn("ShortcutKey", detail)

    def opti_plugin_game(self, *, upscaler="auto", load_asi="auto", with_xess=True, with_ffx=True,
                         plugins_path=None, api_v3=True, flat=False, dll_name="dxgi.dll"):
        """A DirectX 12 game with OptiScaler v10 beside it (Plugin API v3 by default)."""
        top = self.base / "OptiScaler v10 game (test)"
        exe = write_pe(top / "Game.exe")
        own = top if flat else top / core.OPTISCALER_FOLDER
        own.mkdir(parents=True, exist_ok=True)
        markers = b"OptiPluginInit\0Api_RegisterProvider Registering provider\0" if api_v3 else b"OptiScaler 0.9.4\0"
        write_pe(top / dll_name, suffix=markers)
        lines = ["[Upscalers]", f"Dx12Upscaler={upscaler}", "[Plugins]", f"LoadAsiPlugins={load_asi}"]
        if plugins_path is not None:
            lines.append(f"Path={plugins_path}")
        lines += ["[Menu]", "ShortcutKey=auto"]
        (top / core.OPTISCALER_INI).write_text("\n".join(lines) + "\n", encoding="utf-8")
        if with_xess:
            write_pe_exporting(own / core.XESS_NAME, XESS_EXPORTS[:-1], suffix=b"OptiScaler's XeSS")
        if with_ffx:
            write_pe_exporting(own / core.FFX_CUSTOM_NAME, FFX_EXPORTS, suffix=b"OptiScaler's FSR")
        write_pe_exporting(self.root / core.OPTI_PLUGIN, ("OptiPluginInit",), suffix=b"NR OptiScaler plugin v1")
        write_pe_exporting(self.root / core.XESS_PROXY, XESS_EXPORTS, suffix=b"NR's XeSS proxy")
        write_pe_exporting(self.root / core.FFX_PROXY, FFX_EXPORTS, suffix=b"NR's FSR proxy")
        return replace(self.profile, api="d3d12", game_exe=exe), own

    def test_d3d12_installs_optiscaler_v10_plugin_and_remove_cleans_up(self):
        profile, own = self.opti_plugin_game()
        plugins = own / "plugins"
        nr_dir = plugins / core.OPTI_PLUGIN_DIR
        xess_bytes = (own / core.XESS_NAME).read_bytes()
        ffx_bytes = (own / core.FFX_CUSTOM_NAME).read_bytes()
        self.assertFalse(plugins.exists())

        target, detail = core._d3d12_target(profile)
        self.assertEqual(target, {"upscaler": "opti-plugin", "folder": plugins, "name": core.OPTI_PLUGIN,
                                  "original": None, "proxy": core.OPTI_PLUGIN, "custom": None})
        self.assertIn('"NR + XeSS" and "NR + FSR"', detail)
        self.assertIn("no DLL is renamed", detail)
        self.assertNotIn("ShortcutKey", detail)

        checked = core.validate(profile)
        self.assertTrue(checked["ok"], checked)
        self.assertEqual(checked["plan"]["aside"], [])
        self.assertEqual([(w["name"], w["values"]) for w in checked["warnings"]],
                         [("optiscaler_plugin", [str(plugins)])])
        window = (Path(core.__file__).resolve().parent / "windows-wizard.ps1").read_text(encoding="utf-8")
        self.assertEqual(window.count("'Warn.optiscaler_plugin'="), 4)

        # Once the user picks NR + XeSS or NR + FSR in OptiScaler.ini, the reminder disappears and
        # neither name is mistaken for a custom\ folder upscaler.
        ini = profile.game_exe.parent / core.OPTISCALER_INI
        for picked in ("NR + XeSS", "NR + FSR"):
            ini.write_text(f"[Upscalers]\nDx12Upscaler={picked}\n[Plugins]\nLoadAsiPlugins=auto\n", encoding="utf-8")
            self.assertIsNone(core.optiscaler(profile.game_exe)["custom"])
            self.assertEqual(core.validate(profile)["warnings"], [])
        ini.write_text("[Upscalers]\nDx12Upscaler=auto\n[Plugins]\nLoadAsiPlugins=auto\n", encoding="utf-8")

        result = core.install(profile)
        self.assertTrue(result["ok"], result)
        installed = core.installed_path(profile)
        self.assertEqual((plugins / core.OPTI_PLUGIN).read_bytes(), (self.root / core.OPTI_PLUGIN).read_bytes())
        self.assertEqual((own / core.XESS_NAME).read_bytes(), xess_bytes)
        self.assertEqual((own / core.FFX_CUSTOM_NAME).read_bytes(), ffx_bytes)
        self.assertFalse((installed / core.GAME_BACKUP).exists())
        self.assertFalse((profile.game_exe.parent / core.PROXY_NAME).exists())
        settings = (nr_dir / core.XESS_SETTINGS).read_text(encoding="utf-8").splitlines()
        self.assertIn("mode=after", settings)
        self.assertIn("pipe=" + core.layer_environment(profile)["NR_LAYER_SOCKET"], settings)
        self.assertIn("env=" + str(installed / core.ENV_FILE), settings)

        # Installation state detects d3d12 API and notices when dlss-nr.asi is updated in the release.
        state = core.installation_state(self.root, installed)
        self.assertEqual((state["api"], state["current"]), ("d3d12", True))
        write_pe_exporting(self.root / core.OPTI_PLUGIN, ("OptiPluginInit",), suffix=b"NR OptiScaler plugin v2")
        state = core.installation_state(self.root, installed)
        self.assertEqual((state["current"], state["changed"]), (False, [core.OPTI_PLUGIN]))
        self.assertTrue(core.install(profile)["ok"])
        self.assertEqual((plugins / core.OPTI_PLUGIN).read_bytes(), (self.root / core.OPTI_PLUGIN).read_bytes())
        self.assertFalse((installed / ".undo").exists())

        # set_pacing rewrites cache lines in plugins\dlss-nr\nr-xess.txt and updates its recorded hash.
        paced = replace(profile, nr_cache=True, nr_cache_fade=True)
        self.assertTrue(core.set_pacing(paced)["applied"])
        updated_settings = (nr_dir / core.XESS_SETTINGS).read_text(encoding="utf-8").splitlines()
        self.assertIn("cache=2", updated_settings)
        self.assertIn("cache_fade=1", updated_settings)

        # Save report includes plugins\dlss-nr\nr-xess.log.
        (nr_dir / core.XESS_LOG).write_text("OptiScaler's plugin\nNR + FSR is picked\n", encoding="utf-8")
        report = self.base / "opti-plugin-report.json"
        with patch.object(core, "_system_metadata", return_value={}):
            self.assertTrue(core.export_report(profile, report)["ok"])
        carried = core._read_json(report)["nr_xess_log"]
        self.assertEqual(Path(carried["path"]), nr_dir / core.XESS_LOG)
        self.assertIn("NR + FSR is picked", carried["text"])

        # Remove NR removes dlss-nr.asi, nr-xess.txt, runtime leftovers (log + copied DLLs) and empty dlss-nr\.
        for leftover in core.OPTI_PLUGIN_COPIES:
            (nr_dir / leftover).write_bytes(b"copied by nr_opti.c")
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertFalse((plugins / core.OPTI_PLUGIN).exists())
        self.assertFalse(nr_dir.exists())
        self.assertFalse(installed.exists())
        self.assertEqual((own / core.XESS_NAME).read_bytes(), xess_bytes)
        self.assertEqual((own / core.FFX_CUSTOM_NAME).read_bytes(), ffx_bytes)

        # A late commit failure rolls back dlss-nr.asi, nr-xess.txt and empty dlss-nr\.
        with patch.object(core, "save_profile", side_effect=ValueError("fixture commit failure")):
            failed = core.install(profile)
        self.assertFalse(failed["ok"])
        self.assertFalse((plugins / core.OPTI_PLUGIN).exists())
        self.assertFalse(nr_dir.exists())

    def test_d3d12_optiscaler_v10_plugin_checks_and_fallbacks(self):
        # OptiScaler 0.9.x (no plugin SDK): falls back to libxess.dll proxy.
        profile, own = self.opti_plugin_game(api_v3=False, flat=True)
        self.assertFalse(core.optiscaler(profile.game_exe)["plugin_api"])
        target, _ = core._d3d12_target(profile)
        self.assertEqual(target["upscaler"], "xess")

        # Early v10 with OptiPluginInit but no RegisterProvider: still falls back to xess.
        write_pe(profile.game_exe.parent / "dxgi.dll", suffix=b"OptiPluginInit\0v1\0")
        self.assertFalse(core.optiscaler(profile.game_exe)["plugin_api"])
        self.assertEqual(core._d3d12_target(profile)[0]["upscaler"], "xess")

        # Upgrade to API v3 with LoadAsiPlugins=false: refused with clear guidance.
        shutil.rmtree(profile.game_exe.parent)
        profile, own = self.opti_plugin_game(load_asi="false")
        check = self.checks(profile)["xess_library"]
        self.assertFalse(check["ok"])
        self.assertIn("LoadAsiPlugins=false", check["detail"])

        # Missing both upscaler DLLs in OptiScaler's folder: refused.
        ini = profile.game_exe.parent / core.OPTISCALER_INI
        ini.write_text("[Upscalers]\nDx12Upscaler=auto\n[Plugins]\nLoadAsiPlugins=true\n", encoding="utf-8")
        (own / core.XESS_NAME).unlink()
        # With FSR alone, still succeeds and advertises "NR + FSR" alone.
        check = self.checks(profile)["xess_library"]
        self.assertTrue(check["ok"], check)
        self.assertIn('"NR + FSR"', check["detail"])
        self.assertNotIn('"NR + XeSS"', check["detail"])
        (own / core.FFX_CUSTOM_NAME).unlink()
        check = self.checks(profile)["xess_library"]
        self.assertFalse(check["ok"])
        self.assertIn(core.XESS_NAME, check["detail"])
        self.assertIn(core.FFX_CUSTOM_NAME, check["detail"])

        # Restore FSR; missing or 32-bit dlss-nr.asi in release is caught cleanly.
        write_pe_exporting(own / core.FFX_CUSTOM_NAME, FFX_EXPORTS, suffix=b"OptiScaler's FSR")
        write_pe(self.root / core.OPTI_PLUGIN, x64=False)
        self.assertFalse(self.checks(profile)["xess_library"]["ok"])
        (self.root / core.OPTI_PLUGIN).unlink()
        check = self.checks(profile)["xess_library"]
        self.assertFalse(check["ok"])
        self.assertIn(core.OPTI_PLUGIN, check["detail"])
        write_pe_exporting(self.root / core.OPTI_PLUGIN, ("OptiPluginInit",), suffix=b"NR OptiScaler plugin")

        # [Plugins] Path=...: used when it exists, falls back to OptiScaler\plugins when absent.
        custom_plugins = profile.game_exe.parent / "my_plugins"
        ini.write_text("[Upscalers]\nDx12Upscaler=auto\n[Plugins]\nPath=my_plugins\n", encoding="utf-8")
        self.assertEqual(core.optiscaler(profile.game_exe)["plugins_dir"], own / "plugins")
        custom_plugins.mkdir()
        self.assertEqual(core.optiscaler(profile.game_exe)["plugins_dir"], custom_plugins)
        self.assertTrue(core.install(profile)["ok"])
        self.assertTrue((custom_plugins / core.OPTI_PLUGIN).is_file())
        self.assertTrue((custom_plugins / core.OPTI_PLUGIN_DIR / core.XESS_SETTINGS).is_file())

        # Switching Dx12Upscaler to a custom folder upscaler after plugin install is flagged, and
        # removing NR lets the custom upscaler take over.
        custom_dir = own / "custom" / "xmxsr" / "ffx"
        write_pe_exporting(custom_dir / core.FFX_CUSTOM_NAME, FFX_EXPORTS, suffix=b"XMX-SR")
        ini.write_text("[Upscalers]\nDx12Upscaler=xmxsr\n[Plugins]\nPath=my_plugins\n", encoding="utf-8")
        check = self.checks(profile)["xess_library"]
        self.assertFalse(check["ok"])
        self.assertIn("custom upscaler xmxsr", check["detail"])

        # Missing OptiScaler.ini after plugin install is also reported cleanly, and Remove NR still works.
        ini.unlink()
        check = self.checks(profile)["xess_library"]
        self.assertFalse(check["ok"])
        self.assertIn(core.OPTISCALER_INI, check["detail"])
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertFalse((custom_plugins / core.OPTI_PLUGIN).exists())
        # Restore ini with custom upscaler: setup now targets xmxsr via nr_ffx.dll.
        ini.write_text("[Upscalers]\nDx12Upscaler=xmxsr\n[Plugins]\nPath=my_plugins\n", encoding="utf-8")
        target, _ = core._d3d12_target(profile)
        self.assertEqual((target["upscaler"], target["custom"]), ("fsr", "xmxsr"))

    def test_d3d12_in_front_of_the_games_fsr_says_when_optiscaler_takes_a_custom_upscaler(self):
        # NR in front of the game's own FSR 3.1, then OptiScaler set beside it to a custom upscaler,
        # which takes the game's FidelityFX calls: NR would get none.
        profile, folder = self.fsr_game()
        self.assertTrue(core.install(profile)["ok"])
        (folder / core.OPTISCALER_INI).write_text("[Upscalers]\nDx12Upscaler=xmxsr\n", encoding="utf-8")
        write_pe_exporting(folder / core.OPTISCALER_FOLDER / "custom" / "xmxsr" / "ffx" / core.FFX_CUSTOM_NAME,
                           FFX_EXPORTS, suffix=b"XMX-SR")
        detail = self.checks(profile)["xess_library"]
        self.assertFalse(detail["ok"])
        self.assertIn("NR is in front of the game's FSR 3.1", detail["detail"])
        self.assertIn("Install NR again to run NR after it", detail["detail"])
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertEqual(core._d3d12_target(profile)[0]["custom"], "xmxsr")

    def test_pacing_in_the_profile_the_environment_and_an_installed_game(self):
        # Asynchronous mode and every Nth frame: kept in the profile, set for the layer either
        # way, and written into an installed game's ENV_FILE without its other lines moving. They
        # act with the GPU path off, which is on unless turned off.
        self.profile = replace(self.profile, gpu_image_path=False)
        self.assertEqual((self.profile.nr_async, self.profile.nr_every), (False, 1))
        env = core.layer_environment(self.profile)
        self.assertEqual((env["NR_LAYER_LIVE"], env["NR_LAYER_ASYNC"]), ("1", "0"))
        paced = replace(self.profile, nr_async=True, nr_every=2)
        env = core.runtime_env(paced)
        self.assertEqual((env["NR_LAYER_LIVE"], env["NR_LAYER_ASYNC"]), ("2", "1"))
        self.assertEqual(core.Profile.from_dict(paced.to_dict()), paced)
        earlier = self.profile.to_dict()
        del earlier["nr_async"], earlier["nr_every"]
        self.assertEqual(core.Profile.from_dict(earlier), self.profile)
        for bad in ({"nr_async": "yes"}, {"nr_every": 0}, {"nr_every": core.MAX_EVERY + 1},
                    {"nr_every": True}, {"nr_every": 1.5}, {"nr_every": "2"}):
            with self.assertRaises(ValueError, msg=bad):
                core.Profile.from_dict({**self.profile.to_dict(), **bad})

        # Not installed: kept in the profile, and nothing else written.
        result = core.set_pacing(paced)
        self.assertEqual((result["ok"], result["applied"]), (True, False))
        self.assertEqual(core.load_profile(self.root), paced)
        self.assertFalse(core.installed_path(paced).exists())

        def written():
            lines = env_file.read_text(encoding="utf-8").splitlines()
            return lines, dict(line.split("=", 1) for line in lines
                               if "=" in line and not line.startswith("#"))

        self.assertTrue(core.install(self.profile)["ok"])
        env_file = core.installed_path(self.profile) / core.ENV_FILE
        before, values = written()
        self.assertEqual((values["NR_LAYER_LIVE"], values["NR_LAYER_ASYNC"]), ("1", "0"))
        # The window writes BOTH now - the profile and the game's env file. It used to write the
        # profile alone, on the reasoning that two writers for one file need ordering and none
        # existed; what that cost was a window that said "takes effect at the next start" while
        # never writing the file the layer reads. The panel keeps the profile in step
        # (`write_profile_pacing`), so the window's write cannot silently revert the panel's.
        result = core.set_pacing(replace(paced, python=self.base / "unchecked" / "python.exe"))
        self.assertEqual((result["ok"], result["applied"]), (True, True))
        after, values = written()
        # The pacing lines are what changed, and everything else is byte-identical: NR_GAME_EXE,
        # NR_LAUNCH_STATE and the rest are the installation, not this function's to rewrite.
        self.assertNotEqual(after, before, "the window wrote nothing - the game keeps the old values")
        kept = [line for line in before if line.split("=", 1)[0].strip() not in core.PACING]
        self.assertEqual([line for line in after if line.split("=", 1)[0].strip() not in core.PACING],
                         kept, "a line the window does not own was rewritten")
        # And the file now agrees with the profile it was written from.
        self.assertEqual((values["NR_LAYER_LIVE"], values["NR_LAYER_ASYNC"]), ("2", "1"))
        self.assertEqual(values["NR_PYTHON"], str(self.python))
        # The profile it did write is the one a later reader sees.
        self.assertEqual(core.load_profile(self.root).nr_every, core.Profile.from_dict(
            {**paced.to_dict(), "python": str(self.base / "unchecked" / "python.exe")}).nr_every)
        self.assertFalse(env_file.with_name(core.ENV_FILE + ".new").exists())
        # Another release's installation: the profile is kept, and its file is left alone.
        other = replace(self.profile, root=self.base / "another release", nr_every=3)
        (self.base / "another release" / "work").mkdir(parents=True)
        result = core.set_pacing(other)
        self.assertEqual((result["ok"], result["applied"]), (True, False))
        self.assertEqual(written()[0], after)
        self.assertTrue(core.uninstall(self.profile)["ok"])

    def test_gpu_image_profile_is_on_by_default_and_updates_installed_environment(self):
        # On unless turned off since 0.0.2, in a profile from before the option too.
        self.assertTrue(self.profile.gpu_image_path)
        old = self.profile.to_dict()
        del old["gpu_image_path"]
        self.assertEqual(core.Profile.from_dict(old), self.profile)
        for value in ("true", 1, None, []):
            with self.assertRaises(ValueError):
                core.Profile.from_dict({**old, "gpu_image_path": value})
        plain = replace(self.profile, gpu_image_path=False)
        for flag in ("NR_GPU_IMAGE", "NR_GPU_TRANSPORT", "NR_GPU_ONLY"):
            self.assertEqual(core.runtime_env(plain)[flag], "0")
        with patch.dict(os.environ, {"NR_GPU_ONLY": "1"}):
            self.assertEqual(core.runtime_env(plain)["NR_GPU_ONLY"], "0")
        enabled = replace(self.profile, gpu_image_path=True, nr_async=True, nr_every=3)
        self.assertEqual(core.Profile.from_dict(enabled.to_dict()), enabled)
        self.assertTrue(core.install(plain)["ok"])
        path = core.installed_path(self.profile) / core.ENV_FILE
        before = path.read_text(encoding="utf-8").splitlines()
        # The profile carries the choice and the window writes the game's file too, so the file the
        # layer reads at its next start is the one this profile describes.
        result = core.set_pacing(enabled)
        self.assertTrue(result["applied"])
        self.assertEqual(core.load_profile(self.root), enabled)
        environment = core.layer_environment(enabled)
        # Never strict: where the GPU path stands aside, NR takes its usual path (issue #17).
        self.assertEqual((environment["NR_GPU_IMAGE"], environment["NR_GPU_TRANSPORT"],
                          environment["NR_GPU_ONLY"]), ("1", "1", "0"))
        # The GPU path takes every frame in step or stands aside: the asynchronous mode and
        # every Nth frame asked for wait in the profile until it is off.
        self.assertEqual((environment["NR_LAYER_ASYNC"], environment["NR_LAYER_LIVE"]), ("0", "1"))
        # And the installed file carries those values now, with the installation's own lines
        # untouched - NR_GAME_EXE and friends are not this function's to rewrite.
        after = path.read_text(encoding="utf-8").splitlines()
        self.assertNotEqual(after, before, "the GPU path was never given to the game")
        self.assertEqual([line for line in after if line.split("=", 1)[0].strip() not in core.PACING],
                         [line for line in before if line.split("=", 1)[0].strip() not in core.PACING],
                         "a line the window does not own was rewritten")
        file_values = dict(line.split("=", 1) for line in after if "=" in line)
        self.assertEqual((file_values["NR_GPU_IMAGE"], file_values["NR_LAYER_ASYNC"],
                          file_values["NR_LAYER_LIVE"]), ("1", "0", "1"))
        # With the path off the profile keeps what was asked for, and the file follows.
        core.set_pacing(replace(enabled, gpu_image_path=False))
        off = core.layer_environment(core.load_profile(self.root))
        self.assertEqual((off["NR_LAYER_ASYNC"], off["NR_LAYER_LIVE"], off["NR_GPU_IMAGE"]),
                         ("1", "3", "0"))
        off_values = dict(line.split("=", 1) for line in
                          path.read_text(encoding="utf-8").splitlines() if "=" in line)
        self.assertEqual((off_values["NR_GPU_IMAGE"], off_values["NR_LAYER_ASYNC"],
                          off_values["NR_LAYER_LIVE"]), ("0", "1", "3"))
        self.assertNotIn("NR_LAYER_TIMING", core.runtime_env(enabled))
        self.assertNotIn("NR_LAYER_TIMING_LOG", core.runtime_env(enabled))

    def test_the_change_metric_is_off_unless_the_checkbox_asks_for_it(self):
        # Off by default, and a profile from before the checkbox measured nothing either.
        self.assertFalse(self.profile.change_metric)
        old = self.profile.to_dict()
        del old["change_metric"]
        self.assertEqual(core.Profile.from_dict(old), self.profile)
        for value in ("1", 1, None, ["yes"]):
            with self.assertRaises(ValueError, msg=value):
                core.Profile.from_dict({**old, "change_metric": value})
        # Said either way, so a value the game inherits cannot turn it on.
        with patch.dict(os.environ, {"NR_CHANGE_METRIC": "1"}):
            self.assertEqual(core.runtime_env(self.profile)["NR_CHANGE_METRIC"], "0")
        measured = replace(self.profile, change_metric=True)
        self.assertEqual(core.Profile.from_dict(measured.to_dict()), measured)
        self.assertEqual(core.layer_environment(measured)["NR_CHANGE_METRIC"], "1")
        # The checkbox reaches an installed game's file, as the pacing does, and back.
        self.assertTrue(core.install(self.profile)["ok"])
        path = core.installed_path(self.profile) / core.ENV_FILE

        def values():
            return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines()
                        if "=" in line and not line.startswith("#"))

        self.assertEqual(values()["NR_CHANGE_METRIC"], "0")
        others = {k: v for k, v in values().items() if k != "NR_CHANGE_METRIC"}
        self.assertTrue(core.set_pacing(measured)["applied"])
        self.assertTrue(core.load_profile(self.root).change_metric)
        self.assertEqual(values()["NR_CHANGE_METRIC"], "1")
        self.assertEqual({k: v for k, v in values().items() if k != "NR_CHANGE_METRIC"}, others)
        core.set_pacing(self.profile)
        self.assertEqual(values()["NR_CHANGE_METRIC"], "0")
        self.assertTrue(core.uninstall(self.profile)["ok"])

    def test_compute_backend_defaults_to_vulkan_and_writes_opencl_modes(self):
        # Defaults to Vulkan; older profiles without compute_backend or with legacy opencl_xe2 /
        # deprecated prefer_tiled still load cleanly.
        self.assertEqual(self.profile.compute_backend, "vulkan")
        old = self.profile.to_dict()
        del old["compute_backend"]
        self.assertEqual(core.Profile.from_dict(old), self.profile)
        self.assertEqual(core.Profile.from_dict({**old, "prefer_tiled": True}), self.profile)
        self.assertEqual(core.Profile.from_dict({**old, "opencl_xe2": True}).compute_backend, "opencl")
        for value in ("metal", 1, None, ["opencl"]):
            with self.assertRaises(ValueError, msg=value):
                core.Profile.from_dict({**old, "compute_backend": value})
        for value in ("1", 1, None, ["yes"]):
            with self.assertRaises(ValueError, msg=value):
                core.Profile.from_dict({**old, "opencl_xe2": value})
        # Explicit 0 overrides inherited XMX_OPENCL and XMX_PREFER_TILED.
        with patch.dict(os.environ, {"XMX_OPENCL": "fast", "XMX_PREFER_TILED": "1"}):
            env = core.runtime_env(self.profile)
            self.assertEqual(env["XMX_OPENCL"], "0")
            self.assertEqual(env["XMX_PREFER_TILED"], "0")
        ocl = replace(self.profile, compute_backend="opencl")
        ocl_fast = replace(self.profile, compute_backend="opencl-fast")
        self.assertEqual(core.Profile.from_dict(ocl.to_dict()), ocl)
        self.assertEqual(core.Profile.from_dict(ocl_fast.to_dict()), ocl_fast)
        self.assertEqual(core.layer_environment(ocl)["XMX_OPENCL"], "1")
        self.assertEqual(core.layer_environment(ocl_fast)["XMX_OPENCL"], "fast")
        # Both OpenCL modes reach an installed game's nr-env.txt via set_pacing, and revert cleanly.
        self.assertTrue(core.install(self.profile)["ok"])
        path = core.installed_path(self.profile) / core.ENV_FILE

        def values():
            return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines()
                        if "=" in line and not line.startswith("#"))

        self.assertEqual(values()["XMX_OPENCL"], "0")
        self.assertEqual(values()["XMX_PREFER_TILED"], "0")
        others = {k: v for k, v in values().items() if k != "XMX_OPENCL"}
        self.assertTrue(core.set_pacing(ocl)["applied"])
        self.assertEqual(core.load_profile(self.root).compute_backend, "opencl")
        self.assertEqual(values()["XMX_OPENCL"], "1")
        self.assertEqual({k: v for k, v in values().items() if k != "XMX_OPENCL"}, others)
        self.assertTrue(core.set_pacing(ocl_fast)["applied"])
        self.assertEqual(core.load_profile(self.root).compute_backend, "opencl-fast")
        self.assertEqual(values()["XMX_OPENCL"], "fast")
        self.assertEqual({k: v for k, v in values().items() if k != "XMX_OPENCL"}, others)
        core.set_pacing(self.profile)
        self.assertEqual(values()["XMX_OPENCL"], "0")
        self.assertTrue(core.uninstall(self.profile)["ok"])

    def preset_b_weights(self):
        return self.root / core.PRESETS["B"][0]

    def test_the_network_preset_in_the_profile_the_environment_and_an_installed_game(self):
        # A profile from before the presets runs A, the only network there was.
        self.assertEqual(self.profile.preset, "A")
        old = self.profile.to_dict()
        del old["preset"]
        self.assertEqual(core.Profile.from_dict(old), self.profile)
        for value in ("C", "a", 1, None, ["B"]):
            with self.assertRaises(ValueError, msg=value):
                core.Profile.from_dict({**old, "preset": value})
        self.assertEqual(core.runtime_env(self.profile)["NR_PRESET"], "A")
        with patch.dict(os.environ, {"NR_PRESET": "B"}):
            self.assertEqual(core.runtime_env(self.profile)["NR_PRESET"], "A")
        chosen = replace(self.profile, preset="B")
        self.assertEqual(core.Profile.from_dict(chosen.to_dict()), chosen)
        self.assertEqual(core.status(self.profile)["presets"], {"A": True, "B": False})
        self.assertTrue(core.install(self.profile)["ok"])
        path = core.installed_path(self.profile) / core.ENV_FILE

        def values():
            return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines()
                        if "=" in line and not line.startswith("#"))

        self.assertEqual(values()["NR_PRESET"], "A")
        # Without B's weights a daemon started for it would end at once, and the game run
        # without NR: refused, and neither the profile nor the game's environment changes.
        before = path.read_bytes()
        result = core.set_pacing(chosen)
        self.assertFalse(result["ok"])
        self.assertIn("310.9.16.0", result["error"])
        self.assertEqual(result["presets"], {"A": True, "B": False})
        self.assertEqual(core.load_profile(self.root).preset, "A")
        self.assertEqual(path.read_bytes(), before)
        write_weights(self.preset_b_weights(), count=core.PRESETS["B"][1])
        self.assertEqual(core.status(self.profile)["presets"], {"A": True, "B": True})
        result = core.set_pacing(chosen)
        self.assertEqual((result["ok"], result["applied"]), (True, True))
        self.assertEqual(core.load_profile(self.root).preset, "B")
        # The profile carries the network AND the window writes the game's file, so a game started
        # from this profile is given B - which is the whole point of choosing it here.
        self.assertEqual(core.layer_environment(core.load_profile(self.root))["NR_PRESET"], "B")
        self.assertEqual(values()["NR_PRESET"], "B")
        # And back: the window's own control reaches the game as well.
        core.set_pacing(self.profile)
        self.assertEqual(core.layer_environment(core.load_profile(self.root))["NR_PRESET"], "A")
        self.assertEqual(values()["NR_PRESET"], "A")
        self.assertTrue(core.uninstall(self.profile)["ok"])

    def test_a_profile_without_the_panels_keys_gets_the_panels_own_defaults(self):
        """The window and the panel must agree about a profile that predates both keys.

        `load_settings` in the panel reads a missing `menu_counter` as "the panel alone", 0,
        because a counter nobody asked for must not appear over a game. The window read the
        same absence as 1 - `Profile.from_dict`'s default and `CounterCheck IsChecked="True"`
        in its XAML - so a fresh install said "top left" over a panel that was drawing nothing,
        and the first click on either new checkbox wrote that 1 into `nr_settings.json`.
        `menu_graphs` is the other way round on purpose: the panel draws the graphs unless told
        not to, so absent means 1 on both sides.
        """
        old = self.profile.to_dict()
        del old["menu_counter"]
        del old["menu_graphs"]
        got = core.Profile.from_dict(old)
        self.assertEqual(got.menu_counter, 0, "an absent counter key must mean the panel alone")
        self.assertEqual(got.menu_graphs, 1, "an absent graphs key must mean the corner draws them")
        # And a file that says 0 round-trips as 0 rather than being read as absent.
        self.assertEqual(core.Profile.from_dict({**old, "menu_counter": 0}).menu_counter, 0)
        self.assertEqual(core.Profile.from_dict({**old, "menu_counter": 4}).menu_counter, 4)
        for bad in (5, -1, "2", 1.0, True, None):
            with self.assertRaises(ValueError, msg=bad):
                core.Profile.from_dict({**old, "menu_counter": bad})

    def test_the_window_does_not_write_a_stale_pacing_over_the_panel(self):
        """The ordering that made this window stop writing nr-env.txt in the first place.

        The window's pacing controls hold the values the profile had when it opened:
        `Apply-Profile` runs after discover/dependencies/install and never on the `status` poll, so
        nothing refreshes them while the window sits there. The in-game panel writes both
        `nr-env.txt` and `windows-profile.json` while that window is open. So the sequence

            window opens (async off, every 1)
            panel changes it (async on, every 3) - both files move
            user touches anything pacing-related in the window

        would, without care, put the window's stale values back over the panel's. That is the
        regression stage 3 reintroduced by making this function write the file again.

        The window resolves it in `windows-wizard.ps1` by comparing each control against
        `$script:LastProfile` - the profile the controls were last filled from - and taking the
        file's value for the fields the user did NOT move. The comparison is reproduced here
        because the decision is what has to be right; the PowerShell around it is one property
        read.
        """
        # The pacing in question acts with the GPU path off, which is on unless turned off.
        self.profile = replace(self.profile, gpu_image_path=False)
        self.assertTrue(core.install(self.profile)["ok"])
        path = core.installed_path(self.profile) / core.ENV_FILE

        def values():
            return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines()
                        if "=" in line and not line.startswith("#"))

        # The window opened and filled its controls from this profile: async off, every 1.
        window_opened_from = core.load_profile(self.root)
        self.assertEqual((window_opened_from.nr_async, window_opened_from.nr_every), (False, 1))

        # The panel moves it, and keeps the profile in step - which is what makes this safe.
        moved = replace(window_opened_from, nr_async=True, nr_every=3)
        self.assertTrue(core.set_pacing(moved)["applied"])
        self.assertEqual((values()["NR_LAYER_ASYNC"], values()["NR_LAYER_LIVE"]), ("1", "3"))

        # Now the user touches something in the window that sends a pacing request. The controls
        # still show the values the window opened with; LastProfile is the same profile, so every
        # pacing field compares equal and each takes the FILE's value.
        on_disk = core.load_profile(self.root)
        stale = window_opened_from
        resolved = {}
        for key in ("nr_async", "nr_every", "gpu_image_path", "preset"):
            shown = getattr(stale, key)          # what the control shows
            was = getattr(window_opened_from, key)   # what it was filled from
            resolved[key] = getattr(on_disk, key) if shown == was else shown
        self.assertEqual(resolved["nr_async"], True, "the panel's async was overwritten by the window")
        self.assertEqual(resolved["nr_every"], 3, "the panel's cadence was overwritten by the window")

        # And a field the user DID move keeps the user's choice: that is what the control is for.
        shown = 2                                     # the user dragged the cadence to 2
        resolved_every = getattr(on_disk, "nr_every") if shown == getattr(stale, "nr_every") else shown
        self.assertEqual(resolved_every, 2, "the user's own change was discarded")

        # The file the layer reads, after the window writes the resolved values, still says what
        # the panel said - because the window resolved to the file's values.
        self.assertTrue(core.set_pacing(replace(on_disk, **resolved))["applied"])
        self.assertEqual((values()["NR_LAYER_ASYNC"], values()["NR_LAYER_LIVE"]), ("1", "3"))
        self.assertTrue(core.uninstall(self.profile)["ok"])

        # ---- and the window actually implements that decision ----
        #
        # The block above reproduces the DECISION, so on its own it would still pass if the
        # PowerShell stopped making it. The behavioural proof lives in the window's own self-test
        # (`Merge-PacingFromProfile` is called there with an untouched control, a moved one, and
        # no profile at all), because a PowerShell function cannot be driven from here. What is
        # checked here is only that the window still routes pacing through that function - the
        # text of the function itself is the self-test's to verify, not this one's.
        window = Path(core.__file__).parent / "windows-wizard.ps1"
        source = window.read_text(encoding="utf-8")
        self.assertIn("function Merge-PacingFromProfile", source,
                      "the window no longer has the pacing merge it needs")
        self.assertIn("Merge-PacingFromProfile $requestValues $script:LastProfile $fresh", source,
                      "pacing requests no longer go through the merge")

    def test_preset_b_is_checked_for_its_weights_or_a_dll_that_carries_them(self):
        chosen = replace(self.profile, preset="B")
        check = self.checks(chosen)["preset"]
        self.assertFalse(check["ok"])
        self.assertIn("needs nvngx_dlssnr.dll 310.9.16.0 or later", check["detail"])
        dll = write_pe(self.base / "owned DLL (fixture)" / "nvngx_dlssnr.dll")
        for version, ok in (("310.8.0.0", False), ("310.9.16.0", True), ("310.10.0.0", True), (None, False)):
            with patch.object(core, "_file_version", return_value=version):
                check = self.checks(replace(chosen, dll=dll))["preset"]
            self.assertEqual(check["ok"], ok, version)
            self.assertIn("Install extracts preset B" if ok else f"this one is {version or 'of unknown'}",
                          check["detail"])
        write_weights(self.preset_b_weights(), count=core.PRESETS["B"][1])
        self.assertTrue(self.checks(chosen)["preset"]["ok"])
        # A count of A's is not B's.
        write_weights(self.preset_b_weights())
        self.assertFalse(self.checks(chosen)["preset"]["ok"])
        self.assertTrue(self.checks(self.profile)["preset"]["ok"])

    def unpacking(self, calls, succeed=True):
        def run(command, timeout=10, env=None, emit=None, cwd=None):
            command = [str(part) for part in command]
            calls.append(command)
            if succeed:
                write_weights(command[-1], count=core.PRESETS["B"][1])
            return {"command": command, "returncode": 0 if succeed else 1, "stdout": "", "stderr": "",
                    "output": "unpacked" if succeed else "no decoder", "timed_out": False}
        return run

    def test_the_installation_that_brings_b_with_a_runs_it(self):
        # get_weights.py takes every network a 310.9.16 DLL carries, B beside A, so B is there
        # before unpack_preset.py is needed: the installation still brought it, and runs it.
        dll = write_pe(self.base / "owned DLL (fixture)" / "nvngx_dlssnr.dll")
        self.weights.unlink()
        calls = []

        def extract(command, timeout=10, env=None, emit=None, cwd=None):
            calls.append([str(part) for part in command])
            write_weights(self.weights)
            write_weights(self.preset_b_weights(), count=core.PRESETS["B"][1])
            return {"command": command, "returncode": 0, "stdout": "", "stderr": "", "output": "both",
                    "timed_out": False}
        with patch.object(core, "_file_version", return_value="310.9.16.0"), \
                patch.object(core, "_run", side_effect=extract):
            result = core.install(replace(self.profile, dll=dll))
        self.assertTrue(result["ok"], result)
        self.assertEqual(len(calls), 1)
        # In UTF-8, as _run reads it, though -I keeps PYTHONUTF8 out.
        self.assertEqual(calls[0][:4], [str(self.python), "-I", "-X", "utf8"])
        self.assertIn("get_weights.py", calls[0][4])
        self.assertEqual(result["profile"]["preset"], "B")
        self.assertIn("NR_PRESET=B", (core.installed_path(self.profile) / core.ENV_FILE).read_text(encoding="utf-8"))
        self.assertTrue(core.uninstall(self.profile)["ok"])

    def test_install_takes_preset_b_out_of_a_dll_that_carries_it_beside_a(self):
        dll = write_pe(self.base / "owned DLL (fixture)" / "nvngx_dlssnr.dll")
        profile = replace(self.profile, dll=dll)
        weights = self.weights.read_bytes()
        calls = []
        with patch.object(core, "_file_version", return_value="310.8.0.0"), \
                patch.object(core, "_run", side_effect=self.unpacking(calls)):
            self.assertTrue(core.install(profile)["ok"])
        self.assertEqual(calls, [])
        self.assertFalse(self.preset_b_weights().exists())
        with patch.object(core, "_file_version", return_value="310.9.16.0"), \
                patch.object(core, "_run", side_effect=self.unpacking(calls)):
            result = core.install(profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual(result["presets"], {"A": True, "B": True})
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][:6], [str(self.python), "-I", "-X", "utf8",
                                        str(self.root / "scripts/unpack_preset.py"), str(dll)])
        # Written under a new name, then moved to the weights' own: nothing left beside them.
        self.assertEqual(Path(calls[0][6]).parent, self.preset_b_weights().parent)
        self.assertNotEqual(Path(calls[0][6]), self.preset_b_weights())
        self.assertEqual(sorted(path.name for path in self.preset_b_weights().parent.iterdir()),
                         sorted([self.weights.name, self.preset_b_weights().name]))
        self.assertEqual(self.weights.read_bytes(), weights)
        self.assertIn("unpacked", (self.root / core.WEIGHTS_LOG).read_text(encoding="utf-8"))
        # The installation that takes B out runs it, the faster network: the window could not
        # offer it before, so the A it asked for was no one's choice.
        self.assertEqual(result["profile"]["preset"], "B")
        self.assertEqual(core.load_profile(self.root).preset, "B")
        self.assertIn("NR_PRESET=B", (core.installed_path(profile) / core.ENV_FILE).read_text(encoding="utf-8"))
        # Once there, not again; and A chosen after that stays A.
        with patch.object(core, "_file_version", return_value="310.9.16.0"), \
                patch.object(core, "_run", side_effect=self.unpacking(calls)):
            self.assertEqual(core.install(profile)["profile"]["preset"], "A")
        self.assertEqual(len(calls), 1)
        self.assertTrue(core.uninstall(profile)["ok"])

    def test_preset_bs_failed_extraction_stops_only_an_installation_that_runs_it(self):
        dll = write_pe(self.base / "owned DLL (fixture)" / "nvngx_dlssnr.dll")
        calls = []
        with patch.object(core, "_file_version", return_value="310.9.16.0"), \
                patch.object(core, "_run", side_effect=self.unpacking(calls, succeed=False)):
            result = core.install(replace(self.profile, dll=dll, preset="B"))
            self.assertFalse(result["ok"])
            self.assertIn("Preset B's extraction failed, from nvngx_dlssnr.dll version 310.9.16.0", result["error"])
            self.assertFalse(core.installed_path(self.profile).exists())
            self.assertEqual(sorted(path.name for path in self.game.parent.iterdir()), [self.game.name])
            # With A, NR is installed, and the window says B is not there.
            result = core.install(replace(self.profile, dll=dll))
        self.assertTrue(result["ok"], result)
        self.assertEqual([warning["name"] for warning in result["warnings"]], ["preset_b_extraction"])
        self.assertEqual(result["warnings"][0]["values"], ["310.9.16.0"])
        self.assertEqual(result["presets"], {"A": True, "B": False})
        self.assertFalse(list(self.preset_b_weights().parent.glob("*.new")))
        self.assertEqual((self.root / core.WEIGHTS_LOG).read_text(encoding="utf-8"), "no decoder")
        self.assertTrue(core.uninstall(self.profile)["ok"])

    def test_remove_takes_dxvks_first_log_from_the_folders_the_game_started_in(self):
        # DXVK opens its first log before it loads the proxy, so in the folder the game was
        # started in: Steam starts Mortal Kombat 11 in its root, above the executable.
        profile = replace(self.profile, api="dxvk")
        game = self.game.parent
        started = self.base / "started (here)"
        started.mkdir()
        old = started / f"{self.game.stem}_d3d9.log"
        old.write_text("a log from before NR")
        own = game / f"{self.game.stem}_d3d11.log"
        own.write_text("beside the game before NR")
        self.assertTrue(core.install(profile)["ok"])
        installed = core.installed_path(profile)
        since = json.loads((installed / core.GAME_FILES).read_text(encoding="utf-8"))["installed_time"]
        os.utime(old, (since - 60, since - 60))
        (started / f"{self.game.stem}_dxgi.log").write_text("NR's DXVK, before DXVK_LOG_PATH")
        (started / "notes.txt").write_text("not DXVK's")
        own.write_text("beside the game before NR, written again")
        (installed / core.START_FOLDERS).write_text("\n".join(
            [str(started), str(started), str(game), str(self.base / "gone"), "relative", ""]),
            encoding="utf-8")
        removed = core.uninstall(profile)
        self.assertTrue(removed["ok"], removed)
        self.assertEqual(sorted(path.name for path in started.iterdir()), sorted([old.name, "notes.txt"]))
        self.assertEqual(sorted(path.name for path in game.iterdir()), sorted([own.name, self.game.name]))

    def test_a_games_own_vulkan_loader_is_set_aside_and_used(self):
        game = self.game.parent
        (game / core.PROXY_NAME).write_bytes(b"the game's own Vulkan loader")
        self.assertIn(core.PROXY_NAME, self.checks()["game_files"]["detail"])
        self.assertTrue(core.install(self.profile)["ok"])
        installed = core.installed_path(self.profile)
        aside = installed / core.GAME_BACKUP / core.PROXY_NAME
        self.assertEqual(aside.read_bytes(), b"the game's own Vulkan loader")
        self.assertIn("NR_REAL_VULKAN=" + str(aside),
                      (installed / core.ENV_FILE).read_text(encoding="utf-8").splitlines())
        self.assertTrue(core.uninstall(self.profile)["ok"])
        self.assertEqual((game / core.PROXY_NAME).read_bytes(), b"the game's own Vulkan loader")

    def test_the_proxy_must_match_the_games_architecture(self):
        self.assertTrue(self.checks()["runtime_architecture"]["ok"])
        write_pe(self.root / "nr_vulkan_proxy.dll", x64=False)
        self.assertFalse(self.checks()["runtime_architecture"]["ok"])

    def test_changing_the_api_after_dxvk_needs_remove_first(self):
        dxvk = replace(self.profile, api="dxvk")
        self.assertTrue(core.install(dxvk)["ok"])
        self.assertFalse(self.checks(self.profile)["game_files"]["ok"])
        self.assertFalse(core.install(self.profile)["ok"])
        self.assertTrue(core.uninstall(dxvk)["ok"])
        self.assertTrue(core.install(self.profile)["ok"])
        self.assertFalse((self.game.parent / "dxgi.dll").exists())

    def test_remove_leaves_files_changed_since_and_keeps_the_originals(self):
        profile = replace(self.profile, api="dxvk")
        (self.game.parent / "d3d11.dll").write_bytes(b"the game's d3d11")
        self.assertTrue(core.install(profile)["ok"])
        (self.game.parent / "d3d11.dll").write_bytes(b"a game update")
        result = core.uninstall(profile)
        self.assertFalse(result["ok"])
        self.assertEqual(result["kept"], ["d3d11.dll"])
        self.assertEqual((self.game.parent / "d3d11.dll").read_bytes(), b"a game update")
        self.assertFalse((self.game.parent / "dxgi.dll").exists())
        backup = core.installed_path(profile) / core.GAME_BACKUP / "d3d11.dll"
        self.assertEqual(backup.read_bytes(), b"the game's d3d11")

    def test_remove_waits_for_steams_launch_options_to_be_restored(self):
        profile = replace(self.profile, api="dxvk")
        self.assertTrue(core.install(profile)["ok"])
        steam = self.root / "work/windows-wizard/steam-backup.json"
        core._atomic_json(steam, {"restored": False})  # the same, unchanged profile
        self.assertFalse(core.uninstall(profile)["ok"])
        self.assertTrue((self.game.parent / "dxgi.dll").exists())
        core._atomic_json(steam, {"restored": True})
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertFalse((self.game.parent / "dxgi.dll").exists())

    def test_remove_nr_returns_steams_launch_options_first(self):
        import windows_launch as launch
        import windows_wizard as bridge
        with patch.object(launch, "restore_steam", return_value={"ok": False, "error": "A Steam game is running"}), \
                patch.object(core, "uninstall") as uninstall:
            result = bridge.remove_nr(self.profile, None)
        self.assertEqual(result["error"], "A Steam game is running")
        uninstall.assert_not_called()
        with patch.object(launch, "restore_steam", return_value={"ok": True, "changed": True}) as restore, \
                patch.object(core, "uninstall", return_value={"ok": True, "removed": True}) as uninstall:
            result = bridge.remove_nr(self.profile, None)
        self.assertTrue(result["ok"])
        self.assertTrue(result["steam_restored"])
        self.assertEqual(restore.call_args.args[0], self.profile)
        uninstall.assert_called_once()
        with patch.object(launch, "restore_steam", return_value={"ok": True, "already_restored": True, "changed": False}), \
                patch.object(core, "uninstall", return_value={"ok": True, "removed": True}):
            self.assertNotIn("steam_restored", bridge.remove_nr(self.profile, None))

    def test_the_window_chooses_which_network_the_speed_test_measures(self):
        # The combo beside the button sends `preset` in the request; the bridge passes it on and
        # leaves it out when absent, so an older window still measures the profile's network.
        import windows_wizard as bridge
        request = self.base / "speed-request.json"
        output = self.base / "speed-result.json"

        def run(values):
            request.write_text(json.dumps(values), encoding="utf-8")
            argv = ["windows_wizard.py", "speedtest", "--root", str(self.root),
                    "--input", str(request), "--output", str(output)]
            with patch.object(sys, "argv", argv):
                bridge.main()
            return core._read_json(output)

        # The words the window sends: a profile and the network to measure.
        values = {**self.profile.to_dict(), "root": str(self.root), "preset": "B"}
        with patch.object(core, "speed_test", return_value={"ok": True}) as speed:
            self.assertTrue(run(values)["ok"])
            self.assertEqual(speed.call_args.kwargs["preset"], "B")
            speed.reset_mock()
            self.assertTrue(run({**values, "preset": "a"})["ok"])
            self.assertEqual(speed.call_args.kwargs["preset"], "A")
            speed.reset_mock()
            # No preset at all: the profile's own network, as before the chooser existed.
            without = dict(values)
            without.pop("preset")
            self.assertTrue(run(without)["ok"])
            self.assertIsNone(speed.call_args.kwargs["preset"])
        # A network that does not exist is the backend's refusal, not the window's, and it
        # costs nothing to reach: no script, no weights, no GPU.
        self.assertFalse(run({**values, "preset": "C"})["ok"])
        self.assertIn("Measure which network?", core._read_json(output)["error"])
        # A value that is not a network at all is refused before anything is measured.
        for bad in ("", "   ", 1, ["B"]):
            refused = run({**values, "preset": bad})
            self.assertFalse(refused["ok"], bad)
            self.assertIn("Specify the network", refused["error"], bad)

    def test_enabling_warns_when_the_game_runs_without_nr(self):
        self.own()
        # Started before NR was installed: no launch record names it, the game runs.
        self.processes.return_value = [{"ProcessId": 77, "ExecutablePath": str(self.game)}]
        result = core.set_effect(self.profile, True)
        self.assertTrue(result["ok"])
        self.assertEqual(result.get("warning"), "game_without_nr")
        self.assertNotIn("warning", core.set_effect(self.profile, False))
        # Started through NR, it is not warned about; nor is a game that is not running.
        self.launch_state(pid=77)
        self.assertNotIn("warning", core.set_effect(self.profile, True))
        self.running.side_effect = None
        self.processes.return_value = []
        self.assertNotIn("warning", core.set_effect(self.profile, True))

    def test_status_and_enabling_say_when_the_game_runs_as_administrator(self):
        # Windows' Vulkan loader ignores VK_LAYER_PATH from High integrity up; the proxy
        # records the game's level, and only the game's own, running, is told about.
        self.own()
        self.launch_state(pid=77)
        state = self.root / "work/windows-wizard/launch-state.json"
        record = core._read_json(state)
        record["integrity"] = 0x3000
        core._atomic_json(state, record)
        seen = core.status(self.profile)
        self.assertTrue(seen["game_elevated"])
        self.assertEqual(seen["game_integrity"], 0x3000)
        self.assertIs(seen["uac_enabled"], True)
        enabled = core.set_effect(self.profile, True)
        self.assertTrue(enabled["ok"])
        self.assertEqual(enabled.get("warning"), "game_elevated")
        self.assertIs(enabled["uac_enabled"], True)
        self.assertIn("without administrator rights", enabled["detail"])
        self.uac.return_value = False
        self.assertIs(core.set_effect(self.profile, True)["uac_enabled"], False)
        self.assertIs(core.status(self.profile)["uac_enabled"], False)
        self.assertNotIn("warning", core.set_effect(self.profile, False))
        # At medium, as Windows starts a game by default, nothing is said.
        record["integrity"] = 0x2000
        core._atomic_json(state, record)
        self.assertFalse(core.status(self.profile)["game_elevated"])
        self.assertNotIn("warning", core.set_effect(self.profile, True))
        # Nor by a record from before the proxy wrote the level.
        del record["integrity"]
        core._atomic_json(state, record)
        self.assertIsNone(core.status(self.profile)["game_integrity"])
        self.assertNotIn("warning", core.set_effect(self.profile, True))
        # Nor once the game has gone, nor for another game's record.
        record["integrity"] = 0x3000
        core._atomic_json(state, record)
        self.running.side_effect = None
        self.processes.return_value = []
        self.assertFalse(core.status(self.profile)["game_elevated"])
        self.assertNotIn("warning", core.set_effect(self.profile, True))
        other = replace(self.profile, game_exe=write_pe(self.base / "other (test)" / "other.exe"))
        self.launch_state(pid=78)
        record = dict(core._read_json(state), integrity=0x3000, game_exe=str(other.game_exe))
        core._atomic_json(state, record)
        self.assertFalse(core._elevated_game(self.profile, record))

    def test_check_says_when_this_window_runs_as_administrator(self):
        # So does a game it starts, and with UAC off every program; a warning, not a failure.
        self.integrity.return_value = 0x3000
        checked = core.validate(self.profile)
        self.assertTrue(checked["ok"], checked)
        self.assertEqual([item["name"] for item in checked["warnings"]], ["window_elevated"])
        self.uac.return_value = False
        self.assertEqual([item["name"] for item in core.validate(self.profile)["warnings"]], ["uac_off"])
        # A standard user's programs run at medium with UAC off too: nothing to say.
        self.integrity.return_value = 0x2000
        self.assertEqual(core.validate(self.profile)["warnings"], [])
        self.integrity.return_value = None
        self.assertEqual(core.validate(self.profile)["warnings"], [])

    def test_check_names_the_executable_that_loads_vulkan_when_the_chosen_one_does_not(self):
        # Steam starts DOOM's DOOMx64.exe, which draws with OpenGL and starts DOOMx64vk.exe.
        folder = self.base / "DOOM (test)"
        launcher = write_pe_importing(folder / "DOOMx64.exe", ["OPENGL32.dll", "KERNEL32.dll"])
        write_pe_importing(folder / "DOOMx64vk.exe", ["KERNEL32.dll", "vulkan-1.dll"])
        write_pe_importing(folder / "crashpad.exe", ["KERNEL32.dll"])
        profile = replace(self.profile, game_exe=launcher)
        checked = core.validate(profile)
        self.assertTrue(checked["ok"], checked)
        self.assertEqual([(item["name"], item["values"]) for item in checked["warnings"]],
                         [("vulkan_executable_other", ["DOOMx64.exe", "DOOMx64vk.exe"])])
        self.assertEqual(core.validate(replace(profile, game_exe=folder / "DOOMx64vk.exe"))["warnings"], [])
        # DXVK loads the loader for a DirectX game: not asked.
        self.assertEqual(core.validate(replace(profile, api="dxvk"))["warnings"], [])
        alone = write_pe_importing(self.base / "alone (test)" / "alone.exe", ["KERNEL32.dll"])
        self.assertEqual([(item["name"], item["values"]) for item in
                          core.validate(replace(profile, game_exe=alone))["warnings"]],
                         [("vulkan_executable", ["alone.exe"])])

    def test_remove_refuses_while_the_game_runs_and_without_an_installation(self):
        profile = replace(self.profile, api="dxvk")
        result = core.uninstall(profile)
        self.assertTrue(result["ok"])
        self.assertFalse(result["removed"])
        self.assertTrue(core.install(profile)["ok"])
        self.launch_state()
        self.assertFalse(core.uninstall(profile)["ok"])
        self.assertTrue((self.game.parent / "dxgi.dll").exists())
        self.assertTrue(core.installed_path(profile).exists())

    def test_foreign_existing_installation_is_preserved(self):
        destination = core.installed_path(self.profile)
        destination.mkdir()
        sentinel = destination / "foreign.txt"
        sentinel.write_bytes(b"do not change")
        before = sentinel.read_bytes()
        self.assertFalse(core.install(self.profile)["ok"])
        self.assertEqual(sentinel.read_bytes(), before)
        # By name: MSYS2's Python joins with "/" where iterdir() gives "\\", and the two paths
        # then compare unequal although they are one file.
        self.assertEqual([entry.name for entry in destination.iterdir()], [sentinel.name])
        core._atomic_json(destination / core.OWNER_NAME, {"schema_version": 1, "root": str(self.base / "foreign")})
        self.assertFalse(core.install(self.profile)["ok"])
        self.assertEqual(sentinel.read_bytes(), before)

    def test_successful_install_spaces_parentheses_defaults_and_no_vendor_copy(self):
        trigger = self.root / "work/nr_trigger"
        trigger.touch()
        core._atomic_json(self.root / "work/nr_settings.json", {"render_scale": 0.8, "min_extent": 640, "keep_me": 7})
        result = core.install(self.profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual(result["warnings"], [])
        saved = core.load_profile(self.root)
        self.assertEqual(saved.python, self.python)
        self.assertEqual(saved.game_exe, self.game)
        settings = core._read_json(self.root / "work/nr_settings.json")
        self.assertEqual(settings, {"render_scale": 0.8, "min_extent": 640, "keep_me": 7})
        self.assertFalse(trigger.exists())
        destination = core.installed_path(self.profile)
        manifest = core._read_json(destination / "VkLayer_dlss_nr.json")
        self.assertEqual(manifest["layer"]["library_path"], str(destination / "nr_layer.dll"))
        self.assertEqual(manifest["layer"]["library_arch"], "64")
        self.assertFalse(any(destination.rglob("*.safetensors")))
        self.assertFalse(any(destination.rglob("nvngx_dlssnr.dll")))
        self.assertTrue(self.weights.is_file())

    def test_the_panels_own_shaders_are_installed(self):
        """`menu.spv` and `menu_rgb10a2.spv` come from `src/layer/nr_menu.c`, not `src/gpu`.

        They were left out of an install once: the shader list scanned `src/gpu` alone, so the
        game got a layer whose menu could not load its shader. The layer said so - "no settings
        menu: the menu's shader was not found beside the layer" - and INS did nothing, while the
        release itself carried both files.
        """
        source = self.root / "src/overlay/nr_menu.c"
        source.parent.mkdir(parents=True, exist_ok=True)
        source.write_text('{ VK_FORMAT_R8G8B8A8_UNORM, "menu.spv", 0 },\n'
                          '{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, "menu_rgb10a2.spv", 1 },\n',
                          encoding="utf-8")
        for name in ("menu.spv", "menu_rgb10a2.spv"):
            (self.root / "work" / name).write_bytes(b"SPIR-V fixture")
        self.assertIn("menu.spv", core._shader_names(self.root))
        self.assertIn("menu_rgb10a2.spv", core._shader_names(self.root))
        result = core.install(self.profile)
        self.assertTrue(result["ok"], result)
        installed = core.installed_path(self.profile) / "work"
        for name in ("menu.spv", "menu_rgb10a2.spv"):
            self.assertTrue((installed / name).is_file(), name)

    def test_first_install_sets_candidate_defaults_only_when_missing(self):
        result = core.install(self.profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual(core._read_json(self.root / "work/nr_settings.json"),
                         {"render_scale": 0.4, "min_extent": 320})

    def test_control_schema_and_daemon_defaults_come_from_linux_catalogue(self):
        catalogue = core._runtime_knobs()
        self.assertEqual([knob["name"] for knob in catalogue], [
            "render_scale", "min_extent", "profile", "intensity", "detail_strength",
            "colour_strength", "temporal", "hold", "release", "cut_limit"])
        names = {knob["name"]: knob for knob in catalogue}
        self.assertEqual(names["profile"]["choices"], ["standard", "natural", "cinematic", "hogwarts"])
        # `weights` is gone: the network is `NR_PRESET`, one setting, not a knob with a list of
        # model names. A catalogue that still offered it would be the second selection path back.
        self.assertNotIn("weights", names)
        self.assertEqual((names["min_extent"]["high"], names["min_extent"]["runtime_high"]), (320, 4096))
        self.assertEqual((names["release"]["high"], names["release"]["runtime_high"]), (64, 255))
        daemon_source = (Path(core.__file__).resolve().parents[2] / "src/daemon/nr_daemon.py").read_text(encoding="utf-8")
        tree = ast.parse(daemon_source)
        actual = {}
        for node in ast.walk(tree):
            if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                    and node.func.attr == "add_argument" and node.args
                    and isinstance(node.args[0], ast.Constant)):
                for keyword in node.keywords:
                    if keyword.arg == "default" and isinstance(keyword.value, ast.Constant):
                        actual[str(node.args[0].value).removeprefix("--").replace("-", "_")] = keyword.value.value
        self.assertEqual({knob["name"]: knob["default"] for knob in catalogue},
                         {knob["name"]: actual[knob["name"]] for knob in catalogue})

    def test_every_choice_value_is_labelled_in_all_four_languages(self):
        """A `choice` knob's combobox is filled with `Choice.<knob>.<value>`, falling back to
        `Profile.<value>`.

        `T` throws on a missing key, so a choice value with no label and no fallback takes the
        SETUP WINDOW's settings page down with `Missing translation: Profile.ht` - which is exactly
        what the weights knob would have done, because its values are not profiles. Nothing else
        covers this: the tests drive the backend, and the label lookup lives in the script.
        """
        source = (Path(core.__file__).resolve().parent
                  / "windows-wizard.ps1").read_text(encoding="utf-8")
        catalogue = core._runtime_knobs()
        checked = 0
        for knob in catalogue:
            if knob["kind"] != "choice":
                continue
            for value in knob["choices"]:
                keys = (f"'Choice.{knob['name']}.{value}'", f"'Profile.{value}'")
                if not any(source.count(key) == 4 for key in keys):
                    self.fail(f"{knob['name']}={value} has no label in all four languages "
                              f"(expected one of {keys} four times)")
                checked += 1
        self.assertGreater(checked, 0)
        # And the lookup goes through the helper, not straight at `Profile.` - the line that made
        # the weights values unresolvable.
        self.assertNotIn("T ('Profile.'+", source)

    def test_reading_control_defaults_needs_no_game_profile_or_processes_and_writes_nothing(self):
        with patch.object(core, "_process_snapshot", side_effect=AssertionError("Controls do not inspect games")), \
                patch.object(core, "_running_executable", side_effect=AssertionError("Controls do not inspect games")):
            result = core.get_settings(self.root)
        self.assertTrue(result["ok"])
        self.assertEqual(result["settings"], result["defaults"])
        self.assertEqual(result["explicit_keys"], [])
        self.assertFalse(core.profile_path(self.root).exists())
        self.assertFalse((self.root / "work/nr_settings.json").exists())
        self.assertFalse((self.root / "work/nr_trigger").exists())

    def test_partial_settings_save_merges_latest_values_and_preserves_trigger_and_profile(self):
        core.save_profile(self.profile)
        profile_before = core.profile_path(self.root).read_bytes()
        trigger = self.root / "work/nr_trigger"
        trigger.write_bytes(b"existing effect")
        path = self.root / "work/nr_settings.json"
        core._atomic_json(path, {"render_scale": 0.4, "min_extent": 640, "release": 100,
                                 "other_tool": {"value": "preserve me"}})
        observed = core.get_settings(self.root)
        self.assertEqual(observed["settings"]["min_extent"], 640)
        external = core._read_json(path)
        external["detail_strength"] = 1.7
        external["other_tool"]["value"] = "new external value"
        core._atomic_json(path, external)
        with patch.object(core, "_process_snapshot", side_effect=AssertionError("No game restart")), \
                patch.object(core, "_running_executable", side_effect=AssertionError("No game restart")):
            result = core.save_settings(self.root, {"render_scale": 0.25})
        saved = core._read_json(path)
        self.assertEqual(saved["render_scale"], 0.25)
        self.assertEqual(saved["detail_strength"], 1.7)
        self.assertEqual(saved["min_extent"], 640)
        self.assertEqual(saved["release"], 100)
        self.assertEqual(saved["other_tool"]["value"], "new external value")
        self.assertFalse(result["game_restart_required"])
        self.assertFalse(result["processing_confirmed"])
        self.assertEqual(trigger.read_bytes(), b"existing effect")
        self.assertEqual(core.profile_path(self.root).read_bytes(), profile_before)

    def test_invalid_runtime_settings_leave_saved_bytes_untouched(self):
        path = self.root / "work/nr_settings.json"
        core._atomic_json(path, {"render_scale": 0.4, "unknown": "untouched"})
        before = path.read_bytes()
        invalid = ({"render_scale": 0.049}, {"render_scale": 1.001}, {"render_scale": True},
                   {"intensity": float("nan")}, {"detail_strength": float("inf")},
                   {"colour_strength": -1}, {"temporal": 1.01}, {"hold": False},
                   {"cut_limit": None}, {"release": 256}, {"min_extent": 127},
                   {"min_extent": 4097}, {"profile": "unknown"}, {"master": True})
        for changes in invalid:
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                core.save_settings(self.root, changes)
            self.assertEqual(path.read_bytes(), before)
        self.assertFalse(list(path.parent.glob(".nr-json-*")))

    def test_saved_invalid_settings_are_reported_instead_of_claiming_default_values(self):
        path = self.root / "work/nr_settings.json"
        for values in ([0.4], {"render_scale": float("nan")}, {"hold": True}):
            with self.subTest(values=values):
                core._atomic_json(path, values)
                with self.assertRaises(ValueError):
                    core.get_settings(self.root)

    def test_atomic_settings_failure_leaves_last_readable_document(self):
        path = self.root / "work/nr_settings.json"
        core._atomic_json(path, {"render_scale": 0.4})
        before = path.read_bytes()
        with patch.object(Path, "replace", side_effect=OSError("fixture rename failure")):
            with self.assertRaises(OSError):
                core.save_settings(self.root, {"render_scale": 0.3})
        self.assertEqual(path.read_bytes(), before)
        self.assertFalse(list(path.parent.glob(".nr-json-*")))

    def test_reset_one_and_all_write_defaults_consumed_by_actual_live_settings_parser(self):
        # Execute just the real daemon's Settings class, avoiding its GPU imports.
        daemon_source = (Path(core.__file__).resolve().parents[2] / "src/daemon/nr_daemon.py").read_text(encoding="utf-8")
        tree = ast.parse(daemon_source)
        actual_class = next(node for node in tree.body if isinstance(node, ast.ClassDef) and node.name == "Settings")
        # The ENGINE's profile table, which stands in for `nr_frame.PROFILES`. It keeps `neutral`
        # even though the menu no longer offers it: the daemon validates a settings file against
        # what the engine can run, not against what the UI lists, so a hand-edited file naming
        # `neutral` is still accepted. `nr_knobs.PROFILES` is the list the menu shows.
        namespace = {"os": os, "math": math, "json": json,
                     # The class asks which preset this install runs. A stub is enough here - the
                     # real module is `src/tools/test_nr_weights.py`'s subject, and the network is
                     # `NR_PRESET` alone now rather than a table of model names.
                     "nr_weight_models": SimpleNamespace(
                         PRESETS=("A", "B"),
                         preset_of=lambda value: (str(value or "").strip().upper()
                                                  if str(value or "").strip().upper() in ("A", "B")
                                                  else "A")),
                     "nr_frame": SimpleNamespace(PROFILES={choice: {} for choice in ("standard", "natural", "cinematic", "neutral")})}
        exec(compile(ast.Module(body=[actual_class], type_ignores=[]), "nr_daemon.py", "exec"), namespace)
        path = self.root / "work/nr_settings.json"
        result = core.save_settings(self.root, {"render_scale": 0.25, "intensity": 0.3, "profile": "natural"})
        values = core._read_json(path)
        values["other_tool"] = 7
        core._atomic_json(path, values)
        args = SimpleNamespace(settings=str(path), **result["defaults"])
        live = namespace["Settings"](args)
        live.refresh()
        self.assertEqual((live.render_scale, live.intensity, live.profile), (0.25, 0.3, "natural"))
        result = core.reset_settings(self.root, ["render_scale"])
        live.stamp = None  # Force observation even on a coarse-mtime test filesystem.
        live.refresh()
        self.assertEqual((live.render_scale, live.intensity, live.profile), (1, 0.3, "natural"))
        self.assertEqual(core._read_json(path)["other_tool"], 7)
        result = core.reset_settings(self.root)
        live.stamp = None
        live.refresh()
        self.assertEqual({name: getattr(live, name) for name in live.KNOBS}, result["defaults"])
        self.assertEqual(set(result["explicit_keys"]), set(result["defaults"]))
        self.assertEqual(core._read_json(path)["other_tool"], 7)

    def test_unknown_reset_does_not_change_settings_or_trigger(self):
        path = self.root / "work/nr_settings.json"
        core._atomic_json(path, {"render_scale": 0.4})
        before = path.read_bytes()
        with self.assertRaises(ValueError):
            core.reset_settings(self.root, ["master", "render_scale"])
        self.assertEqual(path.read_bytes(), before)
        self.assertFalse((self.root / "work/nr_trigger").exists())

    def test_non_regular_settings_destination_is_rejected(self):
        path = self.root / "work/nr_settings.json"
        path.mkdir()
        sentinel = path / "foreign.txt"
        sentinel.write_bytes(b"preserve")
        with self.assertRaises(ValueError):
            core.save_settings(self.root, {"render_scale": 0.3})
        self.assertEqual(sentinel.read_bytes(), b"preserve")

    def test_staging_failure_preserves_existing_owned_installation(self):
        destination = self.own()
        sentinel = destination / "old.dll"
        sentinel.write_bytes(b"previous installation")
        with patch.object(core, "_copy_runtime", side_effect=OSError("fixture copy failed")):
            result = core.install(self.profile)
        self.assertFalse(result["ok"])
        self.assertEqual(sentinel.read_bytes(), b"previous installation")
        self.assertFalse(list(self.game.parent.glob(".dlss-nr-stage-*")))

    def test_late_commit_failure_rolls_back_installation_settings_profile_and_trigger(self):
        destination = self.own()
        sentinel = destination / "old.dll"
        sentinel.write_bytes(b"previous installation")
        core.save_profile(self.profile)
        core._atomic_json(self.root / "work/nr_settings.json", {"render_scale": 0.9})
        (self.root / "work/nr_trigger").write_bytes(b"old trigger")
        paths = [core.profile_path(self.root), self.root / "work/nr_settings.json", self.root / "work/nr_trigger"]
        before = {path: path.read_bytes() for path in paths}
        with patch.object(core, "save_profile", side_effect=ValueError("fixture profile failure")):
            result = core.install(self.profile)
        self.assertFalse(result["ok"])
        self.assertEqual(sentinel.read_bytes(), b"previous installation")
        self.assertEqual({path: path.read_bytes() for path in paths}, before)
        self.assertFalse(list(self.game.parent.glob(".dlss-nr-backup-*")))

    def test_extraction_failure_never_writes_game_even_with_success_exit_code(self):
        self.weights.unlink()
        dll = write_pe(self.base / "owned DLL (fixture)" / "nvngx_dlssnr.dll")
        profile = replace(self.profile, dll=dll)
        self.assertIn("version unknown; tested with 310.8.0.0 and 310.9.16.0",
                      self.checks(profile)["local_model_input"]["detail"])
        with patch.object(core, "_run", return_value={"returncode": 0, "timed_out": False,
                         "output": "Done without usable weights"}) as run:
            result = core.install(profile)
        self.assertFalse(result["ok"])
        self.assertIn("version unknown (tested: 310.8.0.0, 310.9.16.0)", result["error"])
        self.assertEqual(run.call_args.args[0][5], dll)
        self.assertFalse(core.installed_path(profile).exists())
        # What the extractor said outlives the window's next action, for Save report.
        self.assertEqual((self.root / core.WEIGHTS_LOG).read_text(encoding="utf-8"), "Done without usable weights")

    def test_missing_packages_only_uses_prepared_local_interpreter_consistently(self):
        local = write_pe(self.root / "work/windows-python/Scripts/python.exe")
        chosen = replace(self.profile, python=local)
        self.native.side_effect = lambda python, **kwargs: python_info() if Path(python) == local else python_info(packages={}, package_errors={"numpy": "missing", "safetensors": "missing"})
        with patch.object(core, "ensure_dependencies", return_value={"ok": True, "profile": chosen.to_dict(), "python": str(local)}) as prepare:
            result = core.install(self.profile)
        self.assertTrue(result["ok"], result)
        prepare.assert_called_once()
        self.assertEqual(core.load_profile(self.root).python, local)
        self.assertEqual(core.runtime_env(core.Profile.from_dict(result["profile"]))["NR_PYTHON"], str(local))

    def test_prepare_python_venv_and_pip_are_local_argv_without_shell(self):
        local = self.root / "work/windows-python/Scripts/python.exe"
        # The chosen Python lacks both packages; the environment made from it has them.
        self.native.side_effect = lambda python, **kwargs: python_info() if Path(python) == local else python_info(packages={}, package_errors={"numpy": "missing", "safetensors": "missing"})
        calls = []
        def run(command, **kwargs):
            calls.append([str(arg) for arg in command])
            if "venv" in command:
                directory = Path(command[-1])
                write_pe(directory / "Scripts/python.exe")
                (directory / "pyvenv.cfg").write_text("home = fixture\n")
            return {"returncode": 0, "timed_out": False, "output": "fixture"}
        with patch.object(core, "_run", side_effect=run):
            result = core.ensure_dependencies(self.profile)
        self.assertTrue(result["ok"], result)
        self.assertEqual(calls[0][:4], [str(self.python), "-I", "-m", "venv"])
        self.assertEqual(calls[1][:4], [str(local), "-I", "-m", "pip"])
        self.assertIn("--only-binary=:all:", calls[1])
        self.assertEqual(result["profile"]["python"], str(local))

    def test_foreign_local_python_directory_is_preserved(self):
        self.native.return_value = python_info(packages={}, package_errors={"numpy": "missing"})
        directory = self.root / "work/windows-python"
        directory.mkdir()
        sentinel = directory / "foreign.txt"
        sentinel.write_bytes(b"preserve")
        with patch.object(core, "_run") as run:
            self.assertFalse(core.ensure_dependencies(self.profile)["ok"])
        run.assert_not_called()
        self.assertEqual(sentinel.read_bytes(), b"preserve")

    def test_prepare_python_leaves_a_python_with_both_packages_as_it_is(self):
        # The release's own Python has both (scripts/fetch_python.py), and no venv module to make
        # an environment from: Prepare Python must not try.
        with patch.object(core, "_run") as run:
            result = core.ensure_dependencies(self.profile)
        self.assertTrue(result["ok"], result)
        run.assert_not_called()
        self.assertEqual(result["profile"]["python"], str(self.python))
        self.assertFalse((self.root / "work/windows-python").exists())

    def test_discovery_puts_the_release_python_first_with_time_for_numpy(self):
        own = write_pe(self.root / "python" / "python.exe")
        environment = {key: value for key, value in os.environ.items() if key != "NR_PYTHON"}
        with patch.dict(os.environ, environment, clear=True), patch.object(core.sys, "executable", str(self.python)), patch.object(core.shutil, "which", return_value=None):
            found = core.discover_python(self.root)
        self.assertEqual(found[0], str(own.resolve()))
        self.assertIn(str(self.python), found)
        self.assertEqual(found.count(str(own.resolve())), 1)
        # Asked once, with _python_info's own timeout, not the two seconds the others get.
        asked = [call for call in self.native.call_args_list if Path(call.args[0]) == own]
        self.assertEqual(len(asked), 1)
        self.assertNotIn("timeout", asked[0].kwargs)

    def test_discovery_keeps_nr_python_ahead_of_the_release_python(self):
        own = write_pe(self.root / "python" / "python.exe")
        chosen = write_pe(self.base / "developer Python" / "python.exe")
        with patch.dict(os.environ, {"NR_PYTHON": str(chosen)}), patch.object(core.sys, "executable", str(self.python)), patch.object(core.shutil, "which", return_value=None):
            found = core.discover_python(self.root)
        self.assertEqual(found[:2], [str(chosen.resolve()), str(own.resolve())])

    def test_install_nr_returns_steams_launch_options_first(self):
        # An earlier setup could leave Steam starting a game through NR's wrapper. That no
        # longer holds the profile; Install NR returns those options before it installs.
        import windows_launch as launch
        import windows_wizard as bridge
        core.save_profile(self.profile)
        core._atomic_json(self.root / "work/windows-wizard/steam-backup.json", {"restored": False})
        other = replace(self.profile, game_exe=write_pe(self.base / "other game" / "other.exe"))
        core.save_profile(other)
        self.assertEqual(core.load_profile(self.root), other)
        with patch.object(launch, "restore_steam", return_value={"ok": False, "error": "A Steam game is running"}), \
                patch.object(core, "install") as install:
            self.assertEqual(bridge.install_nr(other, None)["error"], "A Steam game is running")
        install.assert_not_called()
        with patch.object(launch, "restore_steam", return_value={"ok": True, "changed": True}) as restore:
            result = bridge.install_nr(other, None)
        self.assertTrue(result["ok"], result)
        self.assertTrue(result["steam_restored"])
        self.assertEqual(restore.call_args.args[0], other)
        self.assertTrue(core.installed_path(other).exists())

    def test_install_blocks_active_selected_game_and_other_root_session(self):
        self.launch_state()
        self.assertFalse(core.install(self.profile)["ok"])
        other = replace(self.profile, game_exe=write_pe(self.base / "other game" / "other.exe"))
        self.assertFalse(core.install(other)["ok"])
        self.assertFalse(core.installed_path(other).exists())

    def test_install_rechecks_game_after_extraction_and_before_commit(self):
        self.processes.side_effect = [[], [], [{"ProcessId": 12, "ExecutablePath": str(self.game)}]]
        self.assertFalse(core.install(self.profile)["ok"])
        self.assertFalse(core.installed_path(self.profile).exists())
        self.assertFalse(list(self.game.parent.glob(".dlss-nr-stage-*")))

    def test_owned_trigger_off_on_does_not_claim_processing(self):
        self.own()
        self.assertTrue(core.set_effect(self.profile, False)["ok"])
        enabled = core.set_effect(self.profile, True)
        self.assertTrue(enabled["ok"])
        self.assertFalse(enabled["processing_confirmed"])
        self.assertTrue((self.root / "work/nr_trigger").is_file())
        self.assertTrue(core.set_effect(self.profile, False)["ok"])
        self.assertFalse((self.root / "work/nr_trigger").exists())

    def test_directory_trigger_returns_failure_without_exception(self):
        self.own()
        (self.root / "work/nr_trigger").mkdir()
        result = core.set_effect(self.profile, True)
        self.assertFalse(result["ok"])
        self.assertTrue((self.root / "work/nr_trigger").is_dir())

    def test_broken_link_trigger_cannot_write_outside_release(self):
        self.own()
        outside = self.base / "outside-trigger"
        trigger = self.root / "work/nr_trigger"
        try:
            trigger.symlink_to(outside)
        except OSError as error:
            self.skipTest("Creating symlinks is unavailable: " + str(error))
        self.assertFalse(core.set_effect(self.profile, True)["ok"])
        self.assertFalse(outside.exists())

    def test_other_profile_cannot_toggle_active_root_game(self):
        self.launch_state()
        other = replace(self.profile, game_exe=write_pe(self.base / "other game" / "other.exe"))
        self.own(other)
        trigger = self.root / "work/nr_trigger"
        trigger.write_bytes(b"active A")
        self.assertFalse(core.set_effect(other, False)["ok"])
        self.assertEqual(trigger.read_bytes(), b"active A")

    def test_status_persists_between_processes_and_excludes_previous_launch(self):
        log = self.root / "work/nr_daemon.log"
        historical = b"half rounding: nearest\nmodel ready in 1s\nkeeping NumPy's large blocks\n800x450 rgba in 1.0s change 0.1 network 320x320\n"
        log.write_bytes(historical)
        self.launch_state(offset=len(historical))
        first = core.status(self.profile)
        self.assertEqual(first["processed"], 0)
        self.assertIsNone(first["half_probe"])
        self.assertFalse(first["allocator"])
        self.assertFalse(first["fresh_frames"])
        core._LOG_STATES.clear()  # each GUI poll starts a separate Python process
        with log.open("ab") as handle:
            handle.write(b"half rounding: nearest\nmodel ready in 1s\nkeeping NumPy's large blocks\n800x450 rgba in 0.2s change 0.1 network 320x320\nframe rejected/failed bad format\n")
        second = core.status(self.profile)
        self.assertEqual(second["processed"], 1)
        self.assertEqual(second["fresh_processed"], 1)
        self.assertTrue(second["fresh_frames"])
        self.assertEqual(second["network_shape"], [320, 320])
        self.assertTrue(second["half_probe"]["ok"])
        self.assertTrue(second["allocator"])
        self.assertEqual(second["rejected"], 1)
        core._LOG_STATES.clear()
        third = core.status(self.profile)
        self.assertEqual(third["processed"], 1)
        self.assertEqual(third["fresh_processed"], 0)
        self.assertFalse(third["fresh_frames"])
        self.launch_state(pid=124, offset=log.stat().st_size, started="new session")
        core._LOG_STATES.clear()
        fourth = core.status(self.profile)
        self.assertEqual(fourth["processed"], 0)
        self.assertIsNone(fourth["half_probe"])
        self.assertFalse(fourth["allocator"])

    def test_historical_daemon_log_does_not_confirm_game_connection(self):
        (self.root / "work/nr_daemon.log").write_text("800x450 rgba in 0.2s change 0.1 network 320x320\n", encoding="utf-8")
        result = core.status(self.profile)
        self.assertEqual(result["processed"], 1)
        self.assertIsNone(result["game_connected"])
        self.assertFalse(result["fresh_frames"])
        self.assertFalse(result["active_game"])

    def test_status_partial_lines_survive_process_restart(self):
        log = self.root / "work/nr_daemon.log"
        log.write_bytes(b"800x450 rgba in 0.2s change")
        self.launch_state()
        self.assertEqual(core.status(self.profile)["processed"], 0)
        core._LOG_STATES.clear()
        with log.open("ab") as handle:
            handle.write(b" 0.1 network 320x320\n")
        result = core.status(self.profile)
        self.assertEqual(result["processed"], 1)
        self.assertTrue(result["fresh_frames"])

    def test_status_read_is_bounded_and_labels_counts_incomplete(self):
        log = self.root / "work/nr_daemon.log"
        log.write_bytes(b"uninteresting\n" * (core.MAX_LOG_READ // 10) + b"800x450 rgba in 0.2s change 0.1 network 320x320\n")
        result = core.status(self.profile)
        self.assertFalse(result["counts_complete"])
        self.assertEqual(result["processed"], 1)

    def test_status_preserves_failed_probe_and_ignores_malformed_timing(self):
        (self.root / "work/nr_daemon.log").write_text("half rounding: packHalf2x16 3/1024\nFAIL: rounding mismatch\nmodel ready in 1s\n800x450 rgba in 1..2s change 0.1\n")
        result = core.status(self.profile)
        self.assertFalse(result["half_probe"]["ok"])
        self.assertEqual(result["processed"], 0)
        self.assertEqual(result["errors"], 1)

    def test_status_tells_the_matrix_shape_from_the_half_rounding(self):
        # Issue #48: where NR's matrix shape is computed wrong the daemon stops with that FAIL line,
        # after the half rounding held, and the window must not blame the rounding.
        def parsed(*lines):
            state = core._new_log_state()
            for line in lines:
                core._parse_log_line(state, line)
            return state

        failed = parsed("half rounding: bit-twiddled 0/90368, packHalf2x16 0/90368, float16_t 0/90368",
                        "FAIL: this GPU computes NR's matrix shape (float16 8x16x16 into float32, 32 lanes) "
                        "wrong on 8064 of 8192 values of an exact product. The network would draw a wrong "
                        "picture, so NR does not start here (issue #48). NR_SKIP_SHAPE_CHECK=1 runs it anyway.")
        self.assertFalse(failed["shape_probe"]["ok"])
        self.assertIsNone(failed["half_probe"]["ok"])
        self.assertEqual(failed["errors"], 1)
        held = parsed("half rounding: bit-twiddled 0/90368",
                      "matrix shape: float16 8x16x16 into float32 exact on 8192 of 8192 values",
                      "model ready in 1s")
        self.assertEqual((held["half_probe"]["ok"], held["shape_probe"]["ok"]), (True, True))
        skipped = parsed("half rounding: NOT CHECKED (NR_SKIP_HALF_CHECK=1)",
                         "matrix shape: NOT CHECKED (NR_SKIP_SHAPE_CHECK=1)", "model ready in 1s")
        self.assertEqual((skipped["shape_probe"]["checked"], skipped["shape_probe"]["ok"]), (False, None))
        self.assertEqual(skipped["errors"], 0)

    def test_gpu_daemon_diagnostics_persist_without_claiming_active_processing(self):
        log = self.root / "work/nr_daemon.log"
        metadata = {"pid": 1234, "python": "3.12", "device": "Intel Arc B580",
                    "gpu_image": True}
        log.write_text("daemon session " + json.dumps(metadata) + "\n"
                       "half rounding: nearest\nmodel ready in 1s\n"
                       "GPU shared transport fallback: asynchronous mode\n"
                       "[nr_layer] GPU transport fallback: Vulkan 1.1 instance required; "
                       "frames take the usual path\n"
                       "[nr_layer] GPU transport ready: 1280x720 format 44\n"
                       "1280x720 rgba in 0.02s change 0.1 network 512x320 "
                       "transport=gpu-image-host image prep=1.25ms compose=2.50ms\n",
                       encoding="utf-8")
        result = core.status(self.profile)
        self.assertEqual(result["daemon_session"], metadata)
        self.assertEqual(result["last_frame"]["transport"], "gpu-image-host")
        self.assertEqual((result["last_frame"]["prep_ms"], result["last_frame"]["compose_ms"]), (1.25, 2.5))
        # The layer's own reason, which it writes into the daemon's log (issue #17).
        self.assertEqual(result["gpu_fallbacks"], [
            "GPU shared transport fallback: asynchronous mode",
            "[nr_layer] GPU transport fallback: Vulkan 1.1 instance required; frames take the usual path"])
        self.assertFalse(result["fresh_frames"])
        core._LOG_STATES.clear()
        result = core.status(self.profile)
        self.assertEqual(result["daemon_session"], metadata)
        self.assertEqual(result["last_frame"]["transport"], "gpu-image-host")
        with log.open("a", encoding="utf-8") as handle:
            handle.write('daemon session {"pid": 1235}\n'
                         "half rounding: nearest\nmodel ready in 1s\n"
                         "1280x720 rgba in 0.01s change 0.1 network 512x320 "
                         "transport=gpu-shared image prep=0.75ms compose=1.00ms\n")
        core._LOG_STATES.clear()
        result = core.status(self.profile)
        self.assertEqual(result["daemon_session"], {"pid": 1235})
        self.assertEqual(result["processed"], 1)
        self.assertEqual(result["gpu_fallbacks"], [])
        self.assertEqual(result["last_frame"]["transport"], "gpu-shared")

    def test_dx12_frame_wait_and_work(self):
        state = core._new_log_state()
        line = ("768x432 R8G8B8A8_UNORM in 0.044s  change off  cut 0.0009  gpu 0+13+0ms  "
                "network 768x448 scale 0.4 transport=gpu-shared-d3d12 image prep=0.850ms "
                "compose=0.310ms history=still shrunk joined c")
        core._parse_log_line(state, line + " ready_wait=29.125ms work=14.875ms")
        self.assertEqual(state["last_frame"]["seconds"], 0.044)
        self.assertEqual(state["last_frame"]["ready_wait_ms"], 29.125)
        self.assertEqual(state["last_frame"]["work_ms"], 14.875)
        for suffix in ("", " ready_wait=nanms work=-1ms", " ready_wait=29.1ms"):
            core._parse_log_line(state, line + suffix)
            self.assertNotIn("ready_wait_ms", state["last_frame"])
            self.assertNotIn("work_ms", state["last_frame"])

    def test_gpu_daemon_diagnostics_ignore_invalid_records_and_limit_fallbacks(self):
        state = core._new_log_state()
        for line in ('daemon session []', 'daemon session {broken}',
                     '1280x720 rgba in 0.01s change 0.1 image prep=nanms compose=-1ms'):
            core._parse_log_line(state, line)
        self.assertIsNone(state["daemon_session"])
        self.assertNotIn("prep_ms", state["last_frame"])
        for index in range(35):
            core._parse_log_line(state, f"GPU image fallback: fixture {index}")
        self.assertEqual(len(state["gpu_fallbacks"]), 30)
        self.assertEqual(state["gpu_fallbacks"][0], "GPU image fallback: fixture 5")
        self.assertEqual(state["errors"], 0)

    def test_layer_timing_report_is_bounded_and_does_not_enable_measurements(self):
        self.assertIsNone(core._layer_timing_report(self.profile))
        path = self.root / "work/logs/layer-timing.jsonl"
        path.parent.mkdir(parents=True)
        with path.open("w", encoding="utf-8") as handle:
            handle.write('{"padding": "' + 'x' * core.MAX_LOG_TAIL + '"}\n')
            handle.write('broken\n[]\n')
            for index in range(140):
                handle.write(json.dumps({"frame": index, "transport": "gpu-shared", "capture_ms": 0.5}) + "\n")
            handle.write('{"frame": 999')
        timing = core._layer_timing_report(self.profile)
        self.assertTrue(timing["truncated"])
        self.assertEqual(len(timing["records"]), 128)
        self.assertEqual(timing["records"][0]["frame"], 12)
        self.assertEqual(timing["records"][-1]["frame"], 139)
        self.assertEqual(timing["malformed_records"], 2)
        report = self.base / "timing report.json"
        with patch.object(core, "_system_metadata", return_value={}):
            self.assertTrue(core.export_report(self.profile, report)["ok"])
        self.assertEqual(core._read_json(report)["layer_timings"], timing)
        self.assertFalse(core.profile_path(self.root).exists())
        self.assertNotIn("NR_LAYER_TIMING", core.runtime_env(self.profile))

    def test_export_without_git_or_settings_includes_diagnostics_only(self):
        core._atomic_json(self.root / "release-metadata.json", {"schema_version": 1, "source_commit": "04459d2", "source_branch": "improve-release"})
        (self.root / "work/nr_daemon.log").write_text("fixture daemon output\n")
        report = self.base / "reports (local)" / "result.json"
        with patch.object(core, "_system_metadata", return_value={"gpu": [{"Name": "fixture GPU", "DriverVersion": "fixture"}]}), patch.object(core, "_run", side_effect=AssertionError("No Git or executable needed")):
            result = core.export_report(self.profile, report)
        self.assertTrue(result["ok"], result)
        saved = core._read_json(report)
        self.assertIsNone(saved["settings"])
        self.assertTrue(saved["settings_error"])
        self.assertEqual(saved["release"]["source_commit"], "04459d2")
        self.assertIn("fixture daemon output", saved["daemon_log_tail"])
        # What Check says, so a report of a failed installation names the item (issue #12).
        self.assertIn("runtime_dependencies", {item["name"] for item in saved["checks"]})
        self.assertEqual(saved["dll"], {"present": False})
        self.assertEqual(saved["weights_log_tail"], "")
        self.assertEqual(saved["warnings"], [])
        self.assertEqual(saved["elevation"], {"window_integrity": 0x2000, "window_elevated": False, "uac_enabled": True})
        self.assertEqual(saved["dxvk_logs"], [])
        self.assertIsNone(saved["layer_timings"])
        self.assertNotIn("fixture_648", report.read_text(encoding="utf-8"))
        self.assertFalse(core.export_report(self.profile, self.base / "report.dll")["ok"])

    def test_report_carries_dxvks_logs_and_the_windows_elevation(self):
        # Whether DXVK drew the game at all is in its logs: the release's work/logs, the game's
        # folder, and the folders the proxy saw the game started in. Another game's are not.
        profile = replace(self.profile, api="dxvk")
        logs = self.root / "work/logs"
        logs.mkdir(parents=True, exist_ok=True)
        (logs / "selected_d3d11.log").write_text("info:  Game: selected.exe\ninfo:  DXVK: v3.1.1\n", encoding="utf-8")
        (logs / "other_d3d11.log").write_text("another game\n", encoding="utf-8")
        (self.game.parent / "selected_dxgi.log").write_bytes(b"head " + b"x" * (3 * core.DXVK_LOG_PART) + b" tail")
        started = self.base / "started (test)"
        started.mkdir()
        (started / "selected_d3d9.log").write_text("from where the game was started\n", encoding="utf-8")
        (self.own(profile) / core.START_FOLDERS).write_text(f"{started}\n{self.base / 'gone'}\n", encoding="utf-8")
        self.integrity.return_value = 0x3000
        self.uac.return_value = False
        report = self.base / "report.json"
        with patch.object(core, "_system_metadata", return_value={}):
            self.assertTrue(core.export_report(profile, report)["ok"])
        saved = core._read_json(report)
        self.assertEqual(saved["elevation"], {"window_integrity": 0x3000, "window_elevated": True, "uac_enabled": False})
        self.assertEqual([item["name"] for item in saved["warnings"]], ["uac_off"])
        texts = {Path(item["path"]).name: item["text"] for item in saved["dxvk_logs"]}
        self.assertEqual(set(texts), {"selected_d3d11.log", "selected_dxgi.log", "selected_d3d9.log"})
        self.assertIn("DXVK: v3.1.1", texts["selected_d3d11.log"])
        self.assertIn("from where the game was started", texts["selected_d3d9.log"])
        # A long log as its start, which names the GPU and the device, and its end.
        long = texts["selected_dxgi.log"]
        self.assertTrue(long.startswith("head ") and long.endswith(" tail") and "[...]" in long, long[:40])
        self.assertLess(len(long), 2 * core.DXVK_LOG_PART + 16)

    def test_report_carries_nrs_directx_12_log_from_beside_the_upscaler(self):
        # Whether the game's XeSS reached NR, and why a frame was turned down, is in the log NR's
        # libxess.dll writes beside itself, and in no other file a report carries (issue #58).
        profile, xess = self.unreal_game()
        report = self.base / "DirectX 12 report.json"

        def saved(profile):
            with patch.object(core, "_system_metadata", return_value={}):
                self.assertTrue(core.export_report(profile, report)["ok"])
            return core._read_json(report)["nr_xess_log"]

        self.assertIsNone(saved(profile))   # NR not installed
        self.assertTrue(core.install(profile)["ok"])
        self.assertIsNone(saved(profile))   # installed, the game not started yet
        log = b"NR in front of XeSS 2.0.2.68\n" + b"x" * (3 * core.XESS_LOG_PART) + b"\ndeclined: format 28\n"
        (xess / core.XESS_LOG).write_bytes(log)
        carried = saved(profile)
        self.assertEqual(Path(carried["path"]), xess / core.XESS_LOG)
        self.assertEqual(carried["size"], len(log))
        # A long log as its start, which names the upscaler, and its end, the latest declines.
        self.assertTrue(carried["text"].startswith("NR in front of XeSS 2.0.2.68\n"))
        self.assertTrue(carried["text"].endswith("declined: format 28\n"))
        self.assertLess(len(carried["text"]), 2 * core.XESS_LOG_PART + 16)
        # Another way into the game carries none: the log belongs to the DirectX 12 one.
        self.assertIsNone(saved(replace(profile, api="dxvk")))
        self.assertTrue(core.uninstall(profile)["ok"])
        self.assertIsNone(saved(profile))

    def speed_script(self):
        script = self.root / "src/cli/speed_test.py"
        script.parent.mkdir(parents=True, exist_ok=True)
        script.write_text("# release fixture\n", encoding="utf-8")
        return script

    def test_the_speed_test_runs_the_releases_script_and_keeps_its_result(self):
        # NR alone on this PC, saved with the PC for Save report: testers' reports gather it.
        script = self.speed_script()
        case = {"width": 640, "height": 360, "render_scale": 0.4, "network": [320, 320],
                "network_ms": 23, "network_fps": 43.5, "round_trip_ms": 26.9,
                "round_trip_min_ms": 25.0, "round_trip_max_ms": 29.0, "round_trip_fps": 37.2}
        asked, paths, choices = [], [], []

        def run(command, timeout=10, env=None, emit=None, cwd=None):
            command = [str(part) for part in command]
            self.assertEqual(command[:5], [str(self.python), "-I", "-X", "utf8", str(script)])
            self.assertEqual(command[command.index("--root") + 1], str(self.root))
            asked.append(command[command.index("--preset") + 1])
            paths.append(command[command.index("--path") + 1])
            choices.append((env["XMX_OPENCL"], env["XMX_PREFER_TILED"], env["NR_DAEMON_NATIVE"]))
            self.assertNotIn("VK_INSTANCE_LAYERS", env)
            self.assertNotIn("NR_LAYER_SPAWN", env)
            target = Path(command[command.index("--json") + 1])
            target.write_text(json.dumps({"ok": True, "error": None, "device": "Fixture GPU", "model_ready_s": 1.0,
                                          "preset": asked[-1], "blocks": 71 if asked[-1] == "A" else 31,
                                          "cases": [case]}), encoding="utf-8")
            return {"command": command, "returncode": 0, "stdout": "", "stderr": "", "output": "",
                    "timed_out": False}

        self.assertIsNone(core.status(self.profile)["speed_test"])
        self.assertTrue(core.install(self.profile)["speed_test_due"])
        write_weights(self.preset_b_weights(), count=core.PRESETS["B"][1])
        with patch.object(core, "_run", side_effect=run), \
                patch.object(core, "_system_metadata", return_value={"gpu": [{"Name": "fixture"}]}):
            result = core.speed_test(replace(self.profile, preset="B"))
        self.assertTrue(result["ok"], result)
        # Both networks the release carries, A first, whichever a game would run.
        self.assertEqual(asked, ["A", "B"])
        # Along the path the profile's games take: on the GPU with setup's GPU path.
        self.assertEqual(paths, ["gpu", "gpu"] if self.profile.gpu_image_path else ["pipe", "pipe"])
        saved = core._read_json(self.root / core.SPEED_TEST)
        self.assertEqual((saved["device"], saved["preset"]), ("Fixture GPU", "A, B"))
        self.assertEqual(saved["cases"], [dict(case, preset="A"), dict(case, preset="B")])
        self.assertEqual([(n["preset"], n["reported"], n["blocks"]) for n in saved["networks"]],
                         [("A", "A", 71), ("B", "B", 31)])
        self.assertEqual(saved["system"], {"gpu": [{"Name": "fixture"}]})
        self.assertIn("created_utc", saved)
        # The window's status line takes a summary; Save report takes the whole.
        summary = {"width": 640, "height": 360, "render_scale": 0.4, "network_ms": 23, "network_fps": 43.5,
                   "round_trip_ms": 26.9, "round_trip_fps": 37.2}
        self.assertEqual(core.status(self.profile)["speed_test"]["cases"],
                         [dict(summary, preset="A"), dict(summary, preset="B")])
        self.assertEqual(core.status(self.profile)["speed_test"]["preset"], "A, B")
        report = self.base / "speed report.json"
        with patch.object(core, "_system_metadata", return_value={}):
            self.assertTrue(core.export_report(self.profile, report)["ok"])
        self.assertEqual(core._read_json(report)["speed_test"]["device"], "Fixture GPU")
        # Run once after a first installation: the next one is not due.
        self.assertFalse(core.install(self.profile)["speed_test_due"])
        # The path follows the profile's GPU path either way, and backend propagates for both.
        for gpu, path, backend, expected_env in ((False, "pipe", "opencl", "1"),
                                                 (True, "gpu", "opencl-fast", "fast")):
            paths.clear()
            with patch.object(core, "_run", side_effect=run), \
                    patch.object(core, "_system_metadata", return_value={}):
                profile = replace(self.profile, gpu_image_path=gpu, compute_backend=backend)
                with patch.dict(os.environ, NR_DAEMON_NATIVE="0", XMX_OPENCL="0"):
                    result = core.speed_test(profile, preset="A")
                self.assertTrue(result["ok"])
                self.assertEqual(choices[-1], (expected_env, "0", "0"))
                self.assertTrue(result["speed_test"]["opencl_requested"])
                self.assertEqual(result["speed_test"]["compute_backend_requested"], backend)
                self.assertEqual(result["speed_test"]["networks"][0]["backend"], "vulkan")
            self.assertEqual(paths, [path])

    def test_the_speed_test_reads_the_network_off_the_daemons_line(self):
        # The daemon's start-up line as nr_daemon.py prints it, and as it did before 346d300: the
        # test read only the old one, and every report from 0.0.2 to 0.0.3 named no network.
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "speed_test", Path(__file__).resolve().parents[2] / "src/cli/speed_test.py")
        speed = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(speed)
        self.assertEqual(speed.network_of("model ready in 2.1s on GPU\nnetwork preset B (dlssnr-b-logical."
                                          "safetensors), 31 blocks, history ceiling 0.76708984375\n"), ("B", 31))
        self.assertEqual(speed.network_of("network preset A, 71 blocks\n"), ("A", 71))
        # The panel's line names a network and no blocks: not the one the daemon runs.
        self.assertIsNone(speed.network_of("settings: network preset B (from the panel)\nready\n"))

    def test_the_speed_test_warms_the_gpu_before_it_measures(self):
        # Before any case, the heaviest one's frames back to back, untimed, for WARM_SECONDS and at
        # least three of them (2026-12-12): Intel's Windows driver read a test that began in its slow
        # state 2-3x slow at 0.4.
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "speed_test", Path(__file__).resolve().parents[2] / "src/cli/speed_test.py")
        speed = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(speed)
        self.assertEqual(speed.WARM_CASE, max(((w, h, s) for w, h in speed.SIZES for s in speed.SCALES),
                                              key=lambda case: case[0] * case[1] * case[2] ** 2))
        ran = []
        warm = speed.warmed(lambda i: ran.append(i) or 0.002, seconds=0)
        self.assertEqual((ran, warm["frames"]), ([0, 1, 2], 3))
        ran.clear()
        warm = speed.warmed(lambda i: (time.sleep(0.01), ran.append(i))[1] or 0.01, seconds=0.05)
        self.assertGreaterEqual(warm["frames"], 4)
        self.assertEqual(ran, list(range(warm["frames"])))
        self.assertEqual((warm["width"], warm["height"], warm["render_scale"]), speed.WARM_CASE)

    def test_the_speed_test_needs_the_weights_and_the_gpu_to_itself_and_says_what_failed(self):
        self.speed_script()
        self.weights.unlink()
        self.assertIn("Install NR first", core.speed_test(self.profile)["error"])
        write_weights(self.weights)
        self.launch_state(pid=77)
        self.assertIn("Close the game first", core.speed_test(self.profile)["error"])
        self.running.side_effect = None

        def failing(command, timeout=10, env=None, emit=None, cwd=None):
            command = [str(part) for part in command]
            Path(command[command.index("--json") + 1]).write_text(json.dumps(
                {"ok": False, "error": "the daemon ended (code 1) before it listened"}), encoding="utf-8")
            return {"command": command, "returncode": 1, "stdout": "", "stderr": "", "output": "",
                    "timed_out": False}

        with patch.object(core, "_run", side_effect=failing):
            result = core.speed_test(self.profile)
        self.assertFalse(result["ok"])
        self.assertIn("before it listened", result["error"])
        self.assertFalse((self.root / core.SPEED_TEST).exists())
        with patch.object(core, "_run", return_value={"command": [], "returncode": None, "stdout": "",
                                                      "stderr": "", "output": "", "timed_out": True}):
            self.assertIn("no answer in 900 s", core.speed_test(self.profile)["error"])
        self.assertFalse((self.root / core.SPEED_TEST).exists())

    def test_the_speed_test_measures_the_network_it_is_asked_for_or_says_which_is_here(self):
        # A and B are measurably different networks, so the window lets a tester compare them on
        # one PC without changing the network a game runs. The choice is the test's own: the
        # profile may say A while the test measures B, and vice versa.
        self.speed_script()
        write_weights(self.weights)
        measured = {"ok": True, "error": None, "device": "Fixture GPU", "preset": "A", "cases": []}
        asked = []

        def run(command, timeout=10, env=None, emit=None, cwd=None):
            command = [str(part) for part in command]
            asked.append(command[command.index("--preset") + 1])
            target = Path(command[command.index("--json") + 1])
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(json.dumps(dict(measured, preset=asked[-1])), encoding="utf-8")
            return {"command": command, "returncode": 0, "stdout": "", "stderr": "", "output": "",
                    "timed_out": False}

        # A release that carries both measures whichever it is asked for, profile untouched.
        write_weights(self.preset_b_weights(), count=core.PRESETS["B"][1])
        self.assertEqual(core.get_settings(self.root)["presets"], {"A": True, "B": True})
        with patch.object(core, "_run", side_effect=run), \
                patch.object(core, "_system_metadata", return_value={}):
            self.assertTrue(core.speed_test(self.profile, preset="B")["ok"], asked)
            self.assertTrue(core.speed_test(replace(self.profile, preset="B"), preset="A")["ok"], asked)
        self.assertEqual(asked, ["B", "A"])
        # The network measured is kept with the result, so a report cannot be read as the other.
        self.assertEqual(core._read_json(self.root / core.SPEED_TEST)["preset"], "A")
        # Measuring changes neither the profile nor what a game would run.
        self.assertFalse(core.profile_path(self.root).exists())

        # A release with A alone still measures A, and refuses B by name rather than running
        # something else: the window greys B for the same reason.
        self.preset_b_weights().unlink()
        self.assertEqual(core.get_settings(self.root)["presets"], {"A": True, "B": False})
        with patch.object(core, "_run", side_effect=run), \
                patch.object(core, "_system_metadata", return_value={}):
            self.assertTrue(core.speed_test(self.profile, preset="A")["ok"])
        refused = core.speed_test(self.profile, preset="B")
        self.assertFalse(refused["ok"])
        self.assertIn("B's weights are not in this release", refused["error"])
        self.assertIn("measure A", refused["error"])
        self.assertEqual(refused["presets"], {"A": True, "B": False})
        self.assertEqual(asked, ["B", "A", "A"])
        # A network the profile's own type would refuse is refused here too, and the message
        # names the two there are.
        for bad in ("C", 1, ["B"]):
            wrong = core.speed_test(self.profile, preset=bad)
            self.assertFalse(wrong["ok"], bad)
            self.assertIn("Measure which network?", wrong["error"])
            self.assertIn("A", wrong["error"])
            self.assertIn("B", wrong["error"])

    def test_a_python_or_a_library_that_fails_says_why_in_its_check(self):
        self.native.return_value = python_info(probe_ok=False, probe_error="no answer in 30 s")
        self.assertIn("did not answer: no answer in 30 s", self.checks()["python_native_x64"]["detail"])
        self.native.return_value = python_info()
        self.deps.return_value = {"ok": False, "failures": {
            str(self.root / "work/libnr_image.dll"): "Could not find module",
            "VCOMP140.DLL": "missing: install the Microsoft Visual C++ x64 Redistributable"}}
        detail = self.checks()["runtime_dependencies"]["detail"]
        self.assertIn("libnr_image.dll: Could not find module", detail)
        self.assertIn("VCOMP140.DLL: missing: install the Microsoft Visual C++ x64 Redistributable", detail)


class ProbeTests(unittest.TestCase):
    """What the Python and library probes say when they fail; the probe's process stood in for."""

    def answering(self, **got):
        result = {"command": [], "returncode": 0, "stdout": "", "stderr": "", "output": "", "timed_out": False}
        result.update(got)
        return patch.object(core, "_run", return_value=result)

    def test_a_missing_openmp_runtime_is_named_with_its_installer(self):
        profile = SimpleNamespace(python=Path("python.exe"), root=Path("release"))
        answer = json.dumps({"loaded": ["vulkan-1.dll"], "failures": {
            "release/work/libnr_image.dll": "Could not find module", "VCOMP140.DLL": "missing"}})
        with self.answering(stdout=answer):
            result = core._load_dependencies(profile)
        self.assertFalse(result["ok"])
        self.assertIn("Visual C++ x64 Redistributable", result["failures"]["VCOMP140.DLL"])
        self.assertIn(core.VC_REDIST, result["failures"]["VCOMP140.DLL"])

    @unittest.skipUnless(os.name == "nt", "Windows' version resource")
    def test_a_files_version_is_read_from_its_resource(self):
        kernel = Path(os.environ["SystemRoot"]) / "System32" / "kernel32.dll"
        self.assertRegex(core._file_version(kernel) or "", r"^\d+\.\d+\.\d+\.\d+$")
        with tempfile.TemporaryDirectory() as folder:
            self.assertIsNone(core._file_version(write_pe(Path(folder) / "no version.dll")))
            self.assertIsNone(core._file_version(Path(folder) / "absent.dll"))

    def test_probes_that_do_not_answer_say_so(self):
        profile = SimpleNamespace(python=Path("python.exe"), root=Path("release"))
        with self.answering(returncode=None, timed_out=True):
            self.assertEqual(core._load_dependencies(profile)["failures"], {"dependency_probe": "no answer in 30 s"})
            info = core._python_info(Path("python.exe"))
        self.assertFalse(info["probe_ok"])
        self.assertEqual(info["probe_error"], "no answer in 30 s")

    @unittest.skipUnless(os.name == "nt", "Windows' token and UAC policy")
    def test_this_processs_integrity_and_uac_are_read(self):
        # Low 0x1000, medium 0x2000, high 0x3000, system 0x4000: whatever runs the tests.
        self.assertIn(core._integrity(), (0x1000, 0x2000, 0x2100, 0x3000, 0x4000))
        self.assertIn(core._uac_enabled(), (True, False))

    def test_off_windows_neither_is_known(self):
        with patch.object(core.os, "name", "posix"):
            self.assertIsNone(core._integrity())
            self.assertIsNone(core._uac_enabled())


class ReleaseUpdateTests(unittest.TestCase):
    """NR in a game from another release, or from this one before its files changed: said before
    Install NR, which puts this release's files in, and Remove NR takes it out."""

    # WizardFixture's release and game, without running its tests a second time.
    setUp = WizardFixture.setUp
    checks = WizardFixture.checks

    def other_release(self, version="0.0.8"):
        other = self.base / "release 0.0.8"
        shutil.copytree(self.root, other, ignore=shutil.ignore_patterns("windows-profile.json"))
        core._atomic_json(other / "release-metadata.json", {"version": version})
        write_pe(other / "work" / "libxmx.dll", suffix=b"a newer runtime")
        return replace(self.profile, root=other)

    def test_an_installation_is_current_until_the_release_changes(self):
        profile = replace(self.profile, api="dxvk")
        core._atomic_json(self.root / "release-metadata.json", {"version": "0.0.7"})
        self.assertTrue(core.install(profile)["ok"])
        installed = core.installed_path(profile)
        state = core.installation_state(self.root, installed)
        self.assertEqual((state["current"], state["own"], state["api"], state["version"]), (True, True, "dxvk", "0.0.7"))
        self.assertIsNone(core.validate(profile)["plan"]["update"])
        write_pe(self.root / "work" / "libxmx.dll", suffix=b"rebuilt")
        state = core.installation_state(self.root, installed)
        self.assertEqual((state["current"], state["changed"]), (False, ["work/libxmx.dll"]))
        checked = core.validate(profile)
        self.assertIn("nr_update", [item["name"] for item in checked["warnings"]])
        self.assertEqual(checked["plan"]["update"]["version"], "0.0.7")
        self.assertTrue(core.install(profile)["ok"])
        self.assertTrue(core.installation_state(self.root, installed)["current"])
        # A placed file of the release's changed too: DXVK in a new release.
        write_pe(self.root / "dxvk" / "x64" / "d3d11.dll", suffix=b"DXVK 3.2")
        self.assertEqual(core.installation_state(self.root, installed)["changed"], ["d3d11.dll"])

    def test_another_releases_installation_is_updated_and_removed_by_this_one(self):
        core._atomic_json(self.root / "release-metadata.json", {"version": "0.0.7"})
        self.assertTrue(core.install(self.profile)["ok"])
        newer = self.other_release()
        installed = core.installed_path(newer)
        state = core.installation_state(newer.root, installed)
        self.assertEqual((state["own"], state["current"], state["version"]), (False, False, "0.0.7"))
        checked = core.validate(newer)
        target = {item["name"]: item for item in checked["checks"]}["installation_target"]
        self.assertTrue(target["ok"], target)
        self.assertIn("another release", target["detail"])
        self.assertEqual([item["values"] for item in checked["warnings"] if item["name"] == "nr_update"], [["0.0.7"]])
        # Turning NR on stays with the release that made it, until this one updates it.
        self.assertFalse(core.set_effect(newer, True)["ok"])
        self.assertTrue(core.install(newer)["ok"])
        owner = core._read_json(installed / core.OWNER_NAME)
        self.assertEqual((owner["root"], owner["version"]), (str(newer.root), "0.0.8"))
        self.assertTrue(core.installation_state(newer.root, installed)["current"])
        # The older release, now, is the other one; and this one takes NR out.
        self.assertFalse(core.installation_state(self.root, installed)["own"])
        removed = core.uninstall(newer)
        self.assertTrue(removed["ok"], removed)
        self.assertFalse(installed.exists())
        self.assertFalse((self.game.parent / core.PROXY_NAME).exists())

    def test_a_release_folder_that_is_gone_needs_updating(self):
        self.assertTrue(core.install(self.profile)["ok"])
        installed = core.installed_path(self.profile)
        owner = core._read_json(installed / core.OWNER_NAME)
        core._atomic_json(installed / core.OWNER_NAME, dict(owner, root=str(self.base / "deleted release")))
        state = core.installation_state(self.root, installed)
        self.assertEqual((state["release_found"], state["current"]), (False, False))
        self.assertEqual(state["changed"], [str(self.base / "deleted release")])
        checked = core.validate(self.profile)
        self.assertEqual([item["values"] for item in checked["warnings"] if item["name"] == "nr_update"],
                         [["deleted release"]])

    def test_an_installation_for_another_executable_is_not_taken(self):
        self.assertTrue(core.install(self.profile)["ok"])
        other = write_pe(self.game.parent / "other.exe")
        newer = replace(self.other_release(), game_exe=other)
        target = {item["name"]: item for item in core.validate(newer)["checks"]}["installation_target"]
        self.assertFalse(target["ok"])
        self.assertIn("selected.exe", target["detail"])
        self.assertFalse(core.install(newer)["ok"])
        self.assertFalse(core.uninstall(newer)["ok"])

    def test_what_install_would_do_and_what_the_game_allows(self):
        profile = replace(self.profile, api="dxvk")
        (self.game.parent / "dxgi.dll").write_bytes(b"the game's own proxy")
        checked = core.validate(profile)
        self.assertEqual(checked["plan"], {"destination": str(core.installed_path(profile)), "aside": ["dxgi.dll"],
                                           "update": None})
        self.assertEqual({name: self.checks(profile)[name]["ok"] for name in ("game_folder_writable", "game_disk_space")},
                         {"game_folder_writable": True, "game_disk_space": True})
        with patch.object(core, "_writable", return_value=False):
            item = self.checks(profile)["game_folder_writable"]
            self.assertFalse(item["ok"])
            self.assertIn(str(self.game.parent), item["detail"])
            self.assertFalse(core.install(profile)["ok"])
        self.assertFalse(core.installed_path(profile).exists())
        with patch.object(core.shutil, "disk_usage", return_value=shutil._ntuple_diskusage(10, 9, 1)):
            self.assertFalse(self.checks(profile)["game_disk_space"]["ok"])
        (self.game.parent / "EasyAntiCheat").mkdir()
        warned = [item for item in core.validate(profile)["warnings"] if item["name"] == "anticheat"]
        self.assertEqual([item["values"] for item in warned], [["EasyAntiCheat"]])

    def test_the_write_check_leaves_nothing(self):
        before = sorted(path.name for path in self.game.parent.iterdir())
        self.assertTrue(core._writable(self.game.parent))
        self.assertEqual(sorted(path.name for path in self.game.parent.iterdir()), before)
        self.assertFalse(core._writable(self.base / "no such folder"))


class GameArchitectureTests(unittest.TestCase):
    """A game the Xbox app keeps locked (#55): its executable cannot be opened, so its
    MicrosoftGame.config says it is a GDK game, which on PC is 64-bit alone."""

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="nr gdk (fixture) ")
        self.addCleanup(self.temporary.cleanup)
        self.content = Path(self.temporary.name) / "XboxGames" / "Atomic Heart" / "Content"
        self.exe = self.content / "AtomicHeart" / "Binaries" / "WinGDK" / "AtomicHeart-WinGDK-Shipping.exe"
        self.exe.parent.mkdir(parents=True)
        # What a locked file reads as here: nothing a PE reader can use.
        self.exe.write_bytes(b"")
        self.locked = set()
        opens = core._opens
        core._opens = lambda path: str(path) not in self.locked and opens(path)
        self.addCleanup(setattr, core, "_opens", opens)

    def test_a_locked_gdk_executable_is_64_bit(self):
        (self.content / "MicrosoftGame.config").write_text('<Game configVersion="1"/>')
        self.assertIsNone(core.game_architecture(self.exe))
        self.locked.add(str(self.exe))
        self.assertEqual(core.game_architecture(self.exe), "x64")

    def test_only_a_gdk_game_and_only_when_locked(self):
        self.locked.add(str(self.exe))
        self.assertIsNone(core.game_architecture(self.exe))
        x86 = write_pe(self.content / "old.exe", x64=False)
        (self.content / "MicrosoftGame.config").write_text('<Game configVersion="1"/>')
        self.assertEqual(core.game_architecture(x86), "x86")
        self.assertIsNone(core.game_architecture(self.content / "absent.exe"))


class PeImportTests(unittest.TestCase):
    """The import and delay-load tables, read from the file: nothing in it is loaded."""

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="nr imports (fixture) ")
        self.addCleanup(self.temporary.cleanup)
        self.folder = Path(self.temporary.name)

    def test_both_tables_and_both_architectures(self):
        game = write_pe_importing(self.folder / "game.exe", ["KERNEL32.dll", "vulkan-1.dll"], ["D3D12.dll"])
        self.assertEqual(core.pe_imports(game), ["kernel32.dll", "vulkan-1.dll", "d3d12.dll"])
        x86 = write_pe_importing(self.folder / "x86.exe", ["USER32.dll"], x64=False)
        self.assertEqual(core.pe_imports(x86), ["user32.dll"])
        self.assertEqual(core.pe_imports(write_pe_importing(self.folder / "none.exe")), [])

    def test_what_is_not_a_readable_pe_file_has_no_imports(self):
        (self.folder / "text.exe").write_bytes(b"not an executable")
        self.assertIsNone(core.pe_imports(self.folder / "text.exe"))
        self.assertIsNone(core.pe_imports(self.folder / "absent.exe"))
        # Headers only, as the other fixtures write them: no optional header to read.
        self.assertIsNone(core.pe_imports(write_pe(self.folder / "headers.exe")))
        whole = write_pe_importing(self.folder / "cut.exe", ["KERNEL32.dll"]).read_bytes()
        (self.folder / "cut.exe").write_bytes(whole[:0x400 + 8])
        self.assertEqual(core.pe_imports(self.folder / "cut.exe"), [])

    def test_a_game_that_loads_the_loader_by_name_is_not_taken_for_a_launcher(self):
        # Unreal loads vulkan-1.dll by a UTF-16 name, imported by nothing.
        named = write_pe_importing(self.folder / "unreal" / "Game.exe", ["KERNEL32.dll"],
                                   text="vulkan-1.dll".encode("utf-16-le"))
        self.assertIsNone(core._vulkan_elsewhere(named))
        ascii_named = write_pe_importing(self.folder / "ascii" / "Game.exe", ["KERNEL32.dll"], text=b"VULKAN-1.DLL")
        self.assertIsNone(core._vulkan_elsewhere(ascii_named))
        alone = write_pe_importing(self.folder / "alone" / "Game.exe", ["KERNEL32.dll"])
        self.assertEqual(core._vulkan_elsewhere(alone), [])
        self.assertIsNone(core._vulkan_elsewhere(write_pe(self.folder / "headers" / "Game.exe")))


class CommandTests(unittest.TestCase):
    def test_capture_both_streams_exact_argv_and_exit_code(self):
        result = core._run([sys.executable, "-I", "-c", "import sys; print(sys.argv[1]); print('stderr fixture',file=sys.stderr); sys.exit(7)", "spaces (and parentheses)"], timeout=5)
        self.assertEqual(result["returncode"], 7)
        self.assertIn("spaces (and parentheses)", result["stdout"])
        self.assertIn("stderr fixture", result["stderr"])

    def test_deadline_applies_when_exited_parent_descendant_keeps_output_open(self):
        # Child is ours, CPU-only and self-terminates; no game or daemon is touched.
        child = "import sys,time; end=time.monotonic()+3;\nwhile time.monotonic()<end: print('x'*100,flush=True); time.sleep(.001)"
        parent = "import subprocess,sys; subprocess.Popen([sys.executable,'-I','-c',sys.argv[1]])"
        started = time.monotonic()
        result = core._run([sys.executable, "-I", "-c", parent, child], timeout=0.1)
        self.assertTrue(result["timed_out"])
        self.assertLess(time.monotonic() - started, 2.8)
        time.sleep(1)  # the finite child finishes before this test process exits


@unittest.skipUnless(os.name == "nt", "asks Windows about a process")
class RunningExecutableTests(unittest.TestCase):
    """The status check's one query: a live process by its path, a finished one not at all."""

    def test_live_process_reports_its_executable(self):
        # Not sys.executable: a virtual environment's python.exe starts the base interpreter.
        import ctypes
        own = ctypes.create_unicode_buffer(32768)
        ctypes.windll.kernel32.GetModuleFileNameW(None, own, len(own))
        self.assertEqual(core._canonical(core._running_executable(os.getpid())),
                         core._canonical(own.value))

    def test_finished_and_invalid_processes_report_nothing(self):
        child = subprocess.Popen([sys.executable, "-c", "pass"])
        child.wait(timeout=60)
        self.assertIsNone(core._running_executable(child.pid))
        for pid in (0, -1, None, True, "12"):
            self.assertIsNone(core._running_executable(pid))


if __name__ == "__main__":
    unittest.main()

