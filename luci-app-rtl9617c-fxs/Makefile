include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI management interface for Realtek Taurus (RTL9617C/9615C/9607DM) FXS telephony & optional 56k dial-up
LUCI_DEPENDS:=@(TARGET_taurus||TARGET_rtl9617c) +luci-base +kmod-rtl9617c-fxs +rtl9617c-fxs-tools +ucode +ucode-mod-fs +ucode-mod-uci +ucode-mod-ubus +rpcd +rpcd-mod-ucode
LUCI_PKGARCH:=all
PKG_VERSION:=1.0.0
PKG_RELEASE:=8
PKG_LICENSE:=GPL-2.0-only
# CSSTidy 1.3 breaks CSS custom properties and responsive grid rules.
CONFIG_LUCI_CSSTIDY:=

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
