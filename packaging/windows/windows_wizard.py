#!/usr/bin/env python3
"""JSON bridge between the native Windows setup window and the runtime tools."""
from __future__ import annotations

import argparse
import ctypes
import json
import os
from pathlib import Path
import shlex
import sys
import traceback

# This file's folder, for windows_wizard_core and windows_launch beside it. The release's own
# Python leaves it off sys.path: its ._pth makes it isolated, as -I would (scripts/fetch_python.py).
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import windows_wizard_core as core  # noqa: E402


def release_root() -> Path:
    here = Path(__file__).resolve().parent
    return here.parent if (here / 'get_weights.py').is_file() else here.parents[1]


def windows_arguments(text: str) -> list[str]:
    if not text.strip():
        return []
    if os.name != 'nt':
        return shlex.split(text)
    # Match the argument rules used by Windows games; never send this to a shell.
    shell = ctypes.WinDLL('shell32', use_last_error=True)
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    shell.CommandLineToArgvW.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_int)]
    shell.CommandLineToArgvW.restype = ctypes.POINTER(ctypes.c_wchar_p)
    kernel.LocalFree.argtypes = [ctypes.c_void_p]
    kernel.LocalFree.restype = ctypes.c_void_p
    count = ctypes.c_int()
    array = shell.CommandLineToArgvW('nr-game ' + text, ctypes.byref(count))
    if not array:
        raise OSError(ctypes.get_last_error(), 'Could not read game arguments')
    try:
        return [array[index] for index in range(1, count.value)]
    finally:
        kernel.LocalFree(array)


def _steam_first(action, profile, emit):
    """`action`, once Steam's launch options are back, where a setup from before the proxy
    left them starting a game through NR's wrapper.

    Setup no longer sets them: vulkan-1.dll beside the game gives it NR's environment whatever
    starts it. The window has no Restore Steam button for what is left of them."""
    import windows_launch as launch
    restored = launch.restore_steam(profile, emit=emit)
    if not restored.get('ok'):
        return restored
    result = action(profile, emit=emit)
    if restored.get('changed'):
        result['steam_restored'] = True
    return result


def remove_nr(profile, emit):
    """Remove NR as one step: Steam's launch options for the game go back first.

    With them still pointing at NR's wrapper the game would not start once the layer is gone,
    which is why core.uninstall refuses while they are set. In the window that refusal left
    the user pressing Remove NR again and again; Restore Steam was a button they had to find."""
    return _steam_first(core.uninstall, profile, emit)


def install_nr(profile, emit):
    """Install NR, Steam's launch options first. NR's wrapper in them does nothing the proxy
    does not, and Install and Remove NR are the only places they still go back."""
    return _steam_first(core.install, profile, emit)


