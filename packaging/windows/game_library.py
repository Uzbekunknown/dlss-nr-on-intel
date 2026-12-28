#!/usr/bin/env python3
"""The games on this PC, for the setup window's list: found where their launchers keep them,
each with the graphics APIs and upscalers its files show and the way NR can reach it.

**What a game's files show is what it carries, not what it runs.** Unreal's and Unity's
executables carry Direct3D 11 and 12, Vulkan and OpenGL whatever the game ships, and the
configuration that picks one is inside the game's packages (HANDOFF section 4, "Do not take a
game's API from its executable"). So for an engine's game the labels are what that engine runs on
Windows and what the game's own files add, and for any game they say what it can draw with: the
API it runs on is the game's own setting. Only standard library; nothing here starts, loads or
changes a game file.

Sources, each read where its launcher keeps it, and each allowed to be absent:
- Steam: `libraryfolders.vdf` and each library's `appmanifest_*.acf`;
- Epic: the launcher's manifests (`*.item`), and the launcher of 2026, installed for one user,
  with its `installations.jsonl` and the titles in its catalog cache;
- GOG: `HKLM\\SOFTWARE\\GOG.com\\Games`;
- the Xbox app and Microsoft Store (GDK): `.GamingRoot` at a drive's root names the folders, and
  each game's `Content\\MicrosoftGame.config` its name and executable;
- Ubisoft Connect: `HKLM\\SOFTWARE\\Ubisoft\\Launcher\\Installs`;
- Windows' list of installed programs, for EA, Battle.net, GOG and Ubisoft games and those from
  installers of their own; a program there counts only where an executable of it draws and reads
  a gamepad or carries a game engine's or a game store's library.
"""
from __future__ import annotations

from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
import time
import xml.etree.ElementTree as ElementTree

# This file's folder, for windows_wizard_core beside it (the release's own Python runs isolated).
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import windows_wizard_core as core  # noqa: E402

SCHEMA_VERSION = 1
SOURCES = ("steam", "epic", "gog", "xbox", "ubisoft", "ea", "battlenet", "other")
# The labels, in the order the window shows them.
APIS = ("vk", "dx12", "dx11", "dx10", "dx9", "dx8", "gl", "cl")
UPSCALERS = ("xess", "fsr31", "fsr2", "dlss")
# What a module importing these draws with. dxgi.dll alone says nothing about which Direct3D.
API_IMPORTS = {
    "vulkan-1.dll": "vk", "d3d12.dll": "dx12", "d3d11.dll": "dx11", "d3d10.dll": "dx10",
    "d3d10_1.dll": "dx10", "d3d10core.dll": "dx10", "d3d9.dll": "dx9", "d3d8.dll": "dx8",
    "opengl32.dll": "gl", "opencl.dll": "cl",
}
INPUT_IMPORTS = ("xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll", "xinput1_2.dll", "xinput1_1.dll",
                 "dinput8.dll", "dinput.dll", "gameinput.dll")
# A loader asked for by name (LoadLibrary) where it is not imported: the name of the DLL and of a
# function only that API has, both in the file, as RDR2-style engines and Source 2's Vulkan
# renderer load them.
API_NAMES = {
    "vk": ((b"vulkan-1", "vulkan-1".encode("utf-16-le")), (b"vkGetInstanceProcAddr", b"vkCreateInstance")),
    "dx12": ((b"d3d12", b"D3D12", "d3d12".encode("utf-16-le"), "D3D12".encode("utf-16-le")),
             (b"D3D12CreateDevice",)),
}
# The largest executable searched for those names: a mapping costs nothing, a search reads it all.
NAME_SEARCH_LIMIT = 1536 * 1024 * 1024
# Libraries beside an executable that draw for it: Source 2's render systems, Source's shader APIs,
# and the renderer DLLs other engines load.
RENDERER = re.compile(r"^(rendersystem\w*|shaderapi\w*|\w*renderer\w*|render_?\w*)\.dll$", re.I)
UPSCALER_FILES = {
    "libxess.dll": "xess",
    "amd_fidelityfx_dx12.dll": "fsr31", "amd_fidelityfx_loader_dx12.dll": "fsr31",
    "amd_fidelityfx_upscaler_dx12.dll": "fsr31",
    "ffx_fsr2_api_x64.dll": "fsr2", "ffx_fsr2_api_dx12_x64.dll": "fsr2", "ffx_fsr2_api_vk_x64.dll": "fsr2",
    "nvngx_dlss.dll": "dlss",
}
# What only a game ships: a store's or an engine's library. A program from Windows' list counts as
# a game with one of these, or with a gamepad import, beside an executable that draws.
GAME_LIBRARIES = re.compile(
    r"^(steam_api(64)?|eossdk-win(32|64)-shipping|galaxy(64)?|unityplayer|bink2?w(32|64)|fmod\w*|"
    r"physx\w*|uplay_r\w*|upc_r\w*|discord_game_sdk|gameoverlayrenderer(64)?|amd_ags_x64|nvngx_dlss)\.dll$", re.I)
