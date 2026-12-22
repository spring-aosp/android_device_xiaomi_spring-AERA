#!/system/bin/sh
# Prepare the cellular data stack on demand. aera-cellular-provider runs this
# when mobile data is turned on and waits for it to finish. It mounts the
# installed system's vendor partitions, loads the IPA and rmnet drivers, starts
# the modem helpers and the modem. Safe to run more than once. The Wi-Fi
# bring-up (aera-wlan-prep.sh) shares the same helper services and mounts.
exec >>/tmp/aera-cell.log 2>&1
echo "== prep $(date +%T)"
S=$(getprop ro.boot.slot_suffix)

mnt() { # device dir
    mkdir -p "$2"
    grep -q " $2 " /proc/mounts || mount -t ext4 -o ro "$1" "$2" || echo "mount $1 failed"
}
mnt /dev/block/mapper/vendor$S /mnt/rv
mnt /dev/block/mapper/vendor_dlkm$S /mnt/rd
mnt /dev/block/mapper/system_dlkm$S /mnt/sd

# modem firmware, readable by everyone because the helpers drop to other users
if ! grep " /firmware " /proc/mounts | grep -q "fmask=0000"; then
    umount /vendor/firmware_mnt 2>/dev/null
    umount /firmware 2>/dev/null
    mkdir -p /firmware /vendor/firmware_mnt
    mount -t vfat -o ro,fmask=0000,dmask=0000 /dev/block/bootdevice/by-name/modem$S /firmware ||
        echo "mount modem failed"
    mount -o bind /firmware /vendor/firmware_mnt || echo "bind firmware failed"
fi
mkdir -p /mnt/vendor/persist /vendor/rfs
grep -q " /mnt/vendor/persist " /proc/mounts || mount -o bind /persist /mnt/vendor/persist
grep -q " /vendor/rfs " /proc/mounts || mount -o bind /mnt/rv/rfs /vendor/rfs
grep -q debugfs /proc/mounts || mount -t debugfs none /sys/kernel/debug

# The IPA driver asks the kernel for ipa_fws, which searches /vendor/firmware
# and not the installed vendor partition.
mkdir -p /vendor/firmware
for f in /mnt/rv/firmware/ipa_fws.*; do
    [ -e "$f" ] && ln -sf "$f" "/vendor/firmware/${f##*/}"
done

load() { # module file name, loaded module name
    [ -d /sys/module/$2 ] && return 0
    f=$(find /lib/modules /mnt/sd/lib/modules /mnt/rd/lib/modules -name "$1.ko" 2>/dev/null | head -1)
    [ -n "$f" ] || { echo "module $1 not found"; return 1; }
    insmod "$f" || echo "insmod $1 failed"
}
# the IPA driver needs these (the USB gadget normally loads them already)
load qmi_helpers qmi_helpers
load mdt_loader mdt_loader
load qcom_va_minidump qcom_va_minidump
load dwc3-msm dwc3_msm
load usb_f_gsi usb_f_gsi
# IPA with its network device, then rmnet on top
load gsim gsim
load ipam ipam
load ipanetm ipanetm
load rmnet_mem rmnet_mem
load rmnet_ctl rmnet_ctl
load rmnet_core rmnet_core

# the storage helpers must run before the modem starts
setprop ctl.start wlan_pd_mapper
setprop ctl.start wlan_rmt_storage
setprop ctl.start wlan_tftp_server

# the audio bring-up restarts the ADSP, which reboots the phone while the
# modem runs (init.recovery.audio.rc, aera_audio_bootstrap.sh)
i=0
while [ "$(getprop sys.aera.audio.adsp)" = "pending" ] && [ $i -lt 240 ]; do
    sleep 0.5
    i=$((i + 1))
done
sleep 1
[ "$(cat /sys/class/remoteproc/remoteproc2/state)" = "running" ] ||
    echo start > /sys/class/remoteproc/remoteproc2/state || echo "modem start failed"
i=0
while [ $i -lt 60 ] && [ "$(cat /sys/class/remoteproc/remoteproc2/state)" != "running" ]; do
    sleep 0.5
    i=$((i + 1))
done
if [ "$(cat /sys/class/remoteproc/remoteproc2/state)" = "running" ] && [ -d /sys/class/net/rmnet_ipa0 ]; then
    echo "prep done"
    exit 0
fi
echo "prep failed: modem $(cat /sys/class/remoteproc/remoteproc2/state), rmnet_ipa0 $([ -d /sys/class/net/rmnet_ipa0 ] && echo present || echo missing)"
exit 1
