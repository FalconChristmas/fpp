#!/bin/bash
#####################################
# Upgrade 173: push the apache site config again, so a Falcon controller's
# UI loads through /proxy again, and rewrite the saved proxies so a name
# with '+' or '?' reaches them
#
# Upgrade 168's /proxy/<ip>/api rules also took a bare /api and passed it on
# as /api/.  A Falcon V5's UI posts its status to /api, and the controller
# answers /api/ with a 404, so its page showed "error in http response"
# (#3263).  etc/apache2.site now leaves a bare /api to the rules after them,
# as before 168.  They also leave a WebSocket under /api to the saved
# proxies' own ws:// rules, which 170 put after them.  The site now refuses
# a /proxy request line with a "." or ".." segment.  git updates never
# refresh the live site config.
#
# Each saved proxy gets a rule that passes its paths on as the client
# escaped them (the rules it had decoded them: %2B arrived as '+', and a %3F
# was refused).  Rewrites the saved list once, as upgrade 170 did.  The DHCP
# server's subnet rules are rewritten by fppinit at boot.
#
# Apache is reloaded gracefully, as upgrade 161 does: requests in flight,
# this step's own output among them, finish on the old children, and an
# Apache that is not running (a container, an image build) is not a failure
# (1b9619123).  Upgrade 138 set the reboot flag instead because it also
# reloaded php-fpm, which cut the PHP request running the upgrade.
#
# Idempotent - safe to re-run.
#####################################

# Captured under our own name: scripts/common reassigns BINDIR and FPPDIR.
UPGDIR=$(cd $(dirname $0) && pwd)
WWWDIR="${UPGDIR}/../../www"
BINDIR="${UPGDIR}"
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 173: update the apache site config and the saved proxies"

CONF="${CFGDIR}/proxy-config.conf"
if [ -s "${CONF}" ]; then
    # As the web UI writes it, so the file keeps its owner.  WriteProxyFile
    # also reloads Apache; the site is replaced first so that one reload
    # would do, and the explicit one below covers a player with no proxies.
    RUNAS=""
    if [ "$(id -u)" = "0" ] && id fpp > /dev/null 2>&1; then
        RUNAS="sudo -u fpp"
    fi
    PENDING_PROXIES=1
else
    echo "  No saved proxies"
    PENDING_PROXIES=0
fi

if [ "${FPPPLATFORM}" = "MacOS" ]; then
    # FPP_Install_Mac.sh generates its httpd conf from etc/apache2.site with the
    # paths rewritten for the Homebrew prefix, so a straight copy would be wrong.
    echo "  Not pushing the site config on MacOS - re-run SD/FPP_Install_Mac.sh to pick it up"
else
    cat /opt/fpp/etc/apache2.site > /etc/apache2/sites-enabled/000-default.conf
fi

if [ "${PENDING_PROXIES}" = "1" ]; then
    (cd "${WWWDIR}" && ${RUNAS} php -r 'require "api/controllers/proxies.php"; WriteProxyFile(LoadProxyList());' > /dev/null 2>&1)
    # The new rules carry NE; without one the list was not rewritten (the
    # old rules keep working, without the escaping fix, until it is saved).
    if grep -q 'NE]' "${CONF}"; then
        echo "  Proxy list rewritten"
    else
        echo "  WARNING: the proxy list was not rewritten; save it on the Proxies page to pick up the fix"
    fi
fi

if [ "${FPPPLATFORM}" != "MacOS" ]; then
    gracefullyReloadApacheConf
fi
