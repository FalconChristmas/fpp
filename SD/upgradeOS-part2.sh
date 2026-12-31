#!/bin/bash

. /opt/fpp/scripts/common
. /opt/fpp/scripts/functions

# common and functions come from the image, which may be older than this script
# (part1 runs the box's copy on some downgrades, and with keepOptFPP). Images
# before FPP 10.0 have no logStage.
type logStage >/dev/null 2>&1 || logStage() { echo "===== $1 ====="; }

cd /

# Keep copying if the browser that started the upgrade goes away. Before FPP 10.2
# the page dies with it, and before 10.0 rsync's next line of output then killed the
# copy half way.
# tee drops the dead output and reads on; it needs /dev/null as a second one, as
# it stops when it has none left.
exec > >(trap '' PIPE; exec tee --output-error=warn /dev/null 2>/dev/null) 2>&1
OUTPUT_TEE=$!
# Let it finish before part1 unmounts the image it runs from, 10 seconds at most.
finishOutput() {
    exec >&- 2>&-
    for ((i = 0; i < 100; i++)); do
        kill -0 "${OUTPUT_TEE}" || break
        sleep 0.1
    done
}
trap finishOutput EXIT

# Refuse an image built for a different CPU architecture, before anything is
# copied. This runs chrooted into the image, so / is the image and /mnt is the
# live system. upgradeOS-part1.sh is the copy shipped with the system being
# upgraded, and the ones from before FPP 10 neither compare architectures nor
# check this script's exit status. On a 64-bit kernel with a 32-bit userland,
# a Pi64 image still gets this far, and without this check the copy would put
# the 64-bit OS over the 32-bit one. The ELF machine of the shell is the ground
# truth here, unlike /etc/fpp/arch, which images from before FPP 10 do not have.
#
# This cannot catch the case where the kernel cannot run the image at all (a
# 64-bit image on a 32-bit kernel): there, this script never starts, and only
# part1 can report the failure.
elfMachine() {
    case "$(od -An -tx1 -j18 -N2 "$1" 2>/dev/null | tr -d ' \n')" in
        2800) echo "32-bit ARM" ;;
        b700) echo "64-bit ARM" ;;
        3e00) echo "x86-64" ;;
        "") ;;
        *) echo "ELF machine $(od -An -tx1 -j18 -N2 "$1" | tr -d ' \n')" ;;
    esac
}
IMAGEARCH=$(elfMachine /bin/bash)
SYSTEMARCH=$(elfMachine /mnt/bin/bash)
if [ -n "${IMAGEARCH}" ] && [ -n "${SYSTEMARCH}" ] && [ "${IMAGEARCH}" != "${SYSTEMARCH}" ]; then
    echo "ERROR: this OS image is for ${IMAGEARCH}, but this system runs ${SYSTEMARCH}."
    echo "ERROR: the upgrade was NOT applied. Nothing was copied; the current OS is unchanged."
    echo "ERROR: download the .fppos for this system's architecture and try again."
    exit 1
fi

# A failed copy must not end in a reboot into a half-written OS: finish, then exit 2.
# Each rsync is grouped in { } so the "wait $!" after it waits for its tee.
COPY_FAILED=""

# Marker for the web UI's banner (www/menu.inc) until a copy succeeds:
# "<image rfs_version>\t<what failed, or interrupted>\t<boot_id>\t<pid>". The boot_id
# (part1 binds /proc) tells the banner whether the box has rebooted since; the pid
# whether this copy is still running.
COPY_FAILED_MARKER=/mnt/etc/fpp/fppos_copy_failed
COPY_FAILED_BEFORE=$(cat "${COPY_FAILED_MARKER}" 2>/dev/null)
IMAGE_VERSION=$(head -n 1 /etc/fpp/rfs_version 2>/dev/null)
BOOT_ID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
# Written beside it and renamed, so the web UI never reads a half-written line.
writeMarkerLine() {
    mkdir -p /mnt/etc/fpp
    printf '%s\n' "$1" > "${COPY_FAILED_MARKER}.tmp" && mv -f "${COPY_FAILED_MARKER}.tmp" "${COPY_FAILED_MARKER}"
}
writeCopyMarker() {
    writeMarkerLine "$(printf '%s\t%s\t%s\t%s' "${IMAGE_VERSION:-unknown}" "$1" "${BOOT_ID}" "$$")"
}
writeCopyMarker interrupted

# The boot_id a complete copy was made in: until it changes, the web UI's banner
# (www/menu.inc) asks for a restart, which the page of FPP before 10.2 never does
# once its browser is gone. Its own file, as FPP 10.6 would call it a failed copy.
COPIED_MARKER=/mnt/etc/fpp/fppos_copied
rm -f "${COPIED_MARKER}"

