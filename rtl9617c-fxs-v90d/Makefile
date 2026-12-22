include $(TOPDIR)/rules.mk

PKG_NAME:=rtl9617c-fxs-v90d
PKG_VERSION:=1.0.0
PKG_RELEASE:=3
PKG_LICENSE:=GPL-2.0-only

LIBV90_VER:=0.8.2
LIBV90_FILE:=libv90modem-$(LIBV90_VER).tar.gz
LIBV90_HASH:=2d1d10c0ab9fabdf04e772d21931643c8d3afa23f96030137e36119c2920955e

include $(INCLUDE_DIR)/package.mk

define Download/libv90modem
  URL:=https://codeload.github.com/georgica/libv90modem/tar.gz/v$(LIBV90_VER)?
  FILE:=$(LIBV90_FILE)
  HASH:=$(LIBV90_HASH)
endef
$(eval $(call Download,libv90modem))

define Package/rtl9617c-fxs-v90d
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Optional 56k V.92/V.90/V.34 retro dial-up PPP server for Realtek Taurus FXS
  DEPENDS:=@(TARGET_taurus||TARGET_rtl9617c) +kmod-rtl9617c-fxs +kmod-ppp +ppp
endef

define Package/rtl9617c-fxs-v90d/description
  Optional retro 56k dial-up answering server (fxs-v90d) powered by libv90modem
  for Realtek Taurus (RTL9617C/9615C/9607DM) native FXS ports (/dev/fxs0). Allows retro 56k/V.92/V.90/V.34
  modems (Conexant CX93010, USR, Dreamcast, Win98/XP) plugged into the RJ11
  telephone jack to dial directly into the LAN via pppd + proxyarp, with a
  built-in low-latency Web Audio / WAV live dial-tone monitor (:8056).
  Disabled in UCI by default so the RJ11 port stays free for VoIP/telephony
  until explicitly enabled.
endef

define Package/rtl9617c-fxs-v90d/conffiles
/etc/config/rtl9617c_fxs_v90d
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/src $(PKG_BUILD_DIR)/libv90modem
	$(CP) ./src/. $(PKG_BUILD_DIR)/src/
	$(TAR) -xzf $(DL_DIR)/$(LIBV90_FILE) --strip-components=1 -C $(PKG_BUILD_DIR)/libv90modem
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR)/libv90modem \
		CC="$(TARGET_CC)" \
		AR="$(TARGET_AR)" \
		LD="$(TARGET_CROSS)ld" \
		OBJCOPY="$(TARGET_CROSS)objcopy" \
		NM="$(TARGET_CROSS)nm" \
		READELF="$(TARGET_CROSS)readelf" \
		CFLAGS="-std=c99 -O2 -Wall -Wextra" \
		BUILD=build/target \
		build/target/libv90modem.a
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) \
		-std=gnu99 -O2 -Wall -Wextra -pthread \
		-I$(PKG_BUILD_DIR)/libv90modem/include \
		$(PKG_BUILD_DIR)/src/fxs-v90d.c \
		$(PKG_BUILD_DIR)/src/mon_http.c \
		$(PKG_BUILD_DIR)/libv90modem/build/target/libv90modem.a \
		-lm -o $(PKG_BUILD_DIR)/fxs-v90d
endef

define Package/rtl9617c-fxs-v90d/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/fxs-v90d $(1)/usr/bin/fxs-v90d

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/rtl9617c_fxs_v90d $(1)/etc/config/rtl9617c_fxs_v90d

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/rtl9617c-fxs-v90d $(1)/etc/init.d/rtl9617c-fxs-v90d

	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) ./files/lib/upgrade/keep.d/rtl9617c-fxs-v90d $(1)/lib/upgrade/keep.d/rtl9617c-fxs-v90d
endef

$(eval $(call BuildPackage,rtl9617c-fxs-v90d))
