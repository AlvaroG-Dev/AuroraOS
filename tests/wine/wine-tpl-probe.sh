#!/bin/sh
WINE_FRESH=1 WAIT_DESKTOP=60 WAIT_APP=${WAIT_APP:-420} exec sh /usr/bin/wine-dock-probe.sh
