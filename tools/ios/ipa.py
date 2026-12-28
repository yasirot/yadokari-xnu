# SPDX-License-Identifier: MIT
"""iOS (ydk_ios=1) に入れる .ipa を作る。署名を ad-hoc で付け直し、ゲストの ydkinstalld が読む形にまとめる。

  python -I tools/ios/ipa.py info    入力.ipa
  python -I tools/ios/ipa.py resign  入力.ipa 出力.ipa
  python -I tools/ios/ipa.py pack    フォルダ.app 出力.ipa
  python -I tools/ios/ipa.py macho   入力 出力 識別子 [権限.plist]
  python -I tools/ios/ipa.py verify  出力.ipa

受けるのは、暗号化されていない .ipa だけ。FairPlay で暗号化されたもの (cryptid が 0 でない) は断る。
SC_Info は再署名の時に外す。権限 (entitlement) は、ふつうのアプリに要るものだけを残す。
"""
import hashlib
import io
import os
import plistlib
import re
import struct
import sys
import zipfile

IOS_VERSION = (27, 3, 1)
PAGE = 4096
TEAM = "YDKLOCAL00"
KEEP_ENTITLEMENTS = {
    "application-identifier",
    "com.apple.developer.team-identifier",
    "keychain-access-groups",
    "com.apple.security.application-groups",
    "get-task-allow",
}

