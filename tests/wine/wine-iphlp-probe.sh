#!/bin/sh
# iphlpapi.dll no carga (DelayLoadFailureHook ... GetAdaptersInfo) y el
# explorer cae: "The explorer process failed to start". Uso (boot-test):
# wine-iphlp-probe [dir]
P=${1:-/tmp/ip}; mkdir -p $P; cd $P
export WINEPREFIX=$P/.wine AURORA_WINE_LOG=$P/aw.log
timeout 2400 aurora-wine --setup > $P/setup.out 2>&1
echo "IPH setup rc=$?"
ls $P/.wine/drive_c/windows/system32 | wc -l | sed 's/^/IPH n=/'
for f in iphlpapi.dll nsi.dll dnsapi.dll ws2_32.dll; do ls -la $P/.wine/drive_c/windows/system32/$f 2>&1 | sed 's/^/IPH l: /'; done
WINEDEBUG=err+all,warn+module,+loaddll timeout 300 wine ipconfig /all > $P/ip.out 2>&1
echo "IPH ipconfig rc=$?"
grep -av fixme $P/ip.out | grep -ai "iphlp\|nsi\|err:\|warn:module\|Unimpl\|adapter\|IPv4" | head -40 | sed 's/^/IPH i: /'
echo "IPH-DONE"