def main() -> int:
    # The window keeps this process's output in files and reads them as UTF-8, while Python writes
    # a file in Windows' ANSI code page. On a Chinese Windows that is GBK, which has no ®, ™ or ©,
    # so the first game named with one stopped the list of games (issue #55). In UTF-8 every name
    # goes out whole; a character no encoding can write (a lone surrogate) goes out escaped.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, 'reconfigure'):
            stream.reconfigure(encoding='utf-8', errors='backslashreplace')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('discover', 'check', 'dependencies', 'install', 'uninstall',
        'launch', 'on', 'off', 'status', 'report', 'save', 'settings', 'settings-save', 'settings-reset',
        'speedtest', 'pacing', 'preset', 'games'))
    parser.add_argument('--root', type=Path, default=release_root())
    parser.add_argument('--input', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--destination', type=Path)
    args = parser.parse_args()
    events: list[str] = []

    def emit(message):
        events.append(str(message))
        print(str(message), flush=True)

    try:
        if args.action == 'discover':
            profile = core.load_profile(args.root, adopt=True)
            result = {'ok': True, 'candidates': core.discover_python(args.root),
                      'profile': profile.to_dict() if profile else None}
        elif args.action == 'games':
            # The games on this PC for the window's list; no profile is needed for it. A request
            # may say {"refresh": true}, which reads every game's files again.
            import game_library
            values = json.loads(args.input.read_text(encoding='utf-8-sig')) if args.input else {}
            if not isinstance(values, dict):
                raise ValueError('The games request must be a JSON object.')
            result = game_library.find_games(args.root, refresh=bool(values.get('refresh')), emit=emit)
        elif args.action in ('settings', 'settings-save', 'settings-reset'):
            # Runtime controls are root-scoped and available before installation.
            # Ignore any input launch profile or root: a slider cannot change the
            # selected game, Steam configuration, Python or effect on/off state.
            values = json.loads(args.input.read_text(encoding='utf-8-sig')) if args.input else {}
            if not isinstance(values, dict):
                raise ValueError('Runtime settings input must be a JSON object.')
            if args.action == 'settings':
                result = core.get_settings(args.root)
            elif args.action == 'settings-save':
                # **A panel save carries no knobs, and must not be validated as one.** The two
                # used to be one call with `settings: {}`, which still ran `save_settings`'s
                # whole-table validation - so a single hand-edited knob sitting out of range in
                # the file made "show the graphs in the corner" fail with
                # "render_scale must be between 0.1 and 1". The keys are independent; the
                # calls are too.
                panel = values.get('panel')
                knobs = values.get('settings')
                if knobs:
                    result = core.save_settings(args.root, knobs)
                elif panel:
                    result = core.get_settings(args.root)
                else:
                    raise ValueError('Specify the runtime settings to save.')
                # The panel's own keys, when the window carried them: separate from the knobs
                # because a daemon never reads them, and separate from the launch profile because
                # they belong to the panel rather than to how the game is started.
                if panel:
                    core.save_panel_preferences(args.root, panel)
            else:
                result = core.reset_settings(args.root, values.get('reset'))
        else:
            measure = None
            if args.input:
                values = json.loads(args.input.read_text(encoding='utf-8-sig'))
                values['root'] = str(args.root.resolve())
                if 'game_args_raw' in values:
                    values['game_args'] = windows_arguments(values.pop('game_args_raw'))
                if args.action == 'speedtest':
                    # `preset` in a speed-test request names the network to MEASURE, which is a
                    # different question from the one a game runs. It is taken out before the
                    # profile is read, so one word cannot mean two things in one request.
                    measure = values.pop('preset', None)
                    if measure is not None and (not isinstance(measure, str) or not measure.strip()):
                        raise ValueError('Specify the network to measure, A or B.')
                    measure = measure.strip().upper() if measure else None
                profile = core.Profile.from_dict(values)
            else:
                profile = core.load_profile(args.root)
            if profile is None:
                raise ValueError('Choose your game and Python first.')
            if args.action == 'check':
                result = core.validate(profile)
            elif args.action == 'dependencies':
                result = core.ensure_dependencies(profile, emit=emit)
            elif args.action == 'install':
                result = install_nr(profile, emit)
            elif args.action == 'uninstall':
                result = remove_nr(profile, emit)
            elif args.action == 'launch':
                import windows_launch as launch
                result = launch.launch(profile, emit=emit)
            elif args.action in ('on', 'off'):
                result = core.set_effect(profile, args.action == 'on')
            elif args.action == 'status':
                result = core.status(profile)
                result.setdefault('ok', True)
            elif args.action == 'save':
                core.save_profile(profile)
                result = {'ok': True, 'profile': profile.to_dict()}
            elif args.action == 'speedtest':
                # Left out, as the window's button leaves it, every network this release
                # carries is measured, A first.
                result = core.speed_test(profile, emit=emit, preset=measure)
            elif args.action in ('pacing', 'preset'):
                # The network is set as frame pacing is; the window words each on its own.
                result = core.set_pacing(profile)
            else:
                if args.destination is None:
                    raise ValueError('Choose a report destination.')
                result = core.export_report(profile, args.destination)
            if not isinstance(result, dict):
                result = {'ok': True, 'result': result}
            result.setdefault('profile', profile.to_dict())
        result['action'] = args.action
        result['events'] = events
    except Exception as error:
        traceback.print_exc()
        result = {'ok': False, 'action': args.action, 'error': str(error), 'events': events}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temporary = args.output.with_suffix('.new')
    temporary.write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    temporary.replace(args.output)
    return 0 if result.get('ok', False) else 1


if __name__ == '__main__':
    raise SystemExit(main())
