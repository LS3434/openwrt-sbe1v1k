DEVICE_VARS += BOOT_SCRIPT

define Build/gl-ipq-factory-nand
	$(CP) $(BOOT_SCRIPT) $(KDIR_TMP)/
	$(TOPDIR)/scripts/mkits-qsdk-ipq-image.sh \
		$@.its \
		$(KDIR_TMP)/$(notdir $(BOOT_SCRIPT)) \
		ubi \
		$@
	PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) mkimage -f $@.its $@.new
	@mv $@.new $@
	$(RM) $@.its $(KDIR_TMP)/$(notdir $(BOOT_SCRIPT))
endef

define Build/gl-ipq-factory-emmc
	$(TOPDIR)/scripts/mkits-qsdk-ipq-image.sh \
		$@.its $(CURDIR)/$(BOOT_SCRIPT) hlos $(IMAGE_KERNEL) rootfs $@
	PATH=$(LINUX_DIR)/scripts/dtc:$(PATH) mkimage -f $@.its $@.new
	@mv $@.new $@
	$(RM) $@.its
endef

define Build/fit-inline-rootfs
	rm -f $@.dtb $@.kernel
	cp $@ $@.kernel
	cp $(word 2,$(1)) $@.dtb
	cp $@.kernel $@
	$(call Build/fit-its,$(word 1,$(1)) $@.dtb with-rootfs)
	$(call Build/fit-image,$(word 1,$(1)) $@.dtb with-rootfs)
	kernel_size="$$(stat -c%s $@.kernel)"; \
	rootfs_offset="$$(grep -oba hsqs $@ | \
		awk -F: -v limit="$$kernel_size" '$$1 >= limit {print $$1; exit}')"; \
	[ -n "$$rootfs_offset" ] || { echo "Failed to locate SquashFS in $@"; exit 1; }; \
	pad="$$(( (4096 - ($$rootfs_offset % 4096)) % 4096 ))"; \
	cp $(word 2,$(1)) $@.dtb; \
	dd if=/dev/zero bs=1 count="$$pad" >> $@.dtb 2>/dev/null; \
	cp $@.kernel $@; \
	$(call Build/fit-its,$(word 1,$(1)) $@.dtb with-rootfs)
	$(call Build/fit-image,$(word 1,$(1)) $@.dtb with-rootfs)
	kernel_size="$$(stat -c%s $@.kernel)"; \
	rootfs_offset="$$(grep -oba hsqs $@ | \
		awk -F: -v limit="$$kernel_size" '$$1 >= limit {print $$1; exit}')"; \
	[ "$$(( $$rootfs_offset % 4096 ))" -eq 0 ] || { echo "SquashFS is misaligned in $@"; exit 1; }; \
	rm -f $@.dtb $@.kernel
endef

# FIT for a 32-bit QSDK U-Boot that boots an arm64 kernel. U-Boot 2016's
# fit_image_check_arch() wants an exact match with its own IH_ARCH (arm) and
# rejects "arm64" with "Unsupported Architecture", but boot_jump_linux() still
# spots the aarch64 Image header and switches to AArch64 through
# jump_kernel64(). So build the normal ITS and relabel every image "arm".
define Build/fit-arm32-uboot
	$(call Build/fit-its,$(1))
	$(SED) 's/arch = "arm64";/arch = "arm";/' $@.its
	$(call Build/fit-image,$(1))
endef

define Device/cudy_wr11000
	$(call Device/FitImage)
	$(call Device/UbiFit)
	DEVICE_VENDOR := Cudy
	DEVICE_MODEL := WR11000
	SOC := ipq5332
	SUPPORTED_DEVICES += cudy,wr11000
	# Stock U-Boot (machid 0x8060000, AP-MI01.6) asks for this config by
	# name: "Using 'config@mi01.6' configuration" in the stock boot log.
	DEVICE_DTS_CONFIG := config@mi01.6
	# U-Boot reads the FIT from UBI to CONFIG_SYS_LOAD_ADDR = 0x41000000;
	# decompressing the kernel to the target default (also 0x41000000)
	# would overwrite the FIT mid-boot ("new format image overwritten").
	KERNEL_LOADADDR := 0x42000000
	KERNEL = kernel-bin | libdeflate-gzip | \
		fit-arm32-uboot gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb
	KERNEL_INITRAMFS = kernel-bin | libdeflate-gzip | \
		fit-arm32-uboot gzip $$(KDIR)/image-$$(DEVICE_DTS).dtb
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	# One rootfs slot: 0x1040000-0x4460000 on the SPI-NAND.
	IMAGE_SIZE := 53376k
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 ipq-wifi-cudy_wr11000 kmod-qrtr-smd
endef
TARGET_DEVICES += cudy_wr11000

