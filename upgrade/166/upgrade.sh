#!/bin/bash
#####################################
# Upgrade 166: install tzdata-legacy, so a time zone such as US/Eastern works
# again (Debian 13 moved the old names out of tzdata), then apply a TimeZone
# setting the system could not use before. Best effort; idempotent.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)
FPPDIR=$(cd "${BINDIR}/../.." && pwd)
. ${BINDIR}/../../scripts/common

echo "FPP - Upgrade 166: install the old time zone names (tzdata-legacy)"

if [ "${FPPPLATFORM}" = "MacOS" ] || [ -f /etc/fpp/desktop ] || [ -f /etc/fpp/container ]; then
    echo "  Not an FPP OS install - skipping"
    exit 0
fi

if ! command -v apt-get > /dev/null 2>&1; then
    echo "  No apt-get - skipping"
    exit 0
fi

APT_OPTS="-o DPkg::Lock::Timeout=120 -o Acquire::http::Timeout=20 -o Acquire::Retries=1"
if dpkg-query -W -f='${Status}' tzdata-legacy 2>/dev/null | grep -q 'install ok installed'; then
    echo "  tzdata-legacy already installed"
elif [ -e /usr/share/zoneinfo/US/Eastern ]; then
    echo "  The old zone names are part of tzdata here - nothing to install"
else
    echo "  Installing tzdata-legacy"
    # Try the install even if a source fails to update: the others may carry it.
    apt-get ${APT_OPTS} update
    if ! DEBIAN_FRONTEND=noninteractive apt-get ${APT_OPTS} install -y tzdata-legacy; then
        echo "  WARNING: could not install tzdata-legacy, and this upgrade is not retried."
        echo "  WARNING: run 'sudo apt-get install tzdata-legacy' if this player uses a zone such as US/Eastern."
        exit 0
    fi
fi

# Apply a TimeZone setting the system could not use before.
TZ_SETTING=$(getSetting TimeZone)
LIVE_ZONE=$(readlink /etc/localtime 2>/dev/null | sed -n 's#^.*zoneinfo/##p')
# Compare the files: US/Eastern is a link to America/New_York, the name tzdata
# itself puts on /etc/localtime. This is the fppinit built before this update
# (git_pull rebuilds after the upgrade steps); its name compare is fine here.
if [ -n "${TZ_SETTING}" ] && [ -L /etc/localtime ] && [ -e "/usr/share/zoneinfo/${TZ_SETTING}" ] \
    && ! [ "/usr/share/zoneinfo/${TZ_SETTING}" -ef /etc/localtime ] \
    && [ -x "${FPPDIR}/src/fppinit" ]; then
    echo "  Setting the time zone to ${TZ_SETTING} (was ${LIVE_ZONE:-unknown})"
    "${FPPDIR}/src/fppinit" setupTimezone
fi

exit 0
