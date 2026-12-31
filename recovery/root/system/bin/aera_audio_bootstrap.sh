#!/system/bin/sh
# Bring up the audio stack: the stock Qualcomm audio HAL (with PAL and AGM) from
# the installed system, the DSP side it needs, and the primary device opener.
# init.recovery.audio.rc starts this when the modules are loaded, and
# aera-audio-bridge runs it again when AERA starts it. Safe to run more than
# once: a second call waits for the first and then reports its result.
#
# Order matters. The audio PD of the ADSP only comes up if the modem firmware,
# pd-mapper, audioadsprpcd and adsprpcd are running when the ADSP boots (without
# adsprpcd everything runs but the speaker stays silent), and the kernel's
# one-shot check for it needs the audio modules loaded, so the ADSP (already
# booted by the kernel) is restarted once after those. The machine driver is
# loaded last, and then the ADSP is restarted a second time through SSR.
PATH=/system/bin:/sbin
export PATH
exec >>/tmp/aera-audio.log 2>&1

LOCK=/tmp/aera-audio.lock
READY=/tmp/aera-audio-ready
OPENED=/tmp/aera-audio-primary-opened
ADSP=/sys/class/remoteproc/remoteproc0
MODEM=/sys/class/remoteproc/remoteproc2

log() {
    echo "[aera-audio] $*"
    echo "[aera-audio] $*" > /dev/kmsg
}

# Wi-Fi waits for this before it starts the modem
adsp_settled() { setprop sys.aera.audio.adsp settled; }

# Not while fastbootd owns the logical partitions. ro.aera.fastbootd is no
# guide: AERA sets it to 1 when it enters fastbootd, and it can never set it
# back to 0, so it stays 1 for the rest of the boot.
case "$(getprop sys.usb.config.aera_fastbootd):$(getprop init.svc.fastbootd)" in
    1:*|true:*|*:running) adsp_settled; exit 0 ;;
esac

# one bring-up at a time; a second caller waits for it
n=0
while ! mkdir "$LOCK" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 1200 ] || { log "ERROR: another bootstrap did not finish"; exit 1; }
    sleep 0.1
done
trap 'adsp_settled; rmdir "$LOCK"' EXIT
trap 'exit 143' TERM HUP INT

svc_running() { [ "$(getprop init.svc.$1)" = running ]; }
# AERA stops the audio services before it unmaps the dynamic partitions (a zip
# install, fastbootd) and starts them again afterwards. The new HAL has not
# registered PAL, because the opener still holds the old one, and the services
# look healthy. The pids written to READY tell that apart.
svc_pids() {
    echo "$(getprop init.svc_debug_pid.aera-audio-hal)" \
        "$(getprop init.svc_debug_pid.aera-audio-primary-opener)"
}
ready() {
    [ -e "$READY" ] && [ -e "$OPENED" ] && svc_running aera-audio-hal &&
        svc_running aera-audio-primary-opener && [ "$(cat "$READY")" = "$(svc_pids)" ]
}
if ready; then
    log "already running"
    exit 0
fi
rm -f "$READY"
log "bootstrap start $(date +%T)"

fail() {
    log "ERROR: $*"
    exit 1
}

try_svc() { # init service, seconds it has to stay up
    svc_running "$1" || setprop ctl.start "$1"
    n=0
    while ! svc_running "$1" && [ "$n" -lt 50 ]; do
        n=$((n + 1))
        sleep 0.1
    done
    sleep "${2:-1}"
    svc_running "$1"
}
start_svc() { try_svc "$@" || fail "service $1 is not running"; }

wait_for() { # file, tenths of a second
    n=0
    while [ ! -e "$1" ] && [ "$n" -lt "$2" ]; do
        n=$((n + 1))
        sleep 0.1
    done
    [ -e "$1" ]
}

stop_audio() {
    setprop ctl.stop aera-audio-primary-opener
    setprop ctl.stop aera-audio-hal
    sleep 1
}

# the HAL, then the opener that makes it register PAL and AGM
start_audio() {
    stop_audio
    rm -f "$OPENED"
    try_svc aera-audio-hal 4 && try_svc aera-audio-primary-opener 1 &&
        wait_for "$OPENED" 400 || return 1
    svc_pids > "$READY"
}

