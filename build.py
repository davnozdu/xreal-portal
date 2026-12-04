#!/usr/bin/env python3
"""Сборка xreal-portal: aarch64-musl статически (для очков) или хост-версия для проверок.

    python3 build.py            -> build/xreal-portal      (aarch64, static, stripped)
    python3 build.py --host     -> build/xreal-portal-host (локальная проверка)
"""
import argparse
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SRC = ROOT / "src" / "portal.c"


def run(cmd):
    print("+", " ".join(map(str, cmd)))
    subprocess.run([str(c) for c in cmd], check=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--host", action="store_true", help="собрать под текущую систему")
    ap.add_argument("--zig", default="zig", help="путь к zig (по умолчанию из PATH)")
    ap.add_argument("--out", type=Path, help="куда положить бинарник")
    args = ap.parse_args()
    (ROOT / "build").mkdir(exist_ok=True)

    if args.host:
        out = args.out or ROOT / "build" / "xreal-portal-host"
        run(["cc", "-Os", "-Wall", "-Wextra", "-o", out, SRC])
    else:
        out = args.out or ROOT / "build" / "xreal-portal"
        run([args.zig, "cc", "-target", "aarch64-linux-musl", "-Os", "-static",
             "-Wall", "-Wextra", "-o", out, SRC])
        strip = shutil.which("llvm-strip") or shutil.which("aarch64-linux-gnu-strip")
        if strip:
            subprocess.run([strip, str(out)], check=False)
    print(f"{out}: {out.stat().st_size} bytes")


if __name__ == "__main__":
    main()
