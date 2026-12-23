# SPDX-License-Identifier: Apache-2.0

include $(TOPDIR)/rules.mk

LUCI_NAME:=luci-app-an7581-hw
LUCI_TITLE:=LuCI AN7581 Hardware Status
LUCI_DESCRIPTION:=Real-time hardware monitor for Airoha AN7581/EN7581 (quad-core A53, 8-core 800MHz 98K NPU, Dual-PPE + QDMA 16K SRAM, WED1 Wi-Fi TX offload, EN8811H 2.5G, thermal sensors, and EN7572 BOSA optical diagnostics).
LUCI_DEPENDS:=+luci-base +rpcd-mod-ucode +ucode-mod-fs
LUCI_PKGARCH:=all
LUCI_URL:=https://github.com/czghzh/luci-app-an7581-hw

PKG_VERSION:=1.0.1
PKG_RELEASE:=1
PKG_LICENSE:=Apache-2.0
PKG_MAINTAINER:=czghzh <czghzh@users.noreply.github.com>

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