# What rsync prints when something was not copied; what a FAT boot copy prints anyway.
COPY_ERR_LINES='^rsync: |could not make way|cannot delete|failed verification'
COPY_FAT_NOISE='^rsync: (\[[A-Za-z]+\] )?((chown|lchown|chgrp|symlink) ".*failed|failed to set (permissions|times) on ".*): Operation not permitted \(1\)$|^rsync: (\[[A-Za-z]+\] )?((rsync_xal_set: )?lsetxattr|set_acl: sys_acl_set_file)\(.*Operation not supported \(95\)$'

# A mount point (USB stick under /opt) the image lacks: rsync cannot delete it, rightly.
COPY_BUSY_MOUNT='^rsync: (\[[A-Za-z]+\] )?delete_file: rmdir\(.*\) failed: Device or resource busy \(16\)$'

# checkCopy <what> <rsync rc> <error file> [strict]: rc 0/24 pass; rc 23 passes
# only if every error line is a busy mount point or (unless strict) FAT noise.
checkCopy() {
    local what="$1" rc="$2" errs="$3" strict="$4" harmless="${COPY_FAT_NOISE}|${COPY_BUSY_MOUNT}"
    [ -n "${strict}" ] && harmless="${COPY_BUSY_MOUNT}"
    [ "${rc}" -eq 0 ] || [ "${rc}" -eq 24 ] && return 0
    if [ "${rc}" -eq 23 ] && \
       grep -qE "${COPY_ERR_LINES}" "${errs}" 2>/dev/null && \
       ! grep -E "${COPY_ERR_LINES}" "${errs}" | grep -qvE "${harmless}"; then
        grep -E "${COPY_BUSY_MOUNT}" "${errs}" | sed -E 's/.*rmdir\((.*)\) failed.*/NOTE: \1 is a mount point; left as it is/'
        return 0
    fi
    echo "ERROR: copying the ${what} failed (rsync rc=${rc})"
    COPY_FAILED="${COPY_FAILED:+${COPY_FAILED}, }${what}"
}

logStage "Updating boot filesystem"
echo "Running rsync to update boot file system:"

# User-supplied inputs that live on the boot partition. fppinit's
# handleBootPartition() (src/boot/FPPINIT_Config.cpp) runs <bootDir>/fpp_boot.sh
# on every boot and copies <bootDir>/fpp/ into the media directory, so both are
# the user's files, not ours -- neither ships in the image. They must survive an
# OS upgrade. rsync applies --exclude on the receiving side as a protect rule
# too (we deliberately do not pass --delete-excluded), so listing them here
# keeps --delete from throwing them away.
#
# Both bootDir spellings are covered because fppinit selects /boot/firmware
# whenever that directory merely EXISTS -- which is true on the BeagleBone
# Black, where the boot files themselves still live in /boot. Paths are
# anchored with a leading / so they match at the transfer root (/boot/) only.
BOOT_KEEP=(--exclude=/fpp/ --exclude=/fpp_boot.sh
           --exclude=/firmware/fpp/ --exclude=/firmware/fpp_boot.sh
           # The image's first-boot "grow the root partition" marker: on an
           # upgrade, fppinit would re-partition the card the next boot.
           --exclude=/fpp_expand_rootfs --exclude=/firmware/fpp_expand_rootfs)