# Executables that are not the game: tools, installers, crash reporters and anti-cheat starters.
NOT_THE_GAME = re.compile(
    r"(unins\d*|setup|install|redist|prereq|crash|report|helper|updat|launcherpatch|webhelper|cef|"
    r"easyanticheat|start_protected_game|battleye|_be$|vconsole|cpl$|^settings$|config|editor|"
    r"dedicated|server|benchmarktool|dxsetup|dotnet|vc_?redist|touchup|cleanup|activation|"
    r"python|pythonw|7z|unity ?crash|uploader|bugsplat|sentry|crs-)", re.I)
# The executable's own name says which API it is the build for: DOOMx64vk, MK11_DX12, bin\x64_dx12.
VARIANT = re.compile(r"([_\- ]?(dx12|dx11|dx9|d3d12|d3d11|vk|vulkan|gl|opengl))$", re.I)
SKIPPED_FOLDERS = {"dlss-nr", "__installer", "_commonredist", "commonredist", "redist", "redistributables",
                   "directx", "easyanticheat", "battleye", "content", "paks", "movies", "localization",
                   "__pycache__", "crashreportclient", "prerequisites", "support", "engine", "wine"}
# Bounds for a game's folder: how deep executables are looked for, and how many entries are read.
EXE_DEPTH = 4
WALK_LIMIT = 6000
# Steam's own tools, which its libraries list beside the games.
STEAM_TOOLS = re.compile(r"^(proton\b|steam linux runtime|steamworks common redistributables|steamvr\b|"
                         r"steam controller configs)", re.I)
UNINSTALL = r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"
# Programs in Windows' list that draw and carry a store's library without being a game: the stores'
# own launchers and the like.
NOT_A_GAME_PROGRAM = re.compile(
    r"(\blauncher\b|\bgalaxy\b|\bea app\b|\borigin\b|ubisoft connect|\buplay\b|battle\.net|\bxbox\b|"
    r"overwolf|discord|playnite|heroic|riot client|obs studio|geforce|nvidia|radeon|adrenalin|"
    r"arc control|intel\(r\)|redistributable|runtime|directx|vulkan sdk|level zero|steam$)", re.I)
CACHE_NAME = "windows-games.json"


@dataclass
class Found:
    """A game as a launcher names it."""
    name: str
    folder: Path
    source: str
    exe: Path | None = None
    app_id: str = ""
    icon: Path | None = None
    # From Windows' list of programs, where only what the folder holds says it is a game.
    listed_program: bool = False


class Registry:
    """Read-only access to the registry; on other systems, and in tests, a stand-in."""

    VIEWS = {64: 0x0100, 32: 0x0200}

    def __init__(self):
        import winreg
        self.winreg = winreg
        self.hives = {"HKLM": winreg.HKEY_LOCAL_MACHINE, "HKCU": winreg.HKEY_CURRENT_USER}

    def _open(self, hive, path, view):
        return self.winreg.OpenKey(self.hives[hive], path, 0, self.winreg.KEY_READ | self.VIEWS[view])

    def values(self, hive, path, view=64):
        """A key's values by name, or None when there is no such key."""
        try:
            with self._open(hive, path, view) as key:
                values, index = {}, 0
                while True:
                    try:
                        name, value, _ = self.winreg.EnumValue(key, index)
                    except OSError:
                        return values
                    values[name] = value
                    index += 1
        except OSError:
            return None

    def subkeys(self, hive, path, view=64):
        try:
            with self._open(hive, path, view) as key:
                names, index = [], 0
                while True:
                    try:
                        names.append(self.winreg.EnumKey(key, index))
                    except OSError:
                        return names
                    index += 1
        except OSError:
            return []


class NoRegistry:
    def values(self, hive, path, view=64):
        return None

    def subkeys(self, hive, path, view=64):
        return []


def _key(path):
    """A path as one key for every spelling of it: case, short 8.3 names, junctions."""
    return os.path.normcase(os.path.realpath(str(path))).rstrip("\\/")


def _text(value):
    return value.strip() if isinstance(value, str) else ""


