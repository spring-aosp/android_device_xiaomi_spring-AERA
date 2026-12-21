#!/system/bin/sh
# Called by inotifyd (see init.recovery.torch.rc) after AERA wrote 1 or 0 to
# /tmp/torch/brightness. The torch is enm-gpio, GPIO 102 of the TLMM, which the
# cam_vio regulator-fixed driver also owns while it is bound: release it to
# drive the pin and give it back when the torch goes off.
exec >>/tmp/aera-torch.log 2>&1

DEV=soc:cam-vio
DRV=/sys/bus/platform/drivers/reg-fixed-voltage
PIN=102

CHIP=
for line in $(gpiodetect | grep 400000.pinctrl | cut -d' ' -f1); do
    CHIP=${line#gpiochip}
done
[ -n "$CHIP" ] || { echo "no TLMM gpiochip"; exit 1; }

value=
read value < /tmp/torch/brightness
echo "$(date +%T) brightness=$value"
if [ "$value" = 1 ]; then
    [ -e "$DRV/$DEV" ] && echo "$DEV" > "$DRV/unbind"
    gpioset "$CHIP" "$PIN=1"
else
    gpioset "$CHIP" "$PIN=0"
    [ -e "$DRV/$DEV" ] || echo "$DEV" > "$DRV/bind"
fi