# the card is up and the DSP side runs, so the HAL only died: a restart of it
# is enough, and the ADSP cannot be restarted while the modem runs
if grep -q blair /proc/asound/cards 2>/dev/null && [ "$(cat $ADSP/state)" = running ] &&
        svc_running wlan_pd_mapper && svc_running aera-audioadsprpcd &&
        svc_running aera-adsprpcd; then
    if start_audio; then
        log "restarted the HAL $(date +%T)"
        exit 0
    fi
    log "restarting the HAL was not enough"
fi
# a failed attempt may have left the HAL half initialised: start over
stop_audio

# the modules are loaded and the installed system is mapped
n=0
while [ "$(getprop twrp.modules.loaded)" != true ] && [ "$n" -lt 300 ]; do
    n=$((n + 1))
    sleep 0.1
done
S=$(getprop ro.boot.slot_suffix)
mnt() { # device dir
    mkdir -p "$2"
    grep -q " $2 " /proc/mounts && return 0
    wait_for "$1" 300 || return 1
    mount -o ro "$1" "$2"
}
bind() { # source target (directory or file)
    if [ -d "$1" ]; then
        mkdir -p "$2"
    elif [ ! -e "$2" ]; then
        mkdir -p "${2%/*}"
        : > "$2"
    fi
    grep -q " $2 " /proc/mounts || mount -o bind "$1" "$2"
}

# the installed system provides the HAL, the vendor libraries, the audio
# configuration and the audio modules
mnt /dev/block/mapper/vendor$S /mnt/rv || fail "cannot mount vendor"
mnt /dev/block/mapper/vendor_dlkm$S /mnt/rd || fail "cannot mount vendor_dlkm"
mnt /dev/block/mapper/system_dlkm$S /mnt/sd || fail "cannot mount system_dlkm"
mnt /dev/block/by-name/dsp$S /mnt/dsp || fail "cannot mount dsp"

# init.recovery.encryption.rc unmounts the firmware once, early in the boot, and
# then sets this to false. A mount made before that is pulled away.
n=0
while [ "$(getprop twrp.firmware.mounted)" = true ] && [ "$n" -lt 100 ]; do
    n=$((n + 1))
    sleep 0.1
done

# modem firmware: the pd-mapper runs as system, so it must be readable by
# everyone (see aera-wlan-prep.sh)
if ! grep " /firmware " /proc/mounts | grep -q "fmask=0000"; then
    umount /vendor/firmware_mnt 2>/dev/null
    umount /firmware 2>/dev/null
    mkdir -p /firmware /vendor/firmware_mnt
    mount -t vfat -o ro,fmask=0000,dmask=0000 /dev/block/bootdevice/by-name/modem$S /firmware ||
        fail "cannot mount modem firmware"
    mount -o bind /firmware /vendor/firmware_mnt || fail "cannot bind firmware"
fi

# the ADSP looks for its dynamic modules (the *.so.1 files) at these paths
bind /mnt/dsp /vendor/dsp
bind /mnt/dsp /dsp
bind /mnt/rv/lib/rfsa/adsp /vendor/lib/rfsa/adsp

# speaker amplifier firmware, HAL implementation and configuration
cp /mnt/rv/firmware/sipa.bin /mnt/rv/firmware/frsm-spk1.bin /vendor/firmware/
mkdir -p /vendor/lib64/hw
for f in android.hardware.audio@7.1-impl.so android.hardware.audio.effect@7.0-impl.so \
        audio.primary.blair.so audio.primary.default.so; do
    [ -e /vendor/lib64/hw/$f ] || cp /mnt/rv/lib64/hw/$f /vendor/lib64/hw/ || fail "cannot copy $f"
done
bind /mnt/rv/etc/audio /vendor/etc/audio
bind /mnt/rv/etc/acdbdata /vendor/etc/acdbdata
for f in card-defs.xml backend_conf.xml usecaseKvManager.xml; do
    bind /mnt/rv/etc/$f /vendor/etc/$f
done
for f in mixer_paths_blair_qrd.xml resourcemanager_blair_qrd.xml; do
    bind /mnt/rv/etc/audio/sku_blair/$f /vendor/etc/$f
