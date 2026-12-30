#!/usr/bin/env python3
"""Exercise release assembly and first-time setup without a compiler or GPU."""
import ast
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from unittest import mock
import zipfile

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("build_release", ROOT / "packaging/release/build_release.py")
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        self.room = tempfile.TemporaryDirectory(prefix="nr-release-test-")
        self.addCleanup(self.room.cleanup)
        self.base = Path(self.room.name)
        self.root = self.base / "checkout (source)"
        self.target = self.base / "package (release)"
        # Minimal input tree with the real runtime's shader inventory and scripts.
        paths = ["src/engine/libxmx.c", "src/engine/xmx.py", "src/engine/xmxres.py",
                 "src/layer/VkLayer_dlss_nr.json", "src/daemon/nr_knobs.py",
                 "src/layer/nr_setup_proxy.py", "packaging/release/get_weights.py", release.UNPACK_PRESET,
                 "packaging/release/build_release.py", "packaging/linux/deploy.sh", "packaging/linux/setup.sh",
                 "packaging/windows/setup.bat", "docs/RELEASE-QUICKSTART.md", "LICENSE", "NOTICE",
                 release.LINUX_QUICKSTART]
        paths += ["packaging/linux/" + name for name in release.LINUX_TOOLS]
        paths += ["src/cli/" + name for name in release.LINUX_CONTROLS]
        paths += ["packaging/windows/" + name for name in release.WINDOWS_UI]
        paths += ["packaging/windows/" + name for name in release.WINDOWS_TOOLS]
        for name in paths:
            dest = self.root / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, dest)
        for name in ("src/daemon/nr_daemon.py", "src/ipc/nr_pipe.py", "src/ref/nr_frame.py",
                     "src/cli/speed_test.py",
                     # The weights table and the tool an install extracts through: a release that
                     # installs weights and then cannot name the model it installed is exactly what
                     # `assemble` is meant to refuse.
                     "src/ref/nr_weight_models.py", "packaging/release/nr_weights.py", "docs/WEIGHTS.md",
                     "work/mlx-dlss/LICENSE", "work/mlx-dlss/python/mlxdlss/features.py",
                     "work/mlx-dlss/python/mlxdlss/tools/extract_dlssnr_weights.py",
                     "work/mlx-dlss/python/mlxdlss/tools/unpack_dlssnr_weights.py"):
            self.write(name, "fixture\n")
        for name in ("nr_layer.dll", "libxmx.dll", "libnr_image.dll", "libnr_alloc.dll", "nr_inproc.dll",
                     "libnr_layer.so", "libnr_layer32.so", "libxmx.so", "libnr_image.so",
                     release.LINUX_DAEMON, release.WINDOWS_DAEMON):
            self.write("work/" + name, name)
        self.write("work/NR-Setup.exe", "own x64 GUI host fixture")
        self.write("work/nr-setup.ico", "the drawn icon fixture")
        self.write("work/nr_layer32.dll", "nr_layer32.dll")
        for name in release.PROXIES:
            self.write("work/" + name, name)
        self.write(release.XESS_PROXY[0], "NR's libxess.dll")
        self.write(release.FFX_PROXY[0], "NR's amd_fidelityfx_dx12.dll")
        self.write(release.OPTI_PLUGIN[0], "NR's dlss-nr.asi")
        self.write(release.XESS_PROBE[0], "the panel's probe")
        self.write(release.GPU_PROBE[0], "the GPU report")
        self.write("VERSION", "0.0.2\n")
        for name in release.DXVK:
            self.write(name, "dxvk:" + name)
        self.write("work/dxvk/LICENSE", "zlib/libpng licence fixture")
        self.write("work/dxvk/VERSION", "3.1.1\n")
        # The release's own Python (scripts/fetch_python.py): what build_release.py requires of it.
        for name in release.PYTHON_FILES:
            self.write(f"{release.PYTHON_RUNTIME}/{name}", "python fixture: " + name)
        self.write(f"{release.PYTHON_RUNTIME}/NR-PYTHON.json", json.dumps(
            {"python": "3.14.10", "packages": {"numpy": "2.5.4", "safetensors": "0.8.0"}, "sha256": {}}))
        # The notices a package must carry beside LICENSE and NOTICE, named by NOTICE and by
        # the shipped shader sources. Their own text is irrelevant here; their presence is not.
        for source, _ in release.LICENCES:
            self.write(source, "third-party licence fixture: " + source)
        for name in release.required_shaders(self.root):
            self.write("work/" + name, "shader:" + name)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def cli(self, script, *args, environment=None):
        command = ([sys.executable] if script.endswith(".py") else ["bash"]) + [str(self.root / script)]
        return subprocess.run(command + list(map(str, args)), capture_output=True, text=True,
                              timeout=30, env={**os.environ, **(environment or {})})

    def test_windows_payload_keeps_allocator_and_excludes_local_inputs(self):
        for name in ("nvngx_dlssnr.dll", "work/mlxw/dlssnr-logical.safetensors",
                     "work/mlx-dlss/.git/config", "src/layer/local.dll",
                     "src/ref/local.safetensors", "src/ref/local.pt", "src/bench/frame.png",
                     "work/mlx-dlss/python/mlxdlss/cache.npy"):
            self.write(name, "must stay local")
        self.write(f"{release.PYTHON_RUNTIME}/Lib/__pycache__/os.cpython-314.pyc", "a local compile")
        release.assemble(self.root, self.target, "windows")
        # The release's own Python, whole, and what it is in the metadata; no local compile.
        self.assertEqual((self.target / "python/python.exe").read_text(), "python fixture: python.exe")
        self.assertTrue((self.target / "python/Lib/site-packages/numpy/__init__.py").is_file())
        self.assertTrue((self.target / "python/LICENSE.txt").is_file())
        self.assertFalse((self.target / "python/Lib/__pycache__").exists())
        metadata = json.loads((self.target / "release-metadata.json").read_text())
        self.assertEqual(metadata["python"], "3.14.10")
        self.assertEqual(metadata["python_packages"], {"numpy": "2.5.4", "safetensors": "0.8.0"})
        self.assertEqual((self.target / "work/libnr_alloc.dll").read_text(), "libnr_alloc.dll")
        self.assertEqual((self.target / "work/nr_inproc.dll").read_text(), "nr_inproc.dll")
        self.assertEqual((self.target / "work/nr_daemon.exe").read_text(), "nr_daemon.exe")
        self.assertTrue((self.target / "src/daemon/nr_daemon.py").is_file())
        self.assertTrue((self.target / "nr_layer.dll").is_file())
        self.assertEqual((self.target / "nr_layer32.dll").read_text(), "nr_layer32.dll")
        for name in release.PROXIES:
            self.assertEqual((self.target / name).read_text(), name)
        # DirectX 12's, under the name the setup window looks for in a release.
        self.assertEqual((self.target / release.XESS_PROXY[1]).read_text(), "NR's libxess.dll")
        self.assertEqual(release.XESS_PROXY[1], "nr_xess.dll")
        # FSR 3.1's, under the name setup copies into a game as its FidelityFX DLL.
        self.assertEqual((self.target / release.FFX_PROXY[1]).read_text(), "NR's amd_fidelityfx_dx12.dll")
        self.assertEqual(release.FFX_PROXY[1], "nr_ffx.dll")
        # OptiScaler v10's plugin, under its own ASI name.
        self.assertEqual((self.target / release.OPTI_PLUGIN[1]).read_text(), "NR's dlss-nr.asi")
        self.assertEqual(release.OPTI_PLUGIN[1], "dlss-nr.asi")
        # And the probe the panel finds Present with, at the root the proxy looks in (NR_ROOT).
        self.assertEqual((self.target / "nr_present_probe.exe").read_text(), "the panel's probe")
        # The GPU report an Arc A-series owner runs, with its two shaders where it looks for them.
        self.assertEqual((self.target / "nr_gpu_probe.exe").read_text(), "the GPU report")
        self.assertTrue((self.target / "work/coopmat_bench8.spv").is_file())
        self.assertTrue((self.target / "work/coopmat_bench16.spv").is_file())
        self.assertEqual((self.target / "dxvk/x32/d3d9.dll").read_text(), "dxvk:work/dxvk/x32/d3d9.dll")
        self.assertTrue((self.target / "dxvk/LICENSE").is_file())
        self.assertEqual(json.loads((self.target / "release-metadata.json").read_text())["dxvk"], "3.1.1")
        # The number the setup window shows and compares with GitHub's latest release.
        self.assertEqual(json.loads((self.target / "release-metadata.json").read_text())["version"], "0.0.2")
        self.assertTrue((self.target / "work/half_probe.spv").is_file())
        self.assertTrue((self.target / "work/mlx-dlss/LICENSE").is_file())
        self.assertTrue((self.target / "work/mlx-dlss/python/mlxdlss/tools/unpack_dlssnr_weights.py").is_file())
        self.assertEqual(json.loads((self.target / "work/nr_settings.json").read_text())["render_scale"], 0.4)
        self.assertFalse((self.target / "work/libxmx.so").exists())
        for name in ("nvngx_dlssnr.dll", "work/mlxw", "work/mlx-dlss/.git",
                     "src/layer/local.dll", "src/ref/local.safetensors", "src/bench/frame.png",
                     "src/ref/local.pt",
                     "work/mlx-dlss/python/mlxdlss/cache.npy"):
            self.assertFalse((self.target / name).exists(), name)

    def test_linux_payload_has_its_tools_and_both_layers(self):
        self.target.mkdir()
        release.assemble(self.root, self.target, "linux")
        # Both layers stay in work/, where src/layer/prepare_layer.py looks for them.
        self.assertEqual((self.target / "work/libnr_layer.so").read_text(), "libnr_layer.so")
        self.assertEqual((self.target / "work/libnr_layer32.so").read_text(), "libnr_layer32.so")
        self.assertTrue((self.target / "work/libnr_image.so").is_file())
        # The daemon nr-run starts, beside libxmx.so, which it finds there.
        self.assertEqual((self.target / "work/nr_daemon").read_text(), "nr_daemon")
        self.assertEqual((self.target / "README.md").read_text(),
                         (self.root / release.LINUX_QUICKSTART).read_text())
        if os.name != "nt":
            self.assertTrue(os.access(self.target / "work/nr_daemon", os.X_OK))
            for name in release.LINUX_TOOLS:
                self.assertTrue(os.access(self.target / name, os.X_OK), name)
            for name in release.LINUX_CONTROLS:
                link = self.target / name
                self.assertTrue(link.is_symlink(), name)
                self.assertEqual(link.resolve(), (self.target / "src/cli" / name).resolve())
        # The old flow - setup.sh installing into a game's folder - is not Linux's any more.
        for gone in ("setup.sh", "setup.bat", "nr_layer.so", "VkLayer_dlss_nr.json"):
            self.assertFalse((self.target / gone).exists(), gone)
        self.assertFalse((self.target / "work/libnr_alloc.dll").exists())
        self.assertFalse((self.target / "work/nr_inproc.dll").exists())
        # Linux users run their own Python; nr-setup gives it NumPy and safetensors.
        self.assertFalse((self.target / "python").exists())
        self.assertIsNone(json.loads((self.target / "release-metadata.json").read_text())["python"])

    def test_linux_release_needs_no_shader_of_the_windows_panel(self):
        # The in-game panel is built for Windows alone, so a Linux build has no menu.spv: the
        # panel's source names it, and only a Windows release may ask for it.
        (self.root / "src/overlay").mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / "src/overlay/nr_menu.c", self.root / "src/overlay/nr_menu.c")
        self.assertIn("menu.spv", release.required_shaders(self.root))
        self.assertNotIn("menu.spv", release.required_shaders(self.root, "linux"))
        release.assemble(self.root, self.target, "linux")
        self.assertFalse((self.target / "work/menu.spv").exists())
        self.assertTrue((self.target / "work/half_probe.spv").is_file())
        with self.assertRaisesRegex(ValueError, "menu.spv"):
            release.assemble(self.root, self.base / "windows package", "windows")

    def test_linux_release_needs_the_32bit_layer(self):
        (self.root / "work/libnr_layer32.so").unlink()
        with self.assertRaisesRegex(ValueError, "libnr_layer32.so"):
            release.assemble(self.root, self.target, "linux")
        self.assertFalse(self.target.exists())

    def test_linux_release_needs_its_own_native_daemon(self):
        (self.root / "work/nr_daemon").unlink()
        with self.assertRaisesRegex(ValueError, r"work[\\/]nr_daemon"):
            release.assemble(self.root, self.target, "linux")
        self.assertFalse(self.target.exists())
        release.assemble(self.root, self.target, "windows")
        self.assertFalse((self.target / "work/nr_daemon").exists())

    def test_windows_requires_the_x64_daemon_and_linux_skips_it(self):
        (self.root / "work/nr_daemon.exe").unlink()
        with self.assertRaisesRegex(ValueError, "nr_daemon[.]exe"):
            release.assemble(self.root, self.target, "windows")
        self.assertFalse(self.target.exists())
        release.assemble(self.root, self.target, "linux")
        self.assertFalse((self.target / "work/nr_daemon.exe").exists())

    def test_windows_wizard_ships_without_git_or_local_profiles(self):
        self.write("work/windows-profile.json", "local paths must stay private")
        self.write("work/windows-wizard/steam-backup.json", "private Steam configuration")
        release.assemble(self.root, self.target, "windows")
        self.assertTrue((self.target / "NR-Setup.cmd").is_file())
        self.assertTrue((self.target / "NR-Setup.exe").is_file())
        # The icon the window shows, beside it.
        self.assertEqual((self.target / "nr-setup.ico").read_text(), "the drawn icon fixture")
        self.assertTrue((self.target / "windows-wizard.ps1").is_file())
        for name in release.WINDOWS_TOOLS:
            self.assertTrue((self.target / "scripts" / name).is_file())
        # Preset B's unpacker lives in scripts/ inside a release beside get_weights.py.
        self.assertEqual((self.target / "scripts/unpack_preset.py").read_bytes(),
                         (self.root / release.UNPACK_PRESET).read_bytes())
        metadata = json.loads((self.target / "release-metadata.json").read_text())
        self.assertEqual(metadata["platform"], "windows")
        self.assertIsNone(metadata["source_commit"])
        self.assertFalse((self.target / "work/windows-profile.json").exists())
        self.assertFalse((self.target / "work/windows-wizard").exists())

    def git(self, root, *arguments):
        result = subprocess.run(["git", "-C", str(root), "-c", "user.name=NR release test",
                                 "-c", "user.email=noreply@github.com", *arguments],
                                capture_output=True, text=True, encoding="utf-8", timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout.strip()

    @unittest.skipUnless(shutil.which("git"), "provenance regression requires Git")
    def test_nested_source_tree_does_not_inherit_parent_repository_commit(self):
        self.git(self.base, "init", "-q")
        self.git(self.base, "commit", "-q", "--allow-empty", "-m", "parent checkout fixture")
        parent_commit = self.git(self.base, "rev-parse", "HEAD")
        self.assertEqual(release.source_commit(self.base), parent_commit)
        self.assertFalse((self.root / ".git").exists())
        self.assertEqual(self.git(self.root, "rev-parse", "HEAD"), parent_commit)
        release.assemble(self.root, self.target, "windows")
        metadata = json.loads((self.target / "release-metadata.json").read_text())
        self.assertIsNone(metadata["source_commit"])

    @unittest.skipUnless(shutil.which("git"), "provenance regression requires Git")
    def test_source_repository_records_its_own_commit(self):
        self.git(self.root, "init", "-q")
        self.git(self.root, "commit", "-q", "--allow-empty", "-m", "source checkout fixture")
        commit = self.git(self.root, "rev-parse", "HEAD")
        release.assemble(self.root, self.target, "windows")
        metadata = json.loads((self.target / "release-metadata.json").read_text())
        self.assertEqual(metadata["source_commit"], commit)

    @unittest.skipUnless(shutil.which("git"), "linked worktree regression requires Git")
    def test_linked_worktree_git_file_records_its_own_commit(self):
        owner = self.base / "git owner"
        owner.mkdir()
        self.git(owner, "init", "-q")
        self.git(owner, "commit", "-q", "--allow-empty", "-m", "worktree owner fixture")
        worktree = self.base / "linked source"
        self.git(owner, "worktree", "add", "-q", "--detach", str(worktree), "HEAD")
        self.assertTrue((worktree / ".git").is_file())
        shutil.copytree(self.root, worktree, dirs_exist_ok=True)
        commit = self.git(worktree, "rev-parse", "HEAD")
        release.assemble(worktree, self.target, "windows")
        metadata = json.loads((self.target / "release-metadata.json").read_text())
        self.assertEqual(metadata["source_commit"], commit)

    def test_windows_release_needs_dxvk_and_the_32bit_layer(self):
        for name in ("work/dxvk/x64/dxgi.dll", "work/nr_layer32.dll", "work/dxvk/LICENSE",
                     "work/nr_vulkan_proxy.dll", "work/nr_vulkan_proxy32.dll", release.XESS_PROXY[0],
                     release.FFX_PROXY[0], release.OPTI_PLUGIN[0], release.XESS_PROBE[0], release.GPU_PROBE[0],
                     "work/python/python.exe",
                     "work/python/Lib/site-packages/numpy/__init__.py", "work/python/LICENSE.txt"):
            path = self.root / name
            saved = path.read_bytes()
            path.unlink()
            with self.assertRaises(ValueError) as caught:
                release.assemble(self.root, self.target, "windows")
            self.assertIn(str(Path(name)), str(caught.exception))
            self.assertFalse(self.target.exists())
            path.write_bytes(saved)
        release.assemble(self.root, self.target, "linux")
        self.assertFalse((self.target / "dxvk").exists())
        self.assertFalse((self.target / release.OPTI_PLUGIN[1]).exists())
        self.assertIsNone(json.loads((self.target / "release-metadata.json").read_text())["dxvk"])

    def test_fetch_dxvk_takes_only_the_pinned_archive(self):
        spec = importlib.util.spec_from_file_location("fetch_dxvk", ROOT / "packaging/release/fetch_dxvk.py")
        fetch = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fetch)
        archive = self.base / "dxvk-9.9.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            for directory in fetch.DIRECTORIES:
                for name in fetch.FILES:
                    data = f"{directory}/{name}".encode()
                    info = tarfile.TarInfo(f"dxvk-9.9/{directory}/{name}")
                    info.size = len(data)
                    tar.addfile(info, io.BytesIO(data))
        pin = self.base / "dxvk.json"
        pin.write_text(json.dumps({"version": "9.9", "url": "https://example.invalid/dxvk-9.9.tar.gz",
                                   "sha256": fetch.sha256(archive)}))
        target = self.base / "work/dxvk"
        fetch.fetch(target, archive, pin)
        self.assertEqual((target / "x32/d3d9.dll").read_bytes(), b"x32/d3d9.dll")
        self.assertEqual((target / "VERSION").read_text().strip(), "9.9")
        self.assertTrue((target / "LICENSE").is_file())
        fetch.fetch(target, self.base / "absent.tar.gz", pin)  # current: the archive is not read
        pin.write_text(json.dumps({"version": "9.8", "url": "unused", "sha256": "0" * 64}))
        with self.assertRaises(ValueError):
            fetch.fetch(target, archive, pin)
        self.assertEqual((target / "VERSION").read_text().strip(), "9.9")

    def test_fetch_python_takes_only_the_pinned_files(self):
        spec = importlib.util.spec_from_file_location("fetch_python", ROOT / "packaging/release/fetch_python.py")
        fetch = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fetch)
        files = self.base / "downloads"
        files.mkdir()

        def zipped(name, members):
            path = files / name
            with zipfile.ZipFile(path, "w") as archive:
                for member, text in members.items():
                    archive.writestr(member, text)
            return path

        def entry(path, **more):
            return {"name": path.name, "url": "https://example.invalid/" + path.name,
                    "sha256": fetch.sha256(path), **more}

        embed = zipped("python-9.9.0-embed-amd64.zip", {"python.exe": "MZ fixture", "LICENSE.txt": "PSF",
                                                        "python399._pth": "python399.zip\n.\n\n#import site\n"})
        numpy_wheel = zipped("numpy-9.9-cp399-cp399-win_amd64.whl", {
            "numpy/__init__.py": "", "numpy-9.9.dist-info/licenses/LICENSE.txt": "BSD"})
        safetensors_wheel = zipped("safetensors-9.9-cp310-abi3-win_amd64.whl", {"safetensors/__init__.py": ""})
        pinned = {"python": entry(embed, version="9.9.0"),
                  "wheels": [entry(numpy_wheel, package="numpy", version="9.9"),
                             entry(safetensors_wheel, package="safetensors", version="9.9")]}
        pin = self.base / "python.json"
        pin.write_text(json.dumps(pinned))
        target = self.base / "work/python"
        fetch.fetch(target, files, pin)
        self.assertEqual((target / "python.exe").read_text(), "MZ fixture")
        # One line more in the ._pth, the folder the wheels went into, as Windows' Python reads it.
        self.assertEqual((target / "python399._pth").read_text().splitlines(),
                         ["python399.zip", ".", "", "#import site", "Lib\\site-packages"])
        self.assertTrue((target / "Lib/site-packages/safetensors/__init__.py").is_file())
        self.assertTrue((target / "Lib/site-packages/numpy-9.9.dist-info/licenses/LICENSE.txt").is_file())
        self.assertEqual(json.loads((target / fetch.MARKER).read_text())["packages"],
                         {"numpy": "9.9", "safetensors": "9.9"})
        fetch.fetch(target, self.base / "absent", pin)  # current: no file is read
        # A file that is not the pinned one is refused, and what was there stays.
        pin.write_text(json.dumps(dict(pinned, wheels=[dict(pinned["wheels"][0], sha256="0" * 64),
                                                       pinned["wheels"][1]])))
        with self.assertRaises(ValueError):
            fetch.fetch(target, files, pin)
        self.assertTrue((target / "Lib/site-packages/numpy/__init__.py").is_file())
        # So is a wheel member pip would place elsewhere, and one that would land outside.
        for member in ("numpy-9.8.data/scripts/f2py.exe", "../outside.py"):
            bad = zipped("numpy-9.8-cp399-cp399-win_amd64.whl", {"numpy/__init__.py": "", member: "x"})
            pin.write_text(json.dumps(dict(pinned, wheels=[entry(bad, package="numpy", version="9.8"),
                                                           pinned["wheels"][1]])))
            with self.subTest(member=member), self.assertRaises(ValueError):
                fetch.fetch(target, files, pin)
        self.assertFalse((self.base / "work/outside.py").exists())
        self.assertEqual(json.loads((target / fetch.MARKER).read_text())["packages"]["numpy"], "9.9")

    def test_missing_runtime_fails_before_creating_a_release(self):
        for name in ("work/libxmx.dll", "work/libnr_image.dll", "work/libnr_alloc.dll",
                     "work/half_probe.spv", "work/gemm_staged.spv",
                     "work/mlx-dlss/python/mlxdlss/features.py",
                     "work/mlx-dlss/python/mlxdlss/tools/extract_dlssnr_weights.py",
                     "work/mlx-dlss/python/mlxdlss/tools/unpack_dlssnr_weights.py"):
            with self.subTest(missing=name):
                path = self.root / name
                saved = path.read_bytes()
                path.unlink()
                try:
                    with self.assertRaisesRegex(ValueError, "Incomplete build") as error:
                        release.assemble(self.root, self.target, "windows")
                    self.assertIn(str(Path(name)), str(error.exception))
                    self.assertFalse(self.target.exists())
                finally:
                    path.write_bytes(saved)

    def test_nonempty_destination_is_preserved(self):
        self.target.mkdir()
        sentinel = self.target / "nvngx_dlssnr.dll"
        sentinel.write_bytes(b"user-owned file")
        with self.assertRaisesRegex(ValueError, "new or empty"):
            release.assemble(self.root, self.target, "windows")
        self.assertEqual(sentinel.read_bytes(), b"user-owned file")
        # By name: MSYS2's Python joins iterdir()'s entries with "\" and the target with "/",
        # and the two paths then compare unequal although they name the same file.
        self.assertEqual([path.name for path in self.target.iterdir()], [sentinel.name])

    def test_missing_shared_controls_catalogue_refuses_release(self):
        (self.root / "src/daemon/nr_knobs.py").unlink()
        with self.assertRaisesRegex(ValueError, "nr_knobs"):
            release.assemble(self.root, self.target, "windows")
        self.assertFalse(self.target.exists())

    def test_licences_named_by_notice_and_by_shipped_sources_are_packaged(self):
        """`licenses/` and ImGui's notice travel with the package, not just with the checkout.

        `src/gpu/publish.glsl` and `src/bench/e4m3_probe.comp` are both shipped and both cite
        `licenses/rdna3-e4m3-MIT.txt`; the layer links ImGui. A release carrying neither is a
        package whose own sources point at a file it does not contain.
        """
        release.assemble(self.root, self.target, "windows")
        for _, destination in release.LICENCES:
            path = self.target / destination
            self.assertTrue(path.is_file(), destination)
            self.assertIn("licence fixture", path.read_text())

    def test_a_fetch_stub_is_refused_rather_than_packaged(self):
        """A placeholder file passes is_file() and is not the file it claims to be.

        `work/dxvk` and `work/mlx-dlss/LICENSE` are written by fetch_dxvk.py and get_weights.py.
        A checkout where those have not run holds short stubs, and a release built from it
        shipped a DXVK no game can load and a licence that is not MLX-DLSS's.
        """
        for name in ("work/dxvk/x64/d3d11.dll", "work/mlx-dlss/LICENSE"):
            with self.subTest(stub=name):
                path = self.root / name
                saved = path.read_bytes()
                path.write_text("placeholder for " + name + " - another script supplies it\n",
                                encoding="utf-8")
                try:
                    with self.assertRaisesRegex(ValueError, "placeholder stubs") as error:
                        release.assemble(self.root, self.target, "windows")
                    self.assertIn(str(Path(name)), str(error.exception))
                    self.assertFalse(self.target.exists())
                finally:
                    path.write_bytes(saved)
        release.assemble(self.root, self.target, "windows")

    def test_source_overlap_is_refused(self):
        for name in ("src/release", "work/release", "packaging/release_out", "tools/release", "tests/release"):
            with self.subTest(destination=name):
                with self.assertRaisesRegex(ValueError, "overlaps"):
                    release.assemble(self.root, self.root / name, "linux")

    def test_copy_failure_does_not_leave_a_release(self):
        with mock.patch.object(release.shutil, "copy2", side_effect=OSError("copy failed")):
            with self.assertRaisesRegex(OSError, "copy failed"):
                release.assemble(self.root, self.target, "linux")
        self.assertFalse(self.target.exists())
        self.assertFalse(list(self.base.glob(".nr-release-*")))

    def test_a_release_hands_out_nothing_others_may_write(self):
        # copytree and copy2 carry the checkout's modes along: a folder anyone could write to
        # there stayed so in the Linux archive, where an extraction by root keeps it.
        for mode, want in ((stat.S_IFDIR | 0o777, 0o755), (stat.S_IFDIR | 0o700, 0o755),
                           (stat.S_IFREG | 0o777, 0o755), (stat.S_IFREG | 0o744, 0o755),
                           (stat.S_IFREG | 0o666, 0o644), (stat.S_IFREG | 0o600, 0o644)):
            self.assertEqual(release.release_mode(mode), want, oct(mode))
        if os.name == "nt":
            return                               # NTFS keeps no group or other bits
        os.chmod(self.root / "src/engine", 0o777)
        os.chmod(self.root / "src/engine/xmx.py", 0o666)
        release.assemble(self.root, self.target, "linux")
        for path in (self.target, *self.target.rglob("*")):
            if not path.is_symlink():
                self.assertFalse(path.stat().st_mode & 0o022, path)
        self.assertEqual(stat.S_IMODE((self.target / "src/engine").stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE((self.target / "src/engine/xmx.py").stat().st_mode), 0o644)
        for name in (*release.LINUX_TOOLS, "work/" + release.LINUX_DAEMON):
            self.assertEqual(stat.S_IMODE((self.target / name).stat().st_mode), 0o755, name)

    def test_the_gpu_report_names_its_passes_inside_a_release(self):
        """nr_gpu_probe.exe runs the release's src/cli/gpu_report_network.py, whose per-pass
        profile names each pass. The names were imported from tools/bench/frame_profile.py,
        which no release carries, so a player's report printed its timings and then "not
        measured: ModuleNotFoundError". Name a profile's passes inside assembled packages, with
        nothing of the checkout on the path, as the checkout names them."""
        names = ["src/cli/gpu_report_network.py", "src/ref/nr_topology.py",
                 "src/engine/profile_kinds.py"]
        names += [f"src/engine/shaders/{name}.comp" for name in
                  ("resident", "attention", "window_attention", "window_block", "global_attention")]
        for name in names:
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, self.root / name)
        spec = importlib.util.spec_from_file_location("profile_kinds",
                                                      ROOT / "src/engine/profile_kinds.py")
        kinds = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(kinds)
        unary, row = min(kinds.UNARY), min(kinds.ROW)
        profile = (f"({{('gemm', 31): (9.0, 3), ('unary', {unary}): (6.0, 30), "
                   f"('row', {row}): (3.0, 9)}}, 3)")
        code = ("import json, sys; sys.path.insert(0, sys.argv[1]); import gpu_report_network; "
                f"print(json.dumps(gpu_report_network.pass_rows({profile}, 8)))")
        for platform in ("linux", "windows"):
            with self.subTest(platform=platform):
                target = self.base / f"{platform} package"
                release.assemble(self.root, target, platform)
                got = subprocess.run([sys.executable, "-I", "-c", code, str(target / "src/cli")],
                                     capture_output=True, text=True, timeout=60, cwd=self.base)
                self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
                rows, device, passes = json.loads(got.stdout)
                self.assertEqual([name for _, _, name in rows],
                                 ["ffn fused", kinds.label("unary", unary), kinds.label("row", row)])
                self.assertEqual((device, passes), (6.0, 14.0))

    def test_every_released_module_imports_only_what_a_release_carries(self):
        """The checks run in the checkout, where every folder is, so a shipped module that imports
        one left behind fails only when a player runs it, as the GPU report's pass names from
        tools/bench/ did. Each import in a module a release ships names one the release carries,
        the standard library, NumPy or safetensors, or sits in a `try` that does without it."""
        modules = [path for name in (*release.SOURCE_DIRS, "overlay")
                   for path in sorted((ROOT / "src" / name).rglob("*.py"))]
        # nr-ctl, nr-panel and nr-toggle are Python without a suffix.
        modules += [path for path in sorted((ROOT / "src/cli").iterdir())
                    if path.is_file() and not path.suffix
                    and b"python" in path.read_bytes().split(b"\n", 1)[0]]
        modules += [ROOT / name for name in ("packaging/release/get_weights.py",
                                             "packaging/release/nr_weights.py",
                                             release.UNPACK_PRESET)]
        modules += [ROOT / "packaging/windows" / name for name in release.WINDOWS_TOOLS]
        known = ({path.stem for path in modules} | {"mlxdlss", "__future__", "numpy", "safetensors"}
                 | set(sys.stdlib_module_names))

        def tolerated(handlers):
            for handler in handlers:
                if handler.type is None:
                    return True
                caught = {getattr(node, "id", None)
                          for node in getattr(handler.type, "elts", [handler.type])}
                if caught & {"ImportError", "ModuleNotFoundError", "Exception"}:
                    return True
            return False

        def imports(node, optional=False):
            if isinstance(node, ast.Try):
                for child in node.body:
                    yield from imports(child, optional or tolerated(node.handlers))
                for child in (*node.handlers, *node.orelse, *node.finalbody):
                    yield from imports(child, optional)
                return
            if isinstance(node, ast.Import):
                for alias in node.names:
                    yield alias.name.split(".")[0], node.lineno, optional
            elif isinstance(node, ast.ImportFrom) and not node.level and node.module:
                yield node.module.split(".")[0], node.lineno, optional
            for child in ast.iter_child_nodes(node):
                yield from imports(child, optional)

        self.assertGreater(len(modules), 40)
        missing = [f"{path.relative_to(ROOT).as_posix()}:{line} imports {name}"
                   for path in modules
                   for name, line, optional in imports(ast.parse(path.read_text(encoding="utf-8")))
                   if name not in known and not optional]
        self.assertEqual(missing, [])

    def test_windows_cli_fails_on_missing_allocator_without_success_message(self):
        (self.root / "work/libnr_alloc.dll").unlink()
        got = self.cli("packaging/release/build_release.py", self.target, "--platform", "windows")
        self.assertEqual(got.returncode, 3, got.stdout + got.stderr)
        self.assertIn("libnr_alloc.dll", got.stderr)
        self.assertNotIn("Done.", got.stdout)
        self.assertFalse(self.target.exists())

    @unittest.skipIf(os.name == "nt", "Linux deploy wrapper needs bash")
    def test_linux_deploy_release_works_without_game_or_weights(self):
        got = self.cli("packaging/linux/deploy.sh", "--release", self.target, "--skip-build", "--skip-weights")
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        self.assertTrue((self.target / "work/libnr_layer.so").is_file())
        self.assertFalse((self.target / "work/mlxw").exists())

    # ---- nr-setup and nr-run, Linux's two commands, against a release assembled from fixtures.

    def linux_release(self):
        """A Linux release whose nr-setup can import the weights table and write real manifests."""
        for name in ("src/ref/nr_weight_models.py", "src/layer/prepare_layer.py"):
            shutil.copy2(ROOT / name, self.root / name)
        release.assemble(self.root, self.target, "linux")
        return self.target

    def fake_python(self, listening=False):
        """An interpreter that says it has NumPy and safetensors, passes the GPU check, extracts
        both networks from any file, records a daemon start and then waits as a daemon does, and
        hands everything else (prepare_layer.py, nr-run's socket check) to this Python."""
        script = self.base / "python (fixture)"
        script.write_text(
            "#!" + sys.executable + "\n"
            "import json, os, sys, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "if args[:1] == ['-c'] and 'safetensors' in args[1]:\n"
            "    print('3.12 2.1.0 0.5.3'); sys.exit(0)\n"
            "if args[:1] == ['-']:\n"
            f"    sys.exit(0 if {listening!r} else 1)\n"
            "if args and args[0].endswith('nr_daemon.py') and '--device-probe' in args:\n"
            "    Path(os.environ['NR_TEST_REPORT'] + '.pyprobe').write_text(json.dumps(args))\n"
            "    print('matrix shape: float16 8x16x16 into float32 exact on 8192 of 8192 values')\n"
            "    sys.exit(0)\n"
            "if args and args[0].endswith('get_weights.py'):\n"
            "    work = Path(args[args.index('--work-dir') + 1])\n"
            "    (work / 'mlxw').mkdir(parents=True, exist_ok=True)\n"
            "    for name in ('dlssnr-logical.safetensors', 'dlssnr-b-logical.safetensors'):\n"
            "        (work / 'mlxw' / name).write_bytes(b'fixture')\n"
            "    Path(os.environ['NR_TEST_REPORT'] + '.weights').write_text(json.dumps(args))\n"
            "    sys.exit(0)\n"
            "if args and args[0].endswith('nr_daemon.py'):\n"
            "    keys = ('NR_ROOT', 'NR_SETTINGS', 'NR_LAYER_LOG', 'LD_PRELOAD', 'NR_GPU_TRANSPORT')\n"
            "    Path(os.environ['NR_TEST_REPORT'] + '.daemon').write_text(json.dumps(\n"
            "        {'argv': args, 'pid': os.getpid(), **{k: os.environ.get(k) for k in keys}}))\n"
            "    time.sleep(60); sys.exit(0)\n"
            "os.execv(sys.executable, [sys.executable] + args)\n")
        script.chmod(0o755)
        return script

    def fake_daemon(self, probe="pass"):
        """The daemon in C at the release's work/nr_daemon. Its device probe passes, fails, or
        cannot start, the dynamic loader saying why: a library missing (`no-library`, exit 127)
        or a glibc too old (`old-glibc`, exit 1). Started as a daemon, it records how and waits."""
        native = self.target / "work/nr_daemon"
        native.write_text(
            "#!" + sys.executable + "\n"
            "import json, os, sys, time\n"
            "args, report = sys.argv[1:], os.environ['NR_TEST_REPORT']\n"
            "if '--device-probe' in args:\n"
            "    open(report + '.cprobe', 'w').write(json.dumps(args))\n"
            f"    probe = {probe!r}\n"
            "    if probe == 'no-library':\n"
            "        print(sys.argv[0] + ': error while loading shared libraries: libvulkan.so.1: '\n"
            "              'cannot open shared object file: No such file or directory', file=sys.stderr)\n"
            "        sys.exit(127)\n"
            "    if probe == 'old-glibc':\n"
            "        print(sys.argv[0] + ': /lib/x86_64-linux-gnu/libc.so.6: version '"
            "              + chr(96) + 'GLIBC_2.38' + chr(39) + ' not found (required by '"
            "              + sys.argv[0] + ')', file=sys.stderr)\n"
            "        sys.exit(1)\n"
            "    good = '8192' if probe == 'pass' else '17'\n"
            "    print('matrix shape: float16 8x16x16 into float32 exact on ' + good + ' of 8192 values')\n"
            "    sys.exit(0 if probe == 'pass' else 1)\n"
            "keys = ('NR_ROOT', 'NR_SETTINGS', 'NR_LAYER_LOG', 'LD_PRELOAD', 'NR_GPU_TRANSPORT',\n"
            "        'NR_LAYER_GPU_ASYNC', 'XMX_QUEUE_FAMILY', 'XMX_OPENCL',\n"
            "        'ENABLE_NR_LAYER', 'DISABLE_NR_LAYER', 'VK_INSTANCE_LAYERS')\n"
            "open(report + '.daemon', 'w').write(json.dumps(\n"
            "    {'argv': sys.argv, 'pid': os.getpid(), **{k: os.environ.get(k) for k in keys}}))\n"
            "time.sleep(60)\n")
        native.chmod(0o755)
        return native

    def run_setup(self, *args, python=None):
        environment = {**os.environ, "NR_TEST_REPORT": str(self.base / "report")}
        command = [str(self.target / "nr-setup"), *map(str, args)]
        if python:
            command += ["--python", str(python)]
        return subprocess.run(command, capture_output=True, text=True, timeout=60, env=environment)

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_extracts_writes_the_manifests_and_names_nr_run(self):
        target = self.linux_release()
        self.fake_daemon("pass")
        python = self.fake_python()
        dll = self.base / "own files (input)" / "nvngx_dlssnr.dll"
        dll.parent.mkdir()
        dll.write_bytes(b"fixture, not a vendor DLL")
        got = self.run_setup("--dll", dll, python=python)
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        extraction = json.loads((self.base / "report.weights").read_text())
        self.assertEqual(extraction[1:], [str(dll), "--work-dir", str(target / "work")])
        for arch, library, manifest in (("64", "libnr_layer.so", "VkLayer_dlss_nr.json"),
                                        ("32", "libnr_layer32.so", "VkLayer_dlss_nr32.json")):
            layer = json.loads((target / "work/layer" / manifest).read_text())["layer"]
            self.assertEqual(layer["library_path"], str(target / "work" / library))
            self.assertEqual(layer["library_arch"], arch)
        values = dict(line.split("=", 1) for line in
                      (target / "work/nr-linux.env").read_text().splitlines() if "=" in line)
        # Both networks came out, so B, the faster: the setup window's choice is not here to ask.
        # The daemon in C, whose own check ran; the Python daemon's did not.
        self.assertEqual(values, {"NR_PYTHON": str(python), "NR_PRESET": "B", "NR_DAEMON_NATIVE": "1"})
        self.assertEqual(json.loads((self.base / "report.cprobe").read_text()),
                         ["--device-probe", "--root", str(target)])
        self.assertFalse((self.base / "report.pyprobe").exists())
        self.assertIn(str(target / "nr-run") + " %command%", got.stdout.replace("'", ""))

        again = self.run_setup("--preset", "A", python=python)
        self.assertEqual(again.returncode, 0, again.stdout + again.stderr)
        self.assertIn("NR_PRESET=A", (target / "work/nr-linux.env").read_text())

    def weights_fixture(self, target):
        for name in ("dlssnr-logical.safetensors", "dlssnr-b-logical.safetensors"):
            (target / "work/mlxw").mkdir(parents=True, exist_ok=True)
            (target / "work/mlxw" / name).write_bytes(b"fixture")

    def env_of(self, target):
        return dict(line.split("=", 1) for line in
                    (target / "work/nr-linux.env").read_text().splitlines() if "=" in line)

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_takes_the_python_daemon_where_the_c_one_cannot_start(self):
        target = self.linux_release()
        self.weights_fixture(target)
        python = self.fake_python()
        # The loader's own words: a library missing, or a glibc older than the build's.
        for why in ("no-library", "old-glibc"):
            with self.subTest(why=why):
                self.fake_daemon(why)
                for leftover in (target / "work/nr-linux.env", self.base / "report.pyprobe"):
                    leftover.unlink(missing_ok=True)
                got = self.run_setup(python=python)
                self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
                self.assertIn("the daemon in C does not start on this system", got.stdout)
                self.assertTrue((self.base / "report.pyprobe").is_file(), "the Python one's check")
                self.assertEqual(self.env_of(target)["NR_DAEMON_NATIVE"], "0")
        # Kept by a later nr-setup, as a network is; --daemon c tries the one in C again.
        self.fake_daemon("pass")
        self.assertEqual(self.run_setup(python=python).returncode, 0)
        self.assertEqual(self.env_of(target)["NR_DAEMON_NATIVE"], "0")
        got = self.run_setup("--daemon", "c", python=python)
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        self.assertEqual(self.env_of(target)["NR_DAEMON_NATIVE"], "1")

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_fails_where_the_c_daemons_check_fails(self):
        # A daemon in C that starts and finds the GPU wrong: the GPU is wrong, and the Python
        # daemon, which checks the same, is not tried.
        target = self.linux_release()
        self.weights_fixture(target)
        self.fake_daemon("fail")
        got = self.run_setup(python=self.fake_python())
        self.assertEqual(got.returncode, 1, got.stdout + got.stderr)
        self.assertIn("the GPU check FAILED", got.stdout)
        self.assertIn("exact on 17 of 8192", got.stdout)
        self.assertFalse((self.base / "report.pyprobe").exists())

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_takes_the_python_daemon_when_told(self):
        target = self.linux_release()
        self.weights_fixture(target)
        self.fake_daemon("pass")
        got = self.run_setup("--daemon", "python", python=self.fake_python())
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        self.assertEqual(self.env_of(target)["NR_DAEMON_NATIVE"], "0")
        self.assertTrue((self.base / "report.pyprobe").is_file())
        self.assertFalse((self.base / "report.cprobe").exists())

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_without_weights_asks_for_the_dll_and_writes_nothing(self):
        target = self.linux_release()
        got = self.run_setup(python=self.fake_python())
        self.assertNotEqual(got.returncode, 0)
        self.assertIn("--dll", got.stdout + got.stderr)
        self.assertFalse((target / "work/nr-linux.env").exists())

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_check_changes_nothing(self):
        target = self.linux_release()
        got = self.run_setup("--check", python=self.fake_python())
        self.assertEqual(got.returncode, 1, got.stdout + got.stderr)
        self.assertFalse((target / "work/nr-linux.env").exists())
        self.assertFalse((target / "work/layer").exists())

    def run_nr_run(self, *game, listening=False, extra=None, launcher_args=()):
        python = self.fake_python(listening)
        game_script = self.base / "game (fixture).py"
        game_script.write_text(
            "#!" + sys.executable + "\n"
            "import json, os, sys, time\n"
            "# A game outlives its daemon's start; this one would not without waiting for it.\n"
            "deadline = time.monotonic() + 10\n"
            "while os.environ.get('NR_TEST_EXPECT_DAEMON') and time.monotonic() < deadline \\\n"
            "        and not os.path.exists(os.environ['NR_TEST_REPORT'] + '.daemon'):\n"
            "    time.sleep(0.05)\n"
            "keys = ('VK_LAYER_PATH', 'VK_INSTANCE_LAYERS', 'ENABLE_NR_LAYER', 'NR_LAYER_LIVE',\n"
            "        'NR_LAYER_SOCKET', 'NR_LAYER_TRIGGER', 'NR_SETTINGS', 'NR_ROOT', 'LD_PRELOAD',\n"
            "        'NR_GPU_TRANSPORT', 'NR_LAYER_GPU_ASYNC', 'XMX_QUEUE_FAMILY', 'XMX_OPENCL')\n"
            "open(os.environ['NR_TEST_REPORT'] + '.game', 'w').write(json.dumps(\n"
            "    {'argv': sys.argv[1:], **{k: os.environ.get(k) for k in keys}}))\n"
            "sys.exit(7)\n")
        game_script.chmod(0o755)
        environment = {key: value for key, value in os.environ.items()
                       if not key.startswith(("NR_", "VK_", "XMX_"))}
        environment.update(NR_PYTHON=str(python), NR_TEST_REPORT=str(self.base / "report"),
                           NR_LAYER_TRIGGER=str(self.base / "trigger"),
                           NR_LAYER_SOCKET=str(self.base / "nr.sock"), **(extra or {}))
        return subprocess.run([str(self.target / "nr-run"), *launcher_args, str(game_script), *game],
                              capture_output=True, text=True, timeout=60, env=environment)

    def set_up_release_for_nr_run(self):
        target = self.linux_release()
        self.fake_daemon("pass")
        (target / "work/nr-linux.env").write_text("NR_PRESET=B\nNR_PYTHON=/nowhere/python\n")
        return target

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_gives_the_game_the_layer_and_starts_and_ends_the_daemon(self):
        target = self.set_up_release_for_nr_run()
        got = self.run_nr_run("--fullscreen", "two words",
                              extra={"NR_TEST_EXPECT_DAEMON": "1", "LD_PRELOAD": "/steam/overlay.so"})
        # The game's own exit status comes back to Steam.
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        self.assertEqual(game["argv"], ["--fullscreen", "two words"])
        self.assertEqual(game["VK_LAYER_PATH"].split(":")[0], str(target / "work/layer"))
        self.assertIn("VK_LAYER_dlssnr_intel", game["VK_INSTANCE_LAYERS"].split(":"))
        self.assertEqual((game["ENABLE_NR_LAYER"], game["NR_LAYER_LIVE"]), ("1", "1"))
        self.assertEqual(game["NR_GPU_TRANSPORT"], "1")
        self.assertEqual(game["NR_LAYER_SOCKET"], str(self.base / "nr.sock"))
        self.assertEqual(game["NR_SETTINGS"], str(target / "work/nr_settings.json"))
        self.assertTrue((self.base / "trigger").exists(), "NR is on from the first frame")
        # The manifests it wrote name this release's layers, as nr-setup's do.
        layer = json.loads((target / "work/layer/VkLayer_dlss_nr.json").read_text())["layer"]
        self.assertEqual(layer["library_path"], str(target / "work/libnr_layer.so"))
        # The daemon in C, as the env file says nothing of a daemon.
        daemon = json.loads((self.base / "report.daemon").read_text())
        argv = daemon["argv"]
        self.assertEqual(argv[0], str(target / "work/nr_daemon"))
        self.assertEqual(argv[argv.index("--root") + 1], str(target))
        self.assertEqual(argv[argv.index("--settings") + 1], str(target / "work/nr_settings.json"))
        self.assertEqual(argv[argv.index("--socket") + 1], str(self.base / "nr.sock"))
        # The env file's network.
        self.assertEqual(argv[argv.index("--preset") + 1], "B")
        self.assertEqual(daemon["NR_LAYER_LOG"], str(target / "work/nr_daemon.log"))
        self.assertEqual(daemon["NR_GPU_TRANSPORT"], "1")
        # Steam's overlay is the game's, not the daemon's, and no program on the way to the
        # daemon loads it either: each would write an ld.so error into the daemon's log.
        # Vulkan layer env vars are also stripped from the daemon so it does not load libnr_layer.so.
        self.assertIsNone(daemon["LD_PRELOAD"])
        self.assertIsNone(daemon["ENABLE_NR_LAYER"])
        self.assertIsNone(daemon["VK_INSTANCE_LAYERS"])
        self.assertEqual(daemon["DISABLE_NR_LAYER"], "1")
        self.assertEqual(game["LD_PRELOAD"], "/steam/overlay.so")
        self.assertNotIn("ld.so", (target / "work/nr_daemon.log").read_text())
        # The daemon this started ended with the game.
        deadline = time.monotonic() + 5
        while Path(f"/proc/{daemon['pid']}").exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertFalse(Path(f"/proc/{daemon['pid']}").exists(), "the daemon outlived the game")

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_starts_the_python_daemon_when_told(self):
        target = self.set_up_release_for_nr_run()
        # In the game's environment ...
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1", "NR_DAEMON_NATIVE": "0",
                                     "LD_PRELOAD": "/steam/overlay.so"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        daemon = json.loads((self.base / "report.daemon").read_text())
        argv = daemon["argv"]
        self.assertEqual(argv[0], str(target / "src/daemon/nr_daemon.py"))
        self.assertEqual(argv[argv.index("--root") + 1], str(target))
        self.assertEqual(argv[argv.index("--settings") + 1], str(target / "work/nr_settings.json"))
        self.assertEqual(argv[argv.index("--socket") + 1], str(self.base / "nr.sock"))
        self.assertEqual(argv[argv.index("--preset") + 1], "B")
        self.assertIsNone(daemon["LD_PRELOAD"])
        # ... or in nr-setup's file, which says so where the one in C does not start.
        (self.base / "report.daemon").unlink()
        (target / "work/nr-linux.env").write_text("NR_PRESET=B\nNR_DAEMON_NATIVE=0\n")
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual(daemon["argv"][0], str(target / "src/daemon/nr_daemon.py"))

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_respects_gpu_transport_off_from_env_or_config(self):
        target = self.set_up_release_for_nr_run()
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1", "NR_GPU_TRANSPORT": "0"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual((game["NR_GPU_TRANSPORT"], daemon["NR_GPU_TRANSPORT"]), ("0", "0"))
        (self.base / "report.daemon").unlink()
        (target / "work/nr-linux.env").write_text("NR_PRESET=B\nNR_GPU_TRANSPORT=0\n")
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual((game["NR_GPU_TRANSPORT"], daemon["NR_GPU_TRANSPORT"]), ("0", "0"))

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_takes_the_python_daemon_where_the_c_one_is_not_there(self):
        target = self.set_up_release_for_nr_run()
        (target / "work/nr_daemon").unlink()
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        self.assertIn("not there", got.stderr)
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual(daemon["argv"][0], str(target / "src/daemon/nr_daemon.py"))

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_respects_gpu_transport_off_from_env_or_config(self):
        target = self.set_up_release_for_nr_run()
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1", "NR_GPU_TRANSPORT": "0"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual((game["NR_GPU_TRANSPORT"], daemon["NR_GPU_TRANSPORT"]), ("0", "0"))
        (self.base / "report.daemon").unlink()
        (target / "work/nr-linux.env").write_text("NR_PRESET=B\nNR_GPU_TRANSPORT=0\n")
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual((game["NR_GPU_TRANSPORT"], daemon["NR_GPU_TRANSPORT"]), ("0", "0"))

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_leaves_a_running_daemon_alone_and_can_start_with_nr_off(self):
        self.set_up_release_for_nr_run()
        got = self.run_nr_run(listening=True, extra={"NR_START": "off"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        self.assertTrue((self.base / "report.game").is_file())
        self.assertFalse((self.base / "report.daemon").exists())
        self.assertFalse((self.base / "trigger").exists())

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_writes_the_manifests_again_for_a_moved_release(self):
        target = self.set_up_release_for_nr_run()
        (target / "work/layer").mkdir()
        stale = {"layer": {"library_path": "/where/it/was/work/libnr_layer.so"}}
        (target / "work/layer/VkLayer_dlss_nr.json").write_text(json.dumps(stale))
        got = self.run_nr_run(listening=True)
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        layer = json.loads((target / "work/layer/VkLayer_dlss_nr.json").read_text())["layer"]
        self.assertEqual(layer["library_path"], str(target / "work/libnr_layer.so"))

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_starts_the_game_without_nr_where_setup_has_not_run(self):
        self.linux_release()
        got = self.run_nr_run()
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        self.assertIn("nr-setup", got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        self.assertIsNone(game["ENABLE_NR_LAYER"])
        self.assertFalse((self.base / "report.daemon").exists())

    @unittest.skipIf(os.name == "nt", "Linux's setup")
    def test_linux_setup_backend_and_async_flags(self):
        target = self.linux_release()
        self.weights_fixture(target)
        self.fake_daemon("pass")
        python = self.fake_python()
        got = self.run_setup("--backend", "opencl", "--async", python=python)
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        env = self.env_of(target)
        self.assertEqual(env["XMX_OPENCL"], "1")
        self.assertEqual(env["NR_LAYER_GPU_ASYNC"], "1")
        self.assertEqual(env["XMX_QUEUE_FAMILY"], "compute")
        self.assertIn("OpenCL Xe2 (exact), async present", got.stdout)
        # Re-running nr-setup without those flags preserves them.
        again = self.run_setup(python=python)
        self.assertEqual(again.returncode, 0, again.stdout + again.stderr)
        self.assertEqual(self.env_of(target)["XMX_OPENCL"], "1")
        self.assertEqual(self.env_of(target)["NR_LAYER_GPU_ASYNC"], "1")
        # Switching to opencl-fast updates XMX_OPENCL.
        fast = self.run_setup("--backend", "opencl-fast", python=python)
        self.assertEqual(fast.returncode, 0, fast.stdout + fast.stderr)
        self.assertEqual(self.env_of(target)["XMX_OPENCL"], "fast")
        # Returning to Vulkan + sync removes the optional keys cleanly.
        back = self.run_setup("--backend", "vulkan", "--sync", python=python)
        self.assertEqual(back.returncode, 0, back.stdout + back.stderr)
        env_back = self.env_of(target)
        self.assertNotIn("XMX_OPENCL", env_back)
        self.assertNotIn("NR_LAYER_GPU_ASYNC", env_back)
        self.assertNotIn("XMX_QUEUE_FAMILY", env_back)

    @unittest.skipIf(os.name == "nt", "Linux's launcher")
    def test_nr_run_opencl_and_async_flags_and_overrides(self):
        target = self.set_up_release_for_nr_run()
        # Explicit --opencl --async sets XMX_OPENCL=1, NR_LAYER_GPU_ASYNC=1, XMX_QUEUE_FAMILY=compute
        # without touching game arguments after the game executable.
        got = self.run_nr_run("--fullscreen", extra={"NR_TEST_EXPECT_DAEMON": "1"},
                              launcher_args=("--opencl", "--async"))
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual(game["argv"], ["--fullscreen"])
        self.assertEqual((game["XMX_OPENCL"], daemon["XMX_OPENCL"]), ("1", "1"))
        self.assertEqual((game["NR_LAYER_GPU_ASYNC"], daemon["NR_LAYER_GPU_ASYNC"]), ("1", "1"))
        self.assertEqual((game["XMX_QUEUE_FAMILY"], daemon["XMX_QUEUE_FAMILY"]), ("compute", "compute"))
        # Explicit --vulkan --sync overrides OpenCL + async saved in work/nr-linux.env.
        (self.base / "report.daemon").unlink()
        (target / "work/nr-linux.env").write_text(
            "NR_PRESET=B\nXMX_OPENCL=1\nNR_LAYER_GPU_ASYNC=1\nXMX_QUEUE_FAMILY=compute\n")
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1"},
                              launcher_args=("--vulkan", "--sync"))
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        game = json.loads((self.base / "report.game").read_text())
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual((game["XMX_OPENCL"], daemon["XMX_OPENCL"]), ("0", "0"))
        self.assertEqual((game["NR_LAYER_GPU_ASYNC"], daemon["NR_LAYER_GPU_ASYNC"]), ("0", "0"))
        # NR_LAYER_GPU_ASYNC=1 via environment automatically defaults XMX_QUEUE_FAMILY=compute.
        (self.base / "report.daemon").unlink()
        (target / "work/nr-linux.env").write_text("NR_PRESET=B\n")
        got = self.run_nr_run(extra={"NR_TEST_EXPECT_DAEMON": "1", "NR_LAYER_GPU_ASYNC": "1"})
        self.assertEqual(got.returncode, 7, got.stdout + got.stderr)
        daemon = json.loads((self.base / "report.daemon").read_text())
        self.assertEqual(daemon["XMX_QUEUE_FAMILY"], "compute")
        # --help exits 0; unknown option before game command exits 2.
        h = subprocess.run([str(target / "nr-run"), "--help"], capture_output=True, text=True, timeout=15)
        self.assertEqual(h.returncode, 0, h.stdout + h.stderr)
        self.assertIn("--opencl", h.stderr)
        bad = subprocess.run([str(target / "nr-run"), "--bogus-flag", "true"],
                             capture_output=True, text=True, timeout=15)
        self.assertEqual(bad.returncode, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
