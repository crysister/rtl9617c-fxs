include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=rtl9617c-fxs
PKG_VERSION:=1.2.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/rtl9617c-fxs
  SUBMENU:=Sound Support
  TITLE:=Realtek RTL9617C native ARM64 FXS/POTS & ALSA driver (Le9641/Le9643/PEF31001)
  DEPENDS:=@TARGET_rtl9617c +kmod-sound-core
  FILES:=$(PKG_BUILD_DIR)/kmod/rtl9617c-fxs.ko
  AUTOLOAD:=$(call AutoLoad,65,rtl9617c-fxs)
  KCONFIG:=
endef

define KernelPackage/rtl9617c-fxs/description
  Native ARM64 Cortina SSP0 + DMA_SSP + PER_SPI driver for Microsemi miSLIC
  ZSI codecs (Le9641PQC / Le9643ZZ on PT1500-H10) and MaxLinear/Infineon
  DuSLIC-XS SPI+PCM codecs (PEF31001 on Tianyi TYFZA1). Keeps MIPS PE0/PE1
  100% free for network offload/WFO. Exposes /dev/fxs0 (8 kHz S16_LE PCM +
  ioctl), ALSA sound card (hw:0,0), /sys/class/fxs/fxs0/ sysfs controls,
  and LED trigger "fxs0". Gracefully detects non-FXS hardware (e.g.
  PT1500-H01) and exits with -ENODEV.
endef

define Package/rtl9617c-fxs-tools
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=CLI utilities and ubus backend for RTL9617C native FXS (/dev/fxs0)
  DEPENDS:=@TARGET_rtl9617c +kmod-rtl9617c-fxs
endef

define Package/rtl9617c-fxs-tools/description
  Includes fxs-bridge (live hook/dBm0/DTMF monitor, bit-exact ZSI hardware
  loopback self-test, handset echo, and raw PCM TCP bridge) plus the rpcd
  ucode backend for FXS line status, diagnostics, and optional 56k dial-up
  service control.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/kmod $(PKG_BUILD_DIR)/tools
	$(CP) ./kmod/. $(PKG_BUILD_DIR)/kmod/
	$(CP) ./tools/. $(PKG_BUILD_DIR)/tools/
endef

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)/kmod" modules
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) \
		-O2 -Wall -Wextra \
		$(PKG_BUILD_DIR)/tools/fxs-bridge.c \
		-lm -o $(PKG_BUILD_DIR)/tools/fxs-bridge
endef

define Package/rtl9617c-fxs-tools/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/tools/fxs-bridge $(1)/usr/bin/fxs-bridge

	$(INSTALL_DIR) $(1)/usr/share/rpcd/ucode
	$(INSTALL_BIN) ./files/usr/share/rpcd/ucode/luci.rtl9617c-fxs $(1)/usr/share/rpcd/ucode/luci.rtl9617c-fxs

	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./files/usr/share/rpcd/acl.d/rtl9617c-fxs.json $(1)/usr/share/rpcd/acl.d/rtl9617c-fxs.json
endef

$(eval $(call KernelPackage,rtl9617c-fxs))
$(eval $(call BuildPackage,rtl9617c-fxs-tools))
