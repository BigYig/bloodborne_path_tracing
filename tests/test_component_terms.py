"""Frozen Windows player acknowledgment covers installed proprietary graphics DLLs."""
from paths import ROOT
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(ROOT / 'launcher'))
import bbport_component_terms as terms  # noqa: E402
import bbport_launcher_win as launcher  # noqa: E402


class ComponentTermsTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.port = Path(folder.name) / 'package'
        self.config = Path(folder.name) / 'config'
        self.record = self.config / terms.ACCEPTANCE_FILE
        self.report = mock.Mock()

    def write(self, name, text='test document'):
        path = self.port / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf-8')
        return path

    def install_dlss(self):
        self.write('bin/nvngx_dlss.dll')
        self.write('licenses/NVIDIA-DLSS-LICENSE.txt')
        return self.write('COMPONENT_TERMS.md')

    def ensure(self, interactive=True):
        return terms.ensure_accepted(self.port, self.config, interactive=interactive, report_error=self.report)

    def test_package_with_only_source_built_provider_passes_without_notices(self):
        self.write('fsr4vk/amd_fidelityfx_upscaler_vk.dll')
        with mock.patch.object(terms, 'confirm', side_effect=AssertionError('unexpected dialog')):
            self.assertTrue(self.ensure())
        self.assertFalse(self.config.exists())
        self.report.assert_not_called()

    def test_dlss_bridge_alone_triggers_nvidia_terms(self):
        self.write('bin/bbport_dlss.dll')
        self.write('licenses/NVIDIA-DLSS-LICENSE.txt')
        self.write('COMPONENT_TERMS.md')
        with mock.patch.object(terms, 'confirm', return_value=False) as confirm:
            self.assertFalse(self.ensure())
        self.assertEqual(list(confirm.call_args.args[0]), ['Component terms', 'NVIDIA DLSS'])
        self.assertFalse(self.record.exists())

    def test_cancel_leaves_existing_settings_alone(self):
        self.install_dlss()
        self.config.mkdir()
        settings = self.config / 'settings.json'
        settings.write_text('saved settings', encoding='utf-8')
        with mock.patch.object(terms, 'confirm', return_value=False):
            self.assertFalse(self.ensure())
        self.assertEqual(list(self.config.iterdir()), [settings])
        self.assertEqual(settings.read_text(encoding='utf-8'), 'saved settings')
        self.report.assert_not_called()

    def test_current_acceptance_allows_internal_runner_without_prompt(self):
        self.install_dlss()
        with mock.patch.object(terms, 'confirm', return_value=True) as confirm:
            self.assertTrue(self.ensure())
            self.assertTrue(self.ensure(interactive=False))
        confirm.assert_called_once_with({'Component terms': 'test document', 'NVIDIA DLSS': 'test document'})
        self.assertRegex(self.record.read_text(encoding='ascii'), r'^[0-9a-f]{64}$')
        self.report.assert_not_called()

    def test_missing_or_changed_acceptance_cannot_be_saved_by_internal_runner(self):
        summary = self.install_dlss()
        with mock.patch.object(terms, 'confirm', return_value=True) as confirm:
            self.assertFalse(self.ensure(interactive=False))
            self.assertFalse(self.config.exists())
            self.assertTrue(self.ensure())
            original = self.record.read_bytes()
            summary.write_text('revised component terms', encoding='utf-8')
            self.assertFalse(self.ensure(interactive=False))
        confirm.assert_called_once()
        self.assertEqual(self.record.read_bytes(), original)
        self.assertEqual(self.report.call_args_list, [mock.call(terms.REVIEW_REQUIRED)] * 2)

    def test_changed_component_set_requires_review_again(self):
        self.install_dlss()
        with mock.patch.object(terms, 'confirm', return_value=True) as confirm:
            self.assertTrue(self.ensure())
            self.write('bin/fsr24/amd_fidelityfx_upscaler_vk.dll')
            self.write('licenses/AMD-FSR-SDK-2.4-LICENSE.md', 'SDK 2.4 document')
            self.assertTrue(self.ensure())
        self.assertEqual(confirm.call_count, 2)
        self.assertEqual(list(confirm.call_args.args[0]), ['Component terms', 'NVIDIA DLSS', 'AMD FidelityFX SDK 2.4'])

    def test_missing_notices_block_launch_before_prompt(self):
        self.install_dlss()
        (self.port / 'licenses' / 'NVIDIA-DLSS-LICENSE.txt').unlink()
        with mock.patch.object(terms, 'confirm', side_effect=AssertionError('unexpected dialog')):
            self.assertFalse(self.ensure())
            self.assertFalse(self.ensure(interactive=False))
        self.assertIn('licenses/NVIDIA-DLSS-LICENSE.txt', self.report.call_args.args[0])
        self.assertFalse(self.config.exists())

    def test_cli_cancel_stops_launcher_before_loading_settings(self):
        self.install_dlss()
        for args in ([], ['--play'], ['--play', '--seamless'], ['--seamless'], ['--after', '123', '--play']):
            with self.subTest(args=args), mock.patch.object(sys, 'argv', ['Bloodborne.exe', *args]), \
                    mock.patch.multiple(launcher, FROZEN=True, PORT_DIR=self.port, CONFIG_DIR=self.config), \
                    mock.patch.object(launcher, 'load_settings') as settings, \
                    mock.patch.object(launcher, 'wait_for_exit') as wait, \
                    mock.patch.object(terms, 'confirm', return_value=False) as confirm:
                with self.assertRaises(SystemExit) as exit_:
                    launcher.main()
                self.assertEqual(exit_.exception.code, 1)
                settings.assert_not_called()
                confirm.assert_called_once()
                self.assertEqual(wait.call_args_list, [mock.call('123')] if '--after' in args else [])
        self.assertFalse(self.config.exists())

    def test_cli_internal_runner_refuses_on_stderr_then_runs_after_review(self):
        self.install_dlss()
        with mock.patch.object(sys, 'argv', ['Bloodborne.exe', '--run']), \
                mock.patch.multiple(launcher, FROZEN=True, PORT_DIR=self.port, CONFIG_DIR=self.config), \
                mock.patch.object(launcher, 'run_role', return_value=0) as run, \
                mock.patch.object(launcher, 'attach_stdio'), mock.patch.object(sys, 'stderr', io.StringIO()) as stderr, \
                mock.patch.object(terms, 'confirm', return_value=True) as confirm:
            with self.assertRaises(SystemExit) as exit_:
                launcher.main()
            self.assertEqual(exit_.exception.code, 1)
            self.assertIn(terms.REVIEW_REQUIRED, stderr.getvalue())
            confirm.assert_not_called()
            run.assert_not_called()
            self.assertTrue(self.ensure())
            with self.assertRaises(SystemExit) as exit_:
                launcher.main()
            self.assertEqual(exit_.exception.code, 0)
            confirm.assert_called_once()
            run.assert_called_once_with(['--run'])

    def test_script_and_source_runner_keep_existing_dispatch(self):
        self.install_dlss()
        for frozen, role in ((True, ['--script', 'smoke.py']), (False, ['--run'])):
            with self.subTest(role=role), mock.patch.object(sys, 'argv', ['Bloodborne', *role]), \
                    mock.patch.multiple(launcher, FROZEN=frozen, PORT_DIR=self.port, CONFIG_DIR=self.config), \
                    mock.patch.object(terms, 'ensure_accepted') as ensure, \
                    mock.patch.object(launcher, 'run_role', return_value=12) as run:
                with self.assertRaises(SystemExit) as exit_:
                    launcher.main()
                self.assertEqual(exit_.exception.code, 12)
                run.assert_called_once_with(role)
                ensure.assert_not_called()