# The same router with the WAN on the second link between switch and SoC. Both
# images can be installed over each other with sysupgrade.
define Device/cudy_wr11000-wan-link
	$(call Device/cudy_wr11000)
	DEVICE_VARIANT := (separate WAN link, experimental)
	DEVICE_DTS := ipq5332-wr11000-wan-link
endef
TARGET_DEVICES += cudy_wr11000-wan-link

define Device/ubnt_u7-pro-xgs
	DEVICE_VENDOR := Ubiquiti
	DEVICE_MODEL := UniFi U7 Pro XGS
	# Stock U-Boot probes config-a6a4 on this board.
	DEVICE_DTS_CONFIG := config-a6a4
	SOC := ipq5332
	SUPPORTED_DEVICES += ubnt,u7-pro-xgs
	DEVICE_PACKAGES := e2fsprogs f2fsck fitblk mkf2fs \
		kmod-ath12k ath12k-firmware-qcn9274 \
		ipq-wifi-ubnt_u7-pro-xgs kmod-leds-pwm \
		kmod-phy-realtek rtl826x-firmware
	KERNEL := kernel-bin | lzma
	KERNEL_INITRAMFS := kernel-bin | lzma | \
		fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 64k
	KERNEL_INITRAMFS_SUFFIX := .itb
	IMAGE_SIZE := 32m
	IMAGES := sysupgrade.itb
	IMAGE/sysupgrade.itb := append-kernel | \
		fit-inline-rootfs lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | \
		check-size | append-metadata
endef
TARGET_DEVICES += ubnt_u7-pro-xgs

define Device/glinet_gl-be6500
	$(call Device/FitImage)
	$(call Device/UbiFit)
	DEVICE_VENDOR := GL.iNet
	DEVICE_MODEL := GL-BE6500
	DEVICE_DTS_CONFIG := config@mi01.2
	SOC := ipq5332
	SUPPORTED_DEVICES += gl.inet,gl-be6500 gl-be6500 qcom,ipq5332-ap-mi01.2
	BLOCKSIZE := 256k
	PAGESIZE := 4096
	KERNEL_INSTALL := 1
	KERNEL_SIZE := 6096k
	IMAGE_SIZE := 25344k
	BOOT_SCRIPT := glinet_gl-be6500.bootscript
	IMAGES += factory.bin
	IMAGE/factory.bin := append-ubi | gl-ipq-factory-nand | append-metadata
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 ipq-wifi-glinet_gl-be6500 \
		kmod-hwmon-pwmfan kmod-qrtr-smd kmod-rtl837x-dsa \
		kmod-usb-storage kmod-usb-storage-uas blockd usbutils dumpimage
endef
TARGET_DEVICES += glinet_gl-be6500

define Device/glinet_gl-be9300
	$(call Device/FitImage)
	$(call Device/EmmcImage)
	DEVICE_VENDOR := GL.iNet
	DEVICE_MODEL := GL-BE9300
	DEVICE_ALT0_VENDOR := GL.iNet
	DEVICE_ALT0_MODEL := Flint 3
	# Stock bootipq falls back to config-1 for AP-MI01.6.
	DEVICE_DTS_CONFIG := config-1
	SOC := ipq5332
	SUPPORTED_DEVICES += gl.inet,gl-be9300 gl-be9300
	# The factory 0:HLOS eMMC partition is 7 MiB.
	KERNEL_SIZE := 7168k
	KERNEL_INSTALL := 1
	BOOT_SCRIPT := glinet_gl-be9300.bootscript
	IMAGE/factory.bin := append-rootfs | pad-rootfs | pad-to 64k | \
		gl-ipq-factory-emmc | append-gl-metadata
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 ipq-wifi-glinet_gl-be9300 \
		kmod-hwmon-pwmfan kmod-qrtr-smd kmod-rtl837x-dsa \
		kmod-phy-realtek f2fsck mkf2fs dumpimage \
		kmod-usb-storage kmod-usb-storage-uas blockd usbutils
