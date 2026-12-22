include $(TOPDIR)/rules.mk

PKG_NAME:=rtl9617c-fxs-h248
PKG_VERSION:=1.0.0
PKG_RELEASE:=4
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/rtl9617c-fxs-h248
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Lightweight pure-C H.248/MEGACO voice gateway daemon for Realtek Taurus FXS
  DEPENDS:=@(TARGET_taurus||TARGET_rtl9617c) +kmod-rtl9617c-fxs
endef

define Package/rtl9617c-fxs-h248/description
  Lightweight pure-C11 H.248.1 / MEGACO (RFC 3525) Media Gateway daemon
  (fxs-h248d) for Realtek Taurus (RTL9617C/9615C/9607DM) native FXS/POTS ports (/dev/fxs0).
  Zero Python3 or heavy runtime dependencies; connects an analog handset on
  the RJ11 jack directly to carrier IMS/SBC voice gateways with in-process
  Goertzel DTMF detection, ITU-T G.711 PCMA/PCMU RTP bridging, primary/backup
  MGC failover, dynamic voice interface IP tracking, and strict MGC/RTP
  source validation. Disabled in UCI by default until configured.
endef

define Package/rtl9617c-fxs-h248/conffiles
/etc/config/rtl9617c_h248
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/src
	$(CP) ./src/. $(PKG_BUILD_DIR)/src/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) \
		-std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -pthread \
		$(PKG_BUILD_DIR)/src/fxs-h248d.c \
		$(PKG_BUILD_DIR)/src/fxs_media.c \
		$(PKG_BUILD_DIR)/src/megaco.c \
		$(PKG_BUILD_DIR)/src/dtmf.c \
		$(PKG_BUILD_DIR)/src/g711.c \
		-lm -o $(PKG_BUILD_DIR)/fxs-h248d
endef

define Package/rtl9617c-fxs-h248/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/fxs-h248d $(1)/usr/bin/fxs-h248d

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/rtl9617c_h248 $(1)/etc/config/rtl9617c_h248

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/rtl9617c-fxs-h248 $(1)/etc/init.d/rtl9617c-fxs-h248

	$(INSTALL_DIR) $(1)/etc/hotplug.d/iface
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/90-rtl9617c-fxs-h248 $(1)/etc/hotplug.d/iface/90-rtl9617c-fxs-h248

	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) ./files/lib/upgrade/keep.d/rtl9617c-fxs-h248 $(1)/lib/upgrade/keep.d/rtl9617c-fxs-h248
endef

$(eval $(call BuildPackage,rtl9617c-fxs-h248))
