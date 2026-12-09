"""Download a portable LLVM-MinGW toolchain into .tools (no system install)."""
import hashlib
import io
import json
from pathlib import Path
import urllib.request
import zipfile

root = Path(__file__).resolve().parents[1] / '.tools'
root.mkdir(exist_ok=True)
request = urllib.request.Request('https://api.github.com/repos/mstorsjo/llvm-mingw/releases/tags/20261202',
                                 headers={'User-Agent': 'diskinfo-lab-build'})
with urllib.request.urlopen(request, timeout=60) as response:
    release = json.load(response)
asset = next(a for a in release['assets'] if a['name'].endswith('-ucrt-x86_64.zip'))
print('Downloading', asset['name'], flush=True)
with urllib.request.urlopen(asset['browser_download_url'], timeout=60) as response:
    data = response.read()
digest = asset.get('digest')
if digest:
    if digest != 'sha256:' + hashlib.sha256(data).hexdigest():
        raise RuntimeError('SHA-256 mismatch')
with zipfile.ZipFile(io.BytesIO(data)) as z:
    for name in z.namelist():
        if not (root / name).resolve().is_relative_to(root.resolve()):
            raise RuntimeError('Unsafe archive path')
    z.extractall(root)
print('Extracted into', root)
