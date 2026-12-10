# Shared settings for building out-of-tree modules against the OpenWrt 25.12.6 SDK.
TOP_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
SDK_DIR := $(TOP_DIR)/sdk
KDIR := $(wildcard $(SDK_DIR)/build_dir/target-*/linux-ipq40xx_generic/linux-6.12.*)
TOOLCHAIN_DIR := $(wildcard $(SDK_DIR)/staging_dir/toolchain-*)
export STAGING_DIR := $(SDK_DIR)/staging_dir
KMAKE := $(MAKE) -C $(KDIR) ARCH=arm CROSS_COMPILE=$(TOOLCHAIN_DIR)/bin/arm-openwrt-linux-muslgnueabi-

all:
	$(KMAKE) M=$(CURDIR) modules

clean:
	$(KMAKE) M=$(CURDIR) clean
