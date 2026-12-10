# NCP-HG100 outer LED ring control (MCU at I2C 1-0015), script only.
#
# Build in the SDK:
#   ln -s ../../package/hg100-ring sdk/package/hg100-ring
#   make -C sdk package/hg100-ring/compile

include $(TOPDIR)/rules.mk

PKG_NAME:=hg100-ring
PKG_RELEASE:=5
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/hg100-ring
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=NCP-HG100 outer LED ring control
  DEPENDS:=@TARGET_ipq40xx +i2c-tools +ucode
  PKGARCH:=all
endef

define Package/hg100-ring/description
  Command line tool for the outer LED ring of the Sony NCP-HG100
  (colour, brightness, blink and the MCU's animated patterns), and an
  init script that applies the boot state from /etc/config/hg100-ring.
endef

define Package/hg100-ring/conffiles
/etc/config/hg100-ring
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

define Package/hg100-ring/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config $(1)/usr/share/hg100-ring
	$(INSTALL_BIN) ./files/hg100-ring $(1)/usr/sbin/hg100-ring
	$(INSTALL_BIN) ./files/hg100-ring.init $(1)/etc/init.d/hg100-ring
	$(INSTALL_CONF) ./files/hg100-ring.config $(1)/etc/config/hg100-ring
	$(INSTALL_DATA) ./files/rainbow.uc $(1)/usr/share/hg100-ring/rainbow.uc
	$(INSTALL_DATA) ./files/fade.uc $(1)/usr/share/hg100-ring/fade.uc
endef

$(eval $(call BuildPackage,hg100-ring))
