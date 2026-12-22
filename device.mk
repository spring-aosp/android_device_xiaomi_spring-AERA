#
# SPDX-License-Identifier: Apache-2.0
#

DEVICE_PATH := device/xiaomi/spring

$(call inherit-product, $(SRC_TARGET_DIR)/product/base.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/compression_with_xor.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)
$(call inherit-product, vendor/twrp/config/common.mk)
$(call inherit-product, $(DEVICE_PATH)/aera_spring.mk)

PRODUCT_SHIPPING_API_LEVEL := 35
BOARD_SHIPPING_API_LEVEL := 34

PRODUCT_USE_DYNAMIC_PARTITIONS := true

PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.egl=adreno

# touch and panel firmware is requested from /odm/firmware
BOARD_ROOT_EXTRA_SYMLINKS += /vendor/firmware:/vendor/odm/firmware

# Audio: PAL client bridge for AERA's browser audio, and the opener that
# makes the stock primary audio HAL register AGM/PAL
PRODUCT_PACKAGES += \
    aera-audio-bridge \
    aera-audio-primary-opener

# Mobile data: the provider AERA's aera-cellular service starts. The modem
# helpers and drivers come from the installed system (aera-cell-prep.sh)
PRODUCT_PACKAGES += \
    aera-cellular-provider
