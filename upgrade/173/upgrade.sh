#!/bin/bash
#####################################
# Upgrade 173: push the apache site config again, so a Falcon controller's
# UI loads through /proxy again
#
# Upgrade 168's /proxy/<ip>/api rules also took a bare /api and passed it on
# as /api/.  A Falcon V5's UI posts its status to /api, and the controller
# answers /api/ with a 404, so its page showed "error in http response"
# (#3263).  etc/apache2.site now leaves a bare /api to the rules after them,
# as before 168.  They also leave a WebSocket under /api to the saved
# proxies' own ws:// rules, which 170 put after them.  The site also
# refuses a /proxy request line with a "." or ".." segment.  git updates
# never refresh the live site config.
#
# Apache is reloaded gracefully, as upgrade 161 does: requests in flight,
# this step's own output among them, finish on the old children, and an
# Apache that is not running (a container, an image build) is not a failure
# (1b9619123).  Upgrade 138 set the reboot flag instead because it also
# reloaded php-fpm, which cut the PHP request running the upgrade.
#
# Idempotent - safe to re-run.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 173: update the apache site config"

if [ "${FPPPLATFORM}" = "MacOS" ]; then
    # FPP_Install_Mac.sh generates its httpd conf from etc/apache2.site with the
    # paths rewritten for the Homebrew prefix, so a straight copy would be wrong.
    echo "  Not pushing the site config on MacOS - re-run SD/FPP_Install_Mac.sh to pick it up"
    exit 0
fi

cat /opt/fpp/etc/apache2.site > /etc/apache2/sites-enabled/000-default.conf
gracefullyReloadApacheConf
