"""Is every launcher function complete? Run after every larger change (tools/check_launcher.py runs this
with the other launcher tests and prints a summary).

Statically, over launcher/bbport_*.py: every attribute a class reads from `self` (a widget, a method, a
setting) is made somewhere: assigned, defined as a method, or a class attribute. The launcher's mixins
count as one class, and what the setup guide reads from the launcher (`app.x`) is checked against it.
This is the check that finds an `update notice that packs before self.side_note` after the side bar
lost side_note.

Live, on Windows with a display, on copies only (nothing is written to the player's files): the
launcher opens every page in both views and the setup guide's steps, checks the PT settings,
and keeps its background loop running past a failing call. Any error a Tk
callback raises on the way fails the check."""
from paths import ROOT
import ast
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(ROOT / 'launcher'))
sys.path.insert(0, str(ROOT / 'scripts'))

LAUNCHER = ROOT / 'launcher'
# One object at run time: Launcher(SetupMixin, HelpMixin, SearchMixin, PadMixin).
LAUNCHER_GROUP = {'Launcher', 'SetupMixin', 'HelpMixin', 'SearchMixin', 'PadMixin'}
SKIP_FILES = {'bbport_launcher.py'}  # the Linux launcher (GTK): a program of its own


def sources():
    return [p for p in sorted(LAUNCHER.glob('bbport_*.py'))
            if not p.name.startswith('bbport_lang') and p.name not in SKIP_FILES]


def is_self(node, name='self'):
    return isinstance(node, ast.Name) and node.id == name


def app_reference(node):
    """`app` or `self.app`: the launcher, inside a helper class that keeps it as self.app."""
    return is_self(node, 'app') or (isinstance(node, ast.Attribute) and node.attr == 'app' and is_self(node.value))


class ClassInfo:
    def __init__(self, name, path):
        self.name, self.paths = name, {path}
        self.defined, self.used = set(), {}  # used: name -> 'file:line'
        self.external_bases = False
        self.keeps_app = False  # self.app is the launcher
        self.app_used = {}


def collect():
    """{class name or 'Launcher' for the group: ClassInfo}, and the launcher attributes other code sets."""
    classes, app_set = {}, set()
    for path in sources():
        tree = ast.parse(path.read_text(encoding='utf-8'), filename=str(path))
        local = {node.name for node in tree.body if isinstance(node, ast.ClassDef)}
        for node in tree.body:
            if not isinstance(node, ast.ClassDef):
                continue
            key = 'Launcher' if node.name in LAUNCHER_GROUP else f'{path.name}:{node.name}'
            info = classes.setdefault(key, ClassInfo(key, path.name))
            info.paths.add(path.name)
            for base in node.bases:
                if not (isinstance(base, ast.Name) and (base.id in local or base.id in LAUNCHER_GROUP)
                        or isinstance(base, ast.Attribute) and base.attr in LAUNCHER_GROUP):
                    if not (isinstance(base, ast.Name) and base.id == 'object'):
                        info.external_bases = True
            for item in node.body:
                if isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)):
                    info.defined.add(item.name)
                elif isinstance(item, ast.Assign):
                    info.defined.update(t.id for t in item.targets if isinstance(t, ast.Name))
                elif isinstance(item, ast.AnnAssign) and isinstance(item.target, ast.Name):
                    info.defined.add(item.target.id)
            for sub in ast.walk(node):
                if isinstance(sub, ast.Attribute) and is_self(sub.value):
                    if isinstance(sub.ctx, (ast.Store, ast.Del)):
                        info.defined.add(sub.attr)
                        if sub.attr == 'app' and key != 'Launcher':
                            info.keeps_app = True
                    elif not sub.attr.startswith('__'):
                        info.used.setdefault(sub.attr, f'{path.name}:{sub.lineno}')
                elif isinstance(sub, ast.Attribute) and app_reference(sub.value) and key != 'Launcher':
                    if isinstance(sub.ctx, (ast.Store, ast.Del)):
                        app_set.add(sub.attr)
                    else:
                        info.app_used.setdefault(sub.attr, f'{path.name}:{sub.lineno}')
    return classes, app_set


def missing_attributes():
    """['Launcher.side_note (bbport_launcher_win.py:3750)', …]: attributes read but never made."""
    classes, app_set = collect()
    launcher = classes['Launcher']
    available = launcher.defined | app_set
    problems = [f'Launcher.{name} ({where})' for name, where in sorted(launcher.used.items())
                if name not in available]
    for key, info in sorted(classes.items()):
        if key == 'Launcher':
            continue
        if not info.external_bases:
            problems += [f'{key}.{name} ({where})' for name, where in sorted(info.used.items())
                         if name not in info.defined]
        if info.keeps_app:
            problems += [f'{key}: launcher.{name} ({where})' for name, where in sorted(info.app_used.items())
                         if name not in available]
    return problems