case "${FPPPLATFORM}" in
    "Raspberry Pi"|"BeagleBone 64")
        # Both Trixie-era Pi and BB64 use /boot/firmware as the FAT boot
        # mount. The old system being upgraded may still be on the older
        # /boot layout, so detect and remount if needed.
        ROOTDEV=$(findmnt -T /mnt | tail -n 1 | awk '{print $2}')
        # Use findmnt to avoid the ambiguous `mount | grep /boot` (which
        # could match unrelated lines inside the chroot).
        OLD_BOOT_AT_ROOT=false
        if findmnt -n /mnt/boot/firmware >/dev/null 2>&1; then
            BOOTMOUNTDEV=$(findmnt -n -o SOURCE /mnt/boot/firmware)
        elif findmnt -n /mnt/boot >/dev/null 2>&1; then
            BOOTMOUNTDEV=$(findmnt -n -o SOURCE /mnt/boot)
            OLD_BOOT_AT_ROOT=true
        else
            echo "ERROR: could not locate the old boot partition at /mnt/boot or /mnt/boot/firmware"
            # nothing was copied: put back what an earlier run left
            if [ -n "${COPY_FAILED_BEFORE}" ]; then
                writeMarkerLine "${COPY_FAILED_BEFORE}"
            else
                rm -f "${COPY_FAILED_MARKER}"
            fi
            exit 1
        fi

        if $OLD_BOOT_AT_ROOT; then
            echo "Remounting old boot partition from /mnt/boot to /mnt/boot/firmware"
            umount /mnt/boot
            mkdir -p /mnt/boot/firmware
            mount "${BOOTMOUNTDEV}" /mnt/boot/firmware
        fi

        # Deliberately NO -x here. /mnt/boot/firmware is the FAT boot
        # partition -- a different filesystem from /mnt/boot -- and rsync's
        # --one-file-system also stops its *deletion* recursion at the
        # receiving side's mount points. With -x, --delete-before silently
        # did nothing at all inside the boot partition, so stale files there
        # survived every upgrade forever.
        #
        # That is how a leftover kernel image bricked the web UI: the Pi
        # firmware picks the kernel to boot by filename and prefers
        # kernel_2712.img over kernel8.img. FPP ships only kernel8.img and
        # only its matching /lib/modules tree, so a kernel_2712.img left
        # behind by raspi-firmware's kernel postinst hook (images from
        # before /etc/default/raspi-firmware pinned KERNEL=none) makes the
        # upgraded box boot a stock Debian kernel with no modules at all --
        # no ipv6, so apache dies on "Listen [::]:80", and no zram, so boot
        # stalls 90s on a dev-zram0.device timeout.
        #
        # The source side does not need -x: /boot inside the mounted image
        # has no submounts.
        { rsync --outbuf=N -aAXvc /boot/ /mnt/boot/ --delete-before "${BOOT_KEEP[@]}"; } 2> >(tee /tmp/rsync-boot.err >&2)
        BOOTRC=$?
        wait $!
        checkCopy "boot partition" ${BOOTRC} /tmp/rsync-boot.err

        if $OLD_BOOT_AT_ROOT; then
            echo "Adjusting /etc/fstab: /boot -> /boot/firmware"
            sed -e "s# /boot # /boot/firmware #" -i /mnt/etc/fstab
        fi

        # Pi uses cmdline.txt; BB64 uses extlinux.conf (updated later).
        # Match end-of-line as well as trailing space: cmdline.txt is a single
        # line and root= is often its last token.
        if [ "${FPPPLATFORM}" = "Raspberry Pi" ]; then
            sed -i "s|root=/dev/[a-zA-Z0-9]* |root=${ROOTDEV} |g" /mnt/boot/firmware/cmdline.txt
            sed -i "s|root=/dev/[a-zA-Z0-9]*\$|root=${ROOTDEV}|" /mnt/boot/firmware/cmdline.txt
        fi
        ;;
    *)
        # BeagleBone Black. Three layouts are in the field, so this assumes
        # nothing about where /boot/firmware is or whether it is a mount:
        #   older images -- no /boot/firmware at all; boot files in /boot.
        #   some images  -- /boot/firmware exists as an empty stub DIRECTORY
        #                   while the board still boots from /boot.
        #   newer images -- /boot/firmware is a real (small, ~36M) FAT mount.
        # Testing for the directory therefore proves nothing; only findmnt does,
        # which is what upgradeOS-part1.sh already uses to pick BOOTMOUNT.
        #
        # Unlike the Pi, that FAT partition is NOT where the kernel lives: on
        # the newer images vmlinuz, uEnv.txt and dtbs/ are still in /boot on the
        # root filesystem, and the FAT holds the Beagle presentation files
        # (ID.txt, START.HTM, services/) plus sysconf.txt.
        #
        # No -x, same reason as the Pi branch above: where /boot/firmware IS a
        # separate filesystem, --one-file-system also stops rsync's deletion
        # recursion at that mount point on the receiving side, silently turning
        # --delete into a no-op there. Where it is not, -x was doing nothing
        # anyway. Deleting is safe because the image is a superset: the .fppos
        # is built with that FAT partition still mounted (it is MOUNTS[1] in
        # build-image-bbb.sh, which the pre-mksquashfs unmount loop skips), so
        # sysconf.txt and friends are inside the image.
        #
        # BOOT_KEEP matters most here -- on the no-separate-partition layout -x
        # never suppressed anything, so this branch has always been deleting the
        # user's fpp_boot.sh and fpp/ on every OS upgrade. On the newer images
        # fppinit resolves bootDir to /boot/firmware (it only checks that the
        # directory exists), so there it is the /firmware/ spelling that is live.
        #
        # An image with no /boot/firmware at all (9.x, on a downgrade) would
        # have --delete empty the box's FAT partition: leave it alone instead.
        BBB_KEEP=()
        if [ ! -d /boot/firmware ]; then
            BBB_KEEP=(--exclude=/firmware/)
        fi
        { rsync -aAXvc /boot/ /mnt/boot/ --delete-during "${BOOT_KEEP[@]}" "${BBB_KEEP[@]}"; } 2> >(tee /tmp/rsync-boot.err >&2)
        BOOTRC=$?
        wait $!
        checkCopy "boot partition" ${BOOTRC} /tmp/rsync-boot.err
        ;;
