#!/system/bin/sh
# Start the audio HAL of the installed system. HyperOS adds _64 to its name.
# exec keeps the process id that init reports for the service.
HW=/mnt/rv/bin/hw
for b in $HW/android.hardware.audio.service $HW/android.hardware.audio.service_64; do
    [ -x "$b" ] && exec "$b"
done
echo "[aera-audio] ERROR: no audio HAL in the installed vendor" > /dev/kmsg
exit 1
