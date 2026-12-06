#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 利用者の Intel の Mac で tools/mac/smbios-collect.sh が集めたもの (yadokari-smbios.tar.gz か、展開したディレクトリ) から、
# ゲストに見せる機種の情報を取り出して、git の外の download/smbios.txt に「名前=値」の行で書く (internal/design/smbios.md)。
#
#   python -I tools\smbios-extract.py download\yadokari-smbios.tar.gz [-o download\smbios.txt]
#
# 値は画面に出さない (名前と長さだけ)。中身は利用者の Mac のシリアル番号やハードウェアの UUID なので、ログや文書や
# commit に写さないこと。入力は利用者のファイルだが、plistlib と決まった形の読み取りだけで扱う (実行はしない)。
import argparse, io, os, plistlib, struct, sys, tarfile

FILES = ('sysctl.txt', 'platform.plist', 'efi.plist', 'smbios.plist', 'hardware.plist', 'firmware-features.txt',
         'firmware-features-mask.txt', 'mlb-rom.txt')


def load_inputs(path):
    """tar.gz かディレクトリから、知っている名前のファイルだけを読む (tar の中のパスは名前の最後だけを見る)"""
    out = {}
    if os.path.isdir(path):
        for root, _, names in os.walk(path):
            for n in names:
                if n in FILES:
                    with open(os.path.join(root, n), 'rb') as f:
                        out[n] = f.read(16 << 20)
        return out
    with tarfile.open(path, 'r:*') as t:
        for m in t.getmembers():
            n = os.path.basename(m.name)
            if m.isfile() and n in FILES and m.size < (16 << 20):
                out[n] = t.extractfile(m).read()
    return out


def plist_first(data):
    """ioreg -a / system_profiler -xml の出力 (配列か辞書) の最初の辞書"""
    if not data:
        return {}
    v = plistlib.loads(data)
    if isinstance(v, list):
        v = v[0] if v else {}
    return v if isinstance(v, dict) else {}


def cstr(v):
    """ioreg の data (0 で終わる文字列) か str を文字列に"""
    if isinstance(v, bytes):
        return v.split(b'\0')[0].decode('utf-8', 'replace')
    return v if isinstance(v, str) else None


def utf16(v):
    """EFI が置く UTF-16LE の data を文字列に"""
    if isinstance(v, bytes):
        return v.decode('utf-16-le', 'replace').split('\0')[0]
    return cstr(v)


def nvram_bytes(text):
    """nvram の出力「GUID:名前<TAB>値」の値 (%xx で書かれたバイト) をバイト列に"""
    if not text:
        return None
    line = text.decode('utf-8', 'replace').strip().split('\n')[0]
    if '\t' not in line:
        return None
    v = line.split('\t', 1)[1]
    out, i = bytearray(), 0
    while i < len(v):
        if v[i] == '%' and i + 2 < len(v):
            try:
                out.append(int(v[i + 1:i + 3], 16))
                i += 3
                continue
            except ValueError:
                pass
        out += v[i].encode('latin-1', 'replace')
        i += 1
    return bytes(out)


def smbios_structs(tab):
    """SMBIOS の表を (型、整形された部分、文字列の並び) に分ける"""
    i, out = 0, []
    while i + 4 <= len(tab):
        typ, ln = tab[i], tab[i + 1]
        if ln < 4 or i + ln > len(tab):
            break
        fmt = tab[i:i + ln]
        j = i + ln
        strs = []
        while j < len(tab):
            k = tab.find(b'\0', j)
            if k < 0:
                k = len(tab)
            if k == j:  # 文字列の並びの終わり (0 が 2 つ。文字列が無ければ整形の直後に 0 が 2 つ)
                j += 1
                break
            strs.append(tab[j:k].decode('latin-1'))
            j = k + 1
        if not strs and j < len(tab) and tab[j:j + 1] == b'\0':
            j += 1
        out.append((typ, fmt, strs))
        if typ == 127:
            break
        i = j
    return out


