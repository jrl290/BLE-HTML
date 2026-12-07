# PlatformIO pre-build script: packs page/index.html into src/page.html.gz when the page has changed.
import os
import subprocess
import sys

Import('env')  # noqa: F821 (PlatformIO SCons global)

root = env['PROJECT_DIR']  # noqa: F821
page = os.path.join(root, 'page', 'index.html')
packed = os.path.join(root, 'src', 'page.html.gz')
if not os.path.exists(packed) or os.path.getmtime(packed) < os.path.getmtime(page):
    subprocess.run([sys.executable, os.path.join(root, '..', '..', 'tools', 'pack.py'), page, packed], check=True)
