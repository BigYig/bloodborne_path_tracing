"""Path tracing settings from the launcher share the overlay's INI."""
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from paths import ROOT

sys.path.insert(0, str(ROOT / 'launcher'))
import bbport_launcher_win as launcher


class PathTracingLauncherTests(unittest.TestCase):
    def test_fresh_settings_enable_high_independently_of_upscaling(self):
        self.assertEqual(launcher.pt_ini_edits(['upscaler=off', '# rt_path=0'], {}),
                         {'rt_shadows': '1', 'rt_path': '1', 'rt_quality': 'high', 'rt_path_denoiser': '1'})

    def test_first_save_with_pt_off_leaves_stock_model_lod(self):
        edits = launcher.pt_ini_edits(['upscaler=off'], {'rt_path': '0'})
        self.assertEqual(edits, {'rt_shadows': '0', 'rt_path': '0', 'rt_quality': 'high', 'rt_path_denoiser': '1'})

    def test_legacy_settings_appear_custom_with_no_ini_migration(self):
        lines = ['rt_shadows=1', 'rt_path=1', 'rt_future=9']
        self.assertEqual(launcher.pt_ini_display(launcher.ini_entries(lines)),
                         {'rt_path': '1', 'rt_quality': 'custom', 'rt_path_denoiser': '1'})
        self.assertEqual(launcher.pt_ini_edits(lines, {'rt_path': '1', 'rt_quality': 'custom',
                                                      'rt_path_denoiser': '1'}), {})

    def test_switch_preserves_startup_scene_after_enabling(self):
        lines = ['rt_shadows=0', 'rt_path=1', 'rt_quality=med']
        self.assertEqual(launcher.pt_ini_edits(lines, {'rt_path': '1'}),
                         {'rt_shadows': '1', 'rt_path': '1'})
        self.assertEqual(launcher.pt_ini_edits(['rt_shadows=1', 'rt_path=1'], {'rt_path': '0'}),
                         {'rt_path': '0'})

    def test_nrd_setting_requires_a_source_checkout_with_the_installed_dll(self):
        lines = ['rt_shadows=1', 'rt_path=1', 'rt_path_denoiser=2']
        entries = launcher.ini_entries(lines)
        with TemporaryDirectory() as temp, patch.object(launcher, 'PORT_DIR', Path(temp)):
            with patch.object(launcher, 'FROZEN', False):
                self.assertEqual(launcher.pt_ini_display(entries)['rt_path_denoiser'], '0')
                sdk = Path(temp) / 'out'
                sdk.mkdir()
                (sdk / 'NRD.dll').touch()
                self.assertIn('2', dict(launcher.pt_denoisers()))
                self.assertEqual(launcher.pt_ini_display(entries)['rt_path_denoiser'], '2')
                self.assertEqual(launcher.pt_ini_edits(lines, {'rt_path_denoiser': '2'}), {})
                self.assertEqual(launcher.pt_ini_edits(lines, {'rt_path_denoiser': '1'}),
                                 {'rt_path_denoiser': '1'})
            with patch.object(launcher, 'FROZEN', True):
                self.assertNotIn('2', dict(launcher.pt_denoisers()))
                self.assertEqual(launcher.pt_ini_display(entries)['rt_path_denoiser'], '0')

    def test_preset_edit_keeps_custom_values_and_unrelated_settings(self):
        lines = ['rt_shadows=1', 'rt_path=1', 'rt_quality=custom', 'rt_future=9',
                 '# Custom settings', 'rt_fog_quality=3', 'rt_water=0',
                 'rt_keep_game_fog=1', 'rt_fog_game=0.25', 'rt_fog_far_density=0.05',
                 'rt_foliage=1', 'rt_leaf_light=0', 'rt_foliage_solid=1',
                 'rt_player_light_off=1', 'rt_fill_lights_off=0', 'rt_gi_eye=0', 'rt_glare=1',
                 'upscaler=off', 'fsr411_backend=vk']
        with TemporaryDirectory() as temp:
            path = Path(temp) / 'bbport.ini'
            path.write_text('\n'.join(lines) + '\n', encoding='utf-8')
            with patch.object(launcher, 'ini_path', return_value=path):
                values, disk = launcher.load_ini()
                self.assertEqual(values['rt_quality'], 'custom')
                launcher.save_ini(launcher.pt_ini_edits(disk, {'rt_quality': 'ultra'}), disk)
                self.assertEqual(path.read_text(encoding='utf-8').splitlines(),
                                 [line.replace('rt_quality=custom', 'rt_quality=ultra') for line in lines])

    def test_old_installer_role_exits_before_reading_user_settings(self):
        with patch.object(sys, 'argv', ['Bloodborne.exe', '--install-update', 'target', '1']), \
                patch.object(launcher, 'load_settings') as load_settings:
            with self.assertRaisesRegex(SystemExit, 'Updates are disabled'):
                launcher.main()
            load_settings.assert_not_called()

    def test_graphics_controls_sync_and_save_with_the_overlay(self):
        import tkinter as tk
        from tkinter import ttk
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(f'Tk display unavailable: {error}')
        self.addCleanup(root.destroy)
        root.withdraw()
        app = launcher.Launcher.__new__(launcher.Launcher)
        app.tk, app.ttk, app.dpi = tk, ttk, 1.0
        app.vars = {}
        app.app = dict(launcher.APP_DEFAULTS)
        app.remap_edits, app.mouse_edited, app.mod_order, app.patch_vars = {}, False, [], {}
        with TemporaryDirectory() as temp:
            path = Path(temp) / 'bbport.ini'
            settings = Path(temp) / 'settings.json'
            config = 'upscaler=off\nfsr411_backend=vk\n'
            path.write_text(config, encoding='utf-8')
            with patch.object(launcher, 'ini_path', return_value=path), \
                    patch.object(launcher, 'CONFIG_DIR', settings.parent), \
                    patch.object(launcher, 'CONFIG_FILE', settings), patch.object(launcher, 'LANG', 'en'):
                app.ini, app.ini_lines = launcher.load_ini()
                app.build_path_tracing(ttk.Frame(root))
                controls = {entry['key']: entry['widget'] for entry in app.search_settings}
                toggle, quality, denoiser = (controls[key] for key in ('rt_path', 'rt_quality', 'rt_path_denoiser'))
                self.assertIsInstance(toggle, ttk.Checkbutton)
                self.assertEqual(quality['values'], ('Low', 'Med', 'High', 'Ultra', 'Custom'))
                self.assertEqual(quality.get(), 'High')
                self.assertEqual(denoiser['values'], ('Built-in', 'DLSS Ray Reconstruction'))
                self.assertEqual(denoiser.get(), 'DLSS Ray Reconstruction')
                self.assertTrue(app.save_settings())
                self.assertIn('rt_quality=high', path.read_text(encoding='utf-8'))
                self.assertIn('rt_path_denoiser=1', path.read_text(encoding='utf-8'))

                config += 'rt_shadows=1\nrt_path=1\nrt_future=9\nrt_path_denoiser=0\n'
                path.write_text(config, encoding='utf-8')
                app.sync_ini()
                self.assertEqual(quality.get(), 'Custom')
                self.assertEqual(denoiser.get(), 'Built-in')
                self.assertTrue(app.save_settings())
                self.assertNotIn('rt_quality=', path.read_text(encoding='utf-8'))
                self.assertIn('rt_path_denoiser=0', path.read_text(encoding='utf-8'))

                app.var('rt_quality', 'ini').set('med')
                app.var('rt_path', 'ini').set(False)
                app.var('rt_path_denoiser', 'ini').set('1')
                # The overlay writes fresh manual values after the launcher controls were edited.
                path.write_text(config.replace('rt_future=9', 'rt_future=7'), encoding='utf-8')
                self.assertTrue(app.save_settings())
                values = launcher.ini_entries(path.read_text(encoding='utf-8').splitlines())
                self.assertEqual({key: values[key] for key in
                                  ('rt_shadows', 'rt_path', 'rt_quality', 'rt_path_denoiser', 'rt_future', 'upscaler')},
                                 {'rt_shadows': '1', 'rt_path': '0', 'rt_quality': 'med',
                                  'rt_path_denoiser': '1', 'rt_future': '7', 'upscaler': 'off'})

                values.update(rt_path='1', upscaler='dlss', output_res='2560x1440',
                              sharp_ui='1', live_resolution='0', effect_dof='1')
                path.write_text(''.join(f'{key}={value}\n' for key, value in values.items()), encoding='utf-8')
                app.sync_ini()
                effects = ttk.Frame(root)
                sharp = app.check(effects, 'sharp_ui', 'ini', 'Sharp UI', pt_override=True)
                dof = app.check(effects, 'effect_dof', 'ini', 'Depth of field', pt_override=True)
                live = app.choice(effects, 'live_resolution', 'ini', launcher.LIVE, pt_override='1')
                self.assertTrue(sharp.instate(['disabled', '!selected']))
                self.assertTrue(dof.instate(['disabled', '!selected']))
                self.assertEqual(live.current(), 2)
                self.assertTrue(app.save_settings())
                saved = launcher.ini_entries(path.read_text(encoding='utf-8').splitlines())
                self.assertEqual((saved['sharp_ui'], saved['effect_dof'], saved['live_resolution']), ('1', '1', '0'))

                saved.update(effect_dof='0', live_resolution='auto')
                path.write_text(''.join(f'{key}={value}\n' for key, value in saved.items()), encoding='utf-8')
                app.sync_ini()
                self.assertEqual(live.current(), 2)
                app.var('rt_path_denoiser', 'ini').set('0')
                self.assertTrue(sharp.instate(['!disabled', 'selected']))
                self.assertTrue(dof.instate(['!disabled', '!selected']))
                self.assertEqual(live.current(), 0)


if __name__ == '__main__':
    unittest.main()
