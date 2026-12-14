#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
kmod-filter.py —— 通用 OpenWrt kmod-*.apk 裁剪与依赖闭包工具（适用于任意目标设备）。

读取 <src> 目录下的 kmod-*.apk，解析其包名、kmod 依赖关系与包含的 .ko 文件，
按预设规则剔除无头路由器/网关通常不需要的子系统驱动（或通过 --mode all 全量保留），
再自动识别目标 rootfs 中已包含的 .ko 并补全完整 kmod 依赖闭包，确保 apk mkndx
生成的索引不会出现断链。

用法示例：
  ./kmod-filter.py --src bin/targets/<board>/<subtarget>/packages \
                   --apk staging_dir/host/bin/apk \
                   --rootfs build_dir/target-*/root-<board> \
                   --mode router --stats
"""
import argparse
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

# 默认在 router 模式下剔除的“非路由/无头设备外设”子系统正则
DEFAULT_ROUTER_DROP_RE = (
    r"^("
    r"sound.*|snd-.*|video-.*|drm.*|fb.*|backlight.*|"
    r"bluetooth.*|btusb|hidp|rfcomm|bnep|"
    r"can.*|isdn.*|ib-.*|rdma.*|firewire.*|pcmcia.*|"
    r"w1-.*|misc-.*|auxdisplay.*|media-.*|v4l2-.*|"
    r"speakup.*|accessibility.*"
    r")$"
)


def short(name):
    return name[5:] if name.startswith("kmod-") else name


def collect_rootfs_kos(rootfs_dir):
    """自动扫描目标 rootfs/lib/modules 下的内置 .ko 文件名。"""
    kos = set()
    if not rootfs_dir or not os.path.isdir(rootfs_dir):
        return kos
    mod_root = os.path.join(rootfs_dir, "lib", "modules")
    if not os.path.isdir(mod_root):
        return kos
    for _, _, filenames in os.walk(mod_root):
        for fn in filenames:
            if fn.endswith(".ko") or fn.endswith(".ko.xz") or fn.endswith(".ko.zst"):
                base = re.sub(r"\.(xz|zst|gz)$", "", fn)
                kos.add(base)
    return kos


def dump_apk(apk_bin, path):
    """通过 host apk adbdump 解析包的 name、kmod 依赖列表及包含的 .ko。"""
    try:
        out = subprocess.run(
            [apk_bin, "adbdump", path],
            capture_output=True,
            text=True,
            timeout=60,
        ).stdout
    except Exception:
        return None

    name, mode, deps, kos = None, None, [], []
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("name:"):
            name = s.split(":", 1)[1].strip()
        elif s.startswith("depends:"):
            mode = "dep"
            continue
        elif s.startswith(("provides:", "paths:", "tags:", "installed-size:")):
            mode = None
        if mode == "dep" and s.startswith("- "):
            dep = re.split(r"[=<>~]", s[2:].strip())[0]
            if dep.startswith("kmod-"):
                deps.append(dep)
        if s.endswith(".ko"):
            m = re.search(r"([A-Za-z0-9_.\-]+\.ko)$", s)
            if m:
                kos.append(m.group(1))
    if not name:
        return None
    return {
        "file": path,
        "name": name,
        "deps": deps,
        "kos": sorted(set(kos)),
        "size": os.path.getsize(path),
    }


def main():
    ap = argparse.ArgumentParser(description="通用 OpenWrt kmod 离线源裁剪与依赖闭包工具")
    ap.add_argument("--src", required=True, help="目标架构 packages 目录（含 kmod-*.apk）")
    ap.add_argument("--apk", required=True, help="宿主机 staging_dir/host/bin/apk 路径")
    ap.add_argument("--rootfs", default="", help="build_dir/target-*/root-<board> 目录（自动收集内置 .ko）")
    ap.add_argument("--builtin", default="", help="可选的额外内置 .ko 清单文件（每行一个）")
    ap.add_argument(
        "--mode",
        choices=("router", "all"),
        default="router",
        help="router=裁剪声卡/显卡/蓝牙/CAN等无头无关驱动（默认）；all=全量保留所有 kmod",
    )
    ap.add_argument("--extra-drop", default="", help="附加排除的 kmod 短名正则（不含 kmod- 前缀）")
    ap.add_argument("--extra-keep", default="", help="附加强制保留的 kmod 短名正则（优先级高于排除）")
    ap.add_argument("--stats", action="store_true", help="将体积与包数统计输出到 stderr")
    args = ap.parse_args()

    files = sorted(
        f
        for f in os.listdir(args.src)
        if f.startswith("kmod-") and f.endswith(".apk")
    )
    if not files:
        sys.exit(f"目录 {args.src} 中没有找到 kmod-*.apk，请先完成目标包编译")

    with ThreadPoolExecutor(max_workers=16) as pool:
        metas = [
            m
            for m in pool.map(
                lambda f: dump_apk(args.apk, os.path.join(args.src, f)), files
            )
            if m
        ]

    builtin = collect_rootfs_kos(args.rootfs)
    if args.builtin and os.path.exists(args.builtin):
        with open(args.builtin, encoding="utf-8") as fh:
            builtin.update(line.strip() for line in fh if line.strip())

    drop_res = []
    if args.mode == "router":
        drop_res.append(re.compile(DEFAULT_ROUTER_DROP_RE))
    if args.extra_drop:
        drop_res.append(re.compile(args.extra_drop))
    extra_keep_re = re.compile(args.extra_keep) if args.extra_keep else None

    byname = {m["name"]: m for m in metas}
    seed = set()
    for m in metas:
        n = m["name"]
        s = short(n)
        if args.mode == "all":
            seed.add(n)
        elif any(ko in builtin for ko in m["kos"]):
            seed.add(n)
        elif extra_keep_re and extra_keep_re.match(s):
            seed.add(n)
        elif any(r.match(s) for r in drop_res):
            continue
        else:
            seed.add(n)

    # 依赖闭包：保证所有被保留 kmod 的前置 kmod 依赖同样保留
    keep, stack = set(), list(seed)
    while stack:
        n = stack.pop()
        if n in keep or n not in byname:
            continue
        keep.add(n)
        stack.extend(d for d in byname[n]["deps"] if d not in keep)

    broken = [
        (n, d)
        for n in keep
        for d in byname[n]["deps"]
        if d in byname and d not in keep
    ]
    if broken:
        sys.exit(f"存在未闭合的 kmod 依赖: {broken[:5]}")

    keep_files = sorted(byname[n]["file"] for n in keep)
    for f in keep_files:
        print(os.path.basename(f))

    if args.stats:
        tot = sum(m["size"] for m in metas)
        ks = sum(os.path.getsize(f) for f in keep_files)
        print(
            f"[kmod-filter] mode={args.mode}, rootfs_ko={len(builtin)}, "
            f"{len(files)} -> {len(keep_files)} 个, "
            f"{tot / 1048576:.1f} -> {ks / 1048576:.1f} MiB",
            file=sys.stderr,
        )


if __name__ == "__main__":
    main()
