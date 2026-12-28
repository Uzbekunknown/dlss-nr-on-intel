#!/usr/bin/env python3
"""The setup window's list of games (`game_library.py`): each launcher's records, read from
fixtures shaped as the launchers write them, and what a game's files say about its APIs, its
upscalers and NR's way in. A stand-in replaces the registry, so this runs on Linux too."""
import json
import os
import shutil
from pathlib import Path
import sys
import tempfile
import time
import unittest

_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(_ROOT / "packaging" / "windows"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import game_library as library  # noqa: E402
from test_windows_wizard import write_pe, write_pe_importing  # noqa: E402

ICON_HASH = "0123456789abcdef0123456789abcdef01234567"


class FakeRegistry:
    """{(hive, view): {path: {name: value}}}; paths and names in any case, as Windows reads them."""

    def __init__(self, keys=None):
        self.keys = {}
        for (hive, view), paths in (keys or {}).items():
            for path, values in paths.items():
                self.add(hive, path, values, view)

    def add(self, hive, path, values, view=64):
        self.keys.setdefault((hive, view), {})[path] = values

    def values(self, hive, path, view=64):
        for key, values in self.keys.get((hive, view), {}).items():
            if key.lower() == path.lower():
                return dict(values)
        return None

    def subkeys(self, hive, path, view=64):
        prefix = path.lower() + "\\"
        return sorted({key[len(prefix):].split("\\")[0] for key in self.keys.get((hive, view), {})
                       if key.lower().startswith(prefix)})


def write_vdf(path, text):
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_text(text, encoding="utf-8")


def steam_manifest(library_folder, app, name, folder, flags=4):
    write_vdf(Path(library_folder) / "steamapps" / f"appmanifest_{app}.acf",
              f'"AppState"\n{{\n\t"appid"\t\t"{app}"\n\t"name"\t\t"{name}"\n\t"StateFlags"\t\t"{flags}"\n'
              f'\t"installdir"\t\t"{folder}"\n}}\n')
    game = Path(library_folder) / "steamapps" / "common" / folder
    game.mkdir(parents=True, exist_ok=True)
    return game


class LibraryFixture(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.base = Path(self.temporary.name)
        self.registry = FakeRegistry()
        self.environment = {}

    def tearDown(self):
        self.temporary.cleanup()

    def find(self, refresh=True, root=None, roots=()):
        result = library.find_games(root, refresh=refresh, registry=self.registry,
                                    environment=self.environment, roots=list(roots))
        self.assertEqual(result["errors"], [])
        return result

    def game(self, result, name):
        games = [game for game in result["games"] if game["name"] == name]
        self.assertEqual(len(games), 1, [game["name"] for game in result["games"]])
        return games[0]

    def ways(self, game):
        return [(way["api"], way["via"], Path(way["exe"]).name) for way in game["ways"]]


class ValveFormatTests(unittest.TestCase):
    def test_nested_values_and_escapes(self):
        parsed = library.vdf('"libraryfolders"\n{\n\t"0"\n\t{\n\t\t"path"\t\t"C:\\\\Program Files (x86)\\\\Steam"\n'
                             '\t\t"apps"\n\t\t{\n\t\t\t"730"\t\t"1"\n\t\t}\n\t}\n\t"1"\t"D:\\\\Old \\"quoted\\""\n}\n')
        self.assertEqual(parsed["libraryfolders"]["0"]["path"], "C:\\Program Files (x86)\\Steam")
        self.assertEqual(parsed["libraryfolders"]["0"]["apps"], {"730": "1"})
        self.assertEqual(parsed["libraryfolders"]["1"], 'D:\\Old "quoted"')

    def test_gaming_root_of_a_real_drive(self):
        # C:\.GamingRoot as the Xbox app writes it, byte for byte.
        data = bytes.fromhex("52474258 01000000 5800 6200 6f00 7800 4700 6100 6d00 6500 7300 0000")
        self.assertEqual(data, b"RGBX" + (1).to_bytes(4, "little") + "XboxGames\0".encode("utf-16-le"))
        self.assertEqual(library.gaming_root_folders(data), ["XboxGames"])
        self.assertEqual(library.gaming_root_folders(b"RGBY" + data[4:]), [])
        two = b"RGBX" + (2).to_bytes(4, "little") + "XboxGames\0Games\\Xbox\0".encode("utf-16-le")
        self.assertEqual(library.gaming_root_folders(two), ["XboxGames", "Games\\Xbox"])


class SteamTests(LibraryFixture):
    def setUp(self):
        super().setUp()
        self.steam = self.base / "Steam"
        self.second = self.base / "SteamLibrary"
        (self.steam / "steamapps").mkdir(parents=True)
        write_vdf(self.steam / "steamapps" / "libraryfolders.vdf",
                  f'"libraryfolders"\n{{\n\t"0"\n\t{{\n\t\t"path"\t\t"{str(self.steam).replace(chr(92), chr(92) * 2)}"\n\t}}\n'
                  f'\t"1"\n\t{{\n\t\t"path"\t\t"{str(self.second).replace(chr(92), chr(92) * 2)}"\n\t}}\n}}\n')
        self.registry.add("HKCU", r"Software\Valve\Steam", {"SteamPath": str(self.steam)})

    def test_two_builds_of_one_game_and_its_icon(self):
        doom = steam_manifest(self.second, 379720, "DOOM", "DOOM")
        write_pe_importing(doom / "DOOMx64.exe", ["opengl32.dll", "xinput1_3.dll"], text=bytes(4096))
        write_pe_importing(doom / "DOOMx64vk.exe", ["vulkan-1.dll", "xinput1_3.dll"], text=bytes(8192))
        icon = self.steam / "appcache" / "librarycache" / "379720" / f"{ICON_HASH}.jpg"
        icon.parent.mkdir(parents=True)
        icon.write_bytes(b"\xff\xd8")
        (icon.parent / "header.jpg").write_bytes(b"\xff\xd8")
        game = self.game(self.find(), "DOOM")
        self.assertEqual((game["source"], game["app_id"], game["apis"]), ("steam", "379720", ["vk", "gl"]))
        self.assertEqual(Path(game["exe"]).name, "DOOMx64.exe")
        self.assertEqual(self.ways(game), [("vulkan", "vk", "DOOMx64vk.exe")])
        self.assertTrue(os.path.samefile(game["icon"], icon))

    def test_direct3d_12_build_needs_the_games_upscaler(self):
        game_folder = steam_manifest(self.steam, 976310, "Mortal Kombat 11", "Mortal Kombat 11") / "Binaries" / "Retail"
        write_pe_importing(game_folder / "MK11.exe", ["d3d11.dll", "dxgi.dll", "dinput8.dll"], text=bytes(4096))
        write_pe_importing(game_folder / "MK11_DX12.exe", ["d3d12.dll", "dxgi.dll", "dinput8.dll"], text=bytes(4096))
        write_pe(game_folder / "PSOConsolidator.exe")
        game = self.game(self.find(), "Mortal Kombat 11")
        self.assertEqual(Path(game["exe"]).name, "MK11.exe")
        self.assertEqual(game["apis"], ["dx12", "dx11"])
        self.assertEqual(self.ways(game), [("dxvk", "dx11", "MK11.exe")])
        write_pe(game_folder / "libxess.dll")
        game = self.game(self.find(), "Mortal Kombat 11")
        self.assertEqual(game["upscalers"], ["xess"])
        self.assertEqual(self.ways(game), [("d3d12", "xess", "MK11_DX12.exe"), ("dxvk", "dx11", "MK11.exe")])

    def test_tools_and_unfinished_downloads_are_not_games(self):
        steam_manifest(self.second, 1493710, "Proton Experimental", "Proton - Experimental")
        steam_manifest(self.second, 1628350, "Steam Linux Runtime 3.0 (sniper)", "SteamLinuxRuntime_sniper")
        partial = steam_manifest(self.second, 2000, "Half Downloaded", "Half Downloaded", flags=1026)
        write_pe_importing(partial / "game.exe", ["d3d11.dll"])
        self.assertEqual(self.find()["games"], [])

    def test_opengl_alone_is_said(self):
        folder = steam_manifest(self.steam, 322170, "Geometry Dash", "Geometry Dash")
        write_pe_importing(folder / "GeometryDash.exe", ["opengl32.dll"])
        game = self.game(self.find(), "Geometry Dash")
        self.assertEqual((game["apis"], game["ways"], game["reason"]), (["gl"], [], "opengl"))

    def test_source_2_render_systems_and_perf_markers(self):
        folder = steam_manifest(self.second, 730, "Counter-Strike 2", "Counter-Strike Global Offensive")
        win64 = folder / "game" / "bin" / "win64"
        write_pe(win64 / "cs2.exe", suffix=bytes(4096))
        write_pe(win64 / "vconsole2.exe", suffix=bytes(8192))
        write_pe_importing(win64 / "rendersystemdx11.dll", ["d3d11.dll", "d3d9.dll", "dxgi.dll"])
        write_pe_importing(win64 / "rendersystemvulkan.dll", [], text=b"vulkan-1.dll\0vkGetInstanceProcAddr\0")
        game = self.game(self.find(), "Counter-Strike 2")
        self.assertEqual((Path(game["exe"]).name, game["engine"], game["apis"]), ("cs2.exe", "source2", ["vk", "dx11"]))
        self.assertEqual(self.ways(game), [("dxvk", "dx11", "cs2.exe"), ("vulkan", "vk", "cs2.exe")])

    def test_a_name_without_the_function_is_not_vulkan(self):
        folder = steam_manifest(self.steam, 311730, "Dead or Alive 5 Last Round", "Dead or Alive 5 Last Round")
        write_pe_importing(folder / "game.exe", ["d3d9.dll", "dinput8.dll"], x64=False, text=b"vulkan-1.dll\0")
        write_pe(folder / "startup_setting.exe", x64=False)
        game = self.game(self.find(), "Dead or Alive 5 Last Round")
        self.assertEqual((Path(game["exe"]).name, game["arch"], game["apis"]), ("game.exe", "x86", ["dx9"]))
        self.assertEqual(self.ways(game), [("dxvk", "dx9", "game.exe")])

    def test_unity_draws_with_direct3d_11_whatever_its_player_carries(self):
        folder = steam_manifest(self.second, 1451940, "NEEDY GIRL OVERDOSE", "NEEDY GIRL OVERDOSE")
        write_pe(folder / "Windose.exe")
        write_pe_importing(folder / "UnityPlayer.dll", ["opengl32.dll"],
                           text=b"d3d12.dll\0D3D12CreateDevice\0vulkan-1.dll\0vkGetInstanceProcAddr\0")
        (folder / "Windose_Data").mkdir()
        game = self.game(self.find(), "NEEDY GIRL OVERDOSE")
        self.assertEqual((game["engine"], game["apis"]), ("unity", ["dx11"]))
        (folder / "D3D12").mkdir()
        write_pe(folder / "D3D12" / "D3D12Core.dll")
        game = self.game(self.find(), "NEEDY GIRL OVERDOSE")
        self.assertEqual(game["apis"], ["dx12", "dx11"])
        self.assertEqual(self.ways(game), [("dxvk", "dx11", "Windose.exe")])

    def test_nr_installed_comes_first(self):
        for app, name in ((10, "Alpha"), (20, "Zulu")):
            folder = steam_manifest(self.steam, app, name, name)
            write_pe_importing(folder / f"{name}.exe", ["d3d11.dll", "xinput1_4.dll"])
        (self.steam / "steamapps" / "common" / "Zulu" / "dlss-nr").mkdir()
        (self.steam / "steamapps" / "common" / "Zulu" / "dlss-nr" / "game-files.json").write_text("{}")
        result = self.find()
        self.assertEqual([(game["name"], game["installed"]) for game in result["games"]], [("Zulu", True), ("Alpha", False)])
        self.assertEqual(result["counts"]["steam"], 2)

    def test_nr_from_an_older_release_needs_updating(self):
        release = self.base / "release"
        write_pe(release / "nr_layer.dll", suffix=b"layer 0.0.8")
        write_pe(release / "nr_vulkan_proxy.dll", suffix=b"proxy 0.0.8")
        (release / "src" / "daemon").mkdir(parents=True)
        (release / "src" / "daemon" / "nr_daemon.py").write_text("# 0.0.8\n")
        games = {}
        for app, name, root, version in ((50, "Older", self.base / "deleted 0.0.1", "0.0.1"), (60, "Current", release, None)):
            folder = steam_manifest(self.steam, app, name, name)
            exe = write_pe_importing(folder / f"{name}.exe", ["vulkan-1.dll", "xinput1_4.dll"])
            installed = folder / "dlss-nr"
            (installed / "src" / "daemon").mkdir(parents=True)
            owner = {"schema_version": 1, "root": str(root), "game_exe": str(exe)}
            if version:
                owner["version"] = version
            (installed / ".windows-wizard-owner.json").write_text(json.dumps(owner))
            (installed / "game-files.json").write_text(json.dumps({"schema_version": 1, "arch": "x64", "files": {
                "vulkan-1.dll": {"placed": True, "sha256": library.core._sha256(release / "nr_vulkan_proxy.dll")}}}))
            for relative in ("nr_layer.dll", "src/daemon/nr_daemon.py"):
                shutil.copy2(release / relative, installed / relative)
            games[name] = exe
        result = library.find_games(release, refresh=True, registry=self.registry, environment=self.environment, roots=[])
        state = {game["name"]: (game["installed"], game["nr_update"], game["nr_version"], game["nr_api"]) for game in result["games"]}
        self.assertEqual(state, {"Older": (True, True, "0.0.1", "vulkan"), "Current": (True, False, "release", "vulkan")})
        self.assertEqual(Path(self.game(result, "Older")["nr_exe"]), games["Older"])
        # The release's own files moved on: its own installation needs updating too.
        (release / "src" / "daemon" / "nr_daemon.py").write_text("# 0.0.9, longer\n")
        result = library.find_games(release, refresh=False, registry=self.registry, environment=self.environment, roots=[])
        self.assertTrue(self.game(result, "Current")["nr_update"])
        # Without a release to compare with, nothing is said to need updating.
        self.assertEqual([game["nr_update"] for game in self.find()["games"]], [False, False])

    def test_optiscaler_v10_plugin_and_optiscaler_09(self):
        folder = steam_manifest(self.steam, 99, "OptiGame", "OptiGame")
        write_pe_importing(folder / "OptiGame.exe", ["d3d12.dll", "dxgi.dll", "xinput1_4.dll"], text=bytes(4096))
        (folder / "OptiScaler.ini").write_text("[Upscalers]\nDx12Upscaler=auto\n", encoding="utf-8")
        write_pe(folder / "dxgi.dll", suffix=b"OptiScaler 0.9.4\0")
        write_pe(folder / "libxess.dll")
        game = self.game(self.find(), "OptiGame")
        self.assertTrue(game["optiscaler"])
        self.assertEqual(self.ways(game), [("d3d12", "optiscaler", "OptiGame.exe")])
        # OptiScaler v10 (Plugin API v3) prefers the ASI plugin even when the game also ships XeSS.
        write_pe(folder / "dxgi.dll", suffix=b"OptiPluginInit\0Api_RegisterProvider Registering provider\0")
        own = folder / "OptiScaler"
        write_pe(own / "amd_fidelityfx_upscaler_dx12.dll")
        game = self.game(self.find(), "OptiGame")
        self.assertTrue(game["optiscaler"])
        self.assertEqual(self.ways(game), [("d3d12", "optiscaler_plugin", "OptiGame.exe")])
        # A custom folder upscaler still routes through OptiScaler's custom upscaler path.
        (folder / "OptiScaler.ini").write_text("[Upscalers]\nDx12Upscaler=xmxsr\n", encoding="utf-8")
        write_pe(own / "custom" / "xmxsr" / "ffx" / "amd_fidelityfx_upscaler_dx12.dll")
        game = self.game(self.find(), "OptiGame")
        self.assertEqual(self.ways(game), [("d3d12", "optiscaler", "OptiGame.exe")])
        # A DX12 game that loads D3D12 without ".dll" (like DOA6LR: D3D12 + D3D12CreateDevice) with OptiScaler v10 as d3d12.dll.
        doa = steam_manifest(self.steam, 100, "DOA6Like", "DOA6Like")
        write_pe_importing(doa / "DOA6Like.exe", ["dxgi.dll", "xinput1_4.dll"],
                           text=b"D3D12\0D3D12CreateDevice\0" + bytes(4096))
        (doa / "OptiScaler.ini").write_text("[Upscalers]\nDx12Upscaler=auto\n", encoding="utf-8")
        write_pe(doa / "d3d12.dll", suffix=b"OptiPluginInit\0Api_RegisterProvider Registering provider\0")
        write_pe(doa / "OptiScaler" / "libxess.dll")
        game = self.game(self.find(), "DOA6Like")
        self.assertEqual((game["apis"], game["optiscaler"]), (["dx12"], True))
        self.assertEqual(self.ways(game), [("d3d12", "optiscaler_plugin", "DOA6Like.exe")])

    def test_a_folder_without_an_executable_is_listed_with_why(self):
        steam_manifest(self.steam, 30, "Empty", "Empty")
        game = self.game(self.find(), "Empty")
        self.assertEqual((game["exe"], game["reason"], game["ways"]), ("", "no_exe", []))


class UnrealTests(LibraryFixture):
    def unreal_game(self, folder):
        write_pe(folder / "Phoenix.exe", suffix=bytes(1024))
        binaries = folder / "Phoenix" / "Binaries" / "Win64"
        # Every RHI is in the executable, Vulkan's loaded by name, whatever the game ships.
        write_pe_importing(binaries / "Phoenix.exe", ["d3d11.dll", "d3d12.dll", "opengl32.dll", "d3d9.dll",
                                                     "dxgi.dll", "xinput1_3.dll"],
                           text=b"vulkan-1.dll\0vkGetInstanceProcAddr\0" + bytes(65536))
        write_pe(binaries / "amd_fidelityfx_dx12.dll")
        plugin = folder / "Engine" / "Plugins" / "Runtime" / "Intel" / "XeSS" / "Binaries" / "ThirdParty" / "Win64"
        write_pe(plugin / "libxess.dll")
        write_pe(folder / "Engine" / "Binaries" / "Win64" / "CrashReportClient.exe")
        return binaries / "Phoenix.exe"

    def test_epic_manifest_and_the_executable_its_starter_starts(self):
        folder = self.base / "Games" / "Phoenix"
        real = self.unreal_game(folder)
        manifests = self.base / "ProgramData" / "Epic" / "EpicGamesLauncher" / "Data" / "Manifests"
        manifests.mkdir(parents=True)
        (manifests / "A.item").write_text(json.dumps({
            "DisplayName": "Phoenix Legacy", "InstallLocation": str(folder), "LaunchExecutable": "Phoenix.exe",
            "AppName": "Phoenix", "AppCategories": ["public", "games", "applications"]}))
        (manifests / "B.item").write_text(json.dumps({
            "DisplayName": "Unreal Engine", "InstallLocation": str(folder), "AppCategories": ["engines"]}))
        (manifests / "C.item").write_text(json.dumps({
            "DisplayName": "Half", "InstallLocation": str(self.base), "bIsIncompleteInstall": True}))
        self.environment["PROGRAMDATA"] = str(self.base / "ProgramData")
        game = self.game(self.find(), "Phoenix Legacy")
        self.assertEqual((game["source"], Path(game["exe"]), game["engine"]), ("epic", real, "unreal"))
        # Not OpenGL, Direct3D 9 or Vulkan: the engine carries them, the game does not ship them.
        self.assertEqual((game["apis"], game["upscalers"]), (["dx12", "dx11"], ["xess", "fsr31"]))
        self.assertEqual(self.ways(game), [("d3d12", "xess", "Phoenix.exe"), ("dxvk", "dx11", "Phoenix.exe")])

    def test_epic_launcher_for_one_user(self):
        folder = self.base / "Epic Games" / "Phoenix"
        real = self.unreal_game(folder)
        data = self.base / "com.epicgames.eglv2"
        (data / "cache" / "prod").mkdir(parents=True)
        lines = [{"version": 1, "entries": 3},
                 {"installationId": "AB", "complete": False, "dir": str(folder), "itemId": "it1",
                  "namespace": "ns", "launchExecutable": "Phoenix.exe"},
                 {"installationId": "UE", "complete": True, "dir": str(self.base), "itemId": "ue1", "namespace": "ue"},
                 {"installationId": "AB", "complete": True, "dir": str(folder), "itemId": "it1",
                  "namespace": "ns", "launchExecutable": "Phoenix.exe"}]
        (data / "installations.jsonl").write_text("\n".join(json.dumps(line) for line in lines) + "\n")
        (data / "cache" / "prod" / "catalog-cache.json").write_text(json.dumps({"items": {
            "it1": {"item": {"id": "it1", "title": "Phoenix Legacy", "categories": [{"path": "games"}]}}}}))
        self.registry.add("HKCU", r"Software\Epic Games\EpicGamesLauncher", {"AppDataPath": str(data)})
        result = self.find()
        self.assertEqual([game["name"] for game in result["games"]], ["Phoenix Legacy"])
        self.assertEqual(Path(result["games"][0]["exe"]), real)


class StoreTests(LibraryFixture):
    def test_gog_without_its_dlc(self):
        folder = self.base / "GOG Games" / "Witcher"
        write_pe_importing(folder / "bin" / "x64" / "witcher3.exe", ["d3d11.dll", "xinput1_3.dll"], text=bytes(4096))
        write_pe_importing(folder / "bin" / "x64_dx12" / "witcher3.exe", ["d3d12.dll", "xinput1_3.dll"], text=bytes(4096))
        write_pe(folder / "bin" / "x64_dx12" / "libxess.dll")
        root = r"SOFTWARE\GOG.com\Games"
        self.registry.add("HKLM", root + r"\1207664643", {"gameName": "The Witcher 3", "path": str(folder),
                                                        "exe": str(folder / "bin" / "x64" / "witcher3.exe"),
                                                        "gameID": "1207664643"}, view=32)
        self.registry.add("HKLM", root + r"\1640424747", {"gameName": "Blood and Wine", "path": str(folder),
                                                        "dependsOn": "1207664643"}, view=32)
        game = self.game(self.find(), "The Witcher 3")
        self.assertEqual(game["source"], "gog")
        self.assertEqual(Path(game["exe"]).parent.name, "x64")
        self.assertEqual(game["apis"], ["dx12", "dx11"])
        self.assertEqual([(api, Path(exe).parent.name) for api, _, exe in
                          ((way["api"], way["via"], way["exe"]) for way in game["ways"])],
                         [("d3d12", "x64_dx12"), ("dxvk", "x64")])

    def test_xbox_game_whose_executable_cannot_be_read(self):
        drive = self.base / "D"
        content = drive / "XboxGames" / "Atomic Heart" / "Content"
        content.mkdir(parents=True)
        (drive / ".GamingRoot").write_bytes(b"RGBX" + (1).to_bytes(4, "little") + "XboxGames\0".encode("utf-16-le"))
        (content / "MicrosoftGame.config").write_text(
            '<?xml version="1.0" encoding="utf-8"?>\n<Game configVersion="1">\n'
            '  <Identity Name="FocusHomeInteractiveSA.AtomicHeart" Publisher="CN=X" Version="1.0.0.0"/>\n'
            '  <ExecutableList><Executable Name="AtomicHeart\\Binaries\\WinGDK\\AtomicHeart-WinGDK-Shipping.exe"'
            ' TargetDeviceFamily="PC" Id="Game"/></ExecutableList>\n'
            '  <ShellVisuals DefaultDisplayName="Atomic Heart" PublisherDisplayName="Focus"'
            ' Square44x44Logo="GraphicsLogo44.png" StoreLogo="StoreLogo.png"/>\n</Game>\n', encoding="utf-8")
        (content / "GraphicsLogo44.png").write_bytes(b"\x89PNG")
        binaries = content / "AtomicHeart" / "Binaries" / "WinGDK"
        binaries.mkdir(parents=True)
        write_pe(binaries / "libxess.dll")
        game = self.game(self.find(roots=[drive]), "Atomic Heart")
        self.assertEqual((game["source"], game["arch"], game["apis"]), ("xbox", "x64", ["dx12"]))
        self.assertEqual(Path(game["exe"]).name, "AtomicHeart-WinGDK-Shipping.exe")
        self.assertEqual(Path(game["icon"]).name, "GraphicsLogo44.png")
        self.assertEqual(self.ways(game), [("d3d12", "xess", "AtomicHeart-WinGDK-Shipping.exe")])

    def test_ubisoft_named_by_its_uninstall_entry(self):
        folder = self.base / "Ubisoft Game Launcher" / "games" / "Far Cry 5"
        write_pe_importing(folder / "bin" / "FarCry5.exe", ["d3d11.dll", "xinput1_4.dll"])
        self.registry.add("HKLM", r"SOFTWARE\Ubisoft\Launcher\Installs\1803", {"InstallDir": str(folder)}, view=32)
        self.registry.add("HKLM", library.UNINSTALL + r"\Uplay Install 1803",
                          {"DisplayName": "Far Cry 5", "InstallLocation": str(folder)})
        result = self.find()
        self.assertEqual([(game["name"], game["source"]) for game in result["games"]], [("Far Cry 5", "ubisoft")])


class ProgramListTests(LibraryFixture):
    def program(self, key, name, folder, **values):
        self.registry.add("HKLM", library.UNINSTALL + "\\" + key,
                          dict({"DisplayName": name, "InstallLocation": str(folder)}, **values))

    def test_only_programs_that_are_games(self):
        repack = self.base / "Games" / "Mortal Kombat - Komplete Edition"
        write_pe_importing(repack / "MKKE.exe", ["d3d9.dll", "dinput8.dll", "xinput1_3.dll"], x64=False, text=bytes(8192))
        write_pe_importing(repack / "MKLauncher.exe", ["d3d9.dll"], x64=False)
        self.program("Mortal Kombat - Komplete Edition_is1", "Mortal Kombat - Komplete Edition", repack)
        viewer = self.base / "Programs" / "Viewer"
        write_pe_importing(viewer / "viewer.exe", ["d3d11.dll"])
        self.program("Viewer", "Some Viewer", viewer)
        launcher = self.base / "Programs" / "Epic Games" / "Launcher"
        write_pe_importing(launcher / "EpicGamesLauncher.exe", ["d3d12.dll"])
        write_pe(launcher / "EOSSDK-Win64-Shipping.dll")
        self.program("{E1}", "Epic Games Launcher", launcher)
        ea = self.base / "EA Games" / "Battlefield"
        write_pe_importing(ea / "bf.exe", ["d3d12.dll"])
        write_pe(ea / "steam_api64.dll")
        (ea / "__Installer").mkdir()
        (ea / "__Installer" / "installerdata.xml").write_text("<x/>")
        self.program("{EA}", "Battlefield", ea, DisplayIcon=str(ea / "bf.exe") + ",0")
        self.program("Gone", "Gone Game", self.base / "nowhere")
        result = self.find()
        self.assertEqual([(game["name"], game["source"]) for game in result["games"]],
                         [("Battlefield", "ea"), ("Mortal Kombat - Komplete Edition", "other")])
        mkke = self.game(result, "Mortal Kombat - Komplete Edition")
        self.assertEqual((Path(mkke["exe"]).name, mkke["arch"], mkke["apis"]), ("MKKE.exe", "x86", ["dx9"]))
        self.assertEqual(self.game(result, "Battlefield")["reason"], "dx12_without_upscaler")

    def test_a_launchers_entry_wins_over_the_programs_list(self):
        steam = self.base / "Steam"
        (steam / "steamapps").mkdir(parents=True)
        self.registry.add("HKCU", r"Software\Valve\Steam", {"SteamPath": str(steam)})
        folder = steam_manifest(steam, 311730, "Dead or Alive 5 Last Round", "Dead or Alive 5 Last Round")
        write_pe_importing(folder / "game.exe", ["d3d9.dll", "dinput8.dll"], x64=False)
        self.program("Steam App 311730", "Dead or Alive 5 Last Round", Path(str(folder) + os.sep))
        result = self.find()
        self.assertEqual([(game["name"], game["source"]) for game in result["games"]],
                         [("Dead or Alive 5 Last Round", "steam")])


class CacheTests(LibraryFixture):
    def setUp(self):
        super().setUp()
        self.root = self.base / "release"
        (self.root / "work").mkdir(parents=True)
        self.steam = self.base / "Steam"
        (self.steam / "steamapps").mkdir(parents=True)
        self.registry.add("HKCU", r"Software\Valve\Steam", {"SteamPath": str(self.steam)})
        self.folder = steam_manifest(self.steam, 40, "Cached", "Cached")
        self.exe = write_pe_importing(self.folder / "Cached.exe", ["d3d11.dll", "xinput1_4.dll"])
        self.looked = []
        inspect = library.inspect_game

        def counting(found):
            self.looked.append(found.name)
            return inspect(found)

        library.inspect_game = counting
        self.addCleanup(setattr, library, "inspect_game", inspect)

    def test_a_game_is_read_again_only_when_its_files_moved(self):
        first = self.find(refresh=False, root=self.root)
        self.assertEqual(self.looked, ["Cached"])
        self.assertTrue((self.root / "work" / library.CACHE_NAME).is_file())
        second = self.find(refresh=False, root=self.root)
        self.assertEqual(self.looked, ["Cached"])
        self.assertEqual(first["games"], second["games"])
        stamp = time.time() + 10
        os.utime(self.exe, (stamp, stamp))
        self.find(refresh=False, root=self.root)
        self.assertEqual(self.looked, ["Cached", "Cached"])
        self.find(refresh=True, root=self.root)
        self.assertEqual(self.looked, ["Cached", "Cached", "Cached"])

    def test_the_game_chosen_by_hand_is_listed_once(self):
        own = write_pe_importing(self.base / "Mine" / "mine.exe", ["d3d11.dll", "xinput1_4.dll"])
        (self.root / "work" / "windows-profile.json").write_text(json.dumps({
            "root": str(self.root), "python": sys.executable, "game_exe": str(own), "api": "dxvk"}))
        result = self.find(root=self.root)
        mine = self.game(result, "mine")
        self.assertEqual((mine["source"], mine.get("chosen")), ("other", True))
        (self.root / "work" / "windows-profile.json").write_text(json.dumps({
            "root": str(self.root), "python": sys.executable, "game_exe": str(self.exe), "api": "dxvk"}))
        self.assertEqual([game["name"] for game in self.find(root=self.root)["games"]], ["Cached"])


if __name__ == "__main__":
    unittest.main()
