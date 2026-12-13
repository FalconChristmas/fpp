#!/bin/bash
#####################################
# Upgrade 172: push the apache site config again, so a wedged fppd no
# longer stops the web UI loading
#
# Requests Apache passes to fppd waited as long as ProxyTimeout, 20 minutes:
# an fppd that accepted connections and never answered (deadlocked) held an
# Apache worker for that long on every status poll, until no page loaded.
# etc/apache2.site now gives fppd's routes timeouts of their own (10s for
# /fppd/, 60s for the rest).  git updates never refresh the live site
# config.
#
# The reboot flag is set rather than Apache reloaded, as upgrade 138 does:
# this step's own output may be streaming to the browser through Apache.
#
# Idempotent - safe to re-run.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 172: update the apache site config"

if [ "${FPPPLATFORM}" = "MacOS" ]; then
    # FPP_Install_Mac.sh generates its httpd conf from etc/apache2.site with the
    # paths rewritten for the Homebrew prefix, so a straight copy would be wrong.
    echo "  Not pushing the site config on MacOS - re-run SD/FPP_Install_Mac.sh to pick it up"
else
    cat /opt/fpp/etc/apache2.site > /etc/apache2/sites-enabled/000-default.conf
    setSetting rebootFlag 1
fi

exit 0
