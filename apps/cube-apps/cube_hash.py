#!/usr/bin/env python3
"""Cube Hash: checksums for files, with paste-to-verify (Whitecube style)."""
import argparse
import hashlib
import json
import os
import re
import stat
import sys
import threading
import time
from pathlib import Path

import cube_theme as ct
from cube_theme import Adw, Gdk, GLib, Gtk

APP_ID = "dev.woez.CubeHash"
ALGOS = [("SHA-256", "sha256"), ("SHA-512", "sha512"), ("SHA-1", "sha1"),
         ("MD5", "md5"), ("BLAKE2b", "blake2b"), ("SHA3-256", "sha3_256")]


def hash_file(path, algo="sha256", progress=None, cancel=None) -> str:
    h = hashlib.new(algo)
    done = 0
    last_update = 0
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as f:
        before = os.fstat(f.fileno())
        if not stat.S_ISREG(before.st_mode):
            raise ValueError('Choose a regular file to hash')
        size = before.st_size or 1
        while chunk := f.read(1 << 20):
            if cancel and cancel.is_set():
                raise InterruptedError('Hashing cancelled')
            h.update(chunk)
            done += len(chunk)
            current = time.monotonic()
            if progress and current - last_update >= .05:
                progress(min(1, done / size))
                last_update = current
        after = os.fstat(f.fileno())
        if (before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (after.st_size, after.st_mtime_ns, after.st_ctime_ns):
            raise ValueError('File changed while hashing; compute again')
    if cancel and cancel.is_set():
        raise InterruptedError('Hashing cancelled')
    if progress:
        progress(1.0)
    return h.hexdigest()


def clean_expected(text: str) -> str:
    """Accept '<hash>', '<hash>  file', or a 'sha256: <hash>' style paste."""
    text = text.strip()
    if not text:
        return ""
    bsd = re.fullmatch(r'[A-Za-z0-9_-]+\s*\(.*\)\s*=\s*([a-fA-F0-9]+)', text)
    if bsd:
        return bsd.group(1).lower()
    token = text.split()[0]
    if token.endswith(":") and len(text.split()) > 1:
        token = text.split()[1]
    return token.lower()


_BSD_LINE = re.compile(r'^([A-Za-z0-9_-]+)\s+\((.+)\)\s+=\s+([a-fA-F0-9]+)$')
_GNU_LINE = re.compile(r'^(\\)?([a-fA-F0-9]+)\s+[* ](.+)$')
_LEN_TO_ALGO = {32: 'md5', 40: 'sha1', 64: 'sha256', 128: 'sha512'}
_NAME_TO_ALGO = {
    'md5': 'md5',
    'sha1': 'sha1',
    'sha-1': 'sha1',
    'sha256': 'sha256',
    'sha-256': 'sha256',
    'sha512': 'sha512',
    'sha-512': 'sha512',
    'blake2b': 'blake2b',
    'sha3-256': 'sha3_256',
    'sha3_256': 'sha3_256',
}


def _unescape_gnu_name(name: str, escaped: bool) -> str:
    if not escaped:
        return name
    out = []
    i = 0
    while i < len(name):
        if name[i] == '\\' and i + 1 < len(name):
            nxt = name[i + 1]
            if nxt == 'n':
                out.append('\n')
            elif nxt == 'r':
                out.append('\r')
            elif nxt == '\\':
                out.append('\\')
            else:
                out.append('\\' + nxt)
            i += 2
        else:
            out.append(name[i])
            i += 1
    return ''.join(out)


def parse_manifest(text: str, default_algo: str = 'sha256') -> dict[str, tuple[str, str]]:
    """Parse GNU/BSD checksum manifest -> {normalized_target: (digest_lower, algo)}."""
    entries: dict[str, tuple[str, str]] = {}
    for raw in text.splitlines():
        line = raw.rstrip('\r\n')
        stripped = line.strip()
        if not stripped or stripped.startswith('#'):
            continue
        bsd = _BSD_LINE.fullmatch(stripped)
        if bsd:
            tag, target, digest = bsd.group(1).lower(), bsd.group(2), bsd.group(3).lower()
            algo = _NAME_TO_ALGO.get(tag)
            if not algo or len(digest) != hashlib.new(algo).digest_size * 2:
                raise ValueError(f'Unsupported or invalid BSD checksum line: {line[:80]}')
        else:
            gnu = _GNU_LINE.fullmatch(line)
            if not gnu:
                raise ValueError(f'Unrecognized checksum line: {line[:80]}')
            escaped = bool(gnu.group(1))
            digest = gnu.group(2).lower()
            target = _unescape_gnu_name(gnu.group(3), escaped)
            if len(digest) == hashlib.new(default_algo).digest_size * 2:
                algo = default_algo
            else:
                algo = _LEN_TO_ALGO.get(len(digest), '')
            if not algo:
                raise ValueError(f'Unsupported digest length ({len(digest)} hex chars) in manifest')
        key = target.strip()
        if key in entries and entries[key] != (digest, algo):
            raise ValueError(f'Conflicting manifest entries for {key}')
        entries[key] = (digest, algo)
    if not entries:
        raise ValueError('Manifest contains no checksum entries')
    return entries


def verify_manifest(paths, manifest: dict[str, tuple[str, str]]) -> dict[Path, tuple[bool | None, str, str]]:
    """Compare hashed paths against manifest entries. Returns {path: (ok|None, expected, actual)}."""
    by_exact = {k: v for k, v in manifest.items()}
    by_base: dict[str, list[tuple[str, str]]] = {}
    for target, pair in manifest.items():
        base = Path(target).name
        by_base.setdefault(base, []).append(pair)
    out: dict[Path, tuple[bool | None, str, str]] = {}
    for raw_path in paths:
        p = Path(raw_path)
        hit = by_exact.get(str(p)) or by_exact.get(p.name)
        if hit is None:
            candidates = by_base.get(p.name, [])
            if len(candidates) == 1:
                hit = candidates[0]
            elif len(candidates) > 1:
                raise ValueError(f'Ambiguous manifest entries match {p.name}')
        if hit is None:
            out[p] = (None, '', '')
            continue
        expected, algo = hit
        actual = hash_file(p, algo)
        out[p] = (actual == expected, expected, actual)
    return out


class HashWindow(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Cube Hash",
                         default_width=620, default_height=780)
        self.results: list[tuple[Path, str]] = []
        self.result_algos: dict[Path, str] = {}
        self.manifest: dict[str, tuple[str, str]] | None = None
        self.busy = False
        self.cancel = threading.Event()
        self.result_algo = 'sha256'
        self.toasts = Adw.ToastOverlay()
        view = Adw.ToolbarView()
        view.add_top_bar(Adw.HeaderBar())
        self.toasts.set_child(view)
        self.set_content(self.toasts)
        page = Adw.PreferencesPage()
        view.set_content(Gtk.ScrolledWindow(child=page, vexpand=True))

        files = Adw.PreferencesGroup(title="Files", description="Choose files, or drop them here.")
        add = Gtk.Button(label="Add files…", valign=Gtk.Align.CENTER)
        add.add_css_class("suggested-action")
        add.connect("clicked", lambda _b: ct.pick_files(self, "Choose files", self.add_files))
        clear = Gtk.Button(label="Clear", valign=Gtk.Align.CENTER)
        clear.connect("clicked", lambda _b: self.clear_all() if not self.busy else None)
        box = Gtk.Box(spacing=6)
        box.append(clear)
        box.append(add)
        files.set_header_suffix(box)
        self.files = ct.FileList(on_changed=self.on_change)
        files.add(self.files)
        page.add(files)

        opts = Adw.PreferencesGroup(title="Algorithm")
        self.load_manifest_btn = Gtk.Button(label="Verify manifest…", valign=Gtk.Align.CENTER)
        self.load_manifest_btn.connect("clicked", self.on_load_manifest)
        opts.set_header_suffix(self.load_manifest_btn)
        self.algo = Adw.ComboRow(title="Hash", model=Gtk.StringList.new([n for n, _ in ALGOS]))
        self.expected = Adw.EntryRow(title="Expected hash (optional, to verify)")
        opts.add(self.algo)
        opts.add(self.expected)
        self.algo.connect('notify::selected', self.invalidate)
        page.add(opts)

        act = Adw.PreferencesGroup()
        self.status = ct.status_label()
        self.progress = Gtk.ProgressBar(visible=False)
        self.go = Gtk.Button(label="Compute", halign=Gtk.Align.CENTER)
        self.go.add_css_class("suggested-action")
        self.go.add_css_class("pill")
        self.go.connect("clicked", lambda _b: self.compute())
        self.stop = Gtk.Button(label='Cancel hashing', visible=False)
        self.stop.connect('clicked', lambda _b: self.cancel.set())
        holder = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        for w in (self.status, self.progress, self.go, self.stop):
            holder.append(w)
        act.add(holder)
        page.add(act)

        self.out_group = Adw.PreferencesGroup(title="Results", visible=False)
        self.copy_all = Gtk.Button(label="Copy all", valign=Gtk.Align.CENTER)
        self.copy_all.connect("clicked", self.on_copy_all)
        self.export = Gtk.Button(label='Save checksums…', valign=Gtk.Align.CENTER)
        self.export.connect('clicked', self.save_checksums)
        output_actions = Gtk.Box(spacing=6)
        output_actions.append(self.copy_all)
        output_actions.append(self.export)
        self.out_group.set_header_suffix(output_actions)
        self.out_list = Gtk.ListBox(selection_mode=Gtk.SelectionMode.NONE)
        self.out_list.add_css_class("boxed-list")
        self.out_group.add(self.out_list)
        page.add(self.out_group)

        self.expected.connect("changed", lambda *_: self.show_results())
        self.add_controller(ct.drop_target(self.add_files))
        self.on_change()

    def clear_all(self):
        self.manifest = None
        self.files.clear()

    def add_files(self, paths):
        if not self.busy:
            self.files.add_paths(paths)

    def _manifest_entry(self, path: Path):
        if not self.manifest:
            return None
        entry = self.manifest.get(str(path)) or self.manifest.get(path.name)
        if entry is None:
            matches = [v for k, v in self.manifest.items() if Path(k).name == path.name]
            entry = matches[0] if len(matches) == 1 else None
        return entry

    def on_load_manifest(self, _b):
        if self.busy:
            return

        def chosen(paths):
            if not paths:
                return
            mpath = Path(paths[0])
            default_algo = ALGOS[self.algo.get_selected()][1]
            try:
                manifest = parse_manifest(mpath.read_text(encoding='utf-8'), default_algo=default_algo)
            except (OSError, UnicodeError, ValueError) as exc:
                self.status.set_text(f'Manifest error: {exc}')
                return
            self.manifest = manifest
            manifest_algos = {entry_algo for _, entry_algo in manifest.values()}
            if len(manifest_algos) == 1:
                only_algo = next(iter(manifest_algos))
                for idx, (_, code) in enumerate(ALGOS):
                    if code == only_algo and self.algo.get_selected() != idx:
                        self.algo.set_selected(idx)
                        break
            if not self.files.paths:
                resolved = []
                base = mpath.parent.resolve()
                for target in manifest:
                    candidate = (base / target).resolve()
                    if candidate.is_relative_to(base) and candidate.is_file():
                        resolved.append(candidate)
                if resolved:
                    self.files.add_paths(resolved)
            algo_mismatch = any(
                (entry := self._manifest_entry(p)) is not None
                and self.result_algos.get(p, self.result_algo) != entry[1]
                for p, _ in self.results
            )
            if self.results and not algo_mismatch:
                self.show_results()
            elif self.files.paths:
                self.compute()
            else:
                self.status.set_text(f'Loaded {len(manifest)} manifest entries; add files to verify.')

        ct.pick_files(self, 'Choose checksum manifest', chosen, multiple=False)

    def invalidate(self, *_):
        if not self.busy:
            self.results = []
            self.result_algos = {}
            self.show_results()
            self.on_change()

    def on_change(self):
        if hasattr(self, "go"):
            n = len(self.files.paths)
            self.go.set_sensitive(n > 0 and not self.busy)
            if not self.busy:
                if not n:
                    self.results = []
                    self.show_results()
                self.status.set_text(f"{n} file{'s' if n != 1 else ''} ready." if n else "Add a file.")

    def compute(self):
        if self.busy or not self.files.paths:
            return
        paths, algo = list(self.files.paths), ALGOS[self.algo.get_selected()][1]
        self.result_algo = algo
        file_algos = {
            p: (entry[1] if (entry := self._manifest_entry(p)) is not None else algo)
            for p in paths
        }
        self.result_algos = file_algos
        self.busy = True
        self.cancel.clear()
        self.files.set_sensitive(False)
        self.algo.set_sensitive(False)
        self.stop.set_visible(True)
        self.go.set_sensitive(False)
        self.progress.set_visible(True)
        self.progress.set_fraction(0)
        self.status.set_text("Hashing…")

        def bump(frac, i):
            GLib.idle_add(lambda: (self.progress.set_fraction((i + frac) / len(paths)), False)[1])

        def job():
            out = []
            for i, p in enumerate(paths):
                if self.cancel.is_set():
                    break
                try:
                    out.append((p, hash_file(p, file_algos[p], lambda f, i=i: bump(f, i), self.cancel)))
                except InterruptedError:
                    break
                except (OSError, ValueError) as exc:
                    out.append((p, f"error: {exc}"))
            return out

        def done(result, error):
            self.busy = False
            self.files.set_sensitive(True)
            self.algo.set_sensitive(True)
            self.stop.set_visible(False)
            self.progress.set_visible(False)
            self.results = result or []
            self.show_results()
            self.on_change()
            bad = sum(d.startswith('error:') for _, d in self.results)
            self.status.set_text(f"{'Cancelled. ' if self.cancel.is_set() else ''}Hashed {len(self.results) - bad}; failed {bad}." if not error else f"Failed: {error}")
        ct.run_task(job, done)

    def show_results(self):
        while (child := self.out_list.get_first_child()) is not None:
            self.out_list.remove(child)
        want = clean_expected(self.expected.get_text())
        valid = not want or bool(re.fullmatch(r'[a-f0-9]{' + str(hashlib.new(self.result_algo).digest_size * 2) + r'}', want))
        self.expected.remove_css_class('error')
        if not valid:
            self.expected.add_css_class('error')
        self.expected.set_tooltip_text('Expected checksum has the wrong length or contains non-hexadecimal characters' if not valid else 'Paste a checksum, GNU checksum line, or BSD checksum line')
        self.out_group.set_visible(bool(self.results))
        self.copy_all.set_sensitive(any(not d.startswith('error:') for _, d in self.results))
        self.export.set_sensitive(self.copy_all.get_sensitive())
        for path, digest in self.results:
            row = Adw.ActionRow(title=GLib.markup_escape_text(path.name),
                                subtitle=GLib.markup_escape_text(digest), subtitle_selectable=True)
            row.add_css_class("cube-hash")
            if want and valid and not digest.startswith("error"):
                ok = digest == want
                badge = Gtk.Label(label="MATCH" if ok else "NO MATCH", valign=Gtk.Align.CENTER)
                badge.add_css_class("cube-ok" if ok else "cube-bad")
                row.add_suffix(badge)
            elif self.manifest and not digest.startswith("error"):
                entry = self._manifest_entry(path)
                if entry is None:
                    badge = Gtk.Label(label="UNLISTED", valign=Gtk.Align.CENTER)
                    badge.add_css_class("dim-label")
                else:
                    file_algo = self.result_algos.get(path, self.result_algo)
                    ok = (entry[1] == file_algo and digest == entry[0])
                    badge = Gtk.Label(label="MATCH" if ok else "NO MATCH", valign=Gtk.Align.CENTER)
                    badge.add_css_class("cube-ok" if ok else "cube-bad")
                row.add_suffix(badge)
            cp = Gtk.Button(icon_name="edit-copy-symbolic", valign=Gtk.Align.CENTER, tooltip_text="Copy hash")
            cp.add_css_class("flat")
            cp.set_sensitive(not digest.startswith('error:'))
            cp.connect("clicked", lambda _b, d=digest: self.copy(d))
            row.add_suffix(cp)
            self.out_list.append(row)

    def copy(self, text):
        Gdk.Display.get_default().get_clipboard().set(text)
        self.toasts.add_toast(Adw.Toast(title="Copied"))

    def on_copy_all(self, _b):
        self.copy(self.checksums())

    def checksums(self):
        lines = []
        for p, digest in self.results:
            if digest.startswith('error:'):
                continue
            name = str(p)
            escaped = any(c in name for c in ('\\', '\n', '\r'))
            name = name.replace('\\', '\\\\').replace('\n', '\\n').replace('\r', '\\r')
            lines.append(('\\' if escaped else '') + f'{digest}  {name}')
        return '\n'.join(lines) + ('\n' if lines else '')

    def save_checksums(self, _b):
        contents, algorithm = self.checksums(), self.result_algo
        def chosen(folder):
            try:
                path = ct.write_output(Path(folder) / (algorithm + 'sums.txt'),
                                       lambda p: p.write_text(contents, encoding='utf-8'))
                self.status.set_text(f'Saved {path}')
            except OSError as exc:
                self.status.set_text(f'Failed: {exc}')
        ct.pick_folder(self, 'Save checksums in', chosen)


class HashApp(ct.CubeApp):
    window_class = HashWindow

    def __init__(self):
        super().__init__(APP_ID)


def read_regular_text(path: Path, max_bytes: int = 4 * 1024 * 1024) -> str:
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ValueError('Choose a regular file')
        if st.st_size > max_bytes:
            raise ValueError(f'File exceeds {max_bytes} byte limit')
        chunks = []
        remaining = max_bytes + 1
        while remaining > 0:
            chunk = os.read(fd, min(remaining, 65536))
            if not chunk:
                break
            chunks.append(chunk)
            remaining -= len(chunk)
        raw = b''.join(chunks)
        if len(raw) > max_bytes:
            raise ValueError(f'File exceeds {max_bytes} byte limit')
        return raw.decode('utf-8')
    finally:
        os.close(fd)


def cli_main(argv=None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if '--version' in argv and '--cli' not in argv:
        print(f'Cube Hash {ct.APP_VERSION}')
        return 0
    if argv[:1] == ['--cli']:
        argv = argv[1:]
    p = argparse.ArgumentParser(prog='cube-hash --cli', description='Headless file checksum and manifest verifier')
    p.add_argument('--algo', choices=[a for _, a in ALGOS], default='sha256')
    p.add_argument('--verify', metavar='DIGEST', help='expected checksum (single-file mode)')
    p.add_argument('--manifest', type=Path, help='GNU/BSD checksum manifest file')
    p.add_argument('--json', action='store_true', help='emit machine-readable JSON')
    p.add_argument('--version', action='version', version=f'Cube Hash {ct.APP_VERSION}')
    p.add_argument('files', nargs='+', type=Path)
    args = p.parse_args(argv)
    if args.verify and args.manifest:
        print('cube-hash: use either --verify or --manifest, not both', file=sys.stderr)
        return 2
    if args.verify and len(args.files) != 1:
        print('cube-hash: --verify accepts exactly one file', file=sys.stderr)
        return 2
    if args.manifest:
        manifest = parse_manifest(read_regular_text(args.manifest), default_algo=args.algo)
        checked = verify_manifest(args.files, manifest)
        results = []
        ok = True
        for path, (match, expected, actual) in checked.items():
            if match is not True:
                ok = False
            results.append({'file': str(path), 'match': match, 'expected': expected, 'actual': actual})
        if args.json:
            print(json.dumps({'ok': ok, 'results': results}, indent=2))
        else:
            for item in results:
                status = 'OK' if item['match'] is True else ('MISSING' if item['match'] is None else 'FAILED')
                print(f"{item['file']}: {status}")
        return 0 if ok else 1
    expected = clean_expected(args.verify) if args.verify else ''
    results = []
    ok = True
    for path in args.files:
        actual = hash_file(path, args.algo)
        match = (actual == expected) if expected else None
        if expected and not match:
            ok = False
        results.append({'file': str(path), 'algo': args.algo, 'digest': actual, 'match': match})
    if args.json:
        print(json.dumps({'ok': ok, 'results': results}, indent=2))
    else:
        for item in results:
            suffix = '' if item['match'] is None else ('  OK' if item['match'] else '  MISMATCH')
            print(f"{item['digest']}  {item['file']}{suffix}")
    return 0 if ok else 1


if __name__ == "__main__":
    if '--version' in sys.argv[1:] or sys.argv[1:2] == ['--cli']:
        raise SystemExit(cli_main())
    ct.quit_on_error_main(HashApp)
