#!/system/bin/sh
# Run the vendor cnss-daemon without leaving its sockets in /data.
#
# The daemon runs as root here and creates its sockets in the real
# /data/vendor/wifi/sockets. A file created from the recovery has no SELinux
# label, so the system's own cnss-daemon cannot remove it after the next boot
# ("Address already in use", no wlan0, no Wi-Fi in Android). The daemon works
# without the file names, so remove them as soon as they appear and keep doing
# it for as long as the daemon runs, whenever it was started.
SOCKETS="/data/vendor/wifi/sockets/cnss_user_server /data/vendor/wifi/sockets/cnss_user_client"
export LD_LIBRARY_PATH=/mnt/rv/lib64:/system/lib64

pid=
cleanup() {
    rm -f $SOCKETS
}
stop() {
    [ -n "$pid" ] && kill "$pid" 2>/dev/null
    cleanup
    exit 0
}
trap stop TERM INT HUP

cleanup
/mnt/rv/bin/cnss-daemon -n -l &
pid=$!
while kill -0 "$pid" 2>/dev/null; do
    cleanup
    sleep 0.2
done
cleanup
exit 0