esac

echo

if [ "${FPPPLATFORM}" = "BeagleBone Black" ]; then
    # need to install the bootloader that goes with this version of the os,
    # unless the boot files it has to match were not copied
    if [[ "${COPY_FAILED}" == *"boot partition"* ]]; then
        echo "Not updating the Beagle boot loader: the boot partition copy failed"
    else
        echo "Updating Beagle boot loader:"
        /opt/fpp/bin.bbb/bootloader/install.sh
    fi
    echo
fi

# temporarily copy the ssh keys
echo "Saving system ssh keys"
mkdir tmp/ssh
cp -a mnt/etc/ssh/*key* tmp/ssh
# The Pi image does not enable sshd (a new card turns it on from the boot
# partition's "ssh" flag), so the copy below would delete this box's enable
# link. (The BB images ship the link; there this just re-creates it.)
SSH_UNIT=$(readlink mnt/etc/systemd/system/multi-user.target.wants/ssh.service 2>/dev/null)
echo

echo "Saving hostname"
mkdir tmp/etc
cp -a mnt/etc/hostname tmp/etc

echo "Saving machine-id"
cp -a mnt/etc/machine-id tmp/etc

# The randomly generated system identity, used when the board has no usable
# hardware serial. Unlike machine-id it is created on the device and never
# ships in an image, so the rsync below would simply delete it and the box
# would generate a new one on next boot -- silently becoming a brand new
# install in the stats on every OS upgrade. Guarded because most boards
# derive their identity from a serial and never create this file.
if [ -f mnt/etc/fpp/fpp_uuid ]; then
    echo "Saving fpp_uuid"
    mkdir -p tmp/etc/fpp
    cp -a mnt/etc/fpp/fpp_uuid tmp/etc/fpp
fi

# The replaced system's config version, for fppinit's checkConfigMigrations():
# the rsync below overwrites /etc/fpp/config_version.  None at all is older
# than any of them: 0.
PREV_CFGVERSION=0
if [ -f mnt/etc/fpp/config_version ]; then
    PREV_CFGVERSION=$(grep -o '[0-9]\+' mnt/etc/fpp/config_version | head -n1)
    PREV_CFGVERSION=${PREV_CFGVERSION:-0}
fi
echo "Previous config version: ${PREV_CFGVERSION}"

# --- Reconcile fpp uid/gid with the incoming image --------------------------
# The fpp user's uid/gid has not been consistent across FPP's history (500 on
# older installs/images, 1000 since commit f8f2f1408 for Trixie compatibility).
# We only need the NEW uid/gid (this image's own /etc/passwd, unambiguous --
# no need to also track what it used to be); everything below just compares
# against what's actually on disk/in fstab right now and fixes it if it
# doesn't match, which is simpler and self-correcting regardless of history.
# If the rsync below (which overwrites the real /etc/passwd wholesale) changes
# the uid/gid, anything still owned by the old one becomes inaccessible to fpp
# after reboot; the "chown -R fpp:fpp mnt/home/fpp" below fixes /home/fpp on
# the root filesystem, but that's a non-recursive bind mount of / -- a
# separately mounted drive underneath it (e.g. media on an external USB/SSD,
# see /home/fpp/media in /etc/fstab) is invisible there and is handled below
# instead. Same class of bug as issue #2782.
NEW_FPP_UID=$(awk -F: -v u="${FPPUSER}" '$1==u{print $3}' /etc/passwd)
NEW_FPP_GID=$(awk -F: -v u="${FPPUSER}" '$1==u{print $4}' /etc/passwd)

if [ -n "${NEW_FPP_UID}" ] && [ -n "${NEW_FPP_GID}" ]; then
    # FAT/exFAT synthesizes ownership from the mount's uid=/gid= options rather
    # than storing it on disk, so a stale fstab entry (preserved verbatim by
    # the --exclude=etc/fstab below) would mount with a stale uid/gid after
    # reboot and lock ${FPPUSER} out of its own media. Match whatever uid=/gid=
    # is currently there to the incoming image, whatever it used to be.
    if grep -qE "/home/${FPPUSER}/media[[:space:]].*uid=[0-9]+,gid=[0-9]+" mnt/etc/fstab && \
       ! grep -qE "/home/${FPPUSER}/media[[:space:]].*uid=${NEW_FPP_UID},gid=${NEW_FPP_GID}" mnt/etc/fstab; then
        echo "FPP - Updating /home/${FPPUSER}/media mount options in fstab for the new uid/gid"
        sed -i -E "s/(\/home\/${FPPUSER}\/media[^\n]*uid=)[0-9]+(,gid=)[0-9]+/\1${NEW_FPP_UID}\2${NEW_FPP_GID}/" mnt/etc/fstab
    fi

    # ext4/btrfs persist real ownership on disk (no mount-time uid= option to
    # rewrite), so files written under a different uid need an explicit chown.
    # Only needed when media is a separate mount -- when it's on the root
    # filesystem, the chown below already covers it. Safe to do live/while
    # mounted, same as the chown copy_settings_to_storage.sh does after a
    # restore; chown on a currently-mounted FAT/exFAT filesystem is a no-op
    # since its ownership isn't stored per-file, so this is harmless there too.
    if mountpoint -q "mnt/home/${FPPUSER}/media"; then
        CURRENT_MEDIA_UID=$(stat -c %u "mnt/home/${FPPUSER}/media" 2>/dev/null)
        if [ -n "${CURRENT_MEDIA_UID}" ] && [ "${CURRENT_MEDIA_UID}" != "${NEW_FPP_UID}" ]; then
            echo "FPP - Updating ownership of /home/${FPPUSER}/media to the new uid/gid"
            chown -R "${NEW_FPP_UID}:${NEW_FPP_GID}" "mnt/home/${FPPUSER}/media" 2>/dev/null || true
        fi
    fi
fi

#remove some files that rsync won't copy over as they have the same timestamp and size, but are actually different
#possibly due to ACL's or xtended attributes
echo "Force cleaning files which do not sync properly"
# Detect multiarch triplet (arm-linux-gnueabihf, aarch64-linux-gnu, etc.)
# so this script works on both 32-bit and 64-bit Pi and on BB64.
TRIPLE=$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || gcc -dumpmachine 2>/dev/null)
rm -f mnt/bin/ping
rm -f mnt/lib/${TRIPLE}/librtmp.so.1
rm -f mnt/usr/bin/dc mnt/usr/bin/bc mnt/usr/bin/hardlink mnt/usr/bin/lua5*
# mp3gain kept the same upstream version (1.6.2-2) across the bookworm ->
# trixie move while libmpg123 broke ABI under it (1.31.x -> 1.32.x plus the
# 64-bit time_t rename libmpg123-0 -> libmpg123-0t64), so an upgraded box can
# keep a stale binary that dies with "undefined symbol: mpg123_decode_frame"
# (issues #2873, #2986). Force both sides to be re-copied from the image.
# Both spellings: bookworm and earlier kept a real /lib, trixie uses merged
# usr where /lib is a symlink to /usr/lib.
rm -f mnt/usr/bin/mp3gain
rm -f mnt/usr/lib/${TRIPLE}/libmpg123.so.* mnt/lib/${TRIPLE}/libmpg123.so.*

# The hand-written list above keeps growing because the cause is general:
# Debian rebuilds that keep the upstream version -- binNMUs ("1.6.2-2" ->
# "1.6.2-2+b1") and repository rebuilds ("~bookworm" -> "~trixie") -- take
# SOURCE_DATE_EPOCH from the source changelog, so every file keeps its old
# mtime. Whenever the rebuilt file also happens to keep its size, rsync's
# quick check skips it and the box keeps the old bytes (mp3gain above is
# exactly that). rsync --checksum would catch these but reads every same-size
# file on both sides, which is far too slow on SD cards.
#
# Instead, find them from the package databases: for every package whose
# version differs between the old root and this image, delete the old copies
# of its files whose size and mtime still match the new ones, so rsync copies
# them fresh. This only stat()s files, never reads them, and touches only the
# directories the rsync below copies -- never /boot, which was already synced.
refresh_rebuilt_package_files() {
    local new="${1%/}" old="${2%/}"
    local tmp
    tmp=$(mktemp -d) || return 0
    # Not ${binary:Package}: whether that carries ":arch" depends on the native
    # architecture of the dpkg reading the database, which differs between the
    # two roots on a Pi -> Pi64 upgrade.
    local fmt='${Package}\t${Architecture}\t${Version}\n'

    dpkg-query --admindir="${new}/var/lib/dpkg" -W -f="${fmt}" > "${tmp}/new" 2>/dev/null
    dpkg-query --admindir="${old}/var/lib/dpkg" -W -f="${fmt}" > "${tmp}/old" 2>/dev/null
    # Packages that are new, changed version, or changed architecture.
    awk -F'\t' 'NR == FNR { v[$1 "\t" $2] = $3; next }
                $3 != "" && v[$1 "\t" $2] != $3 { print $1 "\t" $2 }' \
        "${tmp}/old" "${tmp}/new" > "${tmp}/changed"

    # Their files, plus their dpkg/info entries (md5sums, maintainer scripts),
    # which carry the same mtime. dpkg names those "pkg:arch.*" for
    # Multi-Arch: same packages and "pkg.*" otherwise. Merged-/usr: a .list
    # may name /bin/x while the file lives at /usr/bin/x.
    # One listing of dpkg/info matched in awk: probing each name with [ -f ]
    # costs ~30s even on a Pi 5, a squashfs lookup per probe.
    ls "${new}/var/lib/dpkg/info" | awk -F'\t' '
        NR == FNR { want[$1] = 1; want[$1 ":" $2] = 1; next }
        { base = $0; sub(/\.[^.]*$/, "", base); ext = substr($0, length(base) + 2) }
        (base in want) && ext ~ /^(list|md5sums|conffiles|triggers|shlibs|symbols|templates|config|preinst|postinst|prerm|postrm)$/ {
            print "/var/lib/dpkg/info/" $0 }' "${tmp}/changed" - > "${tmp}/info"
    { cat "${tmp}/info"; grep '\.list$' "${tmp}/info" | sed "s#^#${new}#" | xargs -d '\n' -r cat; } \
        | sed -E 's#^/(bin|sbin|lib[^/]*)/#/usr/\1/#' \
        | grep -E '^/(etc|opt|root|usr|var)/' \
        | grep -vE '^/(etc/fstab$|etc/systemd/network/|root/\.ssh/|var/lib/php/sessions/|opt/fpp/)' \
        | sed 's#^/##' | sort -u > "${tmp}/paths"

    # Many paths are missing on one side or the other, so stat exits non-zero
    # here as a matter of course; its output for the rest is still complete.
    (cd "${new}/" && xargs -d '\n' -r stat --printf='%F\t%s\t%Y\t%n\n' < "${tmp}/paths" 2>/dev/null) > "${tmp}/newstat" || true
    (cd "${old}/" && xargs -d '\n' -r stat --printf='%F\t%s\t%Y\t%n\n' < "${tmp}/paths" 2>/dev/null) > "${tmp}/oldstat" || true
    awk -F'\t' 'NR == FNR { if ($1 == "regular file") s[$4] = $2 "\t" $3; next }
                $1 == "regular file" && ($4 in s) && s[$4] == $2 "\t" $3 { print $4 }' \
        "${tmp}/newstat" "${tmp}/oldstat" > "${tmp}/stale"

    echo "Refreshing $(wc -l < "${tmp}/stale") files from rebuilt packages that rsync would skip"
    # Unlink, never truncate: the running system may have these mapped (see
    # force_copy_libs below).
    (cd "${old}/" && xargs -d '\n' -r rm -fv < "${tmp}/stale")
    rm -rf "${tmp}"
}
refresh_rebuilt_package_files / /mnt

SKIPFPP=""
if [ -f /mnt/home/fpp/media/tmp/keepOptFPP ]
then
    echo "Preserving existing /opt/fpp and ccache (cache dir + XDG config)"
    # ccache 4.12+ uses XDG paths (~/.cache/ccache, ~/.config/ccache);
    # older versions used ~/.ccache. Exclude all three so either layout
    # is preserved across the OS upgrade.
    SKIPFPP="--exclude=opt/fpp --exclude=root/.ccache --exclude=root/.cache/ccache --exclude=root/.config/ccache"
fi

#if kiosk was installed, save that state so after reboot, it can be re-installed
KIOSKMODE=$(getSetting Kiosk)
if [ "${KIOSKMODE}" = "1" ]; then
    touch /tmp/kiosk
fi

#copy everything other than fstab and the persistent net names
# Keep the box's zone, not the image's (Europe/London): fppd's scheduler follows
# /etc/localtime live, and a failed copy is not rebooted.
logStage "Updating root filesystem (longest step, please wait)"
echo "Running rsync to update / (root) file system:"
{ stdbuf --output=L --error=L rsync --outbuf=N -aAXxv bin etc lib opt root sbin usr var /mnt --delete-during --exclude=var/lib/php/sessions --exclude=etc/fstab --exclude=/etc/localtime --exclude=/etc/timezone --exclude=/etc/fpp/fppos_copy_failed --exclude=etc/systemd/network/10-*.network --exclude=etc/systemd/network/*-fpp-* --exclude=root/.ssh --exclude=etc/systemd/system/sysinit.target.wants/fpp-expand-rootfs.service ${SKIPFPP}; } 2> >(tee /tmp/rsync-root.err >&2)
ROOTRC=$?
wait $!
checkCopy "root filesystem" ${ROOTRC} /tmp/rsync-root.err strict
echo

# force copy a few libs that rsync won't replace cleanly (same size/mtime
# but different content via xattrs/ACLs). Use globs so we don't hard-code
# package versions that drift with each OS release, and TRIPLE so this
# works on both armhf and aarch64.
#
# --remove-destination: unlink the old file and create a new one, never write
# into the existing inode. fppd, php-fpm and friends have these libraries
# mapped; opening them O_TRUNC makes the kernel discard every process's
# private (relocated) pages, which then refault as raw file bytes. The next
# dlopen() in fppd walks the loader's link map, reads the library's
# now-unrelocated .dynamic and faults on a near-null soname pointer.
force_copy_libs() {
    local pattern
    for pattern in "$@"; do
        local src
        for src in usr/lib/${TRIPLE}/${pattern}; do
            [ -e "$src" ] || continue
            cp -af --remove-destination "$src" "mnt/$src"
        done
    done
}
force_copy_libs 'libzip.so.*' 'libfribidi.so.*' 'libbrotlicommon.so.*'

echo "Adjusting fstab"
sed -i 's|tmpfs\s*/tmp\s*tmpfs.*||g' mnt/etc/fstab
sed -i 's|tmpfs\s*/var/tmp\s*tmpfs.*||g' mnt/etc/fstab

