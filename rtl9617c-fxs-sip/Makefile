include $(TOPDIR)/rules.mk

PKG_NAME:=rtl9617c-fxs-sip
PKG_VERSION:=1.0.0
PKG_RELEASE:=5
# Resolve the feed symlink even when only the SIP package is selected.
VOICE_SRC:=$(realpath $(CURDIR))/../rtl9617c-fxs-h248/src
PKG_FILE_DEPENDS:=$(VOICE_SRC)/fxs_media.c $(VOICE_SRC)/fxs_media.h \
	$(VOICE_SRC)/dtmf.c $(VOICE_SRC)/dtmf.h $(VOICE_SRC)/g711.c $(VOICE_SRC)/g711.h
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/rtl9617c-fxs-sip
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Lightweight SIP/UDP phone for Realtek Taurus FXS
  DEPENDS:=@(TARGET_taurus||TARGET_rtl9617c) +kmod-rtl9617c-fxs
endef

define Package/rtl9617c-fxs-sip/description
  Single-line SIP user agent for /dev/fxs0 with Digest MD5, an optional
  outbound proxy, DTMF dialling and G.711 RTP. Shares the H.248 media
  engine at build time. Disabled until configured.
endef

define Package/rtl9617c-fxs-sip/conffiles
/etc/config/rtl9617c_sip
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/src
	$(CP) ./src/. $(PKG_BUILD_DIR)/src/
	$(CP) $(PKG_FILE_DEPENDS) $(PKG_BUILD_DIR)/src/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) \
		-std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -pthread \
		$(PKG_BUILD_DIR)/src/fxs-sipd.c \
		$(PKG_BUILD_DIR)/src/ua.c \
		$(PKG_BUILD_DIR)/src/fxs_media.c \
		$(PKG_BUILD_DIR)/src/sip.c \
		$(PKG_BUILD_DIR)/src/dtmf.c \
		$(PKG_BUILD_DIR)/src/g711.c \
		-lm -o $(PKG_BUILD_DIR)/fxs-sipd
endef

define Package/rtl9617c-fxs-sip/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/fxs-sipd $(1)/usr/bin/fxs-sipd

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/rtl9617c_sip $(1)/etc/config/rtl9617c_sip

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/rtl9617c-fxs-sip $(1)/etc/init.d/rtl9617c-fxs-sip

	$(INSTALL_DIR) $(1)/etc/hotplug.d/iface
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/90-rtl9617c-fxs-sip $(1)/etc/hotplug.d/iface/90-rtl9617c-fxs-sip

	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) ./files/lib/upgrade/keep.d/rtl9617c-fxs-sip $(1)/lib/upgrade/keep.d/rtl9617c-fxs-sip
endef

$(eval $(call BuildPackage,rtl9617c-fxs-sip))
