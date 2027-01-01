#!/bin/bash
#############################################################################
# build-image-bbb.sh - Automated FPP image builder for BeagleBone Black
# (armhf, am335x).
#
# Modeled on build-image-bb64.sh. Key differences:
#   - 32-bit armhf (uses qemu-arm-static; slow when host is x86_64 or arm64).
#   - Installs FPP's custom kernel from the fpp-linux-kernel github repo
#     (the rcn-ee base image ships a stock 6.18 kernel; FPP needs its
#     PRU/cape patches).
#   - Blacklists bluetooth modules (needed for BBGW / BBBW variants).
#   - fpp_expand_rootfs marker lives in /boot/ (rootfs), not /boot/firmware/
#     (FAT) -- different from Pi/BB64.
#
# Prereqs (Debian/Ubuntu):
#   apt-get install qemu-user-static binfmt-support parted dosfstools \
#       zerofree squashfs-tools zip xz-utils wget ca-certificates e2fsprogs \
#       gpgv u-boot-tools device-tree-compiler
#
# IMPORTANT: qemu-arm-static binfmt must be registered. On arm64/x86_64 hosts
# where the qemu-user-static package skips registering qemu-arm, run:
#   sudo update-binfmts --enable qemu-arm
# (or the manual /proc/sys/fs/binfmt_misc/register write -- see Pi script
# header for the exact line).
#############################################################################

set -euo pipefail

#############################################################################
# Defaults (overridable via args or env)
#############################################################################
VERSION="${VERSION:-}"
OSVERSION="${OSVERSION:-$(date +%Y-%m)}"
FPPBRANCH="${FPPBRANCH:-master}"
# Base image: rcn-ee Debian armhf base rootfs (am335x). FPP replaces the kernel
# with its PRU/cape-patched deb below regardless, so we only need a current
# base. rcn-ee keeps only the ~5 most recent dated builds online (a rolling
# window), so a hardcoded date rots within weeks. Instead we DISCOVER the
# latest build at run time by parsing the directory listing:
#
#   Listing: https://rcn-ee.net/rootfs/debian-armhf-13-base-${BASE_IMAGE_KERNEL}/
#   Each dated subdir holds the image; we pick the one whose filename starts
#   with "${BASE_IMAGE_BOARD}-debian-".
#
# Override knobs, most specific first:
#   --base-image-url URL    full image URL (skips all discovery)
#   --base-image-name NAME  exact filename within the (latest/pinned) date dir
#   --base-image-date DATE  pin a specific dated build instead of the latest
#   --base-image-board STR  board filename prefix (default: am335x)
BASE_IMAGE_KERNEL="${BASE_IMAGE_KERNEL:-v6.18}"
BASE_IMAGE_BOARD="${BASE_IMAGE_BOARD:-am335x}"
BASE_IMAGE_DATE="${BASE_IMAGE_DATE:-}"      # empty => latest available
BASE_IMAGE_NAME="${BASE_IMAGE_NAME:-}"      # empty => discover within date dir
BASE_IMAGE_LISTING="${BASE_IMAGE_LISTING:-https://rcn-ee.net/rootfs/debian-armhf-13-base-${BASE_IMAGE_KERNEL}/}"
BASE_IMAGE_URL="${BASE_IMAGE_URL:-}"
BASE_IMAGE_SHA256="${BASE_IMAGE_SHA256:-}"
IMG_SIZE_MB="${IMG_SIZE_MB:-7000}"

# FPP-patched kernel deb (the rcn-ee base ships a stock kernel; FPP requires
# its PRU/cape patches). Override env vars to point at a different build.
FPP_KERNEL_VER="${FPP_KERNEL_VER:-7.1.6-fpp17_1}"
FPP_KERNEL_URL="${FPP_KERNEL_URL:-https://github.com/FalconChristmas/fpp-linux-kernel/raw/master/debs/linux-image-${FPP_KERNEL_VER}_armhf.deb}"
SKIP_KERNEL_UPDATE="${SKIP_KERNEL_UPDATE:-0}"

# PocketBeagle 2 bootloader, put on the FAT partition so a PB2 booted from this
# (wrong) image flashes its LEDs instead of looking dead. See step 6.
PB2_UBOOT_REPO="${PB2_UBOOT_REPO:-https://rcn-ee.com/repos/debian-trixie-arm64}"
PB2_UBOOT_PKG="${PB2_UBOOT_PKG:-bb-u-boot-pocketbeagle2}"

WORK_DIR="${WORK_DIR:-$(pwd)/build}"
OUTPUT_DIR="${OUTPUT_DIR:-$(pwd)/output}"
KEEP_WORK="${KEEP_WORK:-0}"
SKIP_FPPOS="${SKIP_FPPOS:-0}"
SKIP_ZIP="${SKIP_ZIP:-0}"
USE_LOCAL_SRC="${USE_LOCAL_SRC:-0}"
CCACHE_SEED="${CCACHE_SEED:-}"
# Looked up here, as a relative $0 can no longer be found after the cd below.
SCRIPT_DIR="$(dirname "$(readlink -f "$0")")"
FPP_SRC_DIR="${FPP_SRC_DIR:-$(readlink -f "$SCRIPT_DIR/..")}"
# Resolve the base image URL, print it on stdout, and exit. Used by CI to key
# the base-image download cache on the discovered filename (no root / build).
PRINT_BASE_IMAGE_URL="${PRINT_BASE_IMAGE_URL:-0}"

PLATFORM_SUFFIX="BBB"
QEMU_BIN="qemu-arm-static"