endef
TARGET_DEVICES += glinet_gl-be9300

# UBI for one slot of routers with two of them, in the layout their stock U-Boot
# expects: 0 = kernel (FIT), 1 = ubi_rootfs (squashfs), 2 = rootfs_data.
define Build/two-slot-ubi
	rm -f $@.ubicfg $@.ubi
	rootsize="$$(( ( $$(stat -c%s $(IMAGE_ROOTFS)) + 1023 ) / 1024 * 1024 ))"; \
	printf '%s\n' \
		'[kernel]' 'mode=ubi' 'vol_id=0' 'vol_type=dynamic' 'vol_name=kernel' \
		'image=$(IMAGE_KERNEL)' \
		'[ubi_rootfs]' 'mode=ubi' 'vol_id=1' 'vol_type=dynamic' 'vol_name=ubi_rootfs' \
		'image=$(IMAGE_ROOTFS)' "vol_size=$$rootsize" \
		'[rootfs_data]' 'mode=ubi' 'vol_id=2' 'vol_type=dynamic' 'vol_name=rootfs_data' \
		'vol_size=1MiB' 'vol_flags=autoresize' > $@.ubicfg
	cat $@.ubicfg
	ubinize $(if $(SOURCE_DATE_EPOCH),-Q $(SOURCE_DATE_EPOCH)) -o $@.ubi \
		-p $(BLOCKSIZE:%k=%KiB) -m $(PAGESIZE) -s $(SUBPAGESIZE) \
		-O $(VID_HDR_OFFSET) $@.ubicfg
	cat $@.ubi >> $@
	rm -f $@.ubicfg $@.ubi
endef

define Device/mercusys_mr47be-v2
	$(call Device/FitImageLzma)
	DEVICE_VENDOR := Mercusys
	DEVICE_MODEL := MR47BE
	DEVICE_VARIANT := v2
	DEVICE_DTS := ipq5332-mercusys-mr47be-v2
	DEVICE_DTS_CONFIG := config@mi01.6
	SOC := ipq5332
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 kmod-qrtr-smd
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	SUBPAGESIZE := 2048
	VID_HDR_OFFSET := 2048
	# One slot (rootfs or rootfs_1) is 0x34c0000. The rest is for bad blocks.
	IMAGE_SIZE := 52544k
	IMAGES := factory.ubi sysupgrade.bin
	IMAGE/factory.ubi := two-slot-ubi | check-size
	IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += mercusys_mr47be-v2

# The same router with the WAN on the second link between switch and SoC, see
# cudy_wr11000-wan-link.
define Device/mercusys_mr47be-v2-wan-link
	$(call Device/mercusys_mr47be-v2)
	DEVICE_VARIANT := v2 (separate WAN link, experimental)
	DEVICE_DTS := ipq5332-mercusys-mr47be-v2-wan-link
	SUPPORTED_DEVICES += mercusys,mr47be-v2
endef
TARGET_DEVICES += mercusys_mr47be-v2-wan-link

define Device/xiaomi_be6500
	$(call Device/FitImageLzma)
	DEVICE_VENDOR := Xiaomi
	DEVICE_MODEL := BE6500
	DEVICE_DTS := ipq5312-xiaomi-be6500
	SOC := ipq5312
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5332 \
		ath12k-firmware-qcn9274 ipq-wifi-xiaomi_be6500 kmod-qrtr-smd
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	SUBPAGESIZE := 2048
	VID_HDR_OFFSET := 2048
	# rootfs_1 (mtd20), 0x2a00000
	IMAGE_SIZE := 43008k
	IMAGES := factory.ubi sysupgrade.bin
	IMAGE/factory.ubi := two-slot-ubi | check-size
	IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += xiaomi_be6500

# The same router with the WAN on the second link between switch and SoC, see
# cudy_wr11000-wan-link.
define Device/xiaomi_be6500-wan-link
	$(call Device/xiaomi_be6500)
	DEVICE_VARIANT := (separate WAN link, experimental)
	DEVICE_DTS := ipq5312-xiaomi-be6500-wan-link
	SUPPORTED_DEVICES += xiaomi,be6500
endef
TARGET_DEVICES += xiaomi_be6500-wan-link