def _json_file(path, limit=16 * 1024 * 1024):
    try:
        if Path(path).stat().st_size > limit:
            return None
        return json.loads(Path(path).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return None


_VDF_TOKEN = re.compile(r'"((?:[^"\\]|\\.)*)"|([{}])')


def vdf(text):
    """Valve's text key-values (`libraryfolders.vdf`, `appmanifest_*.acf`) as nested dicts."""
    stack, key = [{}], None
    for match in _VDF_TOKEN.finditer(text):
        if match.group(2) == "{":
            if key is not None:
                child = {}
                stack[-1][key] = child
                stack.append(child)
            key = None
        elif match.group(2) == "}":
            if len(stack) > 1:
                stack.pop()
            key = None
        else:
            word = re.sub(r"\\(.)", lambda escape: {"n": "\n", "t": "\t"}.get(escape.group(1), escape.group(1)),
                          match.group(1))
            if key is None:
                key = word
            else:
                stack[-1][key] = word
                key = None
    return stack[0]


def _vdf_file(path):
    try:
        return vdf(Path(path).read_text(encoding="utf-8", errors="replace"))
    except OSError:
        return {}


def _dedupe(paths):
    seen, kept = set(), []
    for path in paths:
        if path and _key(path) not in seen:
            seen.add(_key(path))
            kept.append(Path(path))
    return kept


# --- Launchers -------------------------------------------------------------------------------

def steam_games(registry, environment):
    steam = None
    for hive, path, name, view in (("HKCU", r"Software\Valve\Steam", "SteamPath", 64),
                                   ("HKLM", r"SOFTWARE\Valve\Steam", "InstallPath", 32),
                                   ("HKLM", r"SOFTWARE\Valve\Steam", "InstallPath", 64)):
        value = _text((registry.values(hive, path, view) or {}).get(name))
        if value and Path(value, "steamapps").is_dir():
            # Steam writes its path in lower case with forward slashes: as the disk spells it.
            steam = Path(os.path.realpath(value))
            break
    if steam is None:
        return []
    libraries = [steam]
    folders = _vdf_file(steam / "steamapps" / "libraryfolders.vdf")
    for entry in (folders.get("libraryfolders") or folders.get("LibraryFolders") or {}).values():
        # {"path": ...} since 2021; a bare path in the format before it.
        path = entry.get("path") if isinstance(entry, dict) else entry if isinstance(entry, str) else None
        if path and (":" in path or path.startswith(("\\", "/"))):
            libraries.append(Path(os.path.realpath(path)))
    found = []
    for library in _dedupe(libraries):
        apps = library / "steamapps"
        try:
            manifests = sorted(apps.glob("appmanifest_*.acf"))
        except OSError:
            continue
        for manifest in manifests:
            state = _vdf_file(manifest).get("AppState") or {}
            name, folder, app = _text(state.get("name")), _text(state.get("installdir")), _text(state.get("appid"))
            if not (name and folder and app.isdecimal()) or STEAM_TOOLS.match(name):
                continue
            try:
                flags = int(state.get("StateFlags") or 0)
            except ValueError:
                flags = 0
            # 4 is "fully installed"; an update in progress keeps it, a first download does not.
            if not flags & 4:
                continue
            if (apps / "common" / folder).is_dir():
                found.append(Found(name, apps / "common" / folder, "steam", app_id=app,
                                   icon=_steam_icon(steam, app)))
    return found


def _steam_icon(steam, app):
    """The game's icon from Steam's own cache: since 2024 a folder per game, the icon named by its
    hash; before that `<app>_icon.jpg`."""
    cache = steam / "appcache" / "librarycache"
    for name in _listing(cache / app):
        stem, suffix = os.path.splitext(name)
        if suffix.lower() == ".jpg" and re.fullmatch(r"[0-9a-f]{40}", stem):
            return cache / app / name
    old = cache / f"{app}_icon.jpg"
    return old if old.is_file() else None


def epic_games(registry, environment):
    found = []
    # The launcher of old, for every user of the PC: a manifest for each installed app.
    folders = []
    data = _text((registry.values("HKLM", r"SOFTWARE\Epic Games\EpicGamesLauncher", 32) or {}).get("AppDataPath"))
    if data:
        folders.append(Path(data) / "Manifests")
    if environment.get("PROGRAMDATA"):
        folders.append(Path(environment["PROGRAMDATA"], "Epic", "EpicGamesLauncher", "Data", "Manifests"))
    for folder in _dedupe(folders):
        try:
            items = sorted(folder.glob("*.item"))
        except OSError:
            continue
        for item in items:
            values = _json_file(item)
            if not isinstance(values, dict) or values.get("bIsIncompleteInstall"):
                continue
            categories = [str(category).lower() for category in values.get("AppCategories") or ()]
            if categories and "games" not in categories:
                continue
            name, location = _text(values.get("DisplayName")), _text(values.get("InstallLocation"))
            if name and location and Path(location).is_dir():
                exe = _text(values.get("LaunchExecutable"))
                found.append(Found(name, Path(location), "epic", exe=Path(location, exe) if exe else None,
                                   app_id=_text(values.get("AppName"))))
    # The launcher of 2026, installed for one user: a log of each installation's states, the last
    # line of an installation its state now, and the titles in its catalog cache.
    user = _text((registry.values("HKCU", r"Software\Epic Games\EpicGamesLauncher") or {}).get("AppDataPath"))
    if user:
        found += _epic_user_games(Path(user))
    return found


def _epic_user_games(data):
    try:
        lines = (data / "installations.jsonl").read_text(encoding="utf-8-sig").splitlines()
    except OSError:
        return []
    latest = {}
    for line in lines:
        try:
            entry = json.loads(line)
        except ValueError:
            continue
        if isinstance(entry, dict) and entry.get("installationId") and entry.get("dir"):
            latest[entry["installationId"]] = entry
    catalog = (_json_file(data / "cache" / "prod" / "catalog-cache.json") or {}).get("items") or {}
    found = []
    for entry in latest.values():
        folder = Path(str(entry["dir"]))
        if not entry.get("complete") or entry.get("namespace") == "ue" or not folder.is_dir():
            continue
        item = (catalog.get(str(entry.get("itemId"))) or {}).get("item") or {}
        categories = [str(category.get("path", "")).lower() for category in item.get("categories") or ()
                      if isinstance(category, dict)]
        if any(path.startswith(("engines", "plugins")) for path in categories):
            continue
        exe = _text(entry.get("launchExecutable"))
        found.append(Found(_text(item.get("title")) or folder.name, folder, "epic",
                           exe=folder / exe if exe else None, app_id=str(entry.get("itemId") or "")))
    return found


def gog_games(registry, environment):
    found = []
    root = r"SOFTWARE\GOG.com\Games"
    for view in (32, 64):
        for game in registry.subkeys("HKLM", root, view):
            values = {key.lower(): value for key, value in (registry.values("HKLM", root + "\\" + game, view) or {}).items()}
            # A DLC names the game it belongs to.
            if _text(values.get("dependson")):
                continue
            name, path = _text(values.get("gamename")), _text(values.get("path"))
            if name and path and Path(path).is_dir():
                exe = _text(values.get("exe"))
                found.append(Found(name, Path(path), "gog", exe=Path(exe) if exe else None,
                                   app_id=_text(values.get("gameid")) or game))
    return found


def drive_roots():
    """The roots of the PC's fixed and removable drives; a network or optical drive is not looked
    at, since one that is gone can hang a look."""
    if os.name != "nt":
        return []
    import ctypes
    kernel = ctypes.windll.kernel32
    mask, roots = kernel.GetLogicalDrives(), []
    for index in range(26):
        if mask & (1 << index):
            root = chr(ord("A") + index) + ":\\"
            if kernel.GetDriveTypeW(root) in (2, 3):
                roots.append(Path(root))
    return roots


def gaming_root_folders(data):
    """The folders a drive's `.GamingRoot` names, relative to that drive: b"RGBX", a count, then
    that many UTF-16 names, each ended by a zero."""
    if len(data) < 8 or data[:4] != b"RGBX":
        return []
    count = struct.unpack_from("<I", data, 4)[0]
    names = [name for name in data[8:].decode("utf-16-le", "replace").split("\0") if name.strip()]
    return names[:max(count, 1)]


def microsoft_game(config):
    """A GDK game's `MicrosoftGame.config`: {"name", "exe" (relative to Content), "icon"}, or None.
    The config writes its paths with Windows' backslashes; they come back with "/", which Path
    reads as a separator on Windows and, for the suite, on Linux too."""
    try:
        if Path(config).stat().st_size > 1024 * 1024:
            return None
        root = ElementTree.parse(config).getroot()
    except (OSError, ElementTree.ParseError):
        return None

    def find(node, tag):
        return next((child for child in node.iter() if child.tag.split("}")[-1] == tag), None)

    if root.tag.split("}")[-1] != "Game":
        return None
    visuals = find(root, "ShellVisuals")
    executables = [child for child in root.iter() if child.tag.split("}")[-1] == "Executable"]
    chosen = next((child for child in executables if child.get("Id", "").lower() == "game"),
                  executables[0] if executables else None)
    name = (visuals.get("DefaultDisplayName", "") if visuals is not None else "").strip()
    icon = next((visuals.get(key) for key in ("Square44x44Logo", "Square150x150Logo", "StoreLogo")
                 if visuals is not None and visuals.get(key)), None)
    exe = chosen.get("Name", "").strip() if chosen is not None else ""
    return {"name": "" if name.lower().startswith("ms-resource:") else name,
            "exe": exe.replace("\\", "/"),
            "icon": icon.replace("\\", "/") if icon else icon}


def xbox_games(registry, environment, roots=None):
    found = []
    for root in drive_roots() if roots is None else roots:
        try:
            data = (Path(root) / ".GamingRoot").read_bytes()
        except OSError:
            continue
        for folder in gaming_root_folders(data):
            base = Path(root) / folder.strip("\\/")
            try:
                games = sorted(path for path in base.iterdir() if path.is_dir())
            except OSError:
                continue
            for game in games:
                content = game / "Content"
                config = microsoft_game(content / "MicrosoftGame.config")
                if not config:
                    continue
                icon = content / config["icon"] if config["icon"] else None
                found.append(Found(config["name"] or game.name, game, "xbox",
                                   exe=content / config["exe"] if config["exe"] else None,
                                   icon=icon if icon and icon.is_file() else None))
    return found


def ubisoft_games(registry, environment):
    found = []
    root = r"SOFTWARE\Ubisoft\Launcher\Installs"
    names = {}
    for view in (64, 32):
        for key in registry.subkeys("HKLM", UNINSTALL, view):
            if key.startswith("Uplay Install "):
                names[key[len("Uplay Install "):]] = _text((registry.values("HKLM", UNINSTALL + "\\" + key, view) or {}).get("DisplayName"))
    for view in (32, 64):
        for install in registry.subkeys("HKLM", root, view):
            folder = _text((registry.values("HKLM", root + "\\" + install, view) or {}).get("InstallDir"))
            if folder and Path(folder).is_dir():
                found.append(Found(names.get(install) or Path(folder).name, Path(folder), "ubisoft", app_id=install))
    return found


def listed_programs(registry, environment):
    """Windows' list of installed programs: each with a folder, as a candidate the folder must
    confirm (`Found.listed_program`), its source where the list says it."""
    found = []
    for hive, view in (("HKLM", 64), ("HKLM", 32), ("HKCU", 64)):
        for key in registry.subkeys(hive, UNINSTALL, view):
            values = registry.values(hive, UNINSTALL + "\\" + key, view) or {}
            name, location = _text(values.get("DisplayName")), _text(values.get("InstallLocation")).strip('"')
            if not name or not location or values.get("SystemComponent") == 1 or values.get("ParentKeyName") \
                    or NOT_A_GAME_PROGRAM.search(name):
                continue
            folder = Path(location)
            if not folder.is_dir() or len(folder.parts) <= 1:
                continue
            source, app = "other", ""
            if key.startswith("Steam App "):
                source, app = "steam", key[len("Steam App "):]
            elif key.startswith("Uplay Install "):
                source, app = "ubisoft", key[len("Uplay Install "):]
            elif (folder / "__Installer" / "installerdata.xml").is_file():
                source = "ea"
            elif "battle.net" in _text(values.get("UninstallString")).lower():
                source = "battlenet"
            elif _text(values.get("Publisher")).lower() == "gog.com" or any(
                    name.lower().startswith("goggame-") for name in _listing(folder)):
                source = "gog"
            icon = _text(values.get("DisplayIcon")).split(",")[0].strip().strip('"')
            exe = Path(icon) if icon.lower().endswith(".exe") else None
            found.append(Found(name, folder, source, exe=exe, app_id=app, listed_program=True))
    return found


LAUNCHERS = (("steam", steam_games), ("epic", epic_games), ("gog", gog_games), ("xbox", xbox_games),
             ("ubisoft", ubisoft_games), ("programs", listed_programs))


# --- What a game's files show ----------------------------------------------------------------

def _variant(path):
    """The API an executable's own name, or its folder's, says it is the build for, or None."""
    for word in (Path(path).stem, Path(path).parent.name):
        match = VARIANT.search(word)
        if match:
            return {"dx12": "dx12", "d3d12": "dx12", "dx11": "dx11", "d3d11": "dx11", "dx9": "dx9",
                    "vk": "vk", "vulkan": "vk", "gl": "gl", "opengl": "gl"}[match.group(2).lower()]
    return None


def _compact(text):
    return re.sub(r"[^0-9a-z]", "", text.lower())


def _initials(text):
    """"Mortal Kombat 11" -> "mk11", "Counter-Strike 2" -> "cs2"."""
    return "".join(word if word.isdigit() else word[0] for word in re.findall(r"[a-z]+|\d+", text.lower()))


def _walk(folder):
    """The executables and libraries under a game's folder, EXE_DEPTH deep, past folders that hold
    no game executable, at most WALK_LIMIT entries: (executables, {lower-case name: [paths]})."""
    executables, files, read = [], {}, 0
    stack = [(Path(folder), 0)]
    while stack and read < WALK_LIMIT:
        here, depth = stack.pop()
        try:
            entries = list(os.scandir(here))
        except OSError:
            continue
        read += len(entries)
        for entry in entries:
            name = entry.name.lower()
            try:
                if entry.is_dir(follow_symlinks=False):
                    if depth < EXE_DEPTH and name not in SKIPPED_FOLDERS and not name.endswith("_data"):
                        stack.append((Path(entry.path), depth + 1))
                    elif name in ("easyanticheat", "battleye", "d3d12"):
                        files.setdefault(name + "/", []).append(Path(entry.path))
                elif name.endswith(".exe"):
                    executables.append(Path(entry.path))
                elif name.endswith(".dll"):
                    files.setdefault(name, []).append(Path(entry.path))
            except OSError:
                continue
    return executables, files


def _imports(path):
    """What an executable's headers show: {"apis", "input" (it reads a gamepad), "arch", "size",
    "readable"}. An Xbox app's executable cannot be opened at all."""
    path = Path(path)
    try:
        size = path.stat().st_size
        with path.open("rb"):
            pass
    except OSError:
        return {"apis": set(), "input": False, "arch": None, "size": 0, "readable": False}
    imports = core.pe_imports(path) or []
    apis = {API_IMPORTS[name] for name in imports if name in API_IMPORTS}
    # Direct3D 9 beside 11 or 12 in one module is its D3DPERF markers for PIX, not a renderer:
    # Source 2's DirectX 11 render system and Unreal's executables import it so.
    if apis & {"dx11", "dx12"}:
        apis.discard("dx9")
    return {"apis": apis, "input": any(name in INPUT_IMPORTS for name in imports),
            "arch": core.pe_architecture(path), "size": size, "readable": True}


def _named_apis(path, size, imported):
    """The APIs a file loads by name where it does not import them (API_NAMES)."""
    if size > NAME_SEARCH_LIMIT:
        return set()
    return {api for api, (names, functions) in API_NAMES.items()
            if api not in imported and core._mentions(path, names) and core._mentions(path, functions)}


def _listing(folder):
    try:
        return [entry.name for entry in os.scandir(folder)]
    except OSError:
        return []


def _renderers(exe):
    return [Path(exe).parent / name for name in _listing(Path(exe).parent) if RENDERER.match(name)]


def _engine(exe):
    """"unreal", "unity", "source2" or "", from the executable's place and what is beside it."""
    exe = Path(exe)
    here = {name.lower() for name in _listing(exe.parent)}
    if "unityplayer.dll" in here:
        return "unity"
    if any(name.startswith("rendersystem") and name.endswith(".dll") for name in here):
        return "source2"
    stem = exe.stem.lower()
    if stem.endswith(("-win64-shipping", "-wingdk-shipping", "-win32-shipping")):
        return "unreal"
    binaries = exe.parent.parent
    if binaries.name.lower() == "binaries" and exe.parent.name.lower() in ("win64", "wingdk") \
            and (binaries.parent.parent / "Engine").is_dir():
        return "unreal"
    return ""


def _resolve_bootstrap(exe, folder):
    """An Unreal game's own executable for the small one at its root that starts it: Epic names
    HogwartsLegacy.exe, which starts Phoenix\\Binaries\\Win64\\HogwartsLegacy.exe."""
    exe, folder = Path(exe), Path(folder)
    if _key(exe.parent) != _key(folder):
        return exe
    for project in sorted(path for path in (folder / name for name in _listing(folder)) if path.is_dir()):
        for platform in ("Win64", "WinGDK"):
            for name in (exe.name, f"{exe.stem}-{platform}-Shipping.exe"):
                candidate = project / "Binaries" / platform / name
                if candidate.is_file():
                    return candidate
    return exe


def _score(path, module, name, renderers):
    """How likely an executable is the game's own: it draws, it reads a gamepad, it is large, its
    name is the game's, and it is no tool and not one API's build of the game."""
    stem = path.stem.lower()
    score = (100 if module["apis"] or renderers else 0) + (10 if module["input"] else 0)
    score += math.log2(max(module["size"], 1024))
    compact, initials = _compact(name), _initials(name)
    plain = _compact(re.sub(r"-(win64|wingdk|win32)-shipping$", "", stem))
    if plain and (plain in (compact, initials) or compact.startswith(plain) or plain.startswith(compact)):
        score += 40
    if stem.endswith(("-win64-shipping", "-wingdk-shipping")):
        score += 30
    if _variant(path):
        score -= 15
    return score


def _game_marks(exe):
    """Whether a store's or an engine's library is beside an executable (GAME_LIBRARIES)."""
    return any(GAME_LIBRARIES.match(name) for name in _listing(Path(exe).parent))


def _listed_executables(folder, exe):
    """Where a program from Windows' list keeps a game's executable: its top level, Unreal's
    `<project>\\Binaries\\Win64`, and the one its icon names. Nothing deeper: the list holds any
    program, and a large tree is not walked for one that is no game."""
    folder = Path(folder)
    found = [folder / name for name in _listing(folder) if name.lower().endswith(".exe")]
    for project in (folder / name for name in _listing(folder)):
        win64 = project / "Binaries" / "Win64"
        found += [win64 / name for name in _listing(win64) if name.lower().endswith(".exe")]
    if exe is not None and Path(exe).is_file() and _key(exe).startswith(_key(folder)):
        found.append(Path(exe))
    return found


def _entry(found, folder, **values):
    entry = {"name": found.name, "source": found.source, "folder": str(folder), "exe": "",
             "app_id": found.app_id, "icon": str(found.icon) if found.icon else "", "arch": None,
             "engine": "", "apis": [], "upscalers": [], "optiscaler": False, "anticheat": [],
             "protected": False, "ways": [], "reason": ""}
    entry.update(values)
    return entry


def inspect_game(found):
    """What `found`'s folder shows: the executable setup would name, the APIs and upscalers, and
    NR's ways in. None for a program from Windows' list that is no game."""
    folder = Path(found.folder)
    xbox = found.source == "xbox"
    if found.listed_program:
        executables = _listed_executables(folder, found.exe)
    else:
        executables, _ = _walk(folder / "Content" if xbox and (folder / "Content").is_dir() else folder)
    modules = {}

    def module_of(path):
        if _key(path) not in modules:
            modules[_key(path)] = _imports(path)
        return modules[_key(path)]

    def score(path):
        return _score(path, module_of(path), found.name, _renderers(path))

    candidates = [path for path in _dedupe(executables) if not NOT_THE_GAME.search(path.stem.lower())]
    drawing = [path for path in candidates if module_of(path)["apis"] or _renderers(path)]
    chosen = None
    if found.exe is not None and (xbox or Path(found.exe).is_file()):
        chosen = Path(found.exe) if xbox else _resolve_bootstrap(found.exe, folder)
        # A launcher's executable that does not draw starts the one that does.
        if not xbox and drawing and not (module_of(chosen)["apis"] or _renderers(chosen)):
            chosen = max(drawing, key=score)
    elif candidates:
        chosen = max(drawing or candidates, key=score)
    if chosen is None:
        return None if found.listed_program else _entry(found, folder, reason="no_exe")
    main = module_of(chosen)
    engine = _engine(chosen) if main["readable"] or not xbox else ""
    apis, alternates = set(), {}
    if engine == "unreal":
        # The engine carries every RHI; what it runs on Windows is Direct3D 11 and 12.
        apis |= main["apis"] & {"dx11", "dx12"}
    elif engine == "unity":
        # Unity draws with Direct3D 11 on Windows unless the game chose another; a build for
        # Direct3D 12 has its runtime beside it (below).
        apis.add("dx11")
    else:
        apis |= main["apis"]
        if main["readable"]:
            apis |= _named_apis(chosen, main["size"], main["apis"])
        for renderer in _renderers(chosen):
            module = _imports(renderer)
            apis |= module["apis"] | _named_apis(renderer, module["size"], module["apis"])
        # Other builds of the same game beside it: MK11_DX12.exe, DOOMx64vk.exe, bin\x64_dx12.
        for path in drawing:
            variant = _variant(path)
            own = module_of(path)["apis"]
            if _key(path) != _key(chosen) and variant and variant in own and module_of(path)["size"] >= main["size"] // 4:
                alternates.setdefault(variant, path)
                apis.add(variant)
    if any((base / "D3D12" / "D3D12Core.dll").is_file() for base in (chosen.parent, folder)):
        apis.add("dx12")
    if xbox:
        # The GDK on PC is Direct3D 12 alone.
        apis.add("dx12")
    upscalers = set()
    for exe in _dedupe([chosen, *alternates.values()]):
        for path in core._game_libraries(exe, tuple(UPSCALER_FILES)) if exe.parent.is_dir() else ():
            upscalers.add(UPSCALER_FILES[path.name.lower()])
            # FSR 3.1's DLL and FSR 2's Direct3D 12 build are Direct3D 12's alone.
            if UPSCALER_FILES[path.name.lower()] == "fsr31" or "_dx12" in path.name.lower():
                apis.add("dx12")
    opti = core.optiscaler(chosen) if chosen.parent.is_dir() else None
    if found.listed_program and not (apis and (main["input"] or engine or _game_marks(chosen))):
        # A program from Windows' list is a game only where it draws and has a game's mark.
        return None
    ways, reason = _ways(apis, upscalers, opti, chosen, alternates)
    return _entry(found, folder, exe=str(chosen), arch=main["arch"] or ("x64" if xbox else None), engine=engine,
                  apis=[api for api in APIS if api in apis], upscalers=[name for name in UPSCALERS if name in upscalers],
                  optiscaler=bool(opti), anticheat=core.anticheat(chosen),
                  protected=not main["readable"] and chosen.exists(), ways=ways, reason=reason)


def _ways(apis, upscalers, opti, chosen, alternates):
    """NR's ways into the game, the one setup offers first, and why there is none when there is
    none: DirectX 12 through OptiScaler's v10 plugin or in front of the game's XeSS or FSR 3.1
    (or OptiScaler 0.9 / custom upscaler), DirectX 8-11 through DXVK, Vulkan as it is."""
    ways = []
    if opti and opti.get("plugin_api") and not opti.get("custom") and (opti.get("xess") or opti.get("ffx")):
        upscaler = "optiscaler_plugin"
    elif opti and (opti.get("custom") or opti.get("xess")):
        upscaler = "optiscaler"
    elif "xess" in upscalers:
        upscaler = "xess"
    elif "fsr31" in upscalers:
        upscaler = "fsr31"
    else:
        upscaler = ""
    if "dx12" in apis and upscaler:
        ways.append({"api": "d3d12", "exe": str(alternates.get("dx12", chosen)), "via": upscaler})
    older = next((api for api in ("dx11", "dx10", "dx9", "dx8") if api in apis), None)
    if older:
        ways.append({"api": "dxvk", "exe": str(alternates.get(older, chosen)), "via": older})
    if "vk" in apis:
        ways.append({"api": "vulkan", "exe": str(alternates.get("vk", chosen)), "via": "vk"})
    if ways:
        return ways, ""
    if "dx12" in apis:
        return ways, "dx12_without_upscaler"
    if "gl" in apis:
        return ways, "opengl"
    return ways, "unknown"


# --- The list ---------------------------------------------------------------------------------

def _watched(found, info):
    """The paths whose times say a game's files changed: its folder, the launcher's executable,
    and the executables the last look chose with their folders, where OptiScaler or an
    upscaler's DLL would go."""
    paths = [found.folder, found.exe]
    for exe in [info.get("exe")] + [way["exe"] for way in info.get("ways", ())] if info else ():
        if exe:
            paths += [Path(exe), Path(exe).parent]
    return [str(path) for path in _dedupe(paths)]


def _stamp(paths):
    stamp = []
    for path in paths:
        try:
            info = os.stat(path)
            stamp.append([path, info.st_size if os.path.isfile(path) else 0, info.st_mtime_ns])
        except OSError:
            stamp.append([path, None, None])
    return stamp


def _same_file(first, second):
    try:
        return os.path.samefile(first, second)
    except OSError:
        return _key(first) == _key(second)


def nr_state(game, root=None, hashes=None):
    """NR's installation beside one of the game's executables: {"installed", "nr_update",
    "nr_version", "nr_api", "nr_exe"}. Read each time, not kept with the rest: Install NR, Remove NR
    and a release updated in its folder change it without touching the game's files. Without
    `root` nothing is compared, and nothing said to need updating."""
    for exe in _dedupe([game["exe"], *(way["exe"] for way in game["ways"])] if game["exe"] else []):
        folder = Path(exe).parent / "dlss-nr"
        if not ((folder / core.OWNER_NAME).is_file() or (folder / core.GAME_FILES).is_file()):
            continue
        state = core.installation_state(root, folder, hashes) if root else None
        # The release NR came from: its version, else the folder it was in, which names the
        # version for a release's own ZIP (dlss-nr-windows-0.0.7).
        named = (state["version"] or (Path(state["release_root"]).name if state["release_root"] else None)) if state else None
        return {"installed": True, "nr_update": bool(state and not state["current"]),
                "nr_version": named, "nr_api": state["api"] if state else None,
                "nr_exe": state["exe"] if state else None}
    return {"installed": False, "nr_update": False, "nr_version": None, "nr_api": None, "nr_exe": None}


def _chosen_game(root):
    """The executable the setup's saved profile names, or None."""
    if not root:
        return None
    try:
        profile = core.load_profile(root)
    except (OSError, ValueError):
        return None
    exe = profile.game_exe if profile else None
    return exe if exe is not None and exe.suffix.lower() == ".exe" and exe.is_file() else None


def find_games(root=None, *, refresh=False, registry=None, environment=None, roots=None, emit=None):
    """Every game found, as the window lists it, with a count per source and what failed.

    What each game's files show is kept in the release's `work/windows-games.json`, by the folder,
    and read again where its stamp moved or `refresh` asks."""
    if registry is None:
        registry = Registry() if os.name == "nt" else NoRegistry()
    environment = os.environ if environment is None else environment
    started = time.monotonic()
    errors, listed = [], []
    for source, finder in LAUNCHERS:
        try:
            listed += finder(registry, environment, roots) if finder is xbox_games else finder(registry, environment)
        except Exception as error:  # a launcher's files we do not understand must not hide the rest
            errors.append({"source": source, "error": f"{type(error).__name__}: {error}"})
    chosen = _chosen_game(root)
    cache_path = Path(root) / "work" / CACHE_NAME if root else None
    cache = {} if refresh or cache_path is None else (_json_file(cache_path) or {})
    known = cache.get("games") if cache.get("schema_version") == SCHEMA_VERSION else None
    known = known if isinstance(known, dict) else {}
    games, kept, seen = [], {}, set()
    # A launcher's own entry first, then Windows' list for what no launcher named.
    for found in sorted(listed, key=lambda item: item.listed_program):
        key = _key(found.folder)
        if key in seen:
            continue
        entry = known.get(key)
        launcher_exe = str(found.exe) if found.exe else None
        if entry and entry.get("source") == found.source and entry.get("exe") == launcher_exe                 and isinstance(entry.get("stamp"), list) and entry["stamp"] == _stamp([part[0] for part in entry["stamp"]]):
            info, stamp = entry.get("info"), entry["stamp"]
        else:
            if emit:
                emit(f"Looking at {found.name}")
            try:
                info = inspect_game(found)
            except Exception as error:
                errors.append({"source": found.source, "game": found.name, "error": f"{type(error).__name__}: {error}"})
                continue
            stamp = _stamp(_watched(found, info))
        kept[key] = {"stamp": stamp, "source": found.source, "exe": launcher_exe, "info": info}
        seen.add(key)
        if info:
            # The name and icon are the launcher's, read each time.
            info = dict(info, name=found.name, icon=str(found.icon) if found.icon else "")
            games.append(info)
    # The game chosen by its executable, where no launcher's game has that executable.
    if chosen is not None and not any(_same_file(chosen, exe) for game in games
                                      for exe in [game["exe"], *(way["exe"] for way in game["ways"])] if exe):
        try:
            info = inspect_game(Found(chosen.stem, chosen.parent, "other", exe=chosen))
        except Exception as error:
            errors.append({"source": "other", "game": chosen.name, "error": f"{type(error).__name__}: {error}"})
            info = None
        if info:
            games.append(dict(info, chosen=True))
    hashes = {}
    for index, game in enumerate(games):
        try:
            games[index] = dict(game, **nr_state(game, root, hashes))
        except (OSError, ValueError) as error:
            errors.append({"source": game["source"], "game": game["name"], "error": f"{type(error).__name__}: {error}"})
            games[index] = dict(game, installed=False, nr_update=False, nr_version=None, nr_api=None, nr_exe=None)
    if cache_path is not None:
        try:
            core._atomic_json(cache_path, {"schema_version": SCHEMA_VERSION, "games": kept})
        except OSError as error:
            errors.append({"source": "cache", "error": str(error)})
    games.sort(key=lambda game: (not game["installed"], game["name"].casefold()))
    counts = {source: sum(game["source"] == source for game in games) for source in SOURCES}
    return {"ok": True, "games": games, "counts": counts, "errors": errors,
            "seconds": round(time.monotonic() - started, 2)}


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path)
    parser.add_argument("--refresh", action="store_true")
    arguments = parser.parse_args()
    print(json.dumps(find_games(arguments.root, refresh=arguments.refresh), ensure_ascii=False, indent=1))
