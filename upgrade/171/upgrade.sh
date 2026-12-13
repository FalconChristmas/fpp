#!/bin/bash
#####################################
# Upgrade 171: push the apache site config again, so browsers pick up
# changed scripts, stylesheets, fonts, images and plugin files
#
# Every file without a ?ref= cache buster in its URL was cached for a year
# (fonts and images as immutable), so after an upgrade a browser went on
# using the old copy of each one without asking -- the fragments fpp.js
# loads, the fonts a stylesheet names, the modules a script imports, every
# file a plugin serves -- until a hard reload.  etc/apache2.site now keeps
# only files asked for with ?ref= for a year, other scripts, stylesheets,
# images and fonts for ten minutes, and has the browser revalidate the rest.
# git updates never refresh the live site config.
#
# The reboot flag is set rather than Apache reloaded, as upgrade 138 does:
# this step's own output may be streaming to the browser through Apache.
#
# Idempotent - safe to re-run.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 171: update the apache site config"

if [ "${FPPPLATFORM}" = "MacOS" ]; then
    # FPP_Install_Mac.sh generates its httpd conf from etc/apache2.site with the
    # paths rewritten for the Homebrew prefix, so a straight copy would be wrong.
    echo "  Not pushing the site config on MacOS - re-run SD/FPP_Install_Mac.sh to pick it up"
else
    cat /opt/fpp/etc/apache2.site > /etc/apache2/sites-enabled/000-default.conf
    setSetting rebootFlag 1
fi

exit 0
