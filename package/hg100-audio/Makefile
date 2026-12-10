# NCP-HG100 speaker support as an add-on package for the stock OpenWrt kernel
# (prototype, option B). The modules come from ../../drivers/hg100-audio.
#
# Build in the SDK:
#   ln -s ../../package/hg100-audio sdk/package/hg100-audio
#   make -C sdk package/hg100-audio/compile

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=hg100-audio
PKG_RELEASE:=3
PKG_LICENSE:=GPL-2.0-only

DRIVER_DIR:=$(TOPDIR)/../drivers/hg100-audio

include $(INCLUDE_DIR)/package.mk

define KernelPackage/hg100-audio
  SUBMENU:=Sound Support
  TITLE:=NCP-HG100 speaker (IPQ4019 I2S0, RT5628, ALC1304)
  DEPENDS:=@TARGET_ipq40xx +kmod-sound-soc-core +alsa-utils +i2c-tools
  FILES:= \
	$(PKG_BUILD_DIR)/hg100-board.ko \
	$(PKG_BUILD_DIR)/hg100-adcc.ko \
	$(PKG_BUILD_DIR)/hg100-rt5628.ko \
	$(PKG_BUILD_DIR)/hg100-i2s.ko \
	$(PKG_BUILD_DIR)/hg100-card.ko
endef

define KernelPackage/hg100-audio/description
  Speaker playback for the Sony NCP-HG100 without device tree changes.
  /etc/init.d/hg100-audio loads the modules at the end of boot and skips
  loading if the previous attempt did not finish (crash guard), and enables
  the touch buttons; the volume buttons change the speaker volume and the
  mic button mutes and unmutes the speaker.
endef

define KernelPackage/hg100-audio/conffiles
/etc/asound.conf
/etc/rc.button/volume_up
/etc/rc.button/volume_down
/etc/rc.button/BTN_1
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) $(DRIVER_DIR)/*.c $(DRIVER_DIR)/Makefile $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

define KernelPackage/hg100-audio/install
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/hg100-audio.init $(1)/etc/init.d/hg100-audio
	$(INSTALL_DATA) ./files/asound.conf $(1)/etc/asound.conf
	$(INSTALL_DIR) $(1)/etc/rc.button
	$(INSTALL_BIN) ./files/hg100-volume.button $(1)/etc/rc.button/volume_up
	$(INSTALL_BIN) ./files/hg100-volume.button $(1)/etc/rc.button/volume_down
	$(INSTALL_BIN) ./files/hg100-mute.button $(1)/etc/rc.button/BTN_1
endef

$(eval $(call KernelPackage,hg100-audio))
