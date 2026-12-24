#!/system/bin/sh
# Start the modem (its storage helpers are already running), let cnss-daemon
# send the board data, wait for the Wi-Fi firmware, then switch the radio on so
# wlan0 appears. Sets sys.aera.wlan.stage to "ready" when finished.
exec >>/tmp/aera-wlan.log 2>&1
echo "== wait $(date +%T)"

# wlan_cnss_daemon (aera-cnss-run.sh) keeps the cnss sockets out of /data
if [ ! -d /sys/class/net/wlan0 ]; then
    # the audio bring-up restarts the ADSP, which reboots the phone while the
    # modem runs (init.recovery.audio.rc, aera_audio_bootstrap.sh)
    i=0
    while [ "$(getprop sys.aera.audio.adsp)" = "pending" ] && [ $i -lt 240 ]; do
        sleep 0.5
        i=$((i + 1))
    done
    sleep 2
    [ "$(cat /sys/class/remoteproc/remoteproc2/state)" = "running" ] ||
        echo start > /sys/class/remoteproc/remoteproc2/state || echo "modem start failed"
    sleep 1
    setprop ctl.start wlan_cnss_daemon
    i=0
    while [ $i -lt 60 ]; do
        grep -q "FW READY" /sys/kernel/debug/icnss/stats 2>/dev/null && break
        sleep 0.5
        i=$((i + 1))
    done
    grep -q "FW READY" /sys/kernel/debug/icnss/stats 2>/dev/null || echo "firmware not ready"
    echo ON > /dev/wlan || echo "radio on failed"
    i=0
    while [ $i -lt 40 ] && [ ! -d /sys/class/net/wlan0 ]; do sleep 0.5; i=$((i + 1)); done
fi
ifconfig wlan0 up
[ -d /sys/class/net/wlan0 ] && echo "wlan0 ready" || echo "wlan0 missing"
setprop sys.aera.wlan.stage ready
exit 0
