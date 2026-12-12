#!/bin/bash
#####################################
# Upgrade 168: push the apache site config again, so model names with a '+'
# or '?' reach fppd
#
# The /api/models and /api/overlays proxy rules handed fppd the decoded path,
# so an escaped '+' (%2B) arrived as '+', which fppd reads as a space, and an
# escaped '?' (%3F) ended the path.  A model or xLights model group with
# either in its name could not be read, so the Display Testing page could not
# test such a group.  etc/apache2.site now passes those paths on as the client
# escaped them, and git updates never refresh the live site config.
#
# The reboot flag is set rather than Apache reloaded, as upgrade 138 does:
# this step's own output may be streaming to the browser through Apache.
#
# Idempotent - safe to re-run.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 168: update the apache site config"

if [ "${FPPPLATFORM}" = "MacOS" ]; then
    # FPP_Install_Mac.sh generates its httpd conf from etc/apache2.site with the
    # paths rewritten for the Homebrew prefix, so a straight copy would be wrong.
    echo "  Not pushing the site config on MacOS - re-run SD/FPP_Install_Mac.sh to pick it up"
else
    cat /opt/fpp/etc/apache2.site > /etc/apache2/sites-enabled/000-default.conf
    setSetting rebootFlag 1
fi

exit 0
