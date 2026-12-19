ZX279132_USB_PACKAGES := \
	block-mount blkid usbutils \
	kmod-usb3 kmod-usb-ledtrig-usbport \
	kmod-usb-storage kmod-usb-storage-uas kmod-usb-storage-extras \
	kmod-fs-ext4 kmod-fs-vfat kmod-fs-exfat kmod-fs-ntfs3 ntfs-3g \
	kmod-nls-cp437 kmod-nls-iso8859-1 kmod-nls-utf8 kmod-nls-cp936

define Device/zte_g7615-cmcc
  $(call Device/FitImage)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615 (CMCC)
  SOC := zx279132
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  KERNEL_IN_UBI := 1
  IMAGES := sysupgrade.bin factory-ubi.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
  IMAGE/factory-ubi.bin := append-ubi
  DEVICE_PACKAGES += kmod-gpio-button-hotplug $(ZX279132_USB_PACKAGES) \
	i2c-tools mtd pciutils kmod-mt7915e kmod-mt7916-firmware \
	wpad-basic-mbedtls iw iwinfo libiwinfo iperf3 \
	kmod-nft-bridge kmod-nft-offload \
	kmod-zx279132-xpon airoha-ponctl airoha-pond \
	luci luci-ssl default-settings-chn luci-i18n-base-zh-cn luci-i18n-firewall-zh-cn \
	luci-app-pon luci-i18n-pon-zh-cn \
	luci-app-zx279132-hw luci-i18n-zx279132-hw-zh-cn \
	luci-app-iptv luci-i18n-iptv-zh-cn \
	omcproxy luci-app-omcproxy luci-i18n-omcproxy-zh-cn \
	udpxy luci-app-udpxy luci-i18n-udpxy-zh-cn igmpproxy
endef
TARGET_DEVICES += zte_g7615-cmcc

define Device/zte_g7615-ct
  $(call Device/FitImage)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615 (CT)
  SOC := zx279132
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  KERNEL_IN_UBI := 1
  IMAGES := sysupgrade.bin factory-ubi.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
  IMAGE/factory-ubi.bin := append-ubi
  DEVICE_PACKAGES += kmod-gpio-button-hotplug $(ZX279132_USB_PACKAGES) \
	i2c-tools mtd pciutils kmod-mt7915e kmod-mt7916-firmware \
	wpad-basic-mbedtls iw iwinfo libiwinfo iperf3 \
	kmod-nft-bridge kmod-nft-offload \
	kmod-zx279132-xpon airoha-ponctl airoha-pond \
	luci luci-ssl default-settings-chn luci-i18n-base-zh-cn luci-i18n-firewall-zh-cn \
	luci-app-pon luci-i18n-pon-zh-cn \
	luci-app-zx279132-hw luci-i18n-zx279132-hw-zh-cn \
	luci-app-iptv luci-i18n-iptv-zh-cn \
	omcproxy luci-app-omcproxy luci-i18n-omcproxy-zh-cn \
	udpxy luci-app-udpxy luci-i18n-udpxy-zh-cn igmpproxy
endef
TARGET_DEVICES += zte_g7615-ct

define Device/zte_hx5-fm1pro
  $(call Device/FitImage)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := HX5-FM1Pro
  SOC := zx279132
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  KERNEL_IN_UBI := 1
  IMAGES := sysupgrade.bin factory-ubi.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
  IMAGE/factory-ubi.bin := append-ubi
  DEVICE_PACKAGES += kmod-gpio-button-hotplug $(ZX279132_USB_PACKAGES) \
	i2c-tools mtd pciutils kmod-mt7915e kmod-mt7916-firmware \
	wpad-basic-mbedtls iw iwinfo libiwinfo iperf3 \
	kmod-nft-bridge kmod-nft-offload \
	kmod-zx279132-xpon airoha-ponctl airoha-pond \
	luci luci-ssl default-settings-chn luci-i18n-base-zh-cn luci-i18n-firewall-zh-cn \
	luci-app-pon luci-i18n-pon-zh-cn \
	luci-app-zx279132-hw luci-i18n-zx279132-hw-zh-cn \
	luci-app-iptv luci-i18n-iptv-zh-cn \
	omcproxy luci-app-omcproxy luci-i18n-omcproxy-zh-cn \
	udpxy luci-app-udpxy luci-i18n-udpxy-zh-cn igmpproxy
endef
TARGET_DEVICES += zte_hx5-fm1pro