usage() {
    cat <<EOF
Usage: $0 [options]

Options:
  --version VER            FPP version string (required, e.g. 10.0)
  --os-version VER         OS version tag for .fppos (default: YYYY-MM)
  --branch BRANCH          FPP git branch to install (default: master)
  --base-image-url URL     Override base image URL (full path to .img.xz;
                           skips directory-listing discovery entirely)
  --base-image-date DATE   Pin a specific rcn-ee build date (YYYY-MM-DD)
                           instead of auto-selecting the latest available
  --base-image-name NAME   Exact rcn-ee image filename within the date dir
                           (default: auto-discovered from the listing)
  --base-image-board STR   Board filename prefix to match (default: ${BASE_IMAGE_BOARD})
  --base-image-sha256 HEX  sha256 of the .img.xz to verify (default: fetched
                           from rcn-ee's published .sha256sum)
  --img-size-mb N          Raw output image size in MiB (default: ${IMG_SIZE_MB})
  --fpp-kernel-ver VER     FPP kernel version (default: ${FPP_KERNEL_VER})
  --fpp-kernel-url URL     Override FPP kernel .deb URL
  --skip-kernel-update     Don't install the FPP-patched kernel
  --work-dir DIR           Scratch dir (default: ./build)
  --output-dir DIR         Artifact dir (default: ./output)
  --skip-fppos             Do not produce .fppos squashfs
  --skip-zip               Do not zip the raw .img (faster iteration when
                           flashing the raw image directly to an SD card)
  --use-local-src          Seed /opt/fpp from local FPP working tree
  --fpp-src-dir DIR        Path to local FPP checkout
  --ccache-seed FILE       Start from the compiled files of an earlier build:
                           the ccache-<suffix>.tar.gz it left in the output
                           dir. Default: compile everything.
  --keep-work              Keep working directory on success
  --print-base-image-url   Resolve the base image, print its URL, and exit
                           (no root needed; used by CI to key the download cache)
  -h, --help               Show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --version)            VERSION="$2"; shift 2 ;;
        --os-version)         OSVERSION="$2"; shift 2 ;;
        --branch)             FPPBRANCH="$2"; shift 2 ;;
        --base-image-url)     BASE_IMAGE_URL="$2"; shift 2 ;;
        --base-image-date)    BASE_IMAGE_DATE="$2"; shift 2 ;;
        --base-image-name)    BASE_IMAGE_NAME="$2"; shift 2 ;;
        --base-image-board)   BASE_IMAGE_BOARD="$2"; shift 2 ;;
        --base-image-listing) BASE_IMAGE_LISTING="$2"; shift 2 ;;
        --base-image-sha256)  BASE_IMAGE_SHA256="$2"; shift 2 ;;
        --img-size-mb)        IMG_SIZE_MB="$2"; shift 2 ;;
        --fpp-kernel-ver)     FPP_KERNEL_VER="$2"; shift 2 ;;
        --fpp-kernel-url)     FPP_KERNEL_URL="$2"; shift 2 ;;
        --skip-kernel-update) SKIP_KERNEL_UPDATE=1; shift ;;
        --work-dir)           WORK_DIR="$2"; shift 2 ;;
        --output-dir)         OUTPUT_DIR="$2"; shift 2 ;;
        --skip-fppos)         SKIP_FPPOS=1; shift ;;
        --skip-zip)           SKIP_ZIP=1; shift ;;
        --use-local-src)      USE_LOCAL_SRC=1; shift ;;
        --fpp-src-dir)        FPP_SRC_DIR="$(readlink -f "$2")"; shift 2 ;;
        --ccache-seed)        CCACHE_SEED="$(readlink -f "$2")"; shift 2 ;;
        --keep-work)          KEEP_WORK=1; shift ;;
        --print-base-image-url) PRINT_BASE_IMAGE_URL=1; shift ;;
        -h|--help)            usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

#############################################################################
# Validate + derive
#############################################################################
# Resolve the base image URL by parsing rcn-ee's directory listing. Echoes the
# full .img.xz URL on stdout; diagnostics + non-zero on failure. Args:
#   $1 listing parent URL   $2 board prefix   $3 pinned date (or "")   $4 name (or "")
resolve_rcn_image_url() {
    local listing="$1" board="$2" date_dir="$3" name="$4"
    case "$listing" in */) ;; *) listing="${listing}/" ;; esac

    # Candidate dated dirs, newest first. A pinned date narrows to just that one;
    # otherwise we walk rcn-ee's dated builds newest->oldest. rcn-ee populates a
    # new dated dir incrementally, so the newest dir can exist while our board
    # image has not been uploaded into it yet -- fall back to the previous
    # complete build instead of hard-failing.
    local candidates
    if [ -n "$date_dir" ]; then
        candidates="$date_dir"
    else
        # Rows look like href="2026-06-24/".
        candidates="$(wget -qO- "$listing" \
            | grep -oE '"[0-9]{4}-[0-9]{2}-[0-9]{2}/"' \
            | grep -oE '[0-9]{4}-[0-9]{2}-[0-9]{2}' \
            | sort -Vr | uniq)"
        [ -n "$candidates" ] || { echo "resolve: no dated build under $listing" >&2; return 1; }
    fi

    local d found
    for d in $candidates; do
        if [ -n "$name" ]; then
            # Caller pinned the exact filename; trust it in this dated dir.
            found="$name"
        else
            # Anchoring on "<board>-debian-" excludes the *.sha256sum sidecars.
            found="$(wget -qO- "${listing}${d}/" \
                | grep -oE 'href="[^"]+\.img\.xz"' \
                | sed -E 's/^href="//; s/"$//' \
                | grep -E "^${board}-debian-.*\.img\.xz$" \
                | sort -V | uniq | tail -n1)"
        fi
        if [ -n "$found" ]; then
            echo "${listing}${d}/${found}"
            return 0
        fi
        echo "resolve: no ${board}-debian-*.img.xz under ${listing}${d}/ -- trying older build" >&2
    done

    echo "resolve: no ${board}-debian-*.img.xz in any dated build under $listing" >&2
    return 1
}

# Diagnostics go to stderr so --print-base-image-url emits ONLY the URL on stdout.
if [ -z "$BASE_IMAGE_URL" ]; then
    echo "Resolving rcn-ee base image ($( [ -n "$BASE_IMAGE_DATE" ] && echo "date $BASE_IMAGE_DATE" || echo "latest available" ))..." >&2
    BASE_IMAGE_URL="$(resolve_rcn_image_url "$BASE_IMAGE_LISTING" "$BASE_IMAGE_BOARD" "$BASE_IMAGE_DATE" "$BASE_IMAGE_NAME")" || {
        echo "ERROR: failed to resolve base image from $BASE_IMAGE_LISTING" >&2
        echo "       Pass --base-image-url to specify the full image URL directly." >&2
        exit 1
    }
fi

# CI cache-key helper: with the URL resolved, print it and exit. Deliberately
# before the root / --version checks so CI can call it cheaply and unprivileged.
if [ "$PRINT_BASE_IMAGE_URL" = "1" ]; then
    echo "$BASE_IMAGE_URL"
    exit 0
fi

if [ -z "$VERSION" ]; then
    echo "--version is required (e.g. --version 10.0)" >&2
    exit 2
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "This script must be run as root (needs losetup, mount, chroot)." >&2
    exit 1
fi

# When no sha was supplied, fetch rcn-ee's published checksum so the download is
# still integrity-verified even though the exact image was discovered at runtime.
if [ -z "$BASE_IMAGE_SHA256" ]; then
    FETCHED_SHA="$(wget -qO- "${BASE_IMAGE_URL}.sha256sum" 2>/dev/null | awk 'NR==1{print $1}')"
    if [ "${#FETCHED_SHA}" -eq 64 ]; then
        BASE_IMAGE_SHA256="$FETCHED_SHA"
    else
        echo "(warning: could not fetch ${BASE_IMAGE_URL}.sha256sum; download will be unverified)" >&2
    fi
fi

LOCAL_INSTALLER="${FPP_SRC_DIR}/SD/FPP_Install.sh"
if [ ! -f "$LOCAL_INSTALLER" ]; then
    echo "Local FPP_Install.sh not found at $LOCAL_INSTALLER" >&2
    exit 1
