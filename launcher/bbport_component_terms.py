# SPDX-License-Identifier: GPL-2.0-or-later
"""First-run acknowledgment for separately licensed DLLs in the Windows player."""
import hashlib
import os
import tempfile


# Match the shipped vendor DLL locations. The source-built fsr4vk provider has its own free software licenses.
COMPONENTS = (
    ('NVIDIA DLSS', 'NVIDIA-DLSS-LICENSE.txt',
     ('bin/bbport_dlss.dll', 'bin/nvngx_dlss.dll', 'bin/nvngx_dlssd.dll', 'bin/nvngx_dlssg.dll')),
    ('Microsoft DirectX 12 Agility SDK', 'Microsoft-D3D12-Agility-LICENSE.txt',
     ('bin/D3D12Core.dll',)),
    ('AMD FidelityFX SDK', 'AMD-FSR-SDK-LICENSE.md',
     ('bin/amd_fidelityfx_upscaler_dx12.dll', 'bin/amd_fidelityfx_framegeneration_dx12.dll',
      'bin/amd_fidelityfx_loader_dx12.dll')),
    ('AMD FidelityFX SDK 2.4', 'AMD-FSR-SDK-2.4-LICENSE.md',
     ('bin/fsr24/amd_fidelityfx_upscaler_dx12.dll', 'bin/fsr24/amd_fidelityfx_upscaler_vk.dll',
      'bin/fsr24/amd_fidelityfx_framegeneration_dx12.dll')),
)
ACCEPTANCE_FILE = 'component-terms.sha256'
REVIEW_REQUIRED = 'Open Bloodborne.exe normally to review the graphics component terms before starting the game.'


def package_terms(port_dir):
    """Read the local terms for installed component groups and identify exactly what was displayed."""
    installed = [(name, notice) for name, notice, dlls in COMPONENTS
                 if any((port_dir / dll).is_file() for dll in dlls)]
    if not installed:
        return '', {}
    paths = {'Component terms': port_dir / 'COMPONENT_TERMS.md'}
    paths.update({name: port_dir / 'licenses' / notice for name, notice in installed})
    digest = hashlib.sha256()
    documents = {}
    for name, path in paths.items():
        try:
            data = path.read_bytes()
            if not data.strip():
                raise ValueError('empty document')
            documents[name] = data.decode('utf-8-sig')
        except (OSError, ValueError) as error:
            relative = path.relative_to(port_dir).as_posix()
            raise ValueError(f'Could not read {relative}. Extract a complete Windows player package and try again.') from error
        digest.update(name.encode('utf-8') + b'\0' + str(len(data)).encode('ascii') + b'\0' + data)
    return digest.hexdigest(), documents


def save_acceptance(path, digest):
    """Write the digest atomically so simultaneous launcher starts cannot truncate the record."""
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
            temporary = stream.name
            stream.write(digest.encode('ascii'))
        os.replace(temporary, path)
    finally:
        if temporary is not None:
            try:
                os.unlink(temporary)
            except FileNotFoundError:
                pass


def confirm(documents):
    """Show every applicable document locally before letting the player acknowledge the terms."""
    import tkinter as tk
    from tkinter import font, ttk

    root = tk.Tk()
    root.title('Bloodborne Path Tracing | Graphics component terms')
    root.columnconfigure(0, weight=1)
    root.rowconfigure(2, weight=1)
    default_font = font.nametofont('TkDefaultFont', root=root)
    width = min(root.winfo_screenwidth() - 48, max(590, default_font.measure('0' * 56)))
    height = min(root.winfo_screenheight() - 96, max(470, 21 * default_font.metrics('linespace')))
    ttk.Label(root, wraplength=width - 24, justify='left',
              text='Review the terms for the separately licensed graphics components in this package. '
                   'Use the list below to read each document. This acknowledgment applies only to those components. '
                   'Your free software rights are preserved.'
              ).grid(row=0, column=0, sticky='ew', padx=12, pady=(12, 6))

    names = ttk.Combobox(root, values=list(documents), state='readonly')
    names.grid(row=1, column=0, sticky='ew', padx=12, pady=(0, 6))
    names.current(0)
    panel = ttk.Frame(root)
    panel.grid(row=2, column=0, sticky='nsew', padx=12)
    panel.columnconfigure(0, weight=1)
    panel.rowconfigure(0, weight=1)
    body = tk.Text(panel, width=1, height=1, wrap='word', font='TkDefaultFont', padx=6, pady=6)
    body.grid(row=0, column=0, sticky='nsew')
    scroll = ttk.Scrollbar(panel, orient='vertical', command=body.yview)
    scroll.grid(row=0, column=1, sticky='ns')
    body.configure(yscrollcommand=scroll.set)

    def show_document(_event=None):
        body.configure(state='normal')
        body.delete('1.0', tk.END)
        body.insert('1.0', documents[names.get()])
        body.yview_moveto(0)
        body.configure(state='disabled')

    names.bind('<<ComboboxSelected>>', show_document)
    show_document()

    agreed = tk.BooleanVar(root, value=False)
    accepted = False

    def accept():
        nonlocal accepted
        if agreed.get():
            accepted = True
            root.destroy()

    ttk.Checkbutton(root, text='I agree to these component terms.',
                    variable=agreed, command=lambda: proceed.configure(
                        state='normal' if agreed.get() else 'disabled')).grid(
                            row=3, column=0, sticky='w', padx=12, pady=(8, 0))
    buttons = ttk.Frame(root)
    buttons.grid(row=4, column=0, sticky='e', padx=12, pady=10)
    ttk.Button(buttons, text='Cancel', command=root.destroy).pack(side='left', padx=(0, 8))
    proceed = ttk.Button(buttons, text='Continue', state='disabled', command=accept)
    proceed.pack(side='left')
    root.bind('<Escape>', lambda _event: root.destroy())
    root.protocol('WM_DELETE_WINDOW', root.destroy)
    root.geometry(f'{width}x{height}')
    root.resizable(False, False)
    names.focus_set()
    root.update_idletasks()
    root.mainloop()
    return accepted


def ensure_accepted(port_dir, config_dir, *, interactive, report_error):
    """Continue only with current acknowledgment, and never prompt from the internal game runner."""
    try:
        digest, documents = package_terms(port_dir)
    except ValueError as error:
        report_error(str(error))
        return False
    if not digest:
        return True

    path = config_dir / ACCEPTANCE_FILE
    try:
        if path.read_bytes() == digest.encode('ascii'):
            return True
    except OSError:
        pass
    if not interactive:
        report_error(REVIEW_REQUIRED)
        return False
    if not confirm(documents):
        return False
    try:
        save_acceptance(path, digest)
    except OSError as error:
        report_error(f'Could not save the graphics component acknowledgment in {config_dir}. {error}')
        return False
    return True
