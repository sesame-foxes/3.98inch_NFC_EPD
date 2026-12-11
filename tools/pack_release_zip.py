#!/usr/bin/env python
"""把固件产物打成一个 zip，供 Release 单文件下载。

用法：
    python tools/pack_release_zip.py [源目录] [输出zip]
默认：artifacts/ -> edp-nfc-firmware.zip（当前工作目录）
CI 里直接 `python3 tools/pack_release_zip.py` 即可。
"""
import glob
import os
import sys
import zipfile

src = sys.argv[1] if len(sys.argv) > 1 else "artifacts"
out = sys.argv[2] if len(sys.argv) > 2 else "epd-nfc-firmware.zip"

files = sorted(f for f in glob.glob(os.path.join(src, "*")) if os.path.isfile(f))
if not files:
    raise SystemExit("源目录没有文件：%s" % src)

with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for f in files:
        z.write(f, os.path.basename(f))

print("%s: %d 个文件, %.1f KB" % (out, len(files), os.path.getsize(out) / 1024.0))
for f in files:
    print("  +", os.path.basename(f))
