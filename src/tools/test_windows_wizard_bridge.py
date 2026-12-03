"""Exercise the native argument boundary and failure reporting of the GUI bridge."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import windows_wizard as bridge


class BridgeTests(unittest.TestCase):
    @unittest.skipUnless(os.name == 'nt', 'Uses the actual Windows game argument parser')
    def test_windows_paths_and_shell_characters_remain_literal_arguments(self):
        wanted = ['+r_mode', '-1', '--assets', r'D:\Games (test)\assets with spaces' + chr(92),
                  'say "hello"', '&', '%PATH%', '$(not-a-command)', 'two\\slashes']
        self.assertEqual(bridge.windows_arguments(subprocess.list2cmdline(wanted)), wanted)

    def test_failed_check_has_nonzero_exit_and_readable_json(self):
        with tempfile.TemporaryDirectory(prefix='nr bridge (test) ') as room:
            root = Path(room)
            request = root / 'request.json'
            result = root / 'result.json'
            request.write_text(json.dumps({'root': 'ignored old root', 'python': sys.executable,
                'game_exe': str(root / 'game.exe'), 'dll': None}), encoding='utf-8')
            with mock.patch.object(bridge.core, 'validate', return_value={
                    'ok': False, 'checks': [{'name': 'runtime', 'ok': False, 'detail': 'Missing allocator'}]}), \
                 mock.patch.object(sys, 'argv', ['wizard', 'check', '--root', str(root),
                    '--input', str(request), '--output', str(result)]):
                self.assertEqual(bridge.main(), 1)
            data = json.loads(result.read_text(encoding='utf-8'))
            self.assertFalse(data['ok'])
            self.assertEqual(data['profile']['root'], str(root.resolve()))
            self.assertIn('Missing allocator', data['checks'][0]['detail'])
            self.assertFalse(result.with_suffix('.new').exists())

    def test_games_needs_no_profile_and_passes_the_refresh_on(self):
        import game_library
        with tempfile.TemporaryDirectory(prefix='nr games bridge ') as room:
            root = Path(room)
            request = root / 'request.json'
            result = root / 'result.json'
            request.write_text(json.dumps({'refresh': True}), encoding='utf-8')
            found = {'ok': True, 'games': [{'name': 'DOOM'}], 'counts': {}, 'errors': [], 'seconds': 0.1}
            with mock.patch.object(game_library, 'find_games', return_value=dict(found)) as games, \
                 mock.patch.object(sys, 'argv', ['wizard', 'games', '--root', str(root),
                    '--input', str(request), '--output', str(result)]):
                self.assertEqual(bridge.main(), 0)
            self.assertEqual(games.call_args.args, (root,))
            self.assertTrue(games.call_args.kwargs['refresh'])
            data = json.loads(result.read_text(encoding='utf-8'))
            self.assertEqual((data['action'], data['games']), ('games', [{'name': 'DOOM'}]))
            self.assertNotIn('profile', data)

    def test_pacing_bridge_keeps_gpu_image_choice_and_requested_pacing(self):
        with tempfile.TemporaryDirectory(prefix='nr gpu profile bridge ') as room:
            root = Path(room)
            request = root / 'request.json'
            result = root / 'result.json'
            request.write_text(json.dumps({'python': sys.executable,
                'game_exe': str(root / 'game.exe'), 'gpu_image_path': True,
                'nr_async': True, 'nr_every': 3}), encoding='utf-8')
            with mock.patch.object(bridge.core, 'set_pacing', return_value={
                    'ok': True, 'applied': False}) as pacing, \
                 mock.patch.object(sys, 'argv', ['wizard', 'pacing', '--root', str(root),
                    '--input', str(request), '--output', str(result)]):
                self.assertEqual(bridge.main(), 0)
            profile = pacing.call_args.args[0]
            self.assertTrue(profile.gpu_image_path)
            self.assertEqual((profile.nr_async, profile.nr_every), (True, 3))
            data = json.loads(result.read_text(encoding='utf-8'))
            self.assertTrue(data['profile']['gpu_image_path'])
            self.assertEqual((data['profile']['nr_async'], data['profile']['nr_every']), (True, 3))

    def test_preset_bridge_sets_the_network_as_pacing_does(self):
        with tempfile.TemporaryDirectory(prefix='nr preset bridge ') as room:
            root = Path(room)
            request = root / 'request.json'
            result = root / 'result.json'
            request.write_text(json.dumps({'python': sys.executable,
                'game_exe': str(root / 'game.exe'), 'preset': 'B'}), encoding='utf-8')
            with mock.patch.object(bridge.core, 'set_pacing', return_value={
                    'ok': True, 'applied': True}) as pacing, \
                 mock.patch.object(sys, 'argv', ['wizard', 'preset', '--root', str(root),
                    '--input', str(request), '--output', str(result)]):
                self.assertEqual(bridge.main(), 0)
            self.assertEqual(pacing.call_args.args[0].preset, 'B')
            data = json.loads(result.read_text(encoding='utf-8'))
            self.assertEqual((data['action'], data['profile']['preset']), ('preset', 'B'))

    def test_no_profile_failure_is_reported_instead_of_silent_console_exit(self):
        with tempfile.TemporaryDirectory(prefix='nr no profile ') as room:
            output = Path(room) / 'result.json'
            with mock.patch.object(bridge.core, 'load_profile', return_value=None), \
                 mock.patch.object(sys, 'argv', ['wizard', 'on', '--root', room, '--output', str(output)]):
                self.assertEqual(bridge.main(), 1)
            data = json.loads(output.read_text())
            self.assertFalse(data['ok'])
            self.assertIn('Choose your game', data['error'])

    def test_runtime_controls_work_before_profile_and_only_write_command_line_root(self):
        with tempfile.TemporaryDirectory(prefix='nr controls bridge (test) ') as room:
            root = Path(room) / 'chosen root (release)'
            other = Path(room) / 'ignored input root'
            root.mkdir()
            other.mkdir()
            request = root / 'request.json'
            output = root / 'result.json'
            request.write_text(json.dumps({'root': str(other), 'game_exe': 'ignored.exe',
                                           'settings': {'render_scale': 0.3, 'min_extent': 128}}), encoding='utf-8')
            for action in ('settings', 'settings-save'):
                with mock.patch.object(bridge.core, 'load_profile', side_effect=AssertionError('No launch profile needed')), \
                     mock.patch.object(sys, 'argv', ['wizard', action, '--root', str(root),
                        '--input', str(request), '--output', str(output)]):
                    self.assertEqual(bridge.main(), 0)
            data = json.loads(output.read_text(encoding='utf-8'))
            self.assertEqual(data['settings']['render_scale'], 0.3)
            self.assertEqual(data['settings']['min_extent'], 128)
            self.assertNotIn('profile', data)
            self.assertFalse((other / 'work').exists())
            self.assertFalse((root / 'work/windows-profile.json').exists())
            self.assertFalse((root / 'work/nr_trigger').exists())
            request.write_text(json.dumps({'reset': ['render_scale']}), encoding='utf-8')
            with mock.patch.object(sys, 'argv', ['wizard', 'settings-reset', '--root', str(root),
                    '--input', str(request), '--output', str(output)]):
                self.assertEqual(bridge.main(), 0)
            data = json.loads(output.read_text(encoding='utf-8'))
            self.assertEqual(data['settings']['render_scale'], 1)
            self.assertEqual(data['settings']['min_extent'], 128)

    def test_invalid_control_save_has_nonzero_exit_and_preserves_existing_settings(self):
        with tempfile.TemporaryDirectory(prefix='nr bad controls ') as room:
            root = Path(room)
            request = root / 'request.json'
            output = root / 'result.json'
            bridge.core.save_settings(root, {'render_scale': 0.4})
            before = (root / 'work/nr_settings.json').read_bytes()
            request.write_text(json.dumps({'settings': {'render_scale': -1}}), encoding='utf-8')
            with mock.patch.object(sys, 'argv', ['wizard', 'settings-save', '--root', room,
                    '--input', str(request), '--output', str(output)]):
                self.assertEqual(bridge.main(), 1)
            data = json.loads(output.read_text(encoding='utf-8'))
            self.assertFalse(data['ok'])
            self.assertIn('render_scale', data['error'])
            self.assertEqual((root / 'work/nr_settings.json').read_bytes(), before)


if __name__ == '__main__':
    unittest.main()
