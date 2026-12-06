#!/usr/bin/env python3
# XNU の全部のオブジェクトを LLVM の IR (-O2 の後) にし、UpperScan のパスを掛ける (WSL の中で動かす)。
# xnu-upperscan.sh から呼ぶ。引数: <ビルドのディレクトリ> <出力のディレクトリ> <プラグイン> <置き換え 元=先 ...>
#   ビルドのディレクトリの *.o.json / *.cpo.json (make が書いたコンパイルの引数) を読み、パスを置き換えてから
#   -emit-llvm でビットコードを <出力>/bc/ に作る (ビルドのツリーの .o には触らない)。ビットコードが既にあれば作らない
#   (REBUILD=1 で作り直す)。パスの出力はオブジェクトごとに <出力>/ups/ に置く
import json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

LLVM = "/usr/lib/llvm-21/bin"
build, out, plugin = sys.argv[1:4]
subst = [a.split("=", 1) for a in sys.argv[4:]]
rebuild = os.environ.get("REBUILD") == "1"
# STAGE=src (既定): 最適化の前の IR (-Xclang -disable-llvm-passes) に、インライン展開と SROA だけを掛けてから調べる。
#   ソースのキャストがそのまま ptrtoint / inttoptr で残り、構造体の欄の型も残る
# STAGE=o2: -O2 の最適化の後の IR を調べる (形が変わる。今のパスでは既知の箇所はどちらでも拾う)
STAGE = os.environ.get("STAGE", "src")
PASSES = {"src": "function(sroa),cgscc(inline),function(sroa),upperscan", "o2": "upperscan"}[STAGE]


def records():
    for root, _, files in os.walk(build):
        for f in files:
            if f.endswith(".o.json") or f.endswith(".cpo.json"):
                s = open(os.path.join(root, f)).read().strip().rstrip(",")
                yield json.loads(s)


def fix(x):
    for a, b in subst:
        x = x.replace(a, b)
    return x


def one(d):
    if d["file"].endswith(".s"):
        return None, None, None
    rel = os.path.relpath(os.path.join(d["directory"], d["output"]), build)
    bc = os.path.join(out, "bc-" + STAGE, rel + ".bc")
    ups = os.path.join(out, "ups-" + STAGE, rel + ".txt")
    os.makedirs(os.path.dirname(bc), exist_ok=True)
    os.makedirs(os.path.dirname(ups), exist_ok=True)
    if rebuild or not os.path.exists(bc):
        args, skip = [], 0
        a = d["arguments"]
        for i, x in enumerate(a):
            if skip:
                skip -= 1
                continue
            if x in ("-MD", "-MMD"):
                continue
            if x in ("-MF", "-MT", "-MQ", "-o"):
                skip = 1
                continue
            args.append(fix(x))
        if STAGE == "src":
            args += ["-Xclang", "-disable-llvm-passes"]
        args += ["-emit-llvm", "-o", bc]
        r = subprocess.run(args, cwd=d["directory"], capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            return rel, "compile", r.stderr[-2000:]
    r = subprocess.run([f"{LLVM}/opt", f"-load-pass-plugin={plugin}", f"-passes={PASSES}", "-disable-output", bc],
                       capture_output=True, text=True, errors="replace")
    open(ups, "w").write("".join(l + "\n" for l in r.stderr.splitlines() if l.startswith("UP")))
    if r.returncode != 0:
        return rel, "opt", r.stderr[-2000:]
    return rel, None, None


recs = list(records())
print(f"オブジェクト {len(recs)} 個", flush=True)
bad = []
with ThreadPoolExecutor(max_workers=os.cpu_count()) as ex:
    for i, (rel, what, err) in enumerate(ex.map(one, recs)):
        if rel is None:
            continue
        if what:
            bad.append((rel, what, err))
        if (i + 1) % 200 == 0:
            print(f"  {i + 1} / {len(recs)}", flush=True)
for rel, what, err in bad[:10]:
    print(f"失敗 ({what}): {rel}\n{err}", file=sys.stderr)
print(f"失敗 {len(bad)} 個")
sys.exit(1 if bad else 0)