def sget(fmt, strs, off):
    if off >= len(fmt):
        return None
    n = fmt[off]
    return strs[n - 1] if 0 < n <= len(strs) else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('input', help='yadokari-smbios.tar.gz か展開したディレクトリ')
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument('-o', '--out', default=os.path.join(here, '..', 'download', 'smbios.txt'))
    a = ap.parse_args()
    src = load_inputs(a.input)
    if 'platform.plist' not in src:
        sys.exit('platform.plist が無い (smbios-collect.sh の出力か確かめる)')
    v = {}

    sysctl = {}
    for line in src.get('sysctl.txt', b'').decode('utf-8', 'replace').splitlines():
        if ':' in line:
            k, x = line.split(':', 1)
            sysctl[k.strip()] = x.strip()
    v['cpu_brand'] = sysctl.get('machdep.cpu.brand_string')
    v['macos_version'] = sysctl.get('kern.osproductversion')

    pe = plist_first(src['platform.plist'])
    v['model'] = cstr(pe.get('model')) or sysctl.get('hw.model')
    v['product_name'] = cstr(pe.get('product-name'))
    v['board_id'] = cstr(pe.get('board-id'))
    v['manufacturer'] = cstr(pe.get('manufacturer'))
    v['target_type'] = cstr(pe.get('target-type'))
    comp = pe.get('compatible')
    if isinstance(comp, bytes):
        v['compatible'] = ';'.join(x.decode('utf-8', 'replace') for x in comp.split(b'\0') if x)  # 機種名に「,」があるので ;
    v['serial'] = cstr(pe.get('IOPlatformSerialNumber'))
    v['system_uuid'] = cstr(pe.get('IOPlatformUUID'))

    efi = plist_first(src.get('efi.plist'))
    v['firmware_vendor'] = utf16(efi.get('firmware-vendor'))
    fr = efi.get('firmware-revision')
    if isinstance(fr, bytes) and len(fr) >= 4:
        v['firmware_revision'] = '0x%x' % struct.unpack_from('<I', fr)[0]
    for ch in efi.get('IORegistryEntryChildren', []) or []:
        if isinstance(ch, dict) and ch.get('IORegistryEntryName') == 'platform':
            sid = ch.get('system-id')
            if isinstance(sid, bytes) and len(sid) == 16:
                v['efi_system_id'] = sid.hex()
            v['efi_model'] = utf16(ch.get('Model'))
            v['efi_serial'] = utf16(ch.get('SystemSerialNumber'))

    sm = plist_first(src.get('smbios.plist'))
    tab = sm.get('SMBIOS')
    if isinstance(tab, bytes):
        v['smbios_table'] = tab.hex()
        for typ, fmt, strs in smbios_structs(tab):
            if typ == 0:
                v['bios_vendor'] = sget(fmt, strs, 4)
                v['bios_version'] = sget(fmt, strs, 5)
                v['bios_date'] = sget(fmt, strs, 8)
            elif typ == 1:
                v['sys_manufacturer'] = sget(fmt, strs, 4)
                v['sys_product'] = sget(fmt, strs, 5)
                v['sys_version'] = sget(fmt, strs, 6)
                v['sys_serial'] = sget(fmt, strs, 7)
                if len(fmt) >= 0x18:
                    v['sys_uuid_raw'] = fmt[8:0x18].hex()
                v['sys_sku'] = sget(fmt, strs, 0x19)
                v['sys_family'] = sget(fmt, strs, 0x1a)
            elif typ == 2:
                v['board_manufacturer'] = sget(fmt, strs, 4)
                v['board_product'] = sget(fmt, strs, 5)
                v['board_version'] = sget(fmt, strs, 6)
                v['board_serial'] = sget(fmt, strs, 7)
            elif typ == 3:
                v['chassis_manufacturer'] = sget(fmt, strs, 4)
                if len(fmt) > 5:
                    v['chassis_type'] = '%d' % fmt[5]
                v['chassis_version'] = sget(fmt, strs, 6)
            elif typ in (128, 131, 133, 134):
                # Apple の型 (128 ファームウェア、131 プロセッサの種類、133 機能、134 SMC)。並びは版で違うので、整形の部分を
                # そのまま残す。128 の FirmwareFeatures / Mask は 8 と 12 から (OpenCore の AppleSmBios.h の形 [読んでいない、記憶])
                v['apple_type%d' % typ] = fmt.hex()
                if typ == 128 and len(fmt) >= 16:
                    v.setdefault('firmware_features_smbios', '0x%08x' % struct.unpack_from('<I', fmt, 8)[0])
                    v.setdefault('firmware_features_mask_smbios', '0x%08x' % struct.unpack_from('<I', fmt, 12)[0])
    eps = sm.get('SMBIOS-EPS')
    if isinstance(eps, bytes):
        v['smbios_eps'] = eps.hex()

    for name, key in (('firmware-features.txt', 'firmware_features'), ('firmware-features-mask.txt', 'firmware_features_mask')):
        b = nvram_bytes(src.get(name))
        if b:
            v[key] = '0x' + int.from_bytes(b[:8], 'little').to_bytes(8, 'big').hex()

    hw = plist_first(src.get('hardware.plist'))
    items = hw.get('_items') if isinstance(hw, dict) else None
    if isinstance(items, list) and items and isinstance(items[0], dict):
        it = items[0]
        v['boot_rom_version'] = it.get('boot_rom_version')
        v['smc_version'] = it.get('SMC_version_system')
        v['machine_name'] = it.get('machine_name')
        v.setdefault('serial', it.get('serial_number'))

    if 'mlb-rom.txt' in src:
        for line in src['mlb-rom.txt'].decode('utf-8', 'replace').splitlines():
            if ':MLB\t' in line:
                v['mlb'] = line.split('\t', 1)[1].strip()
            elif ':ROM\t' in line:
                b = nvram_bytes(line.encode())
                if b:
                    v['rom'] = b.hex()

    v = {k: x for k, x in v.items() if isinstance(x, str) and x and '\n' not in x and '\r' not in x}
    if v.get('cpu_brand', '').startswith('Apple'):
        print('注意: Apple Silicon の Mac の値に見える (CPU が %s)。x86 のゲストには合わない' % 'Apple')
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, 'w', encoding='utf-8', newline='\n') as f:
        f.write('# yadokari-xnu: 利用者の Mac の機種の情報 (tools/smbios-extract.py が作った)。git に入れない、記録に写さない\n')
        for k in sorted(v):
            f.write('%s=%s\n' % (k, v[k]))
    print('書いた: %s (%d 項目。値は出さない)' % (os.path.abspath(a.out), len(v)))
    for k in sorted(v):
        print('  %-30s %d 文字' % (k, len(v[k])))
    for need in ('model', 'board_id', 'serial', 'system_uuid'):
        if need not in v:
            print('足りない: %s' % need)


if __name__ == '__main__':
    main()
