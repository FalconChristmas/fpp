#!/bin/bash
#####################################
# Upgrade 170: WebSockets through /proxy only to the proxied hosts
#
# A single rule in the site config passed a WebSocket upgrade on to any IPv4
# address, internet included, for anyone who could reach the web UI. Each
# saved proxy now carries WebSocket rules of its own, written with its other
# rules, and that catch-all is gone. Rewrites the saved proxy list once so
# the proxies saved before this keep their WebSockets (a controller's live
# view). The DHCP server's subnet rules are rewritten by fppinit at boot.
#
# Idempotent - safe to re-run.
#####################################

# Captured under our own name: scripts/common reassigns BINDIR and FPPDIR.
UPGDIR=$(cd $(dirname $0) && pwd)
WWWDIR="${UPGDIR}/../../www"
BINDIR="${UPGDIR}"
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 170: WebSockets through /proxy only to the proxied hosts"

CONF="${CFGDIR}/proxy-config.conf"
if [ ! -s "${CONF}" ]; then
    echo "  No saved proxies"
    exit 0
fi

# As the web UI writes it, so the file keeps its owner.
RUNAS=""
if [ "$(id -u)" = "0" ] && id fpp > /dev/null 2>&1; then
    RUNAS="sudo -u fpp"
fi
cd "${WWWDIR}" && ${RUNAS} php -r 'require "api/controllers/proxies.php"; WriteProxyFile(LoadProxyList());' > /dev/null 2>&1
if grep -q "ws://" "${CONF}"; then
    echo "  Proxy list rewritten with WebSocket rules"
else
    echo "  Proxy list rewritten (no host needed WebSocket rules)"
fi
