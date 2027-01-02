#!/system/bin/sh
# wpa_supplicant for init.recovery.wifi.rc, started the moment Wi-Fi is turned
# on. Waits until the bring-up reports the radio, up to 3 minutes: the sound
# setup alone can hold it back for 2.
i=0
while [ "$(getprop sys.aera.wlan.radio)" != ready ] && [ $i -lt 360 ]; do
    sleep 0.5
    i=$((i + 1))
done
[ -d /sys/class/net/wlan0 ] || exit 1
exec /system/bin/wpa_supplicant -iwlan0 -Dnl80211 \
    -c/vendor/etc/wifi/wpa_supplicant.conf -O/tmp/recovery/sockets -dd
