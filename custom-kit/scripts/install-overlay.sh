#!/bin/sh
#
# 将 custom-kit/overlay/etc/ 安装到 <openwrt>/files/etc/，并可选将推荐配置片段合并进 .config。
#
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
KIT_DIR=$(cd "$SCRIPT_DIR/.." && pwd)
TOPDIR=$(cd "$KIT_DIR/.." && pwd)
MERGE_CONFIG=0

usage() {
	cat <<EOF
用法: $0 [选项]
  --openwrt <目录>    OpenWrt 源码根目录（默认: $TOPDIR）
  --merge-config      同时将 configs/btf-daed.diffconfig 与 configs/apk-repos-and-dns.diffconfig 追加到 .config 并执行 make defconfig
  -h, --help          显示帮助信息
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
	--openwrt) TOPDIR=$(cd "$2" && pwd); shift 2 ;;
	--merge-config) MERGE_CONFIG=1; shift ;;
	-h|--help) usage; exit 0 ;;
	*) echo "未知参数: $1" >&2; usage >&2; exit 1 ;;
	esac
done

mkdir -p "$TOPDIR/files/etc/apk/keys" "$TOPDIR/files/etc/uci-defaults"

install -m 0644 "$KIT_DIR/overlay/etc/apk/keys/immortalwrt-snapshots.pem" \
	"$TOPDIR/files/etc/apk/keys/immortalwrt-snapshots.pem"
install -m 0755 "$KIT_DIR/overlay/etc/uci-defaults/97-custom-apk-defaults" \
	"$TOPDIR/files/etc/uci-defaults/97-custom-apk-defaults"

echo "已安装覆盖文件至:"
echo "  - $TOPDIR/files/etc/apk/keys/immortalwrt-snapshots.pem (0644)"
echo "  - $TOPDIR/files/etc/uci-defaults/97-custom-apk-defaults (0755)"

if [ "$MERGE_CONFIG" = "1" ]; then
	CFG="$TOPDIR/.config"
	[ -f "$CFG" ] || touch "$CFG"
	{
		echo ""
		echo "# === custom-kit/configs/btf-daed.diffconfig ==="
		cat "$KIT_DIR/configs/btf-daed.diffconfig"
		echo ""
		echo "# === custom-kit/configs/apk-repos-and-dns.diffconfig ==="
		cat "$KIT_DIR/configs/apk-repos-and-dns.diffconfig"
	} >> "$CFG"
	echo "已将 BTF/DAED 与 APK 软件源配置片段合并到 $CFG，正在执行 make defconfig..."
	make -C "$TOPDIR" defconfig
fi