fi

if [ "$USE_LOCAL_SRC" = "1" ] && [ ! -d "$FPP_SRC_DIR/.git" ]; then
    echo "--use-local-src requires $FPP_SRC_DIR to be a git checkout" >&2
    exit 1
fi

if [ "$USE_LOCAL_SRC" = "1" ] && [ "$FPPBRANCH" = "master" ]; then
    LOCAL_BRANCH="$(git -C "$FPP_SRC_DIR" rev-parse --abbrev-ref HEAD 2>/dev/null || true)"
    if [ -n "$LOCAL_BRANCH" ] && [ "$LOCAL_BRANCH" != "HEAD" ]; then
        FPPBRANCH="$LOCAL_BRANCH"
    elif [ "$LOCAL_BRANCH" = "HEAD" ]; then
        # Detached HEAD -- rev-parse can't name a branch. This is exactly the
        # state actions/checkout leaves a release-tag build in, and CI run
        # 30107796268 shipped every 10.0-beta image checked out on "master"
        # because this fallback used to just give up here and leave FPPBRANCH
        # at its "master" default. Resolve the tag name instead of guessing.
        LOCAL_TAG="$(git -C "$FPP_SRC_DIR" describe --tags --exact-match 2>/dev/null || true)"
        if [ -n "$LOCAL_TAG" ]; then
            FPPBRANCH="$LOCAL_TAG"
        else
            echo "ERROR: --use-local-src tree at $FPP_SRC_DIR is a detached HEAD not on any tag, and no --branch was given -- refusing to silently default to 'master'." >&2
            exit 1
        fi
    fi
fi

REQUIRED_CMDS=(wget xz parted losetup e2fsck e2label resize2fs fatlabel
               zerofree zip sha256sum mksquashfs rsync gpgv dpkg-deb mkimage dtc "$QEMU_BIN")
for cmd in "${REQUIRED_CMDS[@]}"; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "Missing required command: $cmd" >&2
        exit 1
    fi
done

mkdir -p "$WORK_DIR" "$OUTPUT_DIR"
WORK_DIR="$(readlink -f "$WORK_DIR")"
OUTPUT_DIR="$(readlink -f "$OUTPUT_DIR")"

cat <<EOF
============================================================
FPP Image Build (BBB / am335x armhf)
  FPP version  : $VERSION
  OS version   : $OSVERSION
  Branch       : $FPPBRANCH
  Base image   : $BASE_IMAGE_URL
  Base sha256  : $( [ -n "$BASE_IMAGE_SHA256" ] && echo "$BASE_IMAGE_SHA256" || echo "(unverified)" )
  FPP kernel   : $( [ "$SKIP_KERNEL_UPDATE" = "1" ] && echo "SKIPPED (--skip-kernel-update)" || echo "$FPP_KERNEL_VER ($FPP_KERNEL_URL)" )
  Local installer: $LOCAL_INSTALLER
  Local src    : $( [ "$USE_LOCAL_SRC" = "1" ] && echo "$FPP_SRC_DIR (seeded into /opt/fpp)" || echo "(not used; installer clones from github)" )
  Image size   : ${IMG_SIZE_MB} MiB
  Work dir     : $WORK_DIR
  Output dir   : $OUTPUT_DIR
============================================================
EOF

#############################################################################
# Cleanup trap
#############################################################################
LOOPDEV=""
declare -a MOUNTS=()
ROOT_MNT=""