class StaticTests(unittest.TestCase):
    def test_every_attribute_read_is_made_somewhere(self):
        self.assertEqual(missing_attributes(), [])

    def test_the_check_finds_a_missing_attribute(self):
        """The check itself: an attribute only read (like side_note after the side bar changed) is found."""
        source = 'class Launcher:\n    def offer(self):\n        self.box.pack(before=self.side_note)\n' \
                 '    def build(self):\n        self.box = 1\n'
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / 'bbport_fake.py').write_text(source, encoding='utf-8')
            global LAUNCHER
            saved, LAUNCHER = LAUNCHER, Path(folder)
            try:
                self.assertEqual([p.split(' ')[0] for p in missing_attributes()], ['Launcher.side_note'])
            finally:
                LAUNCHER = saved


@unittest.skipUnless(sys.platform == 'win32', 'the launcher window is Windows only')
class LiveTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            import tkinter as tk
            from tkinter import filedialog, messagebox, ttk
            cls.root = tk.Tk()
        except Exception:  # no display
            raise unittest.SkipTest('no display') from None
        import bbport_launcher_win as L
        cls.L = L
        cls.temp = tempfile.TemporaryDirectory()
        cls.saved = {name: getattr(L, name) for name in ('CONFIG_DIR', 'CONFIG_FILE', 'LANG', 'ini_path')}
        L.CONFIG_DIR = Path(cls.temp.name)
        L.CONFIG_FILE = L.CONFIG_DIR / 'settings.json'
        L.ini_path = lambda: Path(cls.temp.name) / 'bbport.ini'
        L.ini_path().write_text('upscaler=off\nfsr411_backend=vk\n', encoding='utf-8')
        L.LANG = 'en'
        patches = [('collect', lambda self: None),
                   ('maybe_open_setup', lambda self: None)]
        cls.originals = {name: getattr(L.Launcher, name) for name, _f in patches}
        for name, function in patches:
            setattr(L.Launcher, name, function)
        cls.errors = []
        cls.root.report_callback_exception = lambda kind, value, trace: cls.errors.append(f'{kind.__name__}: {value}')
        messagebox.askyesno = lambda *a, **k: False  # never confirms a dialog during the check
        cls.root.withdraw()
        cls.app = L.Launcher(cls.root, tk, ttk, filedialog, messagebox)
        cls.root.geometry('1280x900+0+0')
        cls.root.deiconify()
        cls.pump(3)

    @classmethod
    def tearDownClass(cls):
        cls.root.destroy()
        for name, function in cls.originals.items():
            setattr(cls.L.Launcher, name, function)
        for name, value in cls.saved.items():
            setattr(cls.L, name, value)
        cls.temp.cleanup()

    @classmethod
    def pump(cls, seconds):
        end = time.time() + seconds
        while time.time() < end:
            cls.root.update()
            time.sleep(0.01)

    def setUp(self):
        self.errors.clear()

    def tearDown(self):
        self.assertEqual(self.errors, [], 'errors in Tk callbacks')

    def test_every_page_opens_in_both_views(self):
        for mode in ('simple', 'expert'):
            self.app.expert_var.set(mode == 'expert')
            self.app.toggle_mode()
            for name, _title in self.L.NAV_SIMPLE + (self.L.NAV_EXPERT if mode == 'expert' else []):
                with self.subTest(view=mode, page=name):
                    self.app.show(name)
                    self.pump(0.3)
                    self.assertEqual(self.app.current_page, name)

    def test_only_supermedo_server(self):
        """Since 1.9.5 beta 10 the Online page offers SuperMedo Server only: no own server (Seamless co-op's own
        start keeps one: settled_pool), and a saved own server shows SuperMedo Server's."""
        self.app.expert_var.set(True)
        self.app.toggle_mode()
        self.app.show('online')
        self.pump(0.3)

        def texts(widget):
            found = []
            for child in widget.winfo_children():
                try:
                    if child.winfo_ismapped():
                        found.append(str(child.cget('text')))
                except Exception:  # a widget without text
                    pass
                found += texts(child)
            return found
        shown = texts(self.root)
        self.assertNotIn(self.L._("Own server (Seamless co-op, a friend's)"), shown)
        self.assertNotIn(self.L._('Server address'), shown)
        self.assertTrue([t for t in shown if t.startswith(self.L._('SuperMedo Server'))])

    def test_sign_out_only_while_signed_in(self):
        """The Online page's Sign out was clickable with nobody signed in to SuperMedo Server: greyed out then, and
        usable once a sign-in filled the account."""
        self.app.show('online')
        self.pump(0.3)
        button, = [w for w in self.widgets(self.app.pages['online'])
                   if w.winfo_class() == 'TButton' and str(w.cget('text')) == self.L._('Sign out')]
        npid, password = self.app.var('supermedo_npid', 'app'), self.app.var('supermedo_pass', 'app')
        saved = npid.get(), password.get()
        try:
            npid.set('')
            password.set('')
            self.assertTrue(button.instate(['disabled']))
            npid.set('Hunter')  # a name alone is no account to sign in with
            self.assertTrue(button.instate(['disabled']))
            password.set('secret')  # what "Sign in with Discord" and "Create account" set
            self.assertFalse(button.instate(['disabled']))
            button.invoke()
            self.assertEqual((npid.get(), password.get()), ('', ''))
            self.assertTrue(button.instate(['disabled']))
        finally:
            npid.set(saved[0])
            password.set(saved[1])

    def test_advanced_and_help_omit_upstream_controls(self):
        for page in ('advanced', 'help'):
            self.app.show(page)
            entries = {entry['key'] for entry in self.app.search_settings}
            self.assertTrue({'button:updates', 'button:versions', 'button:news', 'button:benchmark'}.isdisjoint(entries))

    def test_a_failing_background_call_does_not_stop_the_loop(self):
        ran = []
        self.app.ui_calls.put(lambda: 1 / 0)
        self.app.ui_calls.put(lambda: ran.append(True))
        self.pump(0.5)
        self.assertEqual(ran, [True])
        self.assertEqual(len(self.errors), 1)  # the failing call is reported, the next one still ran
        self.errors.clear()

    def test_graphics_has_pt_controls(self):
        for page in ('picture', 'graphics'):
            self.app.show(page)
            widgets = set(self.widgets(self.app.pages[page]))
            controls = {e['key']: e['widget'] for e in self.app.search_settings if e['widget'] in widgets}
            self.assertEqual(controls['rt_quality'].cget('values'), ('Low', 'Med', 'High', 'Ultra', 'Custom'))
            self.assertEqual(controls['rt_path'].winfo_class(), 'TCheckbutton')
            self.assertEqual(controls['rt_path_denoiser'].cget('values'),
                             tuple(labels[0] for _, labels in self.L.pt_denoisers()))

        ssao = controls['effect_ssao']
        pt = self.app.var('rt_path', 'ini')
        saved = self.app.var('effect_ssao', 'ini')
        self.addCleanup(pt.set, pt.get())
        self.addCleanup(saved.set, saved.get())
        saved.set(True)
        pt.set(True)
        self.assertTrue(ssao.instate(['disabled', '!selected']))
        pt.set(False)
        self.assertTrue(ssao.instate(['!disabled', 'selected']))
        self.assertTrue(saved.get())

    def test_ray_reconstruction_locks_conflicting_graphics_controls(self):
        keys = ('rt_path', 'rt_path_denoiser', 'upscaler', 'output_res',
                'effect_dof', 'sharp_ui', 'live_resolution')
        settings = {key: self.app.var(key, 'ini') for key in keys}
        for key, value in zip(keys, (True, '1', 'dlss', '2560x1440', True, True, '0')):
            var = settings[key]
            self.addCleanup(var.set, var.get())
            var.set(value)

        for page in ('picture', 'graphics'):
            self.app.show(page)
        controls = {e['key']: e['widget'] for e in self.app.search_settings if e['key'] in keys}
        dof, sharp, live = (controls[key] for key in ('effect_dof', 'sharp_ui', 'live_resolution'))

        def check_overrides():
            self.assertTrue(dof.instate(['disabled', '!selected']))
            self.assertTrue(sharp.instate(['disabled', '!selected']))
            self.assertTrue(live.instate(['disabled']))
            self.assertEqual(live.current(), 2)
            self.assertEqual(tuple(settings[key].get() for key in keys[-3:]), (True, True, '0'))

        check_overrides()
        for key, value in (('rt_path', False), ('rt_path_denoiser', '0'),
                           ('upscaler', 'off'), ('output_res', '3440x1440')):
            with self.subTest(key=key):
                original = settings[key].get()
                settings[key].set(value)
                self.assertTrue(dof.instate(['!disabled', 'selected']))
                self.assertTrue(sharp.instate(['!disabled', 'selected']))
                self.assertTrue(live.instate(['!disabled', 'readonly']))
                self.assertEqual(live.current(), 1)
                settings[key].set(original)
                check_overrides()

    def test_the_setup_guide_steps_through(self):
        import bbport_setup
        self.app.open_setup()
        self.pump(0.5)
        guide = self.app.guide
        try:
            for step in range(len(bbport_setup.STEPS)):
                with self.subTest(step=bbport_setup.STEPS[step][0]):
                    guide.show(step)
                    self.pump(0.5)
        finally:
            guide.closed = True
            guide.frame.destroy()

    def widgets(self, parent):
        for child in parent.winfo_children():
            yield child
            yield from self.widgets(child)


if __name__ == '__main__':
    unittest.main()
