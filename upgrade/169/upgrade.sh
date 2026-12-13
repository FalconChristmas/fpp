#!/bin/bash
#####################################
# Upgrade 169: A reload of the WiFi client must not kill it
#
# wpa_supplicant@ reloads with SIGHUP, which kills a supplicant that is still
# starting, and systemd then leaves it stopped. Taking WiFi out of access-point
# mode starts the supplicant and reloads it moments later, so the player came
# out of AP mode with no WiFi client. Installs a drop-in that reloads through
# wpa_cli instead.
#
# New images get this from FPP_Install.sh. Idempotent - safe to re-run.
#####################################

# Captured under our own name: scripts/common reassigns BINDIR and FPPDIR.
UPGDIR=$(cd $(dirname $0) && pwd)
ETCDIR="${UPGDIR}/../../etc"
BINDIR="${UPGDIR}"
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 169: Stop a WiFi client reload from killing it"

if [ "${FPPPLATFORM}" = "MacOS" ]; then
    echo "  Skipping on MacOS"
    exit 0
fi

if [ -f /etc/fpp/container ]; then
    echo "  Container - skipping"
    exit 0
fi

mkdir -p "/etc/systemd/system/wpa_supplicant@.service.d"
cp -f "${ETCDIR}/systemd/wpa_supplicant@.service.d/fpp-safe-reload.conf" "/etc/systemd/system/wpa_supplicant@.service.d/"
systemctl daemon-reload

exit 0
