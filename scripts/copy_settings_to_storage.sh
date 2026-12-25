#!/bin/bash

# Exit code for "refused before anything was copied"; copystorage.php skips the
# restore markers on it, as on RC_REMOTE_MOUNT_FAILED below. Not one rsync uses.
RC_REFUSED=91

# The end banner.  copystorage.php prints it with --banner <rc> after a
# settings-area restore (Stage), which goes on after this script has ended.
PrintBanner() {
    echo " "
    echo "========================================="
    if [ "$1" -ne 0 ]; then
        echo "BACKUP FAILED (rc=$1)"
        if [ "$1" -eq "$RC_REFUSED" ]; then
            echo "Nothing was copied - see the error above."
        else
            echo "One or more items failed to copy - see errors above."
        fi
        echo "This output is also saved in logs/fppd.log."
    else
        # DoJsonBackupToUSB() in www/common.php looks for this line
        echo "BACKUP COMPLETE"
        if [ -n "$SKIPPED" ]; then
            echo "The selected items that the backup has have been successfully copied."
        else
            echo "All selected items have been successfully copied."
        fi
    fi
    echo "You may now close this window."
    echo "Safe to remove storage device if applicable."
    echo "========================================="
    echo " "
}
if [ "$1" = "--banner" ]; then
    [[ "$2" =~ ^[0-9]+$ ]] || exit 1
    PrintBanner "$2"
    exit 0
fi

# Stop before anything is copied, saying why: one line for each argument.
Refuse() {
    printf '%s\n' "$@" >&2
    PrintBanner $RC_REFUSED
    ENDED=1
    exit $RC_REFUSED
}

UnmountUSB() {
    # Non-breaking cleanup: umount may race as busy when multiple USB jobs or
    # file manager still holds /tmp/smnt; suppress noisy rmdir failure and try
    # lazy unmount as fallback. Does not affect OVERALL_RC (backup success).
    umount -- /tmp/smnt 2>/dev/null || umount -l -- /tmp/smnt 2>/dev/null || true
    rmdir -- /tmp/smnt 2>/dev/null || true
    USB_MOUNTED=""
}

# Unmount the remote's storage device, if this asked for it to be mounted.
UnmountRemote() {
    if [ -n "$REMOTE_MOUNTED" ]; then
        #Wait 4 seconds before requesting a unmount
        sleep 4
        REMOTE_UNMOUNT=$(curl -sS --max-time 60 -X POST -H "Content-Type:application/json" -- "$DEVICE/api/backups/devices/unmount/$RSTORAGE/remote_filecopy")
        echo " "
        echo -n  "Remote Host: $DEVICE reported..."
        echo "$REMOTE_UNMOUNT" | grep -Po '"Message": *\K"[^"]*"' | sed 's|\\/|/|g'
        echo " "
        REMOTE_MOUNTED=""
    fi
}

# What a restore copied needs a reboot.  Asked for here and not by copystorage.php,
# which can be gone by then: a restart of php-fpm kills it.  See there for why.
MarkRestore() {
    local action markers="" plugins=""
    for action in "${ACTIONS[@]}"; do
        case $action in
        Configuration|EEPROM) markers=1 ;;
        Plugins) markers=1; plugins=1 ;;
        esac
    done
    if [ -n "$markers" ]; then
        touch /fpp_restored
        (
            . "$(dirname "$0")/common"
            setSetting rebootFlag 1
            setSetting BootActions settings
            [ -z "$plugins" ] || setSetting pluginReinstallNeededAfterOS 1
        )
    fi
}

# However this ends: let go of the drives it had mounted.  ENDED is set where
# it ends by itself; without it, it was killed, as a restart of php-fpm does.
Cleanup() {
    trap '' TERM HUP PIPE
    if [ -z "$ENDED" ]; then
        # Whatever read the output may be gone
        exec > /dev/null 2>&1
        [ -z "$RESTORING" ] || MarkRestore
    fi
    [ -z "$USB_MOUNTED" ] || UnmountUSB
    UnmountRemote
    # Last, as it can take long: systemd kills what is left after a while.
    [ -n "$ENDED" ] || [ -z "$RESTORING" ] || chown -R fpp:fpp -- /home/fpp/media
}
ENDED=""
RESTORING=""
USB_MOUNTED=""
REMOTE_MOUNTED=""
trap Cleanup EXIT
# With these trapped, bash first waits for the mount or rsync it is running.
trap 'exit 143' TERM
trap 'exit 129' HUP
trap 'exit 141' PIPE

