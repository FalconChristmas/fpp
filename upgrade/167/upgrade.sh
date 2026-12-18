#!/bin/bash
#####################################
# Upgrade 167: install gstreamer1.0-pispconvert on Raspberry Pi
#
# The Pi 5's H.265 decoder writes only a tiled frame format that the display
# can't show. Without this package every frame is untiled by the CPU, which
# can't keep up with 4K video: playback is choppy. With it, fppd has the
# Pi 5's ISP do the untiling. Installed on every Pi, since a card moves
# between boards; fppd uses it only where there is an ISP. Best effort;
# idempotent.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 167: install gstreamer1.0-pispconvert"

if [ "${FPPPLATFORM}" != "Raspberry Pi" ]; then
    echo "  Not a Raspberry Pi (${FPPPLATFORM}) - skipping"
    exit 0
fi

if [ -f /etc/fpp/desktop ] || [ -f /etc/fpp/container ]; then
    echo "  Not an FPP OS install - skipping"
    exit 0
fi

if ! command -v apt-get > /dev/null 2>&1; then
    echo "  No apt-get - skipping"
    exit 0
fi

if dpkg-query -W -f='${Status}' gstreamer1.0-pispconvert 2>/dev/null | grep -q 'install ok installed'; then
    echo "  gstreamer1.0-pispconvert already installed"
    exit 0
fi

APT_OPTS="-o DPkg::Lock::Timeout=120 -o Acquire::http::Timeout=20 -o Acquire::Retries=1"
echo "  Installing gstreamer1.0-pispconvert"
# Try the install even if a source fails to update: the others may carry it.
apt-get ${APT_OPTS} update
if ! DEBIAN_FRONTEND=noninteractive apt-get ${APT_OPTS} install -y gstreamer1.0-pispconvert; then
    echo "  WARNING: could not install gstreamer1.0-pispconvert, and this upgrade is not retried."
    echo "  WARNING: run 'sudo apt-get install gstreamer1.0-pispconvert' for smooth 4K H.265 video on a Pi 5."
fi
exit 0
