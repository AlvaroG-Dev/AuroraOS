#!/bin/sh
# Rutas de un prefijo de Wine dentro de un bind (/tmp y /data son binds de
# /oldroot/... con la raiz en el medio). Uso (boot-test).
B=/tmp/bs; mkdir -p $B/pfx/dosdevices $B/pfx/drive_c/windows/system32
echo hola > $B/pfx/drive_c/windows/system32/kernel32.dll
ln -s ../drive_c $B/pfx/dosdevices/c:
ln -s / $B/pfx/dosdevices/z:
t() { if eval "$2" >/dev/null 2>&1; then echo "BSP ok   $1"; else echo "BSP FALLA $1"; fi; }
t "stat via c:"        "stat $B/pfx/dosdevices/c:/windows/system32/kernel32.dll"
t "cat via c:"         "cat $B/pfx/dosdevices/c:/windows/system32/kernel32.dll"
t "ls c:/windows"      "ls $B/pfx/dosdevices/c:/windows"
t "cd c: + cat rel"    "cd $B/pfx/dosdevices/c: && cat windows/system32/kernel32.dll"
t "cd dosdevices rel"  "cd $B/pfx/dosdevices && cat c:/windows/system32/kernel32.dll"
t "cd pfx rel"         "cd $B/pfx && cat dosdevices/c:/windows/system32/kernel32.dll"
t "z: usr"             "stat $B/pfx/dosdevices/z:/usr/lib/wine/x86_64-windows/kernel32.dll"
t "cd pfx z: rel"      "cd $B/pfx && stat dosdevices/z:/usr/lib/wine/x86_64-windows/kernel32.dll"
t "oldroot via c:"     "cat /oldroot$B/pfx/dosdevices/c:/windows/system32/kernel32.dll"
t "cd oldroot rel"     "cd /oldroot$B/pfx && cat dosdevices/c:/windows/system32/kernel32.dll"
t "find"               "find $B/pfx/dosdevices/c:/ -name kernel32.dll | grep -q ."
echo "BSP pwd: $(cd $B/pfx/dosdevices/c: && pwd -P) $(cd $B/pfx/dosdevices/c: && readlink /proc/self/cwd)"
echo "BSP readlink c: $(readlink $B/pfx/dosdevices/c:)"
echo "BSP-DONE"