DEVICE=$1
DPATH=$2 # Folder For backups
DIRECTION=$3
RSTORAGE=$4 # Default 'none', Remote Storage Device (USB, SSD, etc) where backups will go
COMPRESS=$5 # Whether data is sent compressed to spend up network transfers
DELETE=$6
shift 6

# Validate DIRECTION — strict enum to prevent injection of shell flags.
if ! [[ "$DIRECTION" =~ ^(TOUSB|FROMUSB|TOLOCAL|FROMLOCAL|TOREMOTE|FROMREMOTE)$ ]]; then
    Refuse "Invalid direction: $DIRECTION"
fi
# Validate COMPRESS/DELETE — only yes/no.
if ! [[ "$COMPRESS" =~ ^(yes|no)$ ]]; then COMPRESS="no"; fi
if ! [[ "$DELETE" =~ ^(yes|no)$ ]]; then DELETE="no"; fi
# Validate DPATH — only letters, digits, spaces and . _ / - & ' ( ) + , # , and no
# "..". (In a UTF-8 locale the ranges take accented letters too.) For the remote
# directions this is the only check on it; USB and local also use realpath below.
# Not * ? [ ] or a backslash: the remote's rsync daemon expands wildcards.
# Empty DPATH is allowed (means root of USB/backups).
DPATH_OK="^[A-Za-z0-9 ._/&'()+,#-]*\$"
if [[ "$DPATH" == *".."* ]] || ! [[ "$DPATH" =~ $DPATH_OK ]]; then
    Refuse "Invalid path: $DPATH" \
        "A backup folder name can only have the letters A-Z and a-z, digits, spaces, and . _ - / & ' ( ) + , # in it (and no \"..\")." \
        "Rename the folder, or use another name, and try again."
fi
# rsync takes " media/" in a remote path as the start of a second one (the name
# of the daemon's module): an older rsync would copy other files than the backup.
if [[ "$DIRECTION" == *REMOTE && ( "$DPATH/" == *" media/"* || "$DPATH/" == *" remote_filecopy/"* ) ]]; then
    Refuse "Invalid path: $DPATH" \
        "For a copy to or from another player, no folder name can end in \" media\" or \" remote_filecopy\"." \
        "Rename the folder, or use another name, and try again."
