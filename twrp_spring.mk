#
# SPDX-License-Identifier: Apache-2.0
#

DEVICE_PATH := device/xiaomi/spring

$(call inherit-product, $(DEVICE_PATH)/device.mk)

PRODUCT_RELEASE_NAME := spring
PRODUCT_DEVICE := spring
PRODUCT_NAME := twrp_spring
PRODUCT_BRAND := Redmi
PRODUCT_MODEL := 25057RN09G
PRODUCT_MANUFACTURER := Xiaomi

TARGET_OTA_ASSERT_DEVICE := spring
