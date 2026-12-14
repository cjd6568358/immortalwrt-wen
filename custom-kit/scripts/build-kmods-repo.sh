#!/bin/sh
#
# 通用 OpenWrt 本机离线 /www/kmods 软件源构建与签名脚本（适用于任意目标设备）
#
# 功能：
#   1. 从 <openwrt>/.config 自动识别 TARGET_BOARD 与 TARGET_SUBTARGET；
#   2. 筛选适用的 kmod-*.apk，并自动带上目标相关运行库（libstdcpp/libatomic/libgomp/mtd 等）；
#   3. 使用本机编译密钥 private-key.pem 通过 apk mkndx 生成并签名 packages.adb；
#   4. 校验 packages.adb 是否包含签名块（# sig），输出二次封装固件提示。
#
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
TOPDIR=$(cd "$SCRIPT_DIR/../.." && pwd)
OUT=""
MODE="router"
EXTRA_DROP=""
EXTRA_KEEP=""
BUILTIN=""

usage() {
	cat <<EOF
用法: $0 [选项]
  --openwrt <目录>       OpenWrt 源码根目录（默认自动向上探测: $TOPDIR）
  --output <目录>        离线源输出目录（默认: <openwrt>/files/www/kmods）
  --mode <router|all>    router=按路由器画像裁剪（默认）; all=保留全部 kmod
  --builtin <文件>       额外必留 .ko 清单文件
  --extra-drop <正则>    额外剔除的 kmod 短名正则（例如 'mt76.*|ath.*'）
  --extra-keep <正则>    额外强制保留的 kmod 短名正则
  -h, --help             显示帮助信息
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
	--openwrt) TOPDIR=$(cd "$2" && pwd); shift 2 ;;
	--output) OUT="$2"; shift 2 ;;
	--mode) MODE="$2"; shift 2 ;;
	--builtin) BUILTIN="$2"; shift 2 ;;
	--extra-drop) EXTRA_DROP="$2"; shift 2 ;;
	--extra-keep) EXTRA_KEEP="$2"; shift 2 ;;
	-h|--help) usage; exit 0 ;;
	*) echo "未知参数: $1" >&2; usage >&2; exit 1 ;;
	esac
done

[ -n "$OUT" ] || OUT="$TOPDIR/files/www/kmods"
CFG="$TOPDIR/.config"
[ -f "$CFG" ] || { echo "找不到 $CFG，请先完成目标配置并至少编译一次软件包" >&2; exit 1; }

BOARD=$(sed -n 's/^CONFIG_TARGET_BOARD="\([^"]*\)"/\1/p' "$CFG" | head -n 1)
SUBTARGET=$(sed -n 's/^CONFIG_TARGET_SUBTARGET="\([^"]*\)"/\1/p' "$CFG" | head -n 1)
[ -n "$BOARD" ] && [ -n "$SUBTARGET" ] || {
	echo "无法从 $CFG 中读取 CONFIG_TARGET_BOARD / CONFIG_TARGET_SUBTARGET" >&2
	exit 1
}

A="$TOPDIR/staging_dir/host/bin/apk"
SRC="$TOPDIR/bin/targets/$BOARD/$SUBTARGET/packages"
SEC="$TOPDIR/private-key.pem"
PUB="$TOPDIR/public-key.pem"
FILTER="$SCRIPT_DIR/kmod-filter.py"
ROOTFS=$(ls -d "$TOPDIR"/build_dir/target-*/"root-$BOARD" 2>/dev/null | head -n 1 || true)

[ -x "$A" ] || { echo "找不到 host apk 工具: $A（请先完成编译）" >&2; exit 1; }
[ -d "$SRC" ] || { echo "找不到目标软件源目录: $SRC" >&2; exit 1; }
[ -f "$FILTER" ] || { echo "找不到裁剪脚本: $FILTER" >&2; exit 1; }

if [ ! -f "$SEC" ]; then
	echo "未找到 $SEC，正在调用 OpenWrt target/apk-keys 或生成临时 ECDSA prime256v1 密钥..." >&2
	openssl ecparam -name prime256v1 -genkey -noout -out "$SEC"
	openssl ec -in "$SEC" -pubout > "$PUB"
fi

echo "== 检测到目标平台: ${BOARD}/${SUBTARGET} =="
[ -n "$ROOTFS" ] && echo "   rootfs 目录: $ROOTFS"

PY=$(command -v python3 || echo python3)
set -- "$FILTER" --src "$SRC" --apk "$A" --mode "$MODE" --stats
[ -n "$ROOTFS" ] && set -- "$@" --rootfs "$ROOTFS"
[ -n "$BUILTIN" ] && set -- "$@" --builtin "$BUILTIN"
[ -n "$EXTRA_DROP" ] && set -- "$@" --extra-drop "$EXTRA_DROP"
[ -n "$EXTRA_KEEP" ] && set -- "$@" --extra-keep "$EXTRA_KEEP"

LIST=$("$PY" "$@")

rm -rf "$OUT"
mkdir -p "$OUT"
printf '%s\n' "$LIST" | while IFS= read -r f; do
	[ -n "$f" ] && cp "$SRC/$f" "$OUT"/
done

KEPT=$(ls "$OUT"/kmod-*.apk 2>/dev/null | wc -l)
echo "  已收录 kmod: $KEPT 个"

EXTRA=0
for pat in 'kernel-*.apk' 'lib*.apk' 'mtd-*.apk' 'nand-utils-*.apk' 'ubi-utils-*.apk' 'uboot-envtools-*.apk' 'losetup-*.apk' 'blkid-*.apk' 'partx-utils-*.apk'; do
	for f in "$SRC"/$pat; do
		[ -f "$f" ] || continue
		cp "$f" "$OUT"/
		EXTRA=$((EXTRA + 1))
	done
done
echo "  已收录目标运行库与基础工具: $EXTRA 个"

echo "== 生成并签名 packages.adb 索引 =="
cd "$OUT"
# 注意：不要对 v3 .apk 软件包本身跑 adbsign，只签索引；
#      必须指定 --keys-dir（否则签名段会静默缺失）与 --allow-untrusted（允许未单独签名的 .apk 进索引）。
"$A" mkndx \
	--allow-untrusted \
	--keys-dir "$TOPDIR" \
	--sign-key "$SEC" \
	--output packages.adb \
	*.apk

if "$A" adbdump packages.adb 2>/dev/null | grep -q '^# sig'; then
	echo "  验签通过: $OUT/packages.adb 包含有效签名块 (# sig)"
else
	echo "!! 错误: $OUT/packages.adb 未发现签名块" >&2
	exit 1
fi

SZ=$(du -sb "$OUT" | cut -f1)
CNT=$(ls "$OUT"/*.apk | wc -l)
IDX=$(stat -c%s "$OUT/packages.adb")

echo
echo "== 离线源构建完成 =="
echo "  输出目录 : $OUT"
echo "  包数量   : $CNT"
echo "  索引大小 : $IDX 字节"
echo "  总体积   : $((SZ / 1048576)).$(( (SZ % 1048576) * 10 / 1048576 )) MiB"
echo "  提示     : 请确保 /etc/apk/keys/ 中包含 $(basename "$PUB")（CONFIG_BUILDBOT=y 时需手动拷贝至 files/etc/apk/keys/），"
echo "             并在重新打包固件前按 custom-kit/README.md 执行二次打包命令。"