fi
# Validate DEVICE and RSTORAGE per direction.
# For USB directions DEVICE is a block device (sda1, mmcblk0p1, nvme0n1p1); for REMOTE it's IP/hostname.
is_block_device() { [[ "$1" =~ ^(sd[a-z][0-9]+|mmcblk[0-9]+p[0-9]+|nvme[0-9]+n[0-9]+p[0-9]+)$ ]]; }
is_host() { [[ "$1" =~ ^[A-Za-z0-9._-]+$ ]] || [[ "$1" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] || [[ "$1" =~ ^[0-9a-fA-F:]+$ ]]; }
if [[ "$DIRECTION" == "TOUSB" || "$DIRECTION" == "FROMUSB" ]]; then
    if ! is_block_device "$DEVICE"; then
        Refuse "Invalid device: $DEVICE"
    fi
elif [[ "$DIRECTION" == "TOREMOTE" || "$DIRECTION" == "FROMREMOTE" ]]; then
    if ! is_host "$DEVICE"; then
        Refuse "Invalid remote host: $DEVICE"
    fi
    if [[ -n "$RSTORAGE" && "$RSTORAGE" != "none" ]] && ! is_block_device "$RSTORAGE"; then
        Refuse "Invalid remote storage: $RSTORAGE"
    fi
fi
# TOLOCAL/FROMLOCAL use DPATH only, DEVICE is ignored — no check needed.

BASEDIRECTION=$(echo "$DIRECTION" | cut -c1-4)
REMOTE_COMPRESS=""
# rsync to or from the remote's daemon: give up on a remote that is down or
# dropping packets after 15 s, not the TCP connect timeout (about two minutes
# on Linux) for every one of the rsyncs below.  rsync refuses the option for a
# local copy, so it is only set for the remote directions.
CONTIMEOUT=""
if [[ "$DIRECTION" == "TOREMOTE" || "$DIRECTION" == "FROMREMOTE" ]]; then
    CONTIMEOUT="--contimeout=15"
fi
OVERALL_RC=0

IgnoreWarnings() {
    egrep -v "(failed to set|chown|attrs were not)"
}

# Exit code for "the remote host couldn't mount its device, nothing was
# copied"; copystorage.php skips the restore markers on it. Not one rsync uses,
# since rsync's own codes are passed through as the script's exit code.
RC_REMOTE_MOUNT_FAILED=90

# Stop if the remote's reply in $REMOTE_MOUNT says its device didn't mount:
# every rsync would only fail with "@ERROR: chroot failed". A refused mount
# isn't unmounted -- the device may be mounted for someone else.
CheckRemoteMount() {
    if ! echo "$REMOTE_MOUNT" | grep -q '"Status": *"OK"'; then
        echo "Remote Host: $DEVICE could not mount $RSTORAGE, so nothing was copied."
        # A host that couldn't be reached already has curl's error above.
        if [ "$CURL_RC" -eq 0 ] && ! echo "$REMOTE_MOUNT" | grep -q '"Message"'; then
            echo "It gave no reason; check apache2-error.log on $DEVICE."
        fi
        # No reply at all (timeout, dropped connection): it may have mounted
        # anyway. The remote only unmounts if that device is the one there.
        if [ "$CURL_RC" -ne 0 ]; then
            curl -sS --max-time 60 -X POST -H "Content-Type:application/json" -- "$DEVICE/api/backups/devices/unmount/$RSTORAGE/remote_filecopy" > /dev/null 2>&1
        fi
        REMOTE_MOUNTED=""
        rm -rf -- /home/fpp/media/tmp/backups
        echo " "
        echo "========================================="
        echo "BACKUP FAILED (rc=$RC_REMOTE_MOUNT_FAILED)"
        echo "This output is also saved in logs/fppd.log."
        echo "========================================="
        ENDED=1
        exit $RC_REMOTE_MOUNT_FAILED
    fi
}

# Make the backup's folders on the remote: rsync the empty ones made in
# tmp/backups to $1. The path "/" has none to make.
MakeRemoteFolders() {
    local dirs=()
    mapfile -d '' dirs < <(find /home/fpp/media/tmp/backups -mindepth 1 -maxdepth 1 -print0)
    if [ ${#dirs[@]} -gt 0 ]; then
        rsync -a $CONTIMEOUT -- "${dirs[@]}" "$1" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
    fi
    rm -rf -- /home/fpp/media/tmp/backups
}

# Stop if rsync's exit code in $1 says the remote's daemon can't be used.
CheckRemoteRsync() {
    case $1 in
    10|30|35)
        # The connection failed or timed out
        Refuse "Could not reach rsync on $DEVICE." \
            "Check that the other player is on, and that rsync is enabled there under FPP Settings -> Services."
        ;;
    5)
        # The daemon said no: "hosts allow", "max connections" or a missing
        # module in its rsyncd.conf
        Refuse "rsync on $DEVICE refused the connection." \
            "It may be busy with other copies, or not allow this one. rsync's own message is above."
        ;;
    esac
}

# Ask the remote's rsync daemon for its media folder first. If that fails,
# nothing can be copied: say so once, not after a wait for each item.
if [[ "$DIRECTION" == *REMOTE ]]; then
    echo "Connecting to $DEVICE..."
    rsync $CONTIMEOUT --timeout=60 -- "${DEVICE}::media/" > /dev/null; CheckRemoteRsync $?
fi

if [ "$DIRECTION" == "TOUSB" -o "$DIRECTION" == "FROMUSB" ]; then
    FSTYPE=$(file -sL -- "/dev/$DEVICE")
    EXTRA_ARGS=""

    # One at a time: every USB copy mounts its drive at /tmp/smnt. An rsync that
    # outlives this script has the lock open too, and keeps it.
    exec 9> /run/fpp-filecopy-usb.lock
    if ! flock -n 9; then
        echo "Waiting for another USB File Copy to finish..."
        flock -w 10 9 || Refuse "Another USB File Copy is still running." "Try again when it has finished."
    fi
    # Left by a copy that was killed
    mountpoint -q /tmp/smnt 2>/dev/null && UnmountUSB

    # FAT/exFAT have no on-disk ownership, so it must be set at mount time to match
    # the *actual* fpp uid/gid (not hardcoded) -- the fpp uid has not been consistent
    # across FPP's history (500 on older installs/images, 1000 since commit
    # f8f2f1408 for Trixie compatibility). See issue #2782.
    FPP_UID=$(id -u fpp)
    FPP_GID=$(id -g fpp)

    USB_MOUNTED=1
    mkdir -p -- /tmp/smnt
    if [[ "$FSTYPE" =~ "BTRFS" ]]; then
        mount -t btrfs -o noatime,nodiratime,compress=zstd,nofail -- "/dev/$DEVICE" /tmp/smnt
    elif [[ "$FSTYPE" =~ "ext4" ]]; then
        mount -t ext4 -o noatime,nodiratime,nofail -- "/dev/$DEVICE" /tmp/smnt
    elif [[ "$FSTYPE" =~ "FAT" ]]; then
        EXTRA_ARGS="--no-perms --no-owner --no-group --copy-links"
        mount -t auto -o noatime,nodiratime,exec,nofail,utf8,uid="$FPP_UID",gid="$FPP_GID" -- "/dev/$DEVICE" /tmp/smnt
    elif [[ "$FSTYPE" =~ "DOS" ]]; then
        EXTRA_ARGS="--no-perms --no-owner --no-group --copy-links"
        mount -t auto -o noatime,nodiratime,exec,nofail,utf8,uid="$FPP_UID",gid="$FPP_GID" -- "/dev/$DEVICE" /tmp/smnt
    else
        mount -t ext4 -o noatime,nodiratime,nofail -- "/dev/$DEVICE" /tmp/smnt
    fi
    # Non-breaking mount validation: if mount failed (nofail still returns, but
    # mountpoint not active), abort before rsync fills local /tmp (tmpfs) and
    # causes rc=23 "No space left" / stranded files.
    if ! mountpoint -q /tmp/smnt 2>/dev/null; then
        UnmountUSB
        Refuse "ERROR: Failed to mount /dev/$DEVICE to /tmp/smnt (FSTYPE=$FSTYPE)"
    fi
fi

if [ "$DIRECTION" == "TOUSB" ]; then
    SOURCE=/home/fpp/media
    DEST="/tmp/smnt/$DPATH"
    # Containment: ensure DEST stays under /tmp/smnt
    DEST_REAL=$(realpath -m -- "$DEST")
    if [[ "$DEST_REAL" != /tmp/smnt && "$DEST_REAL" != /tmp/smnt/* ]]; then
        UnmountUSB
        Refuse "Invalid destination path: $DPATH" "It leads off the drive."
    fi
    DEST="$DEST_REAL"
    mkdir -p -- "$DEST"
elif [ "$DIRECTION" == "FROMUSB" ]; then
    DEST=/home/fpp/media
    SOURCE="/tmp/smnt/$DPATH"
    SOURCE_REAL=$(realpath -m -- "$SOURCE")
    if [[ "$SOURCE_REAL" != /tmp/smnt && "$SOURCE_REAL" != /tmp/smnt/* ]]; then
        UnmountUSB
        Refuse "Invalid source path: $DPATH" "It leads off the drive."
    fi
    SOURCE="$SOURCE_REAL"
    if [ ! -d "$SOURCE" ]; then
        UnmountUSB
        Refuse "There is no folder \"$DPATH\" on $DEVICE to restore from."
    fi
elif [ "$DIRECTION" == "TOLOCAL" ]; then
    SOURCE=/home/fpp/media
    DEST="/home/fpp/media/backups/$DPATH"
    DEST_REAL=$(realpath -m -- "$DEST")
    # Against the backups directory resolved the same way: a media directory
    # that is a link resolves elsewhere, and every path was refused.
    BACKUPS_REAL=$(realpath -m -- /home/fpp/media/backups)
    if [[ "$DEST_REAL" != "$BACKUPS_REAL" && "$DEST_REAL" != "$BACKUPS_REAL"/* ]]; then
        Refuse "Invalid destination path: $DPATH"
    fi
    DEST="$DEST_REAL"
    mkdir -p -- "$DEST"
elif [ "$DIRECTION" == "FROMLOCAL" ]; then
    SOURCE="/home/fpp/media/backups/$DPATH"
    SOURCE_REAL=$(realpath -m -- "$SOURCE")
    BACKUPS_REAL=$(realpath -m -- /home/fpp/media/backups)
    if [[ "$SOURCE_REAL" != "$BACKUPS_REAL" && "$SOURCE_REAL" != "$BACKUPS_REAL"/* ]]; then
        Refuse "Invalid source path: $DPATH"
    fi
    SOURCE="$SOURCE_REAL"
    if [ ! -d "$SOURCE" ]; then
        Refuse "There is no folder \"$DPATH\" in this player's backups to restore from."
    fi
    DEST=/home/fpp/media
elif [ "$DIRECTION" == "TOREMOTE" ]; then
    SOURCE=/home/fpp/media
    # Destination is as normal will go to the specified FPP Storage Device by default
    DEST="${DEVICE}::media/backups/$DPATH"

    # rsync won't create destination subdirectories for us, so create
    # a temp local subdir tree and sync it over to the remote
    mkdir -p -- "/home/fpp/media/tmp/backups/$DPATH"

    #If a remote storage device has been specified and it's not empty none (which is the default FPP storage), get the remote host to mount it so we can then copy to it
    if [ "$RSTORAGE" != "" ]  && [ "$RSTORAGE" != "none" ]
      then
        # Call the backup API to mount the specified device
        # Build up these variables so the can be called easier (now and unmount at end of script)
        REMOTE_MOUNTED=1
        REMOTE_MOUNT=$(curl -sS --max-time 60 -X POST -H "Content-Type:application/json" -- "$DEVICE/api/backups/devices/mount/$RSTORAGE/remote_filecopy"); CURL_RC=$?
        echo " "
        echo -n "Remote Host: $DEVICE reported..."
        echo "$REMOTE_MOUNT" | grep -Po '"Message": *\K"[^"]*"' | sed 's|\\/|/|g'
        echo " "
        CheckRemoteMount
        # Remote storage device will be mounted to /mnt/remote_filecopy (at the destination), so adjust the destination to accommodate this.
        DEST="${DEVICE}::remote_filecopy/$DPATH"
        # Going to a different storage device so modify the directory and copy over the base directory structure
        MakeRemoteFolders "${DEVICE}::remote_filecopy"
    else
        # Not going to a different storage device so copy over the new directory structure as normal (this will go into the specified default FPP Storage)
        MakeRemoteFolders "${DEVICE}::media/backups/"
    fi

elif [ "$DIRECTION" == "FROMREMOTE" ]; then
    SOURCE="${DEVICE}::media/backups/$DPATH"
    DEST=/home/fpp/media

    #If a remote storage device has been specified and it's not empty none (which is the default FPP storage), get the remote host to mount it so we can then pull from it
    if [ "$RSTORAGE" != "" ]  && [ "$RSTORAGE" != "none" ]
      then
        # Call the backup API to mount the specified device
        # Build up these variables so the can be called easier (now and unmount at end of script)
        REMOTE_MOUNTED=1
        REMOTE_MOUNT=$(curl -sS --max-time 60 -X POST -H "Content-Type:application/json" -- "$DEVICE/api/backups/devices/mount/$RSTORAGE/remote_filecopy"); CURL_RC=$?
        echo " "
        echo -n "Remote Host: $DEVICE reported..."
        echo "$REMOTE_MOUNT" | grep -Po '"Message": *\K"[^"]*"' | sed 's|\\/|/|g'
        echo " "
        CheckRemoteMount
        # Remote storage device will be mounted to /mnt/remote_filecopy (at the destination), so adjust the source (where to pull from) to accommodate this.
        SOURCE="${DEVICE}::remote_filecopy/$DPATH"
    fi

    # If the folder can't be listed, nothing can be copied. The copies would fail
    # too, but with codes that a restore that got partway can also end with.
    LISTING=$(rsync $CONTIMEOUT --timeout=60 --list-only -- "$SOURCE"/); rc=$?
    if [ $rc -ne 0 ] && [ -z "$LISTING" ]; then
        UnmountRemote
        CheckRemoteRsync $rc
        WHERE="$DEVICE"
        if [ "$RSTORAGE" != "" ] && [ "$RSTORAGE" != "none" ]; then
            WHERE="the drive $RSTORAGE of $DEVICE"
        fi
        Refuse "There is no folder \"$DPATH\" that can be read on $WHERE."
    fi
fi

# Whether the backup in $1 (its files and folders, two levels down, one a line)
# has the item $2.  All, Configuration and Plugins copy a filtered folder, so any
# folder would do for rsync, and with Delete extras it then deletes the item here:
# they need a name that such a backup does have, in the case the filters have it.
# The others are found in any case on a FAT drive.
BackupHas() {
    local name
    case $2 in
    All)
        # Delete extras would take the settings here for ones it lacks
        if [ "$DELETE" = "yes" ]; then
            BackupHas "$1" Configuration
        else
            grep -qiE '^(settings|channelmemorymaps|config|playlists|scripts|plugin[^/]*|images|events|effects|music|sequences|videos)$' <<< "$1"
        fi ;;
    Configuration)
        # config/ can be there for only what the Configuration rsync leaves out
        grep -qx 'settings' <<< "$1" ||
            grep -E '^config/' <<< "$1" | grep -qvE '^config/(\.|plugin|backups$|cape-eeprom\.bin$)' ;;
    Plugins)
        grep -qE '^plugin|^config/plugin\.' <<< "$1" ;;
    EEPROM)
        grep -qix 'config/cape-eeprom\.bin' <<< "$1" ;;
    JsonBackups)
        grep -qix 'config/backups' <<< "$1" ;;
    Music|Sequences|Scripts|Images|Events|Effects|Videos|Playlists|Backups)
        name=$(tr '[:upper:]' '[:lower:]' <<< "$2")
        grep -qix "$name" <<< "$1" ;;
    *)
        return 0 ;;
    esac
}

# The names in an rsync --list-only, after the mode, size, date and time: the
# folder itself, as ".", and what is in it.
ListedNames() {
    sed -nE 's/^[a-z-][^ ]* +[^ ]+ +[^ ]+ +[^ ]+ //p' | sed -E 's/ -> .*//'
}

# A restore of only items that the backup does not have copies nothing, but its
# rsync would end with the code a restore that got partway can end with too.
CONTENTS_KNOWN=""
if [ "$BASEDIRECTION" = "FROM" ]; then
    if [ "$DIRECTION" = "FROMREMOTE" ]; then
        CONTENTS=$(ListedNames <<< "$LISTING")
        # One that ended with an error, or is in a form this does not know, may
        # lack some: leave it to the copies
        if [ $rc -eq 0 ] && grep -qx '\.' <<< "$CONTENTS"; then CONTENTS_KNOWN=1; fi
        # Under the name it has there, which a FAT drive can have as Config
        CONFIG=$(grep -ixm1 config <<< "$CONTENTS")
        if [ -n "$CONFIG" ]; then
            CONFIG_LISTING=$(rsync $CONTIMEOUT --timeout=60 --list-only -- "$SOURCE/$CONFIG"/) || CONTENTS_KNOWN=""
            CONTENTS="$CONTENTS"$'\n'"$(ListedNames <<< "$CONFIG_LISTING" | sed "s|^|$CONFIG/|")"
        fi
    else
        CONTENTS_KNOWN=1
        CONTENTS=$(cd "$SOURCE" && find -L . -mindepth 1 -maxdepth 2 2> /dev/null | sed 's|^\./||')
    fi
    FOUND=""
    [ -n "$CONTENTS_KNOWN" ] || FOUND=1
    for action in "$@"; do
        ! BackupHas "$CONTENTS" "$action" || FOUND=1
    done
    if [ -z "$FOUND" ]; then
        [ -z "$USB_MOUNTED" ] || UnmountUSB
        UnmountRemote
        if [ "$DELETE" = "yes" ] && [[ " $* " == *" All "* ]]; then
            Refuse "The folder \"$DPATH\" has no settings, and Delete extras would delete those here, so nothing was restored." \
                "Check the folder, or choose other items, or leave out Delete extras."
        fi
        Refuse "The folder \"$DPATH\" has none of the chosen items, so nothing was restored." \
            "Check the folder, or choose other items."
    fi
fi

EXTRA_ARGS="-av --progress --info=name0 --human-readable --modify-window=1 $CONTIMEOUT $EXTRA_ARGS"

if [ "$COMPRESS" == "yes" ]; then
        REMOTE_COMPRESS=" -Dz "
fi

if [ "$DELETE" == "yes" ]; then
    EXTRA_ARGS="$EXTRA_ARGS --delete"
fi

ACTIONS=()
SKIPPED=""
[ "$BASEDIRECTION" != "FROM" ] || RESTORING=1
for action in "$@"; do
    # See BackupHas.  Of the others, rsync says there is no folder.
    case $action in
    All|Configuration|Plugins)
        if [ -n "$CONTENTS_KNOWN" ] && ! BackupHas "$CONTENTS" "$action"; then
            echo " "
            if [ "$action" = "All" ]; then
                echo "The backup has no settings, and Delete extras would delete those here, so All was not restored."
            else
                echo "The backup has no $action, so there is nothing to restore for it."
            fi
            SKIPPED=1
            continue
        fi ;;
    esac
    ACTIONS+=("$action")
    echo " "
    echo "Copying $action.... Please wait!"

    case $action in
    "All")
        # Exclude backups/* so restoring a snapshot doesn't re-import the source
        # machine's own backups folder (backups-of-backups) - issue #2714
        # Exclude lost+found so restoring with path '/' from a drive root doesn't
        # drop the drive's filesystem artifacts into media/ - issue #2856
        # Fix: use trailing "/" not shell glob "/*" — "host::path/*" never expands locally and rsync rejects literal "*".
        # Fix: remove stray "--" before DEST — the initial "--" already terminated options; second "--" became a bogus local arg.
        rsync $EXTRA_ARGS $REMOTE_COMPRESS --exclude=music/* --exclude=sequences/* --exclude=videos/* --exclude=backups/* --exclude=lost+found -- "$SOURCE"/ "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        rsync $EXTRA_ARGS -- "$SOURCE/music" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/sequences" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        rsync $EXTRA_ARGS -- "$SOURCE/videos" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Music")
        rsync $EXTRA_ARGS -- "$SOURCE/music" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Sequences")
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/sequences" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Scripts")
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/scripts" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Plugins")
        # The plugins, their data, and each one's settings in
        # config/plugin.<name>[.json] -- which Configuration leaves out (its
        # unanchored --exclude=plugin* matches them too), so before this no
        # flag copied a plugin's settings.  Filters rather than a shell glob:
        # "host::path"/plugin* is never expanded here.  pluginHistory.jsonl
        # and pluginPrivacyAccepted.json have no "." after "plugin", so this
        # box leaves them alone (Configuration copies pluginPrivacyAccepted.json;
        # its System Settings area restores it only from this player's own
        # backup).
        rsync $EXTRA_ARGS $REMOTE_COMPRESS --include='/plugin*/***' --include='/config/' --include='/config/plugin.*' \
            --include='/config/plugin.*/***' --exclude='*' -- "$SOURCE"/ "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Images")
        rsync $EXTRA_ARGS -- "$SOURCE/images" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Events")
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/events" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Effects")
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/effects" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Videos")
        rsync $EXTRA_ARGS -- "$SOURCE/videos" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "EEPROM")
        if [ "$DIRECTION" == "FROMREMOTE" ] || [ "$DIRECTION" == "TOREMOTE" ]
        then
            # One side is host::path, which neither [ -f ] nor mkdir can see:
            # the test always said "nothing to copy" on a restore, and the
            # mkdir made nothing on the other player, so a backup saved the
            # EEPROM as a file named config.  rsync makes config/ (the
            # trailing slash) and takes a missing EEPROM as nothing to copy.
            rsync $EXTRA_ARGS $REMOTE_COMPRESS --ignore-missing-args -- "$SOURCE/config/cape-eeprom.bin" "$DEST/config/" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        elif [ -f "$SOURCE/config/cape-eeprom.bin" ]
        then
            if [ ! -d "$DEST/config" ]
            then
                mkdir -- "$DEST/config" 2> /dev/null
                chown fpp:fpp -- "$DEST/config" 2> /dev/null
                chmod 775 -- "$DEST/config" 2> /dev/null
            fi
            cp -v -- "$SOURCE/config/cape-eeprom.bin" "$DEST/config/" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
            chown fpp:fpp -- "$DEST/config/cape-eeprom.bin" 2> /dev/null
            chmod 664 -- "$DEST/config/cape-eeprom.bin" 2> /dev/null
        else
            echo "$SOURCE/config/cape-eeprom.bin does not exist, nothing to copy."
        fi
        ;;
    "Playlists")
        rsync $EXTRA_ARGS -- "$SOURCE/playlists" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "Backups")
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/backups" "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    "JsonBackups")
        if [ ! -d "$DEST/config/backups" ]
        then
            mkdir -p -- "$DEST/config/backups" 2> /dev/null
            chown fpp:fpp -- "$DEST/config/backups" 2> /dev/null
            chmod 775 -- "$DEST/config/backups" 2> /dev/null
        fi
        rsync $EXTRA_ARGS $REMOTE_COMPRESS -- "$SOURCE/config/backups" "$DEST/config" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    Stage:*)
        # A restore of chosen settings areas (copystorage.php's configArea):
        # the files those areas read -- settings, config/ (not its JSON
        # backups, nor the cape EEPROM: the EEPROM item is what restores
        # that, as with a plain Configuration copy), playlists/, scripts/ --
        # into the run's stage, Stage:<folder>, a tmp/filecopy-stage-<id>
        # folder copystorage.php names.
        # Nothing is put in place here: backup.php reads the areas from the
        # stage and restores them as a JSON settings restore would.
        STAGE="${action#Stage:}"
        if [ "$BASEDIRECTION" != "FROM" ]; then
            echo "Stage is only for a restore."
            OVERALL_RC=1
        elif ! [[ "$STAGE" =~ ^/[A-Za-z0-9._/-]+/tmp/filecopy-stage-[A-Za-z0-9]+$ ]] || [[ "$STAGE" == *".."* ]]; then
            echo "Invalid stage folder: $STAGE"
            OVERALL_RC=1
        else
            rm -rf -- "$STAGE"
            mkdir -p -- "$STAGE"
            rsync $EXTRA_ARGS $REMOTE_COMPRESS --include='/settings' --include='/channelmemorymaps' --exclude='/config/backups/' --exclude='/config/cape-eeprom.bin' \
                --include='/config/***' --include='/playlists/***' --include='/scripts/***' --exclude='*' -- "$SOURCE"/ "$STAGE"/ 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
            STAGED=1
        fi
        ;;
    "Configuration")
        # crashes/, upload/ and tmp/ are this player's crash reports, upload
        # leftovers and scratch space, not configuration.
        rsync $EXTRA_ARGS --exclude=/crashes/* --exclude=/upload/* --exclude=/tmp/* --exclude=music/* --exclude=sequences/* --exclude=videos/*  --exclude=config/cape-eeprom.bin --exclude=effects/*  --exclude=events/*  --exclude=logs/*  --exclude=scripts/*  --exclude=plugin*  --exclude=playlists/*   --exclude=images/* --exclude=cache/* --exclude=backups/* --exclude=lost+found --exclude=fpp-info.json -- "$SOURCE"/ "$DEST" 2>&1 | IgnoreWarnings; rc=${PIPESTATUS[0]}; (( rc != 0 )) && OVERALL_RC=$rc
        ;;
    *)
        echo -n "Unknown action $action"
        OVERALL_RC=1
    esac
done
[ -z "$RESTORING" ] || MarkRestore

if [ "$DIRECTION" == "TOUSB" -o "$DIRECTION" == "FROMUSB" ]; then
    UnmountUSB
fi

if [ "$DIRECTION" == "TOREMOTE" -o "$DIRECTION" == "FROMREMOTE" ]; then
    UnmountRemote
fi

if [ "$BASEDIRECTION" = "FROM" ]; then
    chown -R fpp:fpp -- /home/fpp/media
fi

# The settings areas are restored from the stage after this, so the run isn't
# over: copystorage.php prints the banner (--banner) when it has.  A failed
# copy still ends here.
if [ "$STAGED" = "1" ] && [ "$OVERALL_RC" -eq 0 ]; then
    echo " "
    echo "Files copied; restoring the chosen settings areas next."
    ENDED=1
    exit 0
fi

PrintBanner "$OVERALL_RC"
ENDED=1
exit $OVERALL_RC