ARM64 = 0x0100000C
LC_SEGMENT_64, LC_CODE_SIGNATURE, LC_ENCRYPTION_INFO_64, LC_BUILD_VERSION = 0x19, 0x1D, 0x2C, 0x32
LC_VERSION_MIN_IPHONEOS = 0x25
MH_EXECUTE = 2
MACHO_MAGICS = (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf")


class Refused(Exception):
    pass


def sha1(b):
    return hashlib.sha1(b).digest()


def sha256(b):
    return hashlib.sha256(b).digest()


# ---- 署名の部品 ----


def blob(magic, body):
    return struct.pack(">II", magic, 8 + len(body)) + body


def tlv(tag, body):
    n = len(body)
    if n < 0x80:
        size = bytes([n])
    else:
        raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
        size = bytes([0x80 | len(raw)]) + raw
    return bytes([tag]) + size + body


def der_value(v):
    if isinstance(v, bool):
        return tlv(0x01, b"\xff" if v else b"\x00")
    if isinstance(v, int):
        return tlv(0x02, v.to_bytes(v.bit_length() // 8 + 1, "big", signed=True))
    if isinstance(v, str):
        return tlv(0x0C, v.encode())
    if isinstance(v, (list, tuple)):
        return tlv(0x30, b"".join(der_value(x) for x in v))
    if isinstance(v, dict):
        items = sorted(v.items(), key=lambda kv: kv[0].encode())
        return tlv(0xB0, b"".join(tlv(0x30, tlv(0x0C, k.encode()) + der_value(x)) for k, x in items))
    raise Refused(f"権限の値の型 {type(v).__name__} は扱えない")


def der_entitlements(ents):
    return tlv(0x70, b"\x02\x01\x01" + der_value(ents))


# ---- Mach-O ----


def commands(m):
    count, size = struct.unpack_from("<II", m, 16)
    off, end = 32, 32 + size
    if end > len(m):
        raise Refused("Mach-O のロードコマンドがファイルに収まらない")
    for _ in range(count):
        if off + 8 > end:
            raise Refused("Mach-O のロードコマンドが壊れている")
        cmd, n = struct.unpack_from("<II", m, off)
        if n < 8 or off + n > end:
            raise Refused("Mach-O のロードコマンドが壊れている")
        yield cmd & 0x7FFFFFFF, off, n
        off += n


def is_macho(b):
    return b[:4] in MACHO_MAGICS and len(b) >= 32


def thin(b, name):
    """arm64 の分だけを取り出す (無ければ断る)"""
    if b[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        wide = b[:4] == b"\xca\xfe\xba\xbf"
        n = struct.unpack_from(">I", b, 4)[0]
        if n > 32:
            raise Refused(f"{name}: fat Mach-O ではない")
        found = []
        for i in range(n):
            if wide:
                cpu, sub, off, size = struct.unpack_from(">IIQQ", b, 8 + 32 * i)
            else:
                cpu, sub, off, size = struct.unpack_from(">IIII", b, 8 + 20 * i)
            if cpu == ARM64:
                found.append((sub & 0xFF, off, size))
        if not found:
            raise Refused(f"{name}: arm64 の中身が無い")
        _, off, size = min(found)  # ふつうの arm64 (0) を arm64e (2) より先に
        b = b[off : off + size]
    if b[:4] != b"\xcf\xfa\xed\xfe" or struct.unpack_from("<I", b, 4)[0] != ARM64:
        raise Refused(f"{name}: arm64 の Mach-O ではない")
    return b


def x86_only(b):
    """x86_64 だけの Mach-O か。このカーネルは x86_64 なので、付属のプログラムとしてはそのまま動く (YdkTerm の busybox)"""
    return b[:4] == b"\xcf\xfa\xed\xfe" and struct.unpack_from("<I", b, 4)[0] == 0x01000007


def check_macho(b, name):
    for cmd, off, _ in commands(b):
        if cmd == LC_ENCRYPTION_INFO_64 and struct.unpack_from("<I", b, off + 16)[0] != 0:
            raise Refused(f"{name}: FairPlay で暗号化されている (App Store のもの)。この道具では扱わない")
        if cmd == LC_BUILD_VERSION:
            platform = struct.unpack_from("<I", b, off + 8)[0]
            if platform != 2:
                raise Refused(f"{name}: iOS の実機用ではない (platform {platform}。7 はシミュレーター用)")


def signature(b):
    for cmd, off, _ in commands(b):
        if cmd == LC_CODE_SIGNATURE:
            return off, *struct.unpack_from("<II", b, off + 8)
    return None


def read_entitlements(b):
    s = signature(b)
    if s is None:
        return {}
    sb = b[s[1] : s[1] + s[2]]
    if len(sb) < 12 or struct.unpack_from(">I", sb)[0] != 0xFADE0CC0:
        return {}
    for i in range(struct.unpack_from(">I", sb, 8)[0]):
        slot, off = struct.unpack_from(">II", sb, 12 + 8 * i)
        if slot == 5:
            magic, n = struct.unpack_from(">II", sb, off)
            if magic == 0xFADE7171 and n > 8:
                return plistlib.loads(sb[off + 8 : off + n])
    return {}


def sign_macho(b, ident, ents=None, info=None, resources=None):
    """ad-hoc の署名を付けた Mach-O を返す。info と resources は、束の主な実行ファイルの時だけ (その中身)"""
    m = bytearray(b)
    link = text = None
    first = len(m)
    for cmd, off, _ in commands(m):
        if cmd != LC_SEGMENT_64:
            continue
        name = bytes(m[off + 8 : off + 24]).rstrip(b"\0")
        if name == b"__LINKEDIT":
            link = off
        elif name == b"__TEXT":
            text = off
        for i in range(struct.unpack_from("<I", m, off + 64)[0]):
            sect = struct.unpack_from("<I", m, off + 72 + 80 * i + 48)[0]
            if sect:
                first = min(first, sect)
    if link is None or text is None:
        raise Refused(f"{ident}: __TEXT か __LINKEDIT が無い")
    s = signature(m)
    if s is not None:
        lc, end = s[0], s[1]
        if end > len(m):
            raise Refused(f"{ident}: 署名の場所がファイルの外にある")
        del m[end:]
    else:
        count, size = struct.unpack_from("<II", m, 16)
        lc = 32 + size
        if lc + 16 > first:
            raise Refused(f"{ident}: 署名のロードコマンドを足す隙間が無い")
        m.extend(bytes(-len(m) % 16))
        struct.pack_into("<II", m, 16, count + 1, size + 16)
        struct.pack_into("<II", m, lc, LC_CODE_SIGNATURE, 16)
        end = len(m)
    link_off = struct.unpack_from("<Q", m, link + 40)[0]
    if link_off > end:
        raise Refused(f"{ident}: __LINKEDIT が署名より後ろにある")

    parts = [(2, blob(0xFADE0C01, struct.pack(">I", 0)))]
    if ents is not None:
        parts.append((5, blob(0xFADE7171, plistlib.dumps(ents, sort_keys=True))))
        parts.append((7, blob(0xFADE7172, der_entitlements(ents))))
    special = {slot: sha256(body) for slot, body in parts}
    if info is not None:
        special[1] = sha256(info)
    if resources is not None:
        special[3] = sha256(resources)
    nspecial = max(special)
    ncode = (end + PAGE - 1) // PAGE
    name = ident.encode() + b"\0"
    hashes = 88 + len(name) + 32 * nspecial
    cd_size = hashes + 32 * ncode
    cms = blob(0xFADE0B01, b"")
    total = 12 + 8 * (len(parts) + 2) + cd_size + sum(len(x) for _, x in parts) + len(cms)
    total = (total + 15) & ~15

    struct.pack_into("<II", m, lc + 8, end, total)
    struct.pack_into("<Q", m, link + 48, end + total - link_off)
    struct.pack_into("<Q", m, link + 32, (end + total - link_off + 0x3FFF) & ~0x3FFF)

    is_main = struct.unpack_from("<I", m, 12)[0] == MH_EXECUTE
    text_size = struct.unpack_from("<Q", m, text + 48)[0]
    cd = struct.pack(
        ">IIIIIIIIIBBBBIIIIQQQQ",
        0xFADE0C02, cd_size, 0x20400, 2, hashes, 88, nspecial, ncode, end,
        32, 2, 0, 12, 0, 0, 0, 0, 0, 0, text_size, 1 if is_main else 0,
    )
    cd += name + b"".join(special.get(i, bytes(32)) for i in range(nspecial, 0, -1))
    cd += b"".join(sha256(bytes(m[i : min(end, i + PAGE)])) for i in range(0, end, PAGE))
    assert len(cd) == cd_size
    blobs = [(0, cd)] + parts + [(0x10000, cms)]
    at, index, body = 12 + 8 * len(blobs), b"", b""
    for slot, x in blobs:
        index += struct.pack(">II", slot, at)
        body += x
        at += len(x)
    sig = struct.pack(">III", 0xFADE0CC0, at, len(blobs)) + index + body
    return bytes(m) + sig.ljust(total, b"\0")


# ---- 束の中身の封 (CodeResources) ----

RULES = {
    "^.*": True,
    "^.*\\.lproj/": {"optional": True, "weight": 1000.0},
    "^.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
    "^Base\\.lproj/": {"weight": 1010.0},
    "^version.plist$": True,
}
RULES2 = {
    ".*\\.dSYM($|/)": {"weight": 11.0},
    "^(.*/)?\\.DS_Store$": {"omit": True, "weight": 2000.0},
    "^.*": True,
    "^.*\\.lproj/": {"optional": True, "weight": 1000.0},
    "^.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
    "^Base\\.lproj/": {"weight": 1010.0},
    "^Info\\.plist$": {"omit": True, "weight": 20.0},
    "^PkgInfo$": {"omit": True, "weight": 20.0},
    "^embedded\\.provisionprofile$": {"weight": 20.0},
    "^version\\.plist$": {"weight": 20.0},
}


def rule_for(rules, path):
    best, weight = None, -1.0
    for pattern, rule in rules.items():
        w = rule.get("weight", 1.0) if isinstance(rule, dict) else 1.0
        if w > weight and re.search(pattern, path):
            best, weight = rule if isinstance(rule, dict) else {}, w
    return best


def code_resources(files, prefix, executable):
    out1, out2 = {}, {}
    for path in sorted(files):
        if not path.startswith(prefix):
            continue
        rel = path[len(prefix) :]
        if rel == executable or rel.startswith("_CodeSignature/"):
            continue
        body = files[path]
        r1, r2 = rule_for(RULES, rel), rule_for(RULES2, rel)
        if r1 is not None and not r1.get("omit"):
            out1[rel] = {"hash": sha1(body), "optional": True} if r1.get("optional") else sha1(body)
        if r2 is not None and not r2.get("omit"):
            out2[rel] = {"hash": sha1(body), "hash2": sha256(body)}
            if r2.get("optional"):
                out2[rel]["optional"] = True
    return plistlib.dumps({"files": out1, "files2": out2, "rules": RULES, "rules2": RULES2}, sort_keys=True)


# ---- .ipa ----


def load(path):
    """.ipa の中身を {名前: 中身} で返す (フォルダの項目は捨てる)。危ない名前とシンボリックリンクは断る"""
    files = {}
    if not zipfile.is_zipfile(path):
        raise Refused(".ipa (zip) ではない")
    with zipfile.ZipFile(path) as z:
        if sum(i.file_size for i in z.infolist()) > 4 << 30:
            raise Refused("展開すると 4 GB を超える")
        for i in z.infolist():
            name = i.filename
            if name.endswith("/"):
                continue
            if name.startswith("/") or "\\" in name or "\0" in name or ".." in name.split("/"):
                raise Refused(f"危ない名前がある: {name!r}")
            if (i.external_attr >> 16) & 0o170000 == 0o120000:
                raise Refused(f"シンボリックリンクは扱えない: {name}")
            files[name] = z.read(i)
    return files


def find_app(files):
    apps = sorted({m[1] for m in (re.match(r"(Payload/[^/]+\.app/)", n) for n in files) if m})
    if len(apps) != 1:
        raise Refused(f"Payload の中の .app が 1 つではない ({len(apps)} 個)")
    return apps[0]


def version(text):
    return tuple(int(x) for x in re.findall(r"\d+", str(text))[:3]) or (0,)


def describe(files):
    app = find_app(files)
    if app + "Info.plist" not in files:
        raise Refused("Info.plist が無い")
    info = plistlib.loads(files[app + "Info.plist"])
    bundle_id, exe = info.get("CFBundleIdentifier"), info.get("CFBundleExecutable")
    if not isinstance(bundle_id, str) or not re.fullmatch(r"[A-Za-z0-9.\-]{1,155}", bundle_id):
        raise Refused(f"CFBundleIdentifier がおかしい: {bundle_id!r}")
    if bundle_id.startswith("com.apple."):
        raise Refused(f"{bundle_id}: Apple のアプリの名前は使えない")
    if not isinstance(exe, str) or app + exe not in files:
        raise Refused(f"実行ファイル {exe!r} が無い")
    need = info.get("MinimumOSVersion", "0")
    if version(need) > IOS_VERSION:
        raise Refused(f"iOS {need} 以降が要る (ここは {'.'.join(map(str, IOS_VERSION))})")
    return app, info


def app_entitlements(old, bundle_id, log):
    ents = {k: v for k, v in old.items() if k in KEEP_ENTITLEMENTS}
    dropped = sorted(set(old) - set(ents))
    if dropped:
        log(f"  {bundle_id}: 外した権限: {', '.join(dropped)}")
    team = ents.get("com.apple.developer.team-identifier")
    team = team if isinstance(team, str) and team else TEAM
    ents["com.apple.developer.team-identifier"] = team
    ents.setdefault("application-identifier", f"{team}.{bundle_id}")
    if "*" in ents["application-identifier"]:
        ents["application-identifier"] = f"{team}.{bundle_id}"
    groups = [g for g in ents.get("keychain-access-groups", []) if "*" not in g]
    ents["keychain-access-groups"] = groups or [ents["application-identifier"]]
    return ents


def resign(files, log=print):
    app, info = describe(files)
    out = {}
    for name, body in files.items():
        if not name.startswith(app):
            continue  # Payload の外 (iTunesArtwork、Symbols など) は要らない
        base = name.rsplit("/", 1)[-1]
        if "/_CodeSignature/" in name or "/SC_Info/" in name or base in ("embedded.mobileprovision", ".DS_Store"):
            continue
        if is_macho(body) and x86_only(body):
            log(f"  x86_64 のまま残した: {name}")
        elif is_macho(body):
            body = thin(body, name)
            check_macho(body, name)
        out[name] = body

    # Info.plist のある束を、深い所から順に
    bundles = []
    for name in out:
        if name.endswith("/Info.plist"):
            prefix = name[: -len("Info.plist")]
            if re.search(r"\.(app|appex|framework|xctest|bundle)/$", prefix):
                exe = plistlib.loads(out[name]).get("CFBundleExecutable")
                if exe and is_macho(out.get(prefix + exe, b"")):
                    bundles.append((prefix, exe))
    bundles.sort(key=lambda x: (-x[0].count("/"), x[0]))
    mains = {p + e for p, e in bundles}
    for name in mains:
        if x86_only(out[name]):
            raise Refused(f"{name}: arm64 の中身が無い")

    signed = 0
    for name in sorted(out):  # 束の主な実行ファイルではない Mach-O (dylib など)
        if name not in mains and is_macho(out[name]) and not x86_only(out[name]):
            out[name] = sign_macho(out[name], re.sub(r"\.dylib$", "", name.rsplit("/", 1)[-1]))
            signed += 1
    for prefix, exe in bundles:
        meta = plistlib.loads(out[prefix + "Info.plist"])
        ident = meta.get("CFBundleIdentifier") or exe
        old = out[prefix + exe]
        is_program = struct.unpack_from("<I", old, 12)[0] == MH_EXECUTE
        ents = app_entitlements(read_entitlements(old), ident, log) if is_program else None
        res = code_resources(out, prefix, exe)
        out[prefix + exe] = sign_macho(old, ident, ents, out[prefix + "Info.plist"], res)
        out[prefix + "_CodeSignature/CodeResources"] = res
        signed += 1
    log(f"  署名し直した Mach-O: {signed} 個 (束 {len(bundles)} 個)")
    return out, info


def save(files, path):
    tmp = path + ".tmp"
    try:
        with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            dirs = {"/".join(n.split("/")[:i]) + "/" for n in files for i in range(1, n.count("/") + 1)}
            for name in sorted(dirs | set(files)):
                i = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
                i.create_system = 3
                if name.endswith("/"):
                    i.external_attr = (0o40755 << 16) | 0x10
                    z.writestr(i, b"")
                    continue
                i.compress_type = zipfile.ZIP_DEFLATED
                i.external_attr = (0o100755 if is_macho(files[name]) else 0o100644) << 16
                z.writestr(i, files[name])
        os.replace(tmp, path)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)


# ---- 確かめ (作った後に、書いたものを別の道から読み直す) ----


def verify_macho(b, name, info=None, resources=None):
    lc, off, size = signature(b)
    sb = b[off : off + size]
    assert off + size == len(b), f"{name}: 署名がファイルの終わりに無い"
    slots = {}
    for i in range(struct.unpack_from(">I", sb, 8)[0]):
        slot, at = struct.unpack_from(">II", sb, 12 + 8 * i)
        slots[slot] = sb[at : at + struct.unpack_from(">I", sb, at + 4)[0]]
    cd = slots[0]
    _, _, _, flags, hashes, ident, nspecial, ncode, limit = struct.unpack_from(">9I", cd)
    assert flags == 2 and limit == off, f"{name}: CodeDirectory の範囲がおかしい"
    for i in range(ncode):
        want = cd[hashes + 32 * i : hashes + 32 * i + 32]
        assert sha256(b[i * PAGE : min(limit, (i + 1) * PAGE)]) == want, f"{name}: ページ {i} の hash が違う"

    def special(i):
        return cd[hashes - 32 * i : hashes - 32 * i + 32] if i <= nspecial else None

    for i in (2, 5, 7):
        if i in slots:
            assert special(i) == sha256(slots[i]), f"{name}: 欄 {i} の hash が違う"
    if info is not None:
        assert special(1) == sha256(info), f"{name}: Info.plist の hash が違う"
        assert special(3) == sha256(resources), f"{name}: CodeResources の hash が違う"
    return cd[ident : cd.index(b"\0", ident)].decode()


def verify(files):
    app, _ = describe(files)
    count = 0
    mains = {}
    for name, res in files.items():
        if name.endswith("/_CodeSignature/CodeResources"):
            prefix = name[: -len("_CodeSignature/CodeResources")]
            exe = plistlib.loads(files[prefix + "Info.plist"])["CFBundleExecutable"]
            mains[prefix + exe] = (files[prefix + "Info.plist"], res)
            sealed = plistlib.loads(res)["files2"]
            for n in files:
                if n.startswith(prefix):
                    rel = n[len(prefix) :]
                    if rel == exe or rel.startswith("_CodeSignature/") or rel in ("Info.plist", "PkgInfo"):
                        continue
                    assert sealed[rel]["hash2"] == sha256(files[n]), f"{n}: 封の hash が違う"
    assert any(m.startswith(app) for m in mains), "アプリの署名が無い"
    for name, body in files.items():
        if is_macho(body) and not x86_only(body):
            verify_macho(body, name, *mains.get(name, (None, None)))
            count += 1
    return count


def main(argv):
    if len(argv) >= 3 and argv[1] == "info":
        files = load(argv[2])
        _, info = describe(files)
        for n, b in files.items():
            if is_macho(b) and not x86_only(b):
                check_macho(thin(b, n), n)
        print(f"{info.get('CFBundleDisplayName') or info.get('CFBundleName')}\t{info['CFBundleIdentifier']}\t"
              f"{info.get('CFBundleShortVersionString', '?')}\tiOS {info.get('MinimumOSVersion', '?')} 以降")
    elif len(argv) == 4 and argv[1] in ("resign", "pack"):
        if argv[1] == "resign":
            files = load(argv[2])
        else:
            root = os.path.abspath(argv[2])
            files = {}
            for d, _, names in os.walk(root):
                for n in names:
                    p = os.path.join(d, n)
                    rel = os.path.relpath(p, os.path.dirname(root)).replace(os.sep, "/")
                    with open(p, "rb") as f:
                        files["Payload/" + rel] = f.read()
        out, info = resign(files, lambda s: print(s, file=sys.stderr))
        save(out, argv[3])
        verify(load(argv[3]))
        print(info["CFBundleIdentifier"])
    elif len(argv) in (5, 6) and argv[1] == "macho":
        with open(argv[2], "rb") as f:
            b = thin(f.read(), argv[2])
        ents = None
        if len(argv) == 6:
            with open(argv[5], "rb") as f:
                ents = plistlib.load(f)
        out = sign_macho(b, argv[4], ents)
        verify_macho(out, argv[3])
        with open(argv[3], "wb") as f:
            f.write(out)
    elif len(argv) == 3 and argv[1] == "verify":
        print(f"{verify(load(argv[2]))} 個の Mach-O の署名が合っている")
    else:
        print(__doc__, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    for stream in (sys.stdout, sys.stderr):
        if isinstance(stream, io.TextIOWrapper):
            stream.reconfigure(encoding="utf-8")
    try:
        sys.exit(main(sys.argv))
    except Refused as e:
        print(f"断る: {e}", file=sys.stderr)
        sys.exit(3)
