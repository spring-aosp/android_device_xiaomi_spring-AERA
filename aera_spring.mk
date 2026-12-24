#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Based on AERA-Recovery/android_device_xiaomi_peridot-AERA

AERA_MAINTAINER := atom7890

# screen settings (1080x2340)
AERA_UI_ADAPTIVE_RESOLUTION := true
AERA_SCREEN_H := 2340
AERA_STATUS_H := 115
AERA_HIDE_NOTCH := 1
AERA_CLOCK_POS := 1
AERA_STATUS_INDENT_LEFT := 56
AERA_STATUS_INDENT_RIGHT := 48
AERA_ALLOW_DISABLE_NAVBAR := 0
AERA_USE_GREEN_LED := 0

# other stuff
AERA_QUICK_BACKUP_LIST := /boot;/data;
AERA_ENABLE_LPTOOLS := 1
AERA_NO_TREBLE_COMPATIBILITY_CHECK := 1
AERA_DYNAMIC_FULL_SIZE := 9126805504
AERA_OPTIONS_LIST_NUM := 11

# A/B with recovery partition
AERA_AB_DEVICE_WITH_RECOVERY_PARTITION := 1

# data format stuff
AERA_UNBIND_SDCARD_F2FS := 1
AERA_WIPE_METADATA_AFTER_DATAFORMAT := 1

# avoid MTP issues after data format
AERA_BIND_MOUNT_SDCARD_ON_FORMAT := 1

# remove the userdata device-mapper node before formatting /data
AERA_USE_DMCTL := 1

# always format /data as f2fs
AERA_FORCE_DATA_FORMAT_F2FS := 1

# force the casefolding props
AERA_FORCE_CASEFOLDING := 1

# unmount the sdcards before rebooting
AERA_UNMOUNT_SDCARDS_BEFORE_REBOOT := 1

# after a ROM install, block flashing and formatting until AERA is rebooted
AERA_BLOCK_OPERATIONS_AFTER_ROM_FLASH := 1

# only ship the root provider modules for the 6.1 kernel
AERA_ROOT_MODULE_KERNELS := 6.1
