#!/usr/bin/env python3
"""Embeds the loader in the ESP-IDF component, for the Wi-Fi route (SPEC.md section 9).

Writes device/esp-idf/blehtml/loader_files.c: index.html, loader.js, protocol.js and sandbox.js from
loader/, gzipped without a timestamp. The file is only rewritten when its content changes. With --check it
writes nothing and exits 1 if the file is out of date.
"""
import gzip
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / 'device/esp-idf/blehtml/loader_files.c'
FILES = [  # (served path, file in loader/, Content-Type)
    ('/', 'index.html', 'text/html; charset=utf-8'),
    ('/index.html', 'index.html', 'text/html; charset=utf-8'),
    ('/loader.js', 'loader.js', 'text/javascript; charset=utf-8'),
    ('/protocol.js', 'protocol.js', 'text/javascript; charset=utf-8'),
    ('/sandbox.js', 'sandbox.js', 'text/javascript; charset=utf-8'),
]


def generate():
    arrays, names, table = [], {}, []
    for path, name, ctype in FILES:
        if name not in names:
            data = gzip.compress((ROOT / 'loader' / name).read_bytes(), compresslevel=9, mtime=0)
            var = 'f_' + name.replace('.', '_')
            names[name] = (var, len(data))
            rows = [', '.join(f'0x{b:02x}' for b in data[i:i + 16]) for i in range(0, len(data), 16)]
            arrays.append(f'// {name}, {len(data)} bytes gzipped\nstatic const uint8_t {var}[] = {{\n    ' +
                          ',\n    '.join(rows) + ',\n};\n')
        var, _ = names[name]
        table.append(f'    {{ "{path}", "{ctype}", {var}, sizeof {var} }},')
    return ('// Made by tools/pack_loader.py from loader/; run it again after changing the loader.\n'
            '// The loader as the Wi-Fi route serves it (blehtml_wifi.c), gzipped.\n\n'
            '#include "blehtml_priv.h"\n\n' + '\n'.join(arrays) +
            '\nconst blehtml_file_t blehtml_loader_files[] = {\n' + '\n'.join(table) +
            '\n    { 0 },\n};\n')


def main():
    text = generate()
    old = OUT.read_text() if OUT.exists() else None
    if '--check' in sys.argv:
        if old != text:
            print(f'{OUT.relative_to(ROOT)} is out of date: run tools/pack_loader.py', file=sys.stderr)
            sys.exit(1)
        return
    if old != text:
        OUT.write_text(text)
        print(f'wrote {OUT.relative_to(ROOT)}')


if __name__ == '__main__':
    main()
