#!/usr/bin/env python3
"""Serves loader/ at http://localhost:8471 (or the port given) for development. Responses carry
Cache-Control: no-cache, so a plain reload picks up edited scripts; python's http.server alone lets the
browser keep old copies of the modules.

    serve.py [port] [--dev DIR]

--dev also serves DIR under /dev/, for testing a device page against a simulated device:
http://localhost:8471/?mock&page=/dev/index.html&sim=/dev/sim.js (see loader/mock.js)."""
import functools
import http.server
import os
import sys

args = sys.argv[1:]
dev = None
if '--dev' in args:
    i = args.index('--dev')
    dev = os.path.abspath(args[i + 1])
    del args[i:i + 2]
port = int(args[0]) if args else 8471
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'loader')


class Handler(http.server.SimpleHTTPRequestHandler):
    def translate_path(self, path):
        if dev and (path == '/dev' or path.startswith('/dev/')):
            rel = super().translate_path(path[4:] or '/')        # resolved against root, then moved to dev
            return os.path.join(dev, os.path.relpath(rel, os.path.abspath(root)))
        return super().translate_path(path)

    def end_headers(self):
        self.send_header('Cache-Control', 'no-cache')
        super().end_headers()


http.server.ThreadingHTTPServer(('127.0.0.1', port), functools.partial(Handler, directory=root)).serve_forever()
