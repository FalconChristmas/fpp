# Sourced by the build-image-*.sh scripts and Docker/Dockerfile (so plain sh).
#
# Lets an image build start from the compiled files (ccache) of an earlier
# build instead of an empty cache, and leaves in the image only what this build
# used, so the image and the published ccache-<suffix>.tar.gz hold what a build
# from scratch would leave there.
#
# An object is only reused when its source, every header it includes, the
# compiler options and the compiler's version are the same as when it was
# compiled. Two things that misses: a new header that hides another one of the
# same name, and a compiler package rebuilt under the same version number.
# Release builds, and one nightly a week, don't use an earlier build's files.

# start_ccache DIR SEED: fill the empty ccache directory DIR from SEED, a
# ccache-<suffix>.tar.gz or another ccache directory. Whatever is wrong with
# SEED, the build goes on with an empty cache.
start_ccache() {
    CCACHE_STARTED=
    if [ -z "$2" ]; then
        echo "      ccache: none given, compiling everything"
        return 0
    fi
    rm -rf "$1"
    mkdir -p "$1"
    # Both keep the files' times, which finish_ccache goes by.
    if { [ -f "$2" ] && tar -xzf "$2" -C "$1"; } || { [ -d "$2" ] && cp -a "$2/." "$1/"; }; then
        CCACHE_STARTED=$(date +%s)
        echo "      ccache: starting from $2"
    else
        echo "      ccache: could not read $2, compiling everything"
        rm -rf "$1"
        mkdir -p "$1"
    fi
}

# finish_ccache [COMMAND...]: after the build, drop the files it did not use
# (ccache sets a file's time when it uses it). COMMAND is what runs ccache, for
# example "chroot DIR".
finish_ccache() {
    set -- "$@" env CCACHE_DIR=/root/.cache/ccache CCACHE_CONFIGPATH=/root/.config/ccache/ccache.conf ccache
    "$@" -s || true
    [ -n "$CCACHE_STARTED" ] || return 0
    "$@" --evict-older-than "$(($(date +%s) - CCACHE_STARTED + 1))s" ||
        echo "      ccache: WARNING: files this build did not use stay in the image"
    # The next build's statistics start at zero
    "$@" -z || true
}
