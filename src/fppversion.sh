#!/bin/sh
#
# Copied from MythTV version.sh
#
# small shell script to generate version.cpp
# it expects one parameter
# first parameter is the root of the source directory

if test $# -ne 1; then
    echo "Usage: version.sh GIT_TREE_DIR"
    exit 1
fi

TESTFN=`mktemp $1/.test-write-XXXXXX` 2> /dev/null
if test x$TESTFN != x"" ; then
    rm -f $TESTFN
else
    echo "$0: Can not write to destination, skipping.."
    exit 0
fi

GITTREEDIR=$1
GITREPOPATH="exported"

cd ${GITTREEDIR}

git status > /dev/null 2>&1
# --tags is required so release tags created by CI are seen: the workflow makes
# them via `gh api .../git/refs`, which produces LIGHTWEIGHT tags that plain
# `git describe` ignores. --match then restricts describe to release-shaped
# tags (same "starts with a digit" rule as the on.push.tags filter in
# .github/workflows/build-images.yml), so the lightweight 'nightly' tag the
# nightly job moves onto the master tip can never be picked up here -- it would
# make MAJOR_VERSION below literally "nightly" and break every version check.
SOURCE_VERSION=$(git describe --tags --match='[0-9]*' --dirty || git describe --tags --match='[0-9]*' || echo Unknown)
case "${SOURCE_VERSION}" in
    exported|Unknown)
        if ! grep -q Format $GITTREEDIR/EXPORTED_VERSION; then
            . $GITTREEDIR/EXPORTED_VERSION
            BRANCH=$(echo "${BRANCH}" | sed 's/ (\(.*, \)\{0,1\}\(.*\))/\2/')
        elif test -e $GITTREEDIR/VERSION ; then
            . $GITTREEDIR/VERSION
        fi
    ;;
    *)
        #SOURCE_VERSION=$(echo "${SOURCE_VERSION}" | cut -f1-3 -d'-')
        if [ -z "${BRANCH}" ]; then
            BRANCH=$(git branch --no-color | sed -e '/^[^\*]/d' -e 's/^\* //' -e 's/(no branch)/exported/')
        fi
    ;;
esac

# After the case above: an exported tree's version comes from EXPORTED_VERSION,
# and deriving these from "Unknown" left getFPPVersionFloat() returning the
# bare Unknown.Unknown, a fatal error in every PHP page.
MAJOR_VERSION=$(echo ${SOURCE_VERSION} | cut -f1 -d\.)
MINOR_VERSION=$(echo ${SOURCE_VERSION} | cut -f1 -d- | cut -f2 -d\.)
PATCH_VERSION=$(echo ${SOURCE_VERSION} | cut -f1 -d- | cut -f3 -d\.)


if [ "x${MINOR_VERSION}" = "xx" ]; then
	SUBV=$(echo ${SOURCE_VERSION} | cut -f2 -d-)
	MINOR_VERSION=$((1000 + $SUBV))
    PATCH_VERSION=""
    TRIPLET_VERSION="${MAJOR_VERSION}.${MINOR_VERSION}"
elif [ "x${PATCH_VERSION}" = "x"  ]; then
    TRIPLET_VERSION="${MAJOR_VERSION}.${MINOR_VERSION}.0"
else
    TRIPLET_VERSION="${MAJOR_VERSION}.${MINOR_VERSION}.${PATCH_VERSION}"
fi

cat > fppversion.c.new <<EOF
#include <stdio.h>
#include "fppversion.h"

const char *getFPPVersion(void) {
	return "${SOURCE_VERSION}";
}

const char *getFPPMajorVersion(void) {
	return "${MAJOR_VERSION}";
}

const char *getFPPMinorVersion(void) {
	return "${MINOR_VERSION}";
}

const char *getFPPVersionTriplet(void) {
    return "${TRIPLET_VERSION}";
}

const char *getFPPBranch(void) {
	return "${BRANCH}";
}

void printVersionInfo(void) {
	printf("=========================================\n");
	printf("FPP v%s\n", getFPPVersion());
	printf("Branch: %s\n", getFPPBranch());
	printf("=========================================\n");
}

EOF

# Each file is replaced only when its contents change: make runs this script
# on every build (so the version follows the checkout), and a file rewritten
# with the same text would rebuild everything that depends on it.
replace_if_changed() {
    if cmp -s "$1.new" "$1"; then
        rm -f "$1.new"
    else
        mv -f "$1.new" "$1"
    fi
}

replace_if_changed fppversion.c

cat > ../www/fppversion.php.new <<EOF
<?
function getFPPVersion() {
	return "${SOURCE_VERSION}";
}

function getFPPVersionFloat() {
	return ${MAJOR_VERSION}.${MINOR_VERSION};
}

function getFPPVersionFloatStr() {
	return "${MAJOR_VERSION}.${MINOR_VERSION}";
}

function getFPPMajorVersion() {
	return "${MAJOR_VERSION}";
}

function getFPPMinorVersion() {
	return "${MINOR_VERSION}";
}

function getFPPPatchVersion() {
	return "${PATCH_VERSION}";
}

function getFPPVersionTriplet() {
    return "${TRIPLET_VERSION}";
}

function getFPPBranch() {
	return "${BRANCH}";
}

function writeFPPVersionJavascriptFunctions() {
?>
<script>
function getFPPVersion() {
	return "${SOURCE_VERSION}";
}

function getFPPVersionFloat() {
	return ${MAJOR_VERSION}.${MINOR_VERSION};
}

function getFPPVersionFloatStr() {
	return "${MAJOR_VERSION}.${MINOR_VERSION}";
}

function getFPPMajorVersion() {
	return "${MAJOR_VERSION}";
}

function getFPPMinorVersion() {
	return "${MINOR_VERSION}";
}

function getFPPPatchVersion() {
	return "${PATCH_VERSION}";
}

function getFPPVersionTriplet() {
    return "${TRIPLET_VERSION}";
}

function getFPPBranch() {
	return "${BRANCH}";
}

</script>
<?
}
?>
EOF
replace_if_changed ../www/fppversion.php

cat > ./fppversion_defines.h.new <<EOF
#pragma once
#define FPP_VERSION_DEFINES
#define FPP_MAJOR_VERSION ${MAJOR_VERSION}
#define FPP_MINOR_VERSION ${MINOR_VERSION}
#define FPP_FULL_VERSION ${MAJOR_VERSION}.${MINOR_VERSION}
#define FPP_FULL_VERSION_STR "${MAJOR_VERSION}.${MINOR_VERSION}"
#define FPP_TRIPLET_VERSION ${TRIPLET_VERSION}
#define FPP_TRIPLET_VERSION_STR "${TRIPLET_VERSION}"
#define FPP_SOURCE_VERSION_STR "${SOURCE_VERSION}"
#define FPP_BRANCH ${BRANCH}
#define FPP_BRANCH_STR "${BRANCH}"
EOF
replace_if_changed ./fppversion_defines.h
