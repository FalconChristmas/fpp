#!/bin/bash
#####################################
# Upgrade 174: run upgrade 173 again
#
# v10.6 took only the first part of 173 (b83dbbe32, #3263: push the site
# config), so a 10.6.x player is already at 173 without the dot-segment
# refusal (4844f602c) or the saved proxy list rewrite (83019784e) that
# master's 173 also does.  173 is idempotent, so a player that has run it
# already loses nothing by running it again.
#####################################

BINDIR=$(cd $(dirname $0) && pwd)

exec "${BINDIR}/../173/upgrade.sh"
