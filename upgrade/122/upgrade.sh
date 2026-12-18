#!/bin/bash
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

# Default MultiSync mode is changing from Multicast to Unicast-to-known-remotes
# for new/fresh installs (see www/settings.json MultiSyncMulticast/MultiSyncUnicast).
# Pin existing multisync-enabled systems to their current effective mode
# (Multicast) so this upgrade does not silently change their sync behavior.
# FPP 9 defaulted MultiSyncMulticast to 1, so only a MISSING key means it was
# on; an explicit 0 (unticked) stays (#3242).  grep, because getSetting can't
# tell a missing key from an empty one.  fppMode "master" counts as MultiSync
# on: fppd converts it only after this runs.  Twin of
# migrateMultiSyncMulticast() in src/boot/FPPINIT_Config.cpp.
if [ "$(getSetting MultiSyncEnabled)" == "1" ] || [ "$(getSetting fppMode)" == "master" ]; then
    if ! grep -qiE "^MultiSyncMulticast\s*=" "${CFGFILE}" && [ "$(getSetting MultiSyncBroadcast)" != "1" ] && [ "$(getSetting MultiSyncUnicast)" != "1" ]; then
        setSetting MultiSyncMulticast 1
        setSetting MultiSyncUnicast 0
    fi
fi