cleanup() {
    set +e
    local i
    for (( i=${#MOUNTS[@]}-1; i>=0; i-- )); do
        umount "${MOUNTS[$i]}" 2>/dev/null || umount -l "${MOUNTS[$i]}" 2>/dev/null
    done
    if [ -n "$LOOPDEV" ]; then
        losetup -d "$LOOPDEV" 2>/dev/null
    fi
    if [ "$KEEP_WORK" != "1" ] && [ -n "$ROOT_MNT" ] && [ -d "$ROOT_MNT" ]; then
        rmdir "$ROOT_MNT" 2>/dev/null
    fi
}
trap cleanup EXIT

#############################################################################
# 1. Download base image
#############################################################################
cd "$WORK_DIR"

BASE_XZ="$(basename "$BASE_IMAGE_URL")"
BASE_IMG="${BASE_XZ%.xz}"

if [ ! -f "$BASE_XZ" ]; then
    echo "[1/8] Downloading base image..."
    wget -O "${BASE_XZ}.part" "$BASE_IMAGE_URL"
    mv "${BASE_XZ}.part" "$BASE_XZ"
else
    echo "[1/8] Base image already cached: $BASE_XZ"
fi

if [ -n "$BASE_IMAGE_SHA256" ]; then
    echo "      Verifying sha256..."
    echo "${BASE_IMAGE_SHA256}  ${BASE_XZ}" | sha256sum -c -
else
    echo "      (no sha256 provided; skipping verification)"
fi

#############################################################################
# 1b. Pre-fetch FPP kernel deb from host (TLS in chroot under qemu-arm is
#     unreliable -- same family of issues that broke rpi-update self-update).
#############################################################################
FPP_KERNEL_DEB=""
if [ "$SKIP_KERNEL_UPDATE" != "1" ]; then
    FPP_KERNEL_DEB="$(basename "$FPP_KERNEL_URL")"
    if [ ! -f "$WORK_DIR/$FPP_KERNEL_DEB" ]; then
        echo "      Pre-fetching FPP kernel deb on host..."
        wget -O "${FPP_KERNEL_DEB}.part" "$FPP_KERNEL_URL"
        mv "${FPP_KERNEL_DEB}.part" "$FPP_KERNEL_DEB"
    else
        echo "      FPP kernel deb already cached: $FPP_KERNEL_DEB"
    fi
fi

#############################################################################
# 2. Decompress + grow image file
#############################################################################
WORK_IMG="fpp-${PLATFORM_SUFFIX}-v${VERSION}.img"

echo "[2/8] Decompressing and preparing working image..."
rm -f "$WORK_IMG"
xz -dc "$BASE_XZ" > "$WORK_IMG"
CURRENT_BYTES=$(stat -c%s "$WORK_IMG")
TARGET_BYTES=$((IMG_SIZE_MB * 1024 * 1024))
if [ "$TARGET_BYTES" -lt "$CURRENT_BYTES" ]; then
    echo "ERROR: --img-size-mb (${IMG_SIZE_MB}) is smaller than the base" >&2
    echo "       image (~$((CURRENT_BYTES/1024/1024))M). Bump --img-size-mb." >&2
    exit 1
fi
truncate -s "${IMG_SIZE_MB}M" "$WORK_IMG"

#############################################################################
# 3. Grow rootfs partition (p3 on BB layout) + attach loop + resize FS
#############################################################################
echo "[3/8] Growing root partition (p3) to fill image..."
parted -s "$WORK_IMG" resizepart 3 100%

LOOPDEV="$(losetup --show -f -P --direct-io=on "$WORK_IMG" 2>/dev/null)" \
    || LOOPDEV="$(losetup --show -f -P "$WORK_IMG")"
BOOTP="${LOOPDEV}p1"
ROOTP="${LOOPDEV}p3"

for _ in 1 2 3 4 5; do
    [ -b "$BOOTP" ] && [ -b "$ROOTP" ] && break
    sleep 1
done
[ -b "$ROOTP" ] || { echo "Partition device $ROOTP not found" >&2; exit 1; }

echo "      fsck + resize2fs on $ROOTP"
e2fsck -fy "$ROOTP" || true
resize2fs "$ROOTP"

#############################################################################
# 4. Mount + apply pre-boot configuration
#############################################################################
echo "[4/8] Mounting and applying pre-boot configuration..."
ROOT_MNT="$(mktemp -d -t fpp-rootfs.XXXXXX)"
mount "$ROOTP" "$ROOT_MNT"
MOUNTS+=("$ROOT_MNT")
mkdir -p "$ROOT_MNT/boot/firmware"
mount "$BOOTP" "$ROOT_MNT/boot/firmware"
MOUNTS+=("$ROOT_MNT/boot/firmware")

# Disable rcn-ee's first-boot growpart.
rm -f "$ROOT_MNT/etc/bbb.io/growpart"

# Replace stock network configs with FPP's setup.
NET_SRC="${FPP_SRC_DIR}/etc/systemd/network/50-default.network"
if [ -f "$NET_SRC" ]; then
    install -m 0644 "$NET_SRC" "$ROOT_MNT/etc/systemd/network/50-default.network"
fi
rm -f "$ROOT_MNT"/etc/systemd/network/eth0* \
      "$ROOT_MNT"/etc/systemd/network/mlan* \
      "$ROOT_MNT"/etc/systemd/network/wlan*

# sysconf.txt: rcn-ee first-boot reads this to create the user.
{
    echo "user_name=fpp"
    echo "user_password=falcon"
} >> "$ROOT_MNT/boot/firmware/sysconf.txt"

# udev rule for the ASIX USB-Gigabit adapter.
mkdir -p "$ROOT_MNT/etc/udev/rules.d"
cat > "$ROOT_MNT/etc/udev/rules.d/99-asix.rules" <<'UDEV_EOF'
ACTION=="add", SUBSYSTEM=="usb", ATTR{idVendor}=="0b95", ATTR{idProduct}=="1790", ATTR{bConfigurationValue}!="1", ATTR{bConfigurationValue}="1"
UDEV_EOF

# Bluetooth blacklist for BBGW / BBBW (per README.BBB).
mkdir -p "$ROOT_MNT/etc/modprobe.d"
cat > "$ROOT_MNT/etc/modprobe.d/blacklist-bluetooth.conf" <<'BT_EOF'
blacklist bluetooth
blacklist hci_uart
blacklist bnep
BT_EOF

# Stage the FPP kernel deb where the chroot can find it.
if [ -n "$FPP_KERNEL_DEB" ]; then
    install -m 0644 "$WORK_DIR/$FPP_KERNEL_DEB" "$ROOT_MNT/root/$FPP_KERNEL_DEB"
fi

# Writeable resolv.conf for apt/curl in chroot (rcn-ee likely symlinks it).
rm -f "$ROOT_MNT/etc/resolv.conf"
cp -L /etc/resolv.conf "$ROOT_MNT/etc/resolv.conf"

# qemu-user-static for armhf execution.
install -m 0755 "$(command -v "$QEMU_BIN")" "$ROOT_MNT/usr/bin/$QEMU_BIN"

# Bind mounts; /run gets a fresh tmpfs (see Pi script for rationale).
for d in dev dev/pts proc sys; do
    mkdir -p "$ROOT_MNT/$d"
    mount --bind "/$d" "$ROOT_MNT/$d"
    MOUNTS+=("$ROOT_MNT/$d")
done
mkdir -p "$ROOT_MNT/run"
mount -t tmpfs -o mode=755 tmpfs "$ROOT_MNT/run"
MOUNTS+=("$ROOT_MNT/run")

#############################################################################
# 5. Run BBB prep + FPP_Install.sh inside chroot
#############################################################################
echo "[5/8] Staging local FPP_Install.sh into chroot..."
install -m 0700 "$LOCAL_INSTALLER" "$ROOT_MNT/root/FPP_Install.sh"

INSTALLER_EXTRA_ARGS=""
if [ "$USE_LOCAL_SRC" = "1" ]; then
    echo "      Seeding /opt/fpp from $FPP_SRC_DIR ..."
    mkdir -p "$ROOT_MNT/opt/fpp"
    rsync -aH --delete \
        --exclude='/build/' \
        --exclude='/output/' \
        --exclude='**/*.o' \
        --exclude='**/*.so' \
        --exclude='**/*.dylib' \
        --exclude='src/fppd' \
        --exclude='src/fpp' \
        --exclude='src/fppmm' \
        --exclude='src/fppoled' \
        --exclude='src/fsequtils' \
        --exclude='src/fppcapedetect' \
        --exclude='src/fpprtc' \
        --exclude='src/fppinit' \
        --exclude='src/pch/' \
        "${FPP_SRC_DIR}/" "$ROOT_MNT/opt/fpp/"
    INSTALLER_EXTRA_ARGS="--skip-clone"
fi

echo "      Running BBB prep + FPP_Install.sh inside chroot..."
cat > "$ROOT_MNT/tmp/fpp-chroot-install.sh" <<CHROOT_EOF
#!/bin/bash
set -euxo pipefail

export DEBIAN_FRONTEND=noninteractive
export FPP_INSTALL_YES=1
# /sys/class/leds/beaglebone:* autodetection doesn't work in chroot.
export FPPPLATFORM_OVERRIDE="BeagleBone Black"
export FPPIMAGEVER="${OSVERSION}"
export FPPBRANCH="${FPPBRANCH}"

# Locale up front to avoid en_GB regen during apt upgrade.
echo "en_US.UTF-8 UTF-8" > /etc/locale.gen
if [ -f /etc/default/locale ]; then
    echo 'LANG=en_US.UTF-8' > /etc/default/locale
fi
export LANG=en_US.UTF-8

#############################################################################
# Block the BeagleBoard archive's stock kernel from ever being installed.
#
# FPP replaces the kernel with its own PRU/cape-patched build (see the kernel
# step at the end of this script). A stock bone kernel must never land on top
# of it: its postinst runs zz-uenv_txt, which rewrites /boot/uEnv.txt's
# uname_r, so whichever kernel is installed LAST wins the boot no matter what
# FPP put there.
#
# This is not hypothetical -- it shipped as issue #2966. In the 10.1 release
# build the base image carried 6.18.48-bone52 while the archive had moved on
# to 6.18.52-bone54. "apt-get upgrade" correctly kept bbb.io-kernel-6.18-bone
# back (upgrade never installs new packages), but the later "apt-get remove
# --autoremove bbb.io-kernel-tasks" IS allowed to install, so it resolved that
# pending upgrade, pulled in linux-image-6.18.52-bone54 and repointed uEnv.txt
# at it. Every 10.1 BBB image therefore booted a kernel with no PRU patches
# (CONFIG_PRU_REMOTEPROC=m behind a wkup_m3 dependency instead of =y) and no
# PRU-driven cape could start.
#
# The window is open whenever the archive is newer than the base image, which
# is most of the time -- the nightlies only pass because rcn-ee happened to
# have caught up. The pin closes it for good, and stays in the shipped image
# on purpose: an on-device "apt upgrade" hits exactly the same trap.
#############################################################################
mkdir -p /etc/apt/preferences.d
cat > /etc/apt/preferences.d/fpp-kernel-pin <<'PIN_EOF'
# Managed by FPP (SD/build-image-bbb.sh). FPP runs its own PRU-patched kernel;
# installing a stock bone kernel rewrites /boot/uEnv.txt and stops every
# PRU-driven cape from working. Do not remove.
Package: linux-image-*-bone* linux-headers-*-bone*
Pin: release *
Pin-Priority: -1

Package: bbb.io-kernel-* bbb.io-headers-*
Pin: release *
Pin-Priority: -1
PIN_EOF

apt-get update
# rcn-ee/bbbio's gpiod postinst has a buggy guard: it tests
#   getent passwd gpio-monitor   (a typo -- no such user)
# and then unconditionally runs \`useradd ... gpio-manager\`, which aborts with
# exit 9 on UPGRADE because gpio-manager already exists in the base image. That
# kills \`apt-get upgrade\` mid-run. Catch that one failure, drop the stale user,
# and let dpkg reconfigure gpiod (its postinst recreates gpio-manager) so the
# upgrade completes. Remove once bbbio ships a fixed gpiod.
if ! apt-get -y upgrade; then
    echo "FPP - apt upgrade failed; applying gpiod gpio-manager workaround"
    userdel gpio-manager 2>/dev/null || true
    dpkg --configure -a
    apt-get -y upgrade
fi
apt-get -y install wget ca-certificates locales
locale-gen en_US.UTF-8 || true
update-locale LANG=en_US.UTF-8 || true
export LC_ALL=en_US.UTF-8

# Strip BBB-specific bloat per README.BBB. Filter to installed packages.
# cockpit* is the rcn-ee web admin console on :9090 -- pointless for FPP (web
# UI only, no desktop) and only bound to localhost, so purge it.
BB_PURGE_CANDIDATES="bb-code-server libstd-rust-dev rustc docker.io containerd nginx nginx-full nginx-common bb-u-boot-am57xx-evm firmware-nvidia-graphics firmware-intel-graphics cockpit cockpit-ws cockpit-bridge cockpit-system cockpit-packagekit"
# More base-image dev/admin bloat unused by FPP (the dpkg -s filter below skips
# any not present): the full llvm/clang dev stack (~530MB) -- FPP only needs
# clang-format, which keeps its libllvm19/libclang-cpp19 runtime -- plus the
# leftover docker CLI tooling (docker.io/containerd are purged above).
# NOTE: no arm-linux-gnueabihf cross compiler here -- on the 32-bit BBB image
# that is the native toolchain.
# (mesa-vulkan-drivers / samba-ad-provision get pulled back in as deps by
# FPP_Install, so they are purged AFTER it runs -- see POST_PURGE below.)
BB_PURGE_CANDIDATES="\$BB_PURGE_CANDIDATES llvm-19 llvm-19-dev llvm-19-runtime llvm-19-linker-tools clang-19 clang-tools-19 libclang-rt-19-dev libclang-common-19-dev docker-cli docker-buildx docker-compose"
BB_PURGE_INSTALLED=""
for pkg in \$BB_PURGE_CANDIDATES; do
    if dpkg -s "\$pkg" >/dev/null 2>&1; then
        BB_PURGE_INSTALLED="\$BB_PURGE_INSTALLED \$pkg"
    fi
done
if [ -n "\$BB_PURGE_INSTALLED" ]; then
    apt-get remove -y --autoremove --purge \$BB_PURGE_INSTALLED
fi

cd /root
/root/FPP_Install.sh --img --yes --branch ${FPPBRANCH} ${INSTALLER_EXTRA_ARGS}

# Reclaim /opt/source: the base image keeps a device-tree build tree per kernel
# series plus assorted vendor sources. Two things under here have to survive:
#   dtb-<series>.x    capes/drivers/*/Makefile compiles the overlays with
#                     -I/opt/source/dtb-<series>.x/include (DTD_BASE in
#                     capes/drivers/bbb/Makefile). Keeping it only until
#                     FPP_Install has run is not enough -- an on-device rebuild
#                     needs the same include paths, so it ships in the image.
#
# Which series to keep is read back out of the Makefiles rather than hardcoded:
# they are what moves to a new kernel series, and a hand-maintained name list is
# how this went wrong before (the original globs were written for the pre-".x"
# names and had quietly stopped matching anything). An empty lookup keeps every
# dtb-* tree -- this cleanup should fail fat, never broken.
if [ -d /opt/source ]; then
    DTB_KEEP="\$(grep -rhoE '/opt/source/dtb-[0-9.]+x' /opt/fpp/capes/drivers 2>/dev/null | sed 's|.*/||' | sort -u | tr '\n' ' ')"
    if [ -z "\$DTB_KEEP" ]; then
        echo "FPP - WARNING: no /opt/source/dtb-*.x reference found under capes/drivers;"
        echo "FPP -          keeping every dtb-* tree rather than risk breaking an overlay build"
        DTB_KEEP="\$(find /opt/source -mindepth 1 -maxdepth 1 -name 'dtb-*' -printf '%f ')"
    fi
    KEEP_SRC="\$DTB_KEEP"
    echo "FPP - Reclaiming /opt/source, keeping: \$KEEP_SRC"
    find /opt/source -mindepth 1 -maxdepth 1 -printf '%f\n' | while read -r entry; do
        case " \$KEEP_SRC " in
            *" \$entry "*) continue ;;
        esac
        rm -rf "/opt/source/\$entry"
    done
fi

# Purge packages that FPP_Install pulls back in as (recommended) deps but that
# a headless FPP has no use for. Done here, after the install, because the
# pre-install BB_PURGE above runs before these get dragged in. dpkg -s filter
# keeps it safe if a name isn't present.
#   mesa-vulkan-drivers -- Vulkan ICD; FPP video is GStreamer/GL, no Vulkan
#   samba-ad-provision  -- Samba AD domain-controller tooling; FPP only file-shares
POST_PURGE="mesa-vulkan-drivers samba-ad-provision"
POST_PURGE_INSTALLED=""
for pkg in \$POST_PURGE; do
    if dpkg -s "\$pkg" >/dev/null 2>&1; then
        POST_PURGE_INSTALLED="\$POST_PURGE_INSTALLED \$pkg"
    fi
done
if [ -n "\$POST_PURGE_INSTALLED" ]; then
    apt-get remove -y --autoremove --purge \$POST_PURGE_INSTALLED
fi

# FPP_Install.sh replaces /etc/resolv.conf with a symlink to
# /run/systemd/resolve/resolv.conf near its end. In our chroot /run is a
# fresh tmpfs and systemd-resolved never ran -- the symlink dangles and
# DNS breaks for anything that comes after. Restore working DNS for the
# apt-get operations in the kernel step below; step 6 blanks this out
# before the image is finalized.
rm -f /etc/resolv.conf
cat > /etc/resolv.conf <<'RESOLV_EOF'
nameserver 8.8.8.8
nameserver 1.1.1.1
RESOLV_EOF

#############################################################################
# Install FPP-patched kernel.
#
# Done AS THE VERY LAST STEP of the chroot install, after FPP_Install.sh has
# finished all of its apt activity -- earlier ordering let FPP_Install.sh's
# apt-get install silently reinstate a stock kernel via package dependencies
# (bbb.io-kernel-tasks et al), shipping images with the wrong kernel.
#
# "Last step" alone was not enough, which is how #2966 shipped: the apt calls
# IN THIS BLOCK reinstated a stock kernel after the FPP one was already in
# place, and its postinst repointed /boot/uEnv.txt at itself. So this block:
#   * leans on the apt pin written at the top of this script, which stops any
#     stock kernel from being installed at all;
#   * takes the kernel version from the .deb instead of guessing it by sorting
#     /lib/modules (uname -r returns the HOST kernel under qemu);
#   * purges every non-FPP kernel by RE-SCANNING /lib/modules after all apt
#     activity rather than from a snapshot taken before it -- a snapshot
#     cannot see a kernel that apt installs later, and that is precisely the
#     one that got left behind;
#   * writes /boot/uEnv.txt itself, last, and fails the build if the image
#     would boot anything other than the FPP kernel.
#############################################################################
if [ "${SKIP_KERNEL_UPDATE}" != "1" ] && [ -f "/root/${FPP_KERNEL_DEB}" ]; then
    echo "FPP - Installing FPP-patched kernel ${FPP_KERNEL_VER}"

    # The package name carries the kernel version proper
    # ("linux-image-7.1.6-fpp17" -> "7.1.6-fpp17"); FPP_KERNEL_VER also
    # carries the deb revision, so it cannot be used as-is.
    FPP_KV=\$(dpkg-deb -f "/root/${FPP_KERNEL_DEB}" Package 2>/dev/null | sed 's/^linux-image-//') || true
    if [ -z "\$FPP_KV" ]; then
        echo "ERROR: could not read the kernel version out of ${FPP_KERNEL_DEB}" >&2
        exit 1
    fi

    dpkg -i "/root/${FPP_KERNEL_DEB}"
    rm -f "/root/${FPP_KERNEL_DEB}"

    # bbb.io-kernel-tasks exists only to drag stock kernels in via apt.
    apt-get remove -y --purge --autoremove bbb.io-kernel-tasks 2>/dev/null || true

    if [ ! -d "/lib/modules/\$FPP_KV" ]; then
        echo "ERROR: /lib/modules/\$FPP_KV missing after dpkg -i" >&2
        exit 1
    fi
    echo "FPP - New kernel: \$FPP_KV"

    for OLD_KV in \$(ls -1 /lib/modules/ 2>/dev/null || true); do
        [ "\$OLD_KV" = "\$FPP_KV" ] && continue
        echo "FPP - Removing old kernel: \$OLD_KV"
        apt-get remove -y --purge --autoremove "linux-image-\$OLD_KV" 2>/dev/null || true
        apt-get remove -y --purge --autoremove "linux-headers-\$OLD_KV" 2>/dev/null || true
        rm -rf "/lib/modules/\$OLD_KV"
        rm -rf "/boot/dtbs/\$OLD_KV"
        rm -f "/boot/vmlinuz-\$OLD_KV" "/boot/System.map-\$OLD_KV" "/boot/config-\$OLD_KV"
    done

    # The bbb.io-* metapackages are what pull a stock kernel back in on the
    # next apt run. Enumerated via dpkg-query because apt-get treats an
    # unmatched name as a REGEX, where "bbb.io-kernel-*" would not mean what
    # it looks like it means.
    BBIO_KERNEL_PKGS=\$(dpkg-query -W -f='\${Package}\n' 'bbb.io-kernel-*' 'bbb.io-headers-*' 2>/dev/null | tr '\n' ' ') || true
    if [ -n "\$BBIO_KERNEL_PKGS" ]; then
        apt-get remove -y --purge --autoremove \$BBIO_KERNEL_PKGS 2>/dev/null || true
    fi

    rm -rf /boot/initrd.img*

    # Whoever writes /boot/uEnv.txt last wins the boot, and that is not
    # necessarily us -- a kernel postinst/postrm anywhere above may have had
    # the final say. Assert it rather than assume it. Only the uname_r line is
    # touched; FPP_Install.sh owns the overlay and cmdline entries.
    if grep -q '^uname_r=' /boot/uEnv.txt; then
        sed -i "s|^uname_r=.*|uname_r=\$FPP_KV|" /boot/uEnv.txt
    else
        echo "uname_r=\$FPP_KV" >> /boot/uEnv.txt
    fi

    BOOT_KV=\$(sed -n 's/^uname_r=//p' /boot/uEnv.txt)
    STRAY_KV=\$(ls -1 /lib/modules/ 2>/dev/null | grep -v "^\$FPP_KV\\\$" || true)
    if [ "\$BOOT_KV" != "\$FPP_KV" ] || [ -n "\$STRAY_KV" ]; then
        echo "ERROR: this image would not boot the FPP kernel" >&2
        echo "       uEnv.txt uname_r : \$BOOT_KV (want \$FPP_KV)" >&2
        echo "       stray kernels    : \$STRAY_KV" >&2
        exit 1
    fi
    echo "FPP - /boot/uEnv.txt boots \$FPP_KV"

    # Handed to the host-side gate that runs once the chroot exits.
    echo "\$FPP_KV" > /tmp/fpp-installed-kernel

    # Remove the blacklist of the rtw88 drivers as we don't have the out-of-tree drivers
    # as part of our kernel
    rm -f /etc/modprobe.d/rtw88.conf
fi

# Finalization (mirrors SD/README.BBB post-install cleanup)
apt-get clean
journalctl --flush --rotate --vacuum-time=1s || true
rm -f /home/fpp/.bash_history
rm -f /home/fpp/media/settings
rm -rf /home/fpp/media/config/backups/*
rm -f /home/fpp/media/config/*
rm -f /home/fpp/media/logs/*
rm -rf /home/fpp/media/tmp/*
rm -rf /home/fpp/media/crashes/*
rm -rf /home/fpp/media/upload/*
rm -f /var/log/* 2>/dev/null || true
rm -f /etc/ssh/*key*
rm -f /root/.bash_history
# machine-id is FPP's last-resort fallback UUID source (used only when no
# hardware serial exists), so it must be unique per device. systemd seeds it from
# /var/lib/dbus/machine-id when that's a real file, so a baked-in value would be
# shared by every device flashed from the image; symlink the dbus id and reset
# /etc/machine-id so a fresh, unique one is generated on each first boot.
rm -f /var/lib/dbus/machine-id
ln -sf /etc/machine-id /var/lib/dbus/machine-id
echo "uninitialized" > /etc/machine-id
CHROOT_EOF
chmod +x "$ROOT_MNT/tmp/fpp-chroot-install.sh"

. "$SCRIPT_DIR/image-ccache.sh"
start_ccache "$ROOT_MNT/root/.cache/ccache" "$CCACHE_SEED"

chroot "$ROOT_MNT" /tmp/fpp-chroot-install.sh

finish_ccache chroot "$ROOT_MNT"

rm -f "$ROOT_MNT/tmp/fpp-chroot-install.sh"

#############################################################################
# 5a. Gate: the image must boot FPP's kernel.
#
# The chroot step asserts this too, but repeat it from out here so a
# regression cannot hide behind a chroot step that was skipped, exited early,
# or had its output swallowed. Issue #2966 shipped a BBB image whose
# /boot/uEnv.txt pointed at a stock kernel with no PRU patches; this is the
# check that should have failed that build instead of releasing it.
#############################################################################
if [ "$SKIP_KERNEL_UPDATE" != "1" ]; then
    KERNEL_STAMP="$ROOT_MNT/tmp/fpp-installed-kernel"
    EXPECT_KV="$(cat "$KERNEL_STAMP" 2>/dev/null || true)"
    rm -f "$KERNEL_STAMP"

    BOOT_KV="$(sed -n 's/^uname_r=//p' "$ROOT_MNT/boot/uEnv.txt" 2>/dev/null || true)"

    MOD_DIR="$ROOT_MNT/usr/lib/modules"
    [ -d "$MOD_DIR" ] || MOD_DIR="$ROOT_MNT/lib/modules"
    STRAY_KV="$(ls -1 "$MOD_DIR" 2>/dev/null | grep -v "^${EXPECT_KV}\$" || true)"

    if [ -z "$EXPECT_KV" ] || [ "$BOOT_KV" != "$EXPECT_KV" ] || [ -n "$STRAY_KV" ]; then
        echo "ERROR: image does not boot the FPP kernel -- refusing to ship it." >&2
        echo "       expected kernel  : ${EXPECT_KV:-<chroot installed none>}" >&2
        echo "       uEnv.txt uname_r : ${BOOT_KV:-<none>}" >&2
        echo "       stray kernels    : ${STRAY_KV:-none}" >&2
        exit 1
    fi
    echo "[5a/8] Kernel check OK: image boots ${EXPECT_KV}"
fi

#############################################################################
# 5b. Capture the populated ccache so the workflow can attach it to the
# release tag. On upgrade, devices download ccache-<suffix>.tar.gz for the
# matching release and merge it in to make on-device rebuilds fast. Stored in
# XDG layout so it extracts straight into /root/.cache/ccache.
#############################################################################
if [ -d "$ROOT_MNT/root/.cache/ccache" ]; then
    echo "Creating ccache tarball: ccache-${PLATFORM_SUFFIX}.tar.gz"
    tar -czf "$OUTPUT_DIR/ccache-${PLATFORM_SUFFIX}.tar.gz" \
        -C "$ROOT_MNT/root/.cache/ccache" .
fi

#############################################################################
# 6. Mark first-boot expand + strip qemu binary.
# IMPORTANT: BBB looks for fpp_expand_rootfs in /boot/ (rootfs path), not
# /boot/firmware/ -- different from Pi/BB64.
#############################################################################
echo "[6/8] Marking first-boot expand and stripping build artifacts..."
touch "$ROOT_MNT/boot/fpp_expand_rootfs"
rm -f "$ROOT_MNT/usr/bin/$QEMU_BIN"
# Record the base image this was built from. The rcn-ee filename is no longer a
# fixed value in this script (it is discovered from the rolling listing), so
# stamp it next to /etc/fpp/rfs_version for traceability on the device.
mkdir -p "$ROOT_MNT/etc/fpp"
echo "$BASE_XZ" > "$ROOT_MNT/etc/fpp/base_image_name"

# A common support case is the BBB image written to a card and put in a
# PocketBeagle 2, which then does nothing at all and looks dead. Give the PB2
# something to boot: its bootloader on the FAT partition, plus a boot.scr that
# makes its u-boot flash the four user LEDs forever and print a message on the
# serial console.
#
# The BBB is not disturbed. Its ROM finds MLO in the raw area before the first
# partition and never reads the FAT files. Its u-boot's distro boot does run
# boot.scr from the bootable p1, so the script is gated on the PB2's
# board_name; on a BBB it falls through and the legacy /boot/uEnv.txt boot
# carries on as before.
#
# Do NOT use a uEnv.txt here, though both u-boots would read it: FPP finds its
# boot config by probing /boot/firmware/uEnv.txt before /boot/uEnv.txt
# (FPPBOOTDIR in scripts/common, findBootConfigFile() in CapeUtils), so a
# BBB would edit the decoy. Nor extlinux/: the BBB u-boot would try to boot it.
#
# The bootloader comes from rcn-ee's arm64 repo. Its InRelease is verified
# against the rcn-ee keyring shipped in the base image, then the Packages
# index and the .deb against the hashes it signs.
echo "      Adding PocketBeagle 2 wrong-image indicator to the FAT partition"
PB2_DIR="$WORK_DIR/pb2-uboot"
rm -rf "$PB2_DIR"
mkdir -p "$PB2_DIR"
PB2_KEYRINGS=()
for k in "$ROOT_MNT"/usr/share/keyrings/rcn-ee-*-archive-keyring.gpg; do
    [ -f "$k" ] && PB2_KEYRINGS+=(--keyring "$k")
done
[ ${#PB2_KEYRINGS[@]} -gt 0 ] || { echo "ERROR: no rcn-ee archive keyring in the base image" >&2; exit 1; }
wget -q -O "$PB2_DIR/InRelease" "$PB2_UBOOT_REPO/dists/trixie/InRelease"
gpgv "${PB2_KEYRINGS[@]}" --output "$PB2_DIR/Release" "$PB2_DIR/InRelease" 2>/dev/null \
    || { echo "ERROR: $PB2_UBOOT_REPO InRelease signature did not verify" >&2; exit 1; }
PB2_PKGS_SHA="$(awk '/^SHA256:/{f=1;next} /^[^ ]/{f=0} f && $3=="main/binary-arm64/Packages.gz"{print $1}' "$PB2_DIR/Release")"
wget -q -O "$PB2_DIR/Packages.gz" "$PB2_UBOOT_REPO/dists/trixie/main/binary-arm64/Packages.gz"
echo "$PB2_PKGS_SHA  $PB2_DIR/Packages.gz" | sha256sum -c --quiet
PB2_DEB_PATH="" PB2_DEB_SHA=""
read -r PB2_DEB_PATH PB2_DEB_SHA < <(zcat "$PB2_DIR/Packages.gz" | awk -v p="$PB2_UBOOT_PKG" '
    /^Package: /{f=($2==p)} f&&/^Filename: /{fn=$2} f&&/^SHA256: /{s=$2}
    /^$/{if(fn!=""&&s!=""){print fn, s; exit} f=0}
    END{if(fn!=""&&s!="")print fn, s}') || true
[ -n "$PB2_DEB_PATH" ] || { echo "ERROR: $PB2_UBOOT_PKG not found in $PB2_UBOOT_REPO" >&2; exit 1; }
wget -q -O "$PB2_DIR/pkg.deb" "$PB2_UBOOT_REPO/$PB2_DEB_PATH"
echo "$PB2_DEB_SHA  $PB2_DIR/pkg.deb" | sha256sum -c --quiet
dpkg-deb -x "$PB2_DIR/pkg.deb" "$PB2_DIR/x"
for f in tiboot3.bin tispl.bin u-boot.img; do
    install -m 0644 "$PB2_DIR/x/opt/u-boot/$PB2_UBOOT_PKG/$f" "$ROOT_MNT/boot/firmware/$f"
done
cat > "$PB2_DIR/boot.cmd" <<'PB2_SCR_EOF'
if test "${board_name}" = "pocketbeagle2"; then
    echo
    echo "*** This SD card holds the FPP BeagleBone Black (32-bit) image. ***"
    echo "*** PocketBeagle 2 needs the FPP BB64 image. ***"
    while true; do
        led led-1 on; led led-2 off; led led-3 on; led led-4 off; sleep 0.2
        led led-1 off; led led-2 on; led led-3 off; led led-4 on; sleep 0.2
    done
fi
PB2_SCR_EOF
# A FIT, not a legacy (mkimage -T script) image: the PB2's u-boot is built
# without legacy image support and rejects one with "Wrong image format for
# source command". The BBB's u-boot takes the FIT as well.
cat > "$PB2_DIR/boot.its" <<'PB2_ITS_EOF'
/dts-v1/;

/ {
	description = "PB2 wrong-image indicator";
	#address-cells = <1>;

	images {
		default = "pb2";
		pb2 {
			description = "PB2 wrong-image indicator";
			data = /incbin/("boot.cmd");
			type = "script";
			arch = "arm";
			compression = "none";
			hash-1 {
				algo = "sha256";
			};
		};
	};

	configurations {
		default = "conf";
		conf {
			description = "PB2 wrong-image indicator";
			script = "pb2";
		};
	};
};
PB2_ITS_EOF
( cd "$PB2_DIR" && mkimage -f boot.its boot.scr >/dev/null )
install -m 0644 "$PB2_DIR/boot.scr" "$ROOT_MNT/boot/firmware/boot.scr"
echo "      PB2 bootloader: $PB2_DEB_PATH"
# Restore the /etc/resolv.conf -> systemd-resolved symlink for the booted
# image. Leaving it as a static (empty) file means anything that reads
# /etc/resolv.conf directly gets no nameservers; getaddrinfo() still works via
# nss-resolve, masking the problem (GitHub #2675). systemd-resolved does NOT
# create this symlink itself. Matches FPP_Install.sh's finalize_image_post_build().
rm -f "$ROOT_MNT/etc/resolv.conf"
ln -sf /run/systemd/resolve/resolv.conf "$ROOT_MNT/etc/resolv.conf"

#############################################################################
# 7. Drop chroot binds before squashfs
#############################################################################
echo "[7/8] Dropping chroot bind mounts before squashfs/zerofree..."
for (( i=${#MOUNTS[@]}-1; i>=2; i-- )); do
    umount "${MOUNTS[$i]}" || umount -l "${MOUNTS[$i]}" || true
done
MOUNTS=("${MOUNTS[0]}" "${MOUNTS[1]}")

if [ "$SKIP_FPPOS" != "1" ]; then
    echo "[7b/8] Building .fppos squashfs (this takes a LONG time)..."
    FPPOS="$OUTPUT_DIR/${PLATFORM_SUFFIX}-${VERSION}_${OSVERSION}.fppos"
    rm -f "$FPPOS"
    # The PocketBeagle 2 indicator (step 6) is only for a fresh card put in the
    # wrong board; keep it out of the .fppos so an OS upgrade doesn't copy it
    # onto every BBB. -e must be last: it takes the rest of the arguments.
    mksquashfs "$ROOT_MNT" "$FPPOS" -b 512K -comp xz -noappend \
        -e boot/firmware/tiboot3.bin boot/firmware/tispl.bin \
           boot/firmware/u-boot.img boot/firmware/boot.scr
else
    echo "[7b/8] Skipping .fppos generation (SKIP_FPPOS=1)"
    FPPOS=""
fi

#############################################################################
# 8. Unmount remaining, zerofree, package
#############################################################################
echo "[8/8] Unmounting, zeroing free blocks, and packaging..."
for (( i=${#MOUNTS[@]}-1; i>=0; i-- )); do
    umount "${MOUNTS[$i]}"
done
MOUNTS=()

zerofree -v "$ROOTP"

losetup -d "$LOOPDEV"
LOOPDEV=""

OUT_IMG="FPP-v${VERSION}-${PLATFORM_SUFFIX}.img"
mv -f "$WORK_IMG" "$OUTPUT_DIR/$OUT_IMG"
if [ "$SKIP_ZIP" != "1" ]; then
    ( cd "$OUTPUT_DIR" && rm -f "${OUT_IMG}.zip" && zip -9 "${OUT_IMG}.zip" "$OUT_IMG" )
fi

cat <<EOF

============================================================
Build complete.

EOF
if [ "$SKIP_ZIP" != "1" ]; then
    echo "  Flashable image : $OUTPUT_DIR/${OUT_IMG}.zip"
fi
echo "  Raw image       : $OUTPUT_DIR/${OUT_IMG}"
if [ -n "$FPPOS" ]; then
    echo "  OS update image : $FPPOS"
fi
echo "============================================================"

if [ "$KEEP_WORK" != "1" ]; then
    echo "Cleaning work dir (set --keep-work to retain)..."
    rm -f "$WORK_DIR/$WORK_IMG"
fi
