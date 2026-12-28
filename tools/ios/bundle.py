# SPDX-License-Identifier: MIT
# 自作のアプリの束 (.app) を作る: 実行ファイル、Info.plist、アイコン (その場で描く)、付属のファイル
#   python -I tools/ios/bundle.py 実行ファイル 出力.app 識別子 shell|term|cube [付属のファイル...]
# 名前は、出力.app の名前
import os
import plistlib
import shutil
import struct
import sys
import zlib


def segment(u, v, a, b):
    """点 (u, v) から線分 a-b までの長さ"""
    dx, dy = b[0] - a[0], b[1] - a[1]
    k = max(0.0, min(1.0, ((u - a[0]) * dx + (v - a[1]) * dy) / (dx * dx + dy * dy)))
    return ((u - a[0] - k * dx) ** 2 + (v - a[1] - k * dy) ** 2) ** 0.5


def term_pixel(u, v):
    """暗い地に「>_」"""
    if min(segment(u, v, (-0.24, -0.16), (-0.06, 0.0)), segment(u, v, (-0.06, 0.0), (-0.24, 0.16))) < 0.032:
        return (92, 230, 190)
    if segment(u, v, (0.03, 0.17), (0.25, 0.17)) < 0.03:
        return (240, 240, 240)
    return (int(26 - 14 * v), int(32 - 14 * v), int(40 - 14 * v))


def cube_pixel(u, v):
    """紺の地に、斜めから見た立方体 (上、左、右の面)"""
    x, y = u / 0.30, (v + 0.02) / 0.30
    if abs(x) < 0.866 and abs(y) + abs(x) * 0.577 < 1:
        if y < -abs(x) * 0.577:
            return (120, 235, 255)
        return (40, 140, 230) if x < 0 else (200, 70, 190)
    return (int(16 - 8 * v), int(20 - 10 * v), int(48 - 20 * v))


def icon(n, style):
    """青緑の地に、白いやどかりの殻のような渦 (円を 3 つ重ねただけ)"""
    rows = []
    for y in range(n):
        row = bytearray(b"\0")
        for x in range(n):
            u, v = (x + 0.5) / n - 0.5, (y + 0.5) / n - 0.5
            if style in PIXELS:
                row += bytes(PIXELS[style](u, v))
                continue
            c = (20, int(150 + 60 * v), int(170 + 60 * v))
            for cx, cy, r in ((0.0, 0.02, 0.32), (0.07, 0.06, 0.20), (0.11, 0.09, 0.10)):
                d = ((u - cx) ** 2 + (v - cy) ** 2) ** 0.5
                if r - 0.045 < d < r:
                    c = (255, 255, 255)
            row += bytes(c)
        rows.append(bytes(row))

    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))

    head = struct.pack(">IIBBBBB", n, n, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", head) + chunk(b"IDAT", zlib.compress(b"".join(rows), 9)) + chunk(b"IEND", b"")


PIXELS = {"term": term_pixel, "cube": cube_pixel}
exe, app, ident, style = sys.argv[1:5]
name = os.path.basename(app).removesuffix(".app")
os.makedirs(app, exist_ok=True)
shutil.copyfile(exe, os.path.join(app, name))
for extra in sys.argv[5:]:
    shutil.copyfile(extra, os.path.join(app, os.path.basename(extra)))
icons = {"CFBundlePrimaryIcon": {"CFBundleIconFiles": ["Icon60x60"], "CFBundleIconName": "Icon60x60"}}
info = {
    "CFBundleDevelopmentRegion": "en",
    "CFBundleDisplayName": name,
    "CFBundleExecutable": name,
    "CFBundleIcons": icons,
    "CFBundleIdentifier": ident,
    "CFBundleInfoDictionaryVersion": "6.0",
    "CFBundleName": name,
    "CFBundlePackageType": "APPL",
    "CFBundleShortVersionString": "1.0",
    "CFBundleSupportedPlatforms": ["iPhoneOS"],
    "CFBundleVersion": "1",
    "DTPlatformName": "iphoneos",
    "LSRequiresIPhoneOS": True,
    "MinimumOSVersion": "17.0",
    "UIDeviceFamily": [1],
    "UILaunchScreen": {},
    "UIRequiredDeviceCapabilities": ["arm64"],
    "UISupportedInterfaceOrientations": ["UIInterfaceOrientationPortrait"],
}
with open(os.path.join(app, "Info.plist"), "wb") as f:
    plistlib.dump(info, f, fmt=plistlib.FMT_BINARY)
with open(os.path.join(app, "PkgInfo"), "wb") as f:
    f.write(b"APPL????")
for scale in (2, 3):
    with open(os.path.join(app, f"Icon60x60@{scale}x.png"), "wb") as f:
        f.write(icon(60 * scale, style))
