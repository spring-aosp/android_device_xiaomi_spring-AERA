#!/system/bin/sh
# Prepare the Wi-Fi stack on demand. init.recovery.wifi.rc runs this when AERA
# sets sys.aera.wlan.up=1 and continues once it sets sys.aera.wlan.stage to
# "prepared". Safe to run more than once.
exec >>/tmp/aera-wlan.log 2>&1
echo "== prep $(date +%T)"
setprop sys.aera.wlan.stage idle
S=$(getprop ro.boot.slot_suffix)

mnt() { # device dir
    mkdir -p "$2"
    grep -q " $2 " /proc/mounts || mount -t ext4 -o ro "$1" "$2" || echo "mount $1 failed"
}
# the installed system provides the vendor tools and the Wi-Fi modules
mnt /dev/block/mapper/vendor$S /mnt/rv
mnt /dev/block/mapper/vendor_dlkm$S /mnt/rd
mnt /dev/block/mapper/system_dlkm$S /mnt/sd

# modem firmware: the modem and the Wi-Fi board data are read from here.
# pd-mapper and the other helpers drop to non-root users, so the partition
# must be readable by everyone (a restrictive mask hides modemuw.jsn and the
# wlan_pd service is never registered).
if ! grep " /firmware " /proc/mounts | grep -q "fmask=0000"; then
    umount /vendor/firmware_mnt 2>/dev/null
    umount /firmware 2>/dev/null
    mkdir -p /firmware /vendor/firmware_mnt
    mount -t vfat -o ro,fmask=0000,dmask=0000 /dev/block/bootdevice/by-name/modem$S /firmware ||
        echo "mount modem failed"
    mount -o bind /firmware /vendor/firmware_mnt || echo "bind firmware failed"
fi

# modem file system access: persist for the radio's rfs, vendor rfs tree
mkdir -p /mnt/vendor/persist /vendor/rfs
grep -q " /mnt/vendor/persist " /proc/mounts || mount -o bind /persist /mnt/vendor/persist
grep -q " /vendor/rfs " /proc/mounts || mount -o bind /mnt/rv/rfs /vendor/rfs
grep -q debugfs /proc/mounts || mount -t debugfs none /sys/kernel/debug

load() { # module file name, loaded module name
    [ -d /sys/module/$2 ] && return 0
    f=$(find /lib/modules /mnt/sd/lib/modules /mnt/rd/lib/modules -name "$1.ko" 2>/dev/null | head -1)
    [ -n "$f" ] || { echo "module $1 not found"; return 1; }
    insmod "$f" || echo "insmod $1 failed"
}
# same order as the stock boot, before the modem is started
load rfkill rfkill
load cfg80211 cfg80211
load cnss_utils cnss_utils
load cnss_prealloc cnss_prealloc
load cnss_nl cnss_nl
load wlan_firmware_service wlan_firmware_service
load icnss2 icnss2
load qca_cld3_wlan wlan
echo "prep done"
setprop sys.aera.wlan.stage prepared
exit 0
