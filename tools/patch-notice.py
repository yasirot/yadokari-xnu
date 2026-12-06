#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""patches/xnu の各パッチの頭 (最初の diff の前) に、APSL 2.0 の 2.2 (b) が求めるライセンス表示を入れる。

APSL 2.0 は、変えたファイルに Exhibit A の文と「変えたこと、変えた日」をはっきり書くことを求める。このリポジトリが
配る変えたコードはパッチのファイルなので、各パッチの頭に SPDX の行、変えた日、Exhibit A を置く。

  python3 tools/patch-notice.py                 ライセンス表示の無いパッチに今日の日付でライセンス表示を入れる (新しいパッチを足した時)
  python3 tools/patch-notice.py --touch 0033    0033 の「変えた日」の終わりを今日にする (パッチを直した時)
  python3 tools/patch-notice.py --check         ライセンス表示の無いパッチがあれば名前を出して 1 で終わる

patch -p1 は最初の diff より前の文を読み飛ばすので、ライセンス表示を入れても当たり方は変わらない。
tools/wsl/patchgen/common.py は作り直す時にライセンス表示を引き継ぎ、中身が変われば終わりの日を今日にする (notice_for)。
"""
import datetime, os, re, sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
MARK = "SPDX-License-Identifier: APSL-2.0"
EXHIBIT_A = """Portions Copyright (c) 1999-2003 Apple Computer, Inc. All Rights Reserved.

This file contains Original Code and/or Modifications of Original Code
as defined in and that are subject to the Apple Public Source License
Version 2.0 (the 'License'). You may not use this file except in
compliance with the License. Please obtain a copy of the License at
http://www.opensource.apple.com/apsl/ and read it before using this
file.

The Original Code and all software distributed under the License are
distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
Please see the License for the specific language governing rights and
limitations under the License.
"""
DATE_RE = re.compile(r"Date of change: (\d{4}-\d{2}-\d{2})(?: to (\d{4}-\d{2}-\d{2}))?\.")


def today():
    return datetime.date.today().isoformat()


def block(tag, first, last):
    when = first if first == last else f"{first} to {last}"
    return (
        MARK + "\n\n"
        f"This patch contains Modifications of Original Code ({tag}) and is\n"
        "subject to the Apple Public Source License Version 2.0 (LICENSES/APSL-2.0.txt\n"
        "in this repository). Changed by the yadokari-xnu authors. The changed files\n"
        f"are the ones in the diff below. Date of change: {when}.\n\n"
        + EXHIBIT_A + "\n"
    )


def split(text):
    """(説明, ライセンス表示, diff) に分ける。ライセンス表示が無ければライセンス表示は ''"""
    m = re.search(r"^(--- |diff )", text, re.M)
    head, body = (text[: m.start()], text[m.start():]) if m else (text, "")
    i = head.find(MARK)
    if i < 0:
        return head, "", body
    return head[:i], head[i:], body


def dates_of(notice):
    m = DATE_RE.search(notice)
    if not m:
        return None
    return m.group(1), m.group(2) or m.group(1)


def notice_for(tag, old_text, new_body):
    """作り直したパッチのライセンス表示: 前のライセンス表示を引き継ぎ、diff が変わったら終わりの日を今日にする"""
    if old_text is None:
        return block(tag, today(), today())
    _, old_notice, old_body = split(old_text.replace("\r\n", "\n"))
    d = dates_of(old_notice) if old_notice else None
    if not d:
        return block(tag, today(), today())
    first, last = d
    if old_body != new_body:
        last = today()
    return block(tag, first, last)


def main():
    tag = open(os.path.join(REPO, "XNU_TAG")).read().strip()
    d = os.path.join(REPO, "patches", "xnu")
    args = sys.argv[1:]
    touch = args[args.index("--touch") + 1] if "--touch" in args else None
    missing = []
    for name in sorted(os.listdir(d)):
        if not re.match(r"\d{4}-.*\.patch$", name):
            continue
        p = os.path.join(d, name)
        raw = open(p, "rb").read()
        crlf = b"\r\n" in raw[:4000]
        text = raw.decode("utf-8").replace("\r\n", "\n")
        head, notice, body = split(text)
        if "--check" in args:
            if not notice:
                missing.append(name)
            continue
        if notice and not (touch and name.startswith(touch)):
            continue
        if notice:
            first, _ = dates_of(notice) or (today(), today())
            new = head + block(tag, first, today()) + body
        else:
            if not head.endswith("\n\n"):
                head = head.rstrip("\n") + "\n\n"
            new = head + block(tag, today(), today()) + body
        if crlf:
            new = new.replace("\n", "\r\n")
        open(p, "wb").write(new.encode("utf-8"))
        print(f"ライセンス表示: {name}")
    if missing:
        print("APSL のライセンス表示が無いパッチ (python3 tools/patch-notice.py で入れる):", *missing, sep="\n  ")
        sys.exit(1)


if __name__ == "__main__":
    main()
