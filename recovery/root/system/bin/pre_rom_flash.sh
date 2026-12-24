#!/system/bin/sh
# Run by AERA right before a ROM zip is installed.

LOGMSG() {
    echo "I:$@" >> /tmp/recovery.log
}

LOGMSG "---pre_rom_flash.sh start---"

# Lower the security patch date, so a ROM with an older patch level is not
# treated as a downgrade by the update engine.
LOGMSG "Resetting the security patch date..."
resetprop ro.build.version.security_patch 2023-12-31

# Old OTA state in /metadata can make the next ROM install fail.
mount /metadata 2>/dev/null
if [ -d /metadata/ota ]; then
    LOGMSG "Wiping /metadata/ota..."
    rm -rf /metadata/ota 2>/dev/null
fi

LOGMSG "---pre_rom_flash.sh end---"
