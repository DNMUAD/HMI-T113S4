#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成一个 U 盘升级包。

包结构（放在 U 盘根目录）：
    <U盘>/hmi-upgrade/
        manifest.json
        QtApplication
        i18n/HMI-T113S4_zh_CN.qm
        hmi.ini

用法：
    python3 tools/make-upgrade-package.py <输出目录> <版本号> \
        [--bin dist/win/HMI-T113S4.exe] \
        [--qm <自动查找>] \
        [--ini etc/hmi.ini] \
        [--notes "说明文字"]

板端示例：
    python3 tools/make-upgrade-package.py /tmp/hmi-usb 1.0.0 \
        --bin ~/Qt/qtProgram/build-HMI-T113S4-Device-Release/QtApplication \
        --ini etc/hmi.ini --notes "本次改动"

`target` 只有 bin / i18n / config 三种，落到哪个路径由 UpgradeService 写死，
包里无法指定任意目标位置。

关于路径：相对路径优先按**当前目录**解释，找不到再按**仓库根目录**解释。
所以无论从仓库根、还是从 tools/ 里执行都能跑通。

关于 --qm：省略则自动查找（同 Kit 的 .qm/ → resources/i18n/ → build*/.qm/），
找不到只警告并跳过翻译文件；显式指定但不存在则硬错误。
"""

import argparse
import glob
import hashlib
import io
import json
import os
import shutil
import sys

# 本机 / 老系统上 `python` 可能还指向 Python 2.7（实测 ubuntu 18.04 就是 2.7.17）。
# 本工程其它脚本（verify.py / qr_verify.py）也都是 python3，这里给一句能照做的提示，
# 而不是让 Python 2 抛 "SyntaxError: Non-ASCII character" 那种看不出所以然的错。
if sys.version_info[0] < 3:
    sys.stderr.write(
        "This script requires Python 3.\n"
        "It looks like you ran Python %d.%d (probably the `python` command).\n"
        "Please run it with python3, for example:\n"
        "    python3 tools/make-upgrade-package.py <outdir> <version> --bin <QtApplication>\n"
        % (sys.version_info[0], sys.version_info[1]))
    sys.exit(1)

# 仓库根 = 本脚本所在目录的上一层
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

FILES = [
    # (target, 包内相对路径, 命令行开关, 是否可执行)
    ("bin", "QtApplication", "bin", True),
    ("i18n", "i18n/HMI-T113S4_zh_CN.qm", "qm", False),
    ("config", "hmi.ini", "ini", False),
]


def say(msg):
    """打印一行。非 UTF-8 环境下中文不该让脚本崩掉。

    py3 的 stdout 编码跟随 locale：LANG=C / POSIX 下是 ANSI_X3.4-1968，
    直接 print 中文会抛 UnicodeEncodeError。CI 和串口终端上真会遇到。
    """
    try:
        sys.stdout.write(msg + "\n")
    except UnicodeEncodeError:
        sys.stdout.write(msg.encode("ascii", "replace").decode("ascii") + "\n")


def resolve(path):
    """相对路径先按当前目录找，找不到再按仓库根找；都没有就原样返回。

    这样脚本既能在仓库根跑（README 里的写法），也能在 tools/ 里跑
    （cd tools && python3 make-upgrade-package.py ...），不用来回改路径。
    """
    if not path:
        return path
    p = os.path.expanduser(path)
    if os.path.isabs(p):
        return p
    if os.path.exists(p):
        return os.path.abspath(p)
    fallback = os.path.join(REPO, p)
    if os.path.exists(fallback):
        return fallback
    return os.path.abspath(p)


def find_qm(bin_path=""):
    """自动找 .qm：lrelease 的产物位置随 Kit 而变，写死一个默认值必然踩空。

    查找顺序（取第一个命中的）：
      1) 与 --bin 同一个构建目录的 .qm/*.qm —— 最优先，因为那是这次真正编出
         QtApplication 的 Kit。用别的 Kit 的 .qm 虽然内容常常一样，
         但一旦两个 Kit 的源码状态不同就会配错翻译。
      2) 仓库内 resources/i18n/*.qm（tools/gen-i18n.sh 生成的 canonical 产物）
      3) 仓库旁各构建目录的 .qm/*.qm，且优先 *Device*（板端 Kit）
      4) 再往上一层（build 目录与仓库同级的兜底）
    """
    candidates = []

    if bin_path:
        kit_dir = os.path.dirname(os.path.abspath(bin_path))
        candidates += sorted(glob.glob(os.path.join(kit_dir, ".qm", "*.qm")))

    candidates += sorted(glob.glob(os.path.join(REPO, "resources", "i18n", "*.qm")))

    build_qms = sorted(glob.glob(os.path.join(REPO, "..", "build*", ".qm", "*.qm")))
    # 板端包优先用板端 Kit 的产物
    build_qms.sort(key=lambda p: (0 if "Device" in p else 1, p))
    candidates += build_qms

    candidates += sorted(glob.glob(os.path.join(REPO, "..", "*", ".qm", "*.qm")))

    for h in candidates:
        if "zh_CN" in os.path.basename(h):
            return h
    return candidates[0] if candidates else ""


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser(
        description="生成 U 盘升级包（hmi-upgrade/）",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("outdir", help="输出目录（包会生成到 <outdir>/hmi-upgrade/）")
    ap.add_argument("version", help="版本号，例如 1.1.0（会显示在升级页）")
    ap.add_argument("--bin", default="dist/win/HMI-T113S4.exe",
                    help="主程序；板端填构建目录里的 QtApplication")
    ap.add_argument("--qm", default="",
                    help="翻译文件 .qm；留空则自动查找（找不到会跳过 i18n）")
    ap.add_argument("--ini", default="etc/hmi.ini", help="配置文件 hmi.ini")
    ap.add_argument("--notes", default="", help="本次改动说明")
    ap.add_argument("--product", default="HMI-T113S4")
    args = ap.parse_args()

    # ---- 解析源文件 ----
    # 先解析 --bin：找 .qm 时要参考它所在的构建目录（同 Kit 的翻译才配得上）
    sources = {}
    for _target, _rel, key, _exe in FILES:
        if key == "qm":
            continue
        p = resolve(getattr(args, key))
        if not os.path.isfile(p):
            say("错误：源文件不存在: %s" % p)
            if key == "bin":
                say("      板端请指向交叉编译产物，例如 "
                    "--bin ~/Qt/qtProgram/build-HMI-T113S4-Device-Release/QtApplication")
            elif key == "ini":
                say("      从 tools/ 里执行时用 --ini ../etc/hmi.ini")
            return 2
        sources[key] = p

    # ---- 翻译文件：显式指定优先，否则自动查找 ----
    if args.qm:
        p = resolve(args.qm)
        if not os.path.isfile(p):
            # 用户明确指定了却不存在：这必须是硬错误，不能静默跳过
            say("错误：指定的 --qm 不存在: %s" % p)
            return 2
        sources["qm"] = p
    else:
        found = find_qm(sources.get("bin", ""))
        if found:
            sources["qm"] = found
        else:
            say("警告：没找到 .qm，本次包不含翻译文件。")
            say("      需要的话先跑：LRELEASE=<lrelease路径> bash tools/gen-i18n.sh")
            say("      或用 --qm 指定路径。")
            sources["qm"] = ""

    pkg = os.path.join(os.path.abspath(os.path.expanduser(args.outdir)), "hmi-upgrade")
    os.makedirs(os.path.join(pkg, "i18n"), exist_ok=True)

    entries = []
    for target, rel, key, executable in FILES:
        src = sources.get(key, "")
        if not src:
            continue                      # 只有 i18n 可能缺席（上面已警告）
        dst = os.path.join(pkg, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(src, dst)
        entry = {
            "target": target,
            "path": rel,
            "sha256": sha256_of(dst),
            "size": os.path.getsize(dst),
        }
        if executable:
            entry["mode"] = "0755"
        entries.append(entry)
        say("  %-8s %-28s %8d B  <- %s" % (target, rel, entry["size"], src))

    manifest = {
        "product": args.product,
        "version": args.version,
        "notes": args.notes,
        "files": entries,
    }
    with io.open(os.path.join(pkg, "manifest.json"), "w", encoding="utf-8") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=2)

    say("包已生成: %s (v%s, %d 个文件)" % (pkg, args.version, len(entries)))
    say("把 %s 整个目录拷到 U 盘根目录即可。" % os.path.basename(pkg))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
