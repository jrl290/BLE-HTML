#!/usr/bin/env python3
"""Pack a device page for BLE-HTML: gzip it reproducibly (no timestamp or file name in the header, so the
same page always gives the same SHA-256 and the loader's cache keeps working across builds).

    pack.py page/index.html build/page.html.gz
"""
import gzip
import hashlib
import sys


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    raw = open(src, 'rb').read()
    try:
        raw.decode('utf-8')
    except UnicodeDecodeError as e:
        raise SystemExit('%s is not UTF-8: %s' % (src, e))
    packed = gzip.compress(raw, compresslevel=9, mtime=0)
    with open(dst, 'wb') as f:
        f.write(packed)
    print('%s: %d bytes, %d gzipped, sha256 %s' % (src, len(raw), len(packed), hashlib.sha256(packed).hexdigest()))


if __name__ == '__main__':
    main()
