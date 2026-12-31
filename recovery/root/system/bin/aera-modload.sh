#!/system/bin/sh
# Module loader, sourced by aera-wlan-prep.sh and aera-cell-prep.sh. HyperOS
# builds its modules with other dependencies than the ROMs do, so what each one
# needs comes from the installed modules.dep.
insmod_one() { # module file name
    [ -d "/sys/module/$(echo "$1" | tr - _)" ] && return 0
    f=$(find /lib/modules /mnt/sd/lib/modules /mnt/rd/lib/modules -name "$1.ko" 2>/dev/null | head -1)
    [ -n "$f" ] || { echo "module $1 not found"; return 1; }
    insmod "$f" || echo "insmod $1 failed"
}

load() { # module file name, loaded module name
    [ -d /sys/module/$2 ] && return 0
    line=$(grep -E "^[^ ]*/$1\.ko:" /mnt/rd/lib/modules/modules.dep | head -1)
    # modules.dep lists the most basic module last
    rev=
    for d in ${line#*:}; do rev="$d $rev"; done
    for d in $rev; do
        d=${d##*/}
        insmod_one "${d%.ko}"
    done
    insmod_one "$1"
}
