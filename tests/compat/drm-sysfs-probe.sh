#!/bin/sh
sleep 45
cat /proc/mounts
echo "== ls /dev"; ls /dev | tr '\n' ' '; echo
echo "== ls /dev/input"; ls /dev/input
echo "== ls /dev/dri"; ls /dev/dri; stat /dev/dri /dev/dri/card0
echo "== ls /sys/class/drm"; ls /sys/class/drm
echo "== ls /sys/dev/char"; ls /sys/dev/char | head
echo "== ls /sys/devices/pci0000:00/0000:00:02.0"; ls /sys/devices/pci0000:00/0000:00:02.0
/usr/bin/drm_sysfs_test
echo "DRM-SYSFS-PROBE: fin"