#restore the ssh keys
echo "Restoring system ssh keys"
cp -a tmp/ssh/* mnt/etc/ssh
if [ -n "${SSH_UNIT}" ] && [ -e "mnt${SSH_UNIT}" ]; then
    echo "Keeping SSH enabled"
    ln -sfn "${SSH_UNIT}" mnt/etc/systemd/system/multi-user.target.wants/ssh.service
    ln -sfn "${SSH_UNIT}" mnt/etc/systemd/system/sshd.service
fi
echo

# Neutralize the incoming image's FIRST-BOOT identity setup.
#
# Both markers below exist so that a freshly flashed card gives itself a unique
# identity the first time it boots. An in-place OS upgrade is not a fresh flash:
# the device already has an identity, which the restores here deliberately
# preserve, so letting the image's markers through undoes that work on the very
# next boot -- after this script has already "restored" everything.
#
#   /etc/bbb.io/ssh_regenerate     bbbio-set-sysconf (generic-sys-mods) sees it
#                                  and runs bb-regenerate-ssh-host-keys, which
#                                  deletes /etc/ssh/ssh_host_* and runs
#                                  ssh-keygen -A. That is what made every OS
#                                  upgrade hand out new host keys and greet the
#                                  user with "REMOTE HOST IDENTIFICATION HAS
#                                  CHANGED" (the keys restored above were wiped
#                                  ~1 minute later, on first boot).
#   sysconf.txt user_name/password  written into the image by the build script
#                                  for first-boot user creation. bbbio-set-sysconf
#                                  applies them, resetting the user's password
#                                  back to the image default even if it had been
#                                  changed.
#
# Acting on either also triggers an extra "Rebooting after setting up
# sysconf.txt options" reboot immediately after the upgrade.
#
# Both are cleaned unconditionally: they only exist on Beagle images, and rm/sed
# on an absent file is a no-op everywhere else.
rm -f mnt/etc/bbb.io/ssh_regenerate
for SYSCONF in mnt/boot/firmware/sysconf.txt mnt/boot/sysconf.txt; do
    if [ -f "${SYSCONF}" ]; then
        sed -i -E '/^[[:space:]]*(user_name|user_password)[[:space:]]*=/d' "${SYSCONF}"
    fi
done

echo "Restoring hostname"
cp -af tmp/etc/hostname mnt/etc/hostname
rm -f  tmp/etc/hostname
echo 

echo "Restoring machine-id"
cp -af tmp/etc/machine-id mnt/etc/machine-id
rm -f  tmp/etc/machine-id
echo

if [ -f tmp/etc/fpp/fpp_uuid ]; then
    echo "Restoring fpp_uuid"
    mkdir -p mnt/etc/fpp
    cp -af tmp/etc/fpp/fpp_uuid mnt/etc/fpp/fpp_uuid
    rm -f  tmp/etc/fpp/fpp_uuid
    echo
fi


#create a file in root to mark it as requiring kiosk mode to be installed, will be checked on reboot
if [ -f tmp/kiosk ]; then
    touch mnt/fpp_kiosk
fi

# make sure the stuff in fpp's home directory has correct owner/group
echo "Resetting ownership of files in /home/fpp"
chown -R fpp:fpp mnt/home/fpp
# The web server keeps its old uid until the restart. Let it still reach media
# under a 0700 home, for the UI password and settings, or every page fails. It
# stays that way: many players have a 0755 home already.
chmod a+x mnt/home/fpp

# create a file in root to detect that we just did an FPPOS Upgrade, holding
# the config version saved above
echo "${PREV_CFGVERSION}" > mnt/fppos_upgraded

# Old images shipped a first-boot unit that regenerated the host keys; with the
# keys restored above it must not run. Gate on the key types OpenSSH actually
# has today: this test used to require ssh_host_dsa_key as well, which Debian
# has not shipped in years (OpenSSH dropped DSA entirely), so it never fired.
if [ -f mnt/etc/ssh/ssh_host_ed25519_key -a -f mnt/etc/ssh/ssh_host_ed25519_key.pub -a -f mnt/etc/ssh/ssh_host_rsa_key -a -f mnt/etc/ssh/ssh_host_rsa_key.pub ]
then
    if [ -f mnt/etc/systemd/system/multi-user.target.wants/regenerate_ssh_host_keys.service ]; then
        echo "Found all SSH key files, disabling first-boot SSH key regeneration"
        rm mnt/etc/systemd/system/multi-user.target.wants/regenerate_ssh_host_keys.service
    fi
else
    echo "WARNING: SSH host keys were not restored - clients will see a changed host key"
fi

# The EEPROM is not on the disk: leave it alone when the copy failed.
if [ "${FPPPLATFORM}" = "Raspberry Pi" ] && [ -z "${COPY_FAILED}" ]; then
    logStage "Updating boot loader"
    echo "Updating Raspberry Pi boot loader:"
    # This script runs chrooted into the read-only .fppos image mount, so the
    # default backup path (/var/lib/raspberrypi/bootloader/backup) and the
    # default boot partition (/boot/firmware, where it writes pieeprom.sig/
    # .upd) both resolve there and fail with "Read-only file system". Point
    # both at /mnt instead, which from inside this chroot is the bind-mounted
    # real disk that the new FPP will actually boot from.
    FIRMWARE_BACKUP_DIR=/mnt/var/lib/raspberrypi/bootloader/backup BOOTFS=/mnt/boot/firmware /bin/rpi-eeprom-update -a
fi

if [ "${FPPPLATFORM}" = "BeagleBone 64" ]; then
    if [ -f "/dev/mmcblk0p1" ]; then
        # need to install the bootloader to the eMMC that goes with this version of the os
        logStage "Updating boot loader"
        echo "Updating Beagle boot loader:"
        /opt/u-boot/bb-u-boot-pocketbeagle2/install-emmc.sh
        echo
    fi
    NEWROOT=$(findmnt -n -o SOURCE -f /mnt)
    DEVICE="${NEWROOT%p?}"
    # End-of-line variants as above; extlinux.conf stanzas put these mid-line
    # today, but a final token with no trailing space must not keep stale root.
    sed -i "s|root=/dev/[a-zA-Z0-9]*\([0-9]\) |root=${DEVICE}p3 |g" /mnt/boot/firmware/extlinux/extlinux.conf
    sed -i "s|root=/dev/[a-zA-Z0-9]*\([0-9]\)\$|root=${DEVICE}p3|" /mnt/boot/firmware/extlinux/extlinux.conf
    sed -i "s|resume=/dev/[a-zA-Z0-9]*\([0-9]\) |resume=${DEVICE}p2 |g" /mnt/boot/firmware/extlinux/extlinux.conf
    sed -i "s|resume=/dev/[a-zA-Z0-9]*\([0-9]\)\$|resume=${DEVICE}p2|" /mnt/boot/firmware/extlinux/extlinux.conf
fi

if [ -n "${COPY_FAILED}" ]; then
    writeCopyMarker "${COPY_FAILED}"
fi

echo "Running sync command to flush data"
sync

echo "Sync complete"
sleep 3

if [ -n "${COPY_FAILED}" ]; then
    echo
    echo "ERROR: the OS copy is INCOMPLETE (${COPY_FAILED}). What was not copied, first:"
    # The root's errors as rsync wrote them, then the boot's less its FAT noise.
    {
        [[ "${COPY_FAILED}" == *"root filesystem"* ]] && cat /tmp/rsync-root.err
        [[ "${COPY_FAILED}" == *"boot partition"* ]] && grep -vE "${COPY_FAT_NOISE}" /tmp/rsync-boot.err
    } 2>/dev/null | head -n 10 | sed 's/^/    /'
    echo "ERROR: do NOT reboot or power off: it may not boot. Run the OS upgrade again."
    echo "ERROR: If it fails again, or will not start, copy a backup off the box first,"
    echo "ERROR: then reflash the card."
    # A part1 from FPP 10.2 or older ignores this exit code and reboots anyway.
    # Our parent is part1's bash, which holds its script open on fd 255.
    if ! grep -qs PART2RC "/proc/${PPID}/fd/255"; then
        echo "ERROR: This FPP version reboots by itself now anyway: if it does not come"
        echo "ERROR: back up, reflash the card."
    fi
    exit 2
fi

rm -f "${COPY_FAILED_MARKER}"
printf '%s\n' "${BOOT_ID}" > "${COPIED_MARKER}"
sync
exit 0
