#!/usr/bin/env python3
"""End-to-end verification of about:config, live preferences, modern Web APIs,
gzip compression, GIF/inline SVG, view-source, and PDF export."""
import gzip
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from test_net import serve

ROOT = Path(__file__).resolve().parents[1]
BROWSER = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 else ROOT / 'build/cube-browser'

# Minimal valid 2x1 GIF89a (pixel 0 red, pixel 1 green)
GIF_2X1 = bytes([
    0x47,0x49,0x46,0x38,0x39,0x61, 0x02,0x00,0x01,0x00, 0x80,0x00,0x00,
    0xff,0x00,0x00, 0x00,0xff,0x00,
    0x2c,0x00,0x00,0x00,0x00, 0x02,0x00,0x01,0x00,0x00,
    0x02, 0x02,0x44,0x0a, 0x00, 0x3b
])


def http_resp(body, content_type='text/html; charset=utf-8', status='200 OK', headers=None):
    hdrs = [f'HTTP/1.1 {status}', f'Content-Type: {content_type}', f'Content-Length: {len(body)}', 'Connection: close']
    if headers:
        hdrs.extend(headers)
    return ('\r\n'.join(hdrs) + '\r\n\r\n').encode() + body


class BrowserFeatureTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='cube-feat-test-')
        self.home = Path(self.temporary.name)
        runtime = self.home / 'runtime'
        runtime.mkdir(mode=0o700)
        self.env = dict(os.environ,
                        HOME=str(self.home),
                        XDG_CONFIG_HOME=str(self.home / 'config'),
                        XDG_DATA_HOME=str(self.home / 'data'),
                        XDG_STATE_HOME=str(self.home / 'state'),
                        XDG_RUNTIME_DIR=str(runtime))
        for var in ('DISPLAY', 'WAYLAND_DISPLAY', 'WAYLAND_SOCKET'):
            self.env.pop(var, None)

    def tearDown(self):
        self.temporary.cleanup()

    def run_browser(self, *args):
        return subprocess.run([str(BROWSER), *args], env=self.env, text=True,
                              capture_output=True, timeout=25)

    def test_about_config_cli_and_headless(self):
        # --list-prefs shows built-in preferences without creating data/
        listed = self.run_browser('--list-prefs')
        self.assertEqual(listed.returncode, 0, listed.stderr)
        self.assertIn('browser.startup.homepage', listed.stdout)
        self.assertIn('network.http.useragent', listed.stdout)
        self.assertIn('javascript.memory_limit_mb', listed.stdout)
        self.assertIn('layout.color_scheme', listed.stdout)
        self.assertFalse((self.home / 'data').exists())

        # --set-pref built-in and custom keys
        self.assertEqual(self.run_browser('--set-pref', 'network.http.useragent=MyTestUA/4.2').returncode, 0)
        self.assertEqual(self.run_browser('--set-pref', 'my.custom.flag=enabled-value').returncode, 0)
        self.assertEqual(self.run_browser('--get-pref', 'network.http.useragent').stdout.strip(), 'MyTestUA/4.2')
        self.assertEqual(self.run_browser('--get-pref', 'my.custom.flag').stdout.strip(), 'enabled-value')

        # Invalid value rejected
        bad = self.run_browser('--set-pref', 'content.max_resources=99999')
        self.assertEqual(bad.returncode, 1)

        # Config file is owner-only 0600
        cfg = self.home / 'config/cube-browser/config'
        self.assertEqual(cfg.stat().st_mode & 0o777, 0o600)

        # --dump about:config and --render about:config show modified + custom prefs
        dumped = self.run_browser('--dump', 'about:config')
        self.assertEqual(dumped.returncode, 0, dumped.stderr)
        self.assertIn('about:config', dumped.stdout)
        self.assertIn('MyTestUA/4.2', dumped.stdout)
        self.assertIn('my.custom.flag', dumped.stdout)

        png = self.home / 'about-config.png'
        rendered = self.run_browser('--render', 'about:config', str(png), '1024x700')
        self.assertEqual(rendered.returncode, 0, rendered.stderr)
        self.assertEqual(png.read_bytes()[:8], b'\x89PNG\r\n\x1a\n')

        # --reset-pref restores default and deletes custom pref
        self.assertEqual(self.run_browser('--reset-pref', 'network.http.useragent').returncode, 0)
        self.assertEqual(self.run_browser('--get-pref', 'network.http.useragent').stdout.strip(), '')
        self.assertEqual(self.run_browser('--reset-pref', 'my.custom.flag').returncode, 0)
        self.assertEqual(self.run_browser('--get-pref', 'my.custom.flag').returncode, 1)

    def test_live_network_and_layout_prefs_wiring(self):
        # Configure custom UA, DNT, GPC, dark scheme, gzip enabled
        for kv in ('network.http.useragent=CubeCustomAgent/7.0',
                   'network.http.send_dnt=true',
                   'network.http.send_gpc=true',
                   'network.http.accept_encoding_gzip=true',
                   'layout.color_scheme=dark'):
            res = self.run_browser('--set-pref', kv)
            self.assertEqual(res.returncode, 0, res.stderr)

        html = (b'<!doctype html><title>Prefs</title><body><p id=out>init</p>'
                b'<script>'
                b'document.getElementById("out").textContent = '
                b'navigator.userAgent + "|" + matchMedia("(prefers-color-scheme: dark)").matches;'
                b'</script></body>')
        gz_body = gzip.compress(html)
        resp = http_resp(gz_body, headers=['Content-Encoding: gzip'])
        with serve({'/gz': resp}) as (server, url):
            dumped = self.run_browser('--dump', url + '/gz')
            self.assertEqual(dumped.returncode, 0, dumped.stderr)
            self.assertIn('CubeCustomAgent/7.0|true', dumped.stdout)
            req = server.requests[0].decode('latin-1')
            self.assertIn('User-Agent: CubeCustomAgent/7.0\r\n', req)
            self.assertIn('DNT: 1\r\n', req)
            self.assertIn('Sec-GPC: 1\r\n', req)
            self.assertIn('Accept-Encoding: gzip, deflate\r\n', req)

    def test_modern_web_apis_and_post_fetch(self):
        page = (b'<!doctype html><title>APIs</title><body><p id=out>pending</p>'
                b'<button id=btn onclick="document.getElementById(\'out\').dataset.clicked=\'yes\'">Go</button>'
                b'<script>'
                b'const u = new URL("https://example.org/p?a=1&b=two");'
                b'const sp = new URLSearchParams("x=10&y=20"); sp.append("z","30");'
                b'const h = new Headers({"X-Test":"ok"});'
                b'const fd = new FormData(); fd.append("k","v");'
                b'const enc = new TextEncoder().encode("hi");'
                b'const dec = new TextDecoder().decode(enc);'
                b'const b64 = atob(btoa("Cube123"));'
                b'const cl = structuredClone({n:42});'
                b'const uuid = crypto.randomUUID();'
                b'const doc = new DOMParser().parseFromString("<span id=s>ParsedOK</span>","text/html");'
                b'document.cookie = "theme=dark; path=/";'
                b'const ck = document.cookie;'
                b'fetch("/api", {method:"POST", headers:{"Content-Type":"application/json","X-Custom":"hello"}, body:JSON.stringify({ok:true})})'
                b'.then(r => r.text())'
                b'.then(t => {'
                b'  const xhr = new XMLHttpRequest();'
                b'  xhr.open("GET", "/xhr");'
                b'  xhr.onload = () => {'
                b'    document.getElementById("out").textContent = ['
                b'      u.hostname, u.searchParams.get("b"), sp.toString(), h.get("x-test"),'
                b'      fd.get("k"), dec, b64, cl.n, uuid.length, doc.querySelector("#s").textContent,'
                b'      ck.includes("theme=dark"), t, xhr.responseText'
                b'    ].join("|");'
                b'  };'
                b'  xhr.send();'
                b'});'
                b'</script></body>')
        routes = {
            '/page': http_resp(page),
            '/api': http_resp(b'POST_OK', content_type='text/plain'),
            '/xhr': http_resp(b'XHR_OK', content_type='text/plain'),
        }
        with serve(routes) as (server, url):
            res = self.run_browser('--dump', url + '/page')
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn('example.org|two|x=10&y=20&z=30|ok|v|hi|Cube123|42|36|ParsedOK|true|POST_OK|XHR_OK', res.stdout)
            post_reqs = [r.decode('latin-1') for r in server.requests if r.startswith(b'POST /api')]
            self.assertEqual(len(post_reqs), 1)
            self.assertIn('x-custom: hello\r\n', post_reqs[0].lower())
            self.assertIn('{"ok":true}', post_reqs[0])

    def test_gif_inline_svg_view_source_and_pdf_export(self):
        html = (b'<!doctype html><title>MediaDoc</title><body>'
                b'<h1>Hello PDF &amp; Media</h1>'
                b'<img src="/pic.gif" width="40" height="20" alt="gif">'
                b'<svg width="40" height="40" xmlns="http://www.w3.org/2000/svg"><rect width="40" height="40" fill="#123456"/></svg>'
                b'</body>')
        routes = {
            '/doc': http_resp(html),
            '/pic.gif': http_resp(GIF_2X1, content_type='image/gif'),
        }
        with serve(routes) as (server, url):
            # Render GIF + inline SVG
            png = self.home / 'media.png'
            r = self.run_browser('--render', url + '/doc', str(png), '800x600')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(png.read_bytes()[:8], b'\x89PNG\r\n\x1a\n')
            self.assertTrue(any(b'/pic.gif' in req for req in server.requests))

            # view-source:
            vs = self.run_browser('--dump', 'view-source:' + url + '/doc')
            self.assertEqual(vs.returncode, 0, vs.stderr)
            self.assertIn('<h1>Hello PDF &amp; Media</h1>', vs.stdout)

            # --pdf export
            pdf = self.home / 'out.pdf'
            pr = self.run_browser('--pdf', url + '/doc', str(pdf))
            self.assertEqual(pr.returncode, 0, pr.stderr)
            pdf_bytes = pdf.read_bytes()
            self.assertTrue(pdf_bytes.startswith(b'%PDF-1.'), f'Expected PDF header, got {pdf_bytes[:16]!r}')
            self.assertGreater(len(pdf_bytes), 500)


if __name__ == '__main__':
    unittest.main()