done
# tuning of the speaker amplifier, loaded by the HAL (it logs errors without)
bind /mnt/rv/etc/sixth_wrapper_cfg.xml /vendor/etc/sixth_wrapper_cfg.xml
bind /mnt/rv/etc/sixth_param /vendor/etc/sixth_param
bind /mnt/rv/etc/sixth_param_in /vendor/etc/sixth_param_in

# kernel modules, each with its dependencies in modules.dep order
D=/mnt/rd/lib/modules
loadmods() {
    for t in "$@"; do
        line=$(grep -E "^[^ ]*/$t:" $D/modules.dep | head -1)
        rev=
        for d in ${line#*:}; do rev="$d $rev"; done
        for d in $rev /vendor/lib/modules/$t; do
            b=${d##*/}
            out=$(insmod $D/$b 2>&1) || case "$out" in
                *"File exists"*) ;;
                *) log "insmod $b: $out" ;;
            esac
        done
    done
}
# btpower needs rfkill, which the system_dlkm provides
f=$(find /mnt/sd/lib/modules -name rfkill.ko | head -1)
[ -n "$f" ] && insmod "$f" 2>/dev/null
loadmods frpc-adsprpc.ko audio_pkt_dlkm.ko pinctrl_lpi_dlkm.ko swr_dlkm.ko swr_ctrl_dlkm.ko \
    wcd_core_dlkm.ko wcd9xxx_dlkm.ko bolero_cdc_dlkm.ko va_macro_dlkm.ko tx_macro_dlkm.ko \
    rx_macro_dlkm.ko wsa881x_analog_dlkm.ko wcd937x_dlkm.ko wcd937x_slave_dlkm.ko sipa_dlkm.ko \
    sipa_tuning_dlkm.ko lct_audio_info_dlkm.ko stub_dlkm.ko q6_dlkm.ko bt_fm_slim.ko

# the DSP's audio PD needs these before the ADSP restarts
start_svc wlan_pd_mapper 1
start_svc aera-audioadsprpcd 1
start_svc aera-adsprpcd 1

# restart the ADSP, which the kernel booted without them; the modem must not be
# running for this
n=0
while [ "$(cat $ADSP/state)" != running ] && [ "$n" -lt 300 ]; do
    n=$((n + 1))
    sleep 0.1
done
[ "$(cat $MODEM/state)" != running ] || fail "the modem is running, the ADSP cannot be restarted"
log "restarting the ADSP"
echo stop > $ADSP/state
sleep 3
echo start > $ADSP/state
n=0
while [ "$(cat $ADSP/state)" != running ] && [ "$n" -lt 300 ]; do
    n=$((n + 1))
    sleep 0.1
done
[ "$(cat $ADSP/state)" = running ] || fail "the ADSP did not restart"
sleep 15
loadmods machine_dlkm.ko
n=0
while ! grep -q blair /proc/asound/cards 2>/dev/null && [ "$n" -lt 150 ]; do
    n=$((n + 1))
    sleep 0.1
done
grep -q blair /proc/asound/cards 2>/dev/null || fail "no sound card"
log "sound card is up"

# Everything runs now, but the speaker stays silent until the ADSP is restarted
# once more through the kernel's own SSR path, which closes the graphs first and
# reinitialises the codec now that the card exists. Using the remoteproc
# interface a second time instead does not help.
dsp_ups() { dmesg | grep -c "gpr_adsp_up: Q6 is Up"; }
before=$(dsp_ups)
log "restarting the ADSP through SSR"
if [ -e /sys/kernel/boot_adsp/ssr ]; then
    echo 1 > /sys/kernel/boot_adsp/ssr || fail "cannot restart the ADSP through SSR"
else
    # HyperOS has no adsp-loader. Its ssr node does a shutdown and a boot,
    # which remoteproc can do as well.
    echo stop > $ADSP/state
    sleep 3
    echo start > $ADSP/state
fi
n=0
while [ "$(dsp_ups)" -le "$before" ] && [ "$n" -lt 300 ]; do
    n=$((n + 1))
    sleep 0.1
done
[ "$(dsp_ups)" -gt "$before" ] || log "the ADSP did not report that it is up again"
sleep 15
[ "$(cat $ADSP/state)" = running ] || fail "the ADSP is not running after the SSR"

# the ADSP is settled: Wi-Fi may start the modem while the HAL comes up
adsp_settled

start_audio || fail "the primary audio HAL did not open"
log "audio is ready $(date +%T)"
exit 0
