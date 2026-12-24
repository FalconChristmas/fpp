<?php
$skipJSsettings = 1;
require_once "common.php";
require_once "common/oplog.inc.php";
require_once "common/settings.php";
// Ignore user aborts and allow the script to continue running
session_write_close();
ignore_user_abort(true);
set_time_limit(3600);

$wrapped = 0;

if (isset($_GET['wrapped']))
    $wrapped = 1;

if (!$wrapped) {
    echo "<!DOCTYPE html>\n";
    echo "<html>\n";
}

$skipJSsettings = 1;
require_once("common.php");

// Wrapped, the output is plain text for a page to show, names from the request
// included: never HTML, should the URL be opened by itself.
if ($wrapped) {
    header('Content-Type: text/plain; charset=utf-8');
    header('X-Content-Type-Options: nosniff');
}

DisableOutputBuffering();
if (!$wrapped) {
    ?>

    <head>
        <title>
            Copy Settings
        </title>
    </head>

    <body>
        <h2>Copy Settings</h2>
        <pre>
    <?php
}
$date = date("Ymd-Hi");
// $_GET values bound for the shell below: coerce to string (array input would
// fatal inside escapeshellarg/preg_replace) and quote each shell word
// individually. escapeshellcmd() is NOT a word boundary -- spaces in it split
// into extra argv words for the sudo script.
$getStr = function ($k) {
    return (isset($_GET[$k]) && is_string($_GET[$k])) ? $_GET[$k] : '';
};
// The path is interpolated into the shell command below, so wrap it as a
// single shell argument to prevent command injection.
$path = escapeshellarg(preg_replace('/{DATE}/', $date, $getStr('path')));
// Strict enums mirroring copy_settings_to_storage.sh (which enforces the same
// direction set and coerces anything but "yes" to "no"). Legit callers only
// ever send these values.
$direction = $getStr('direction');
if (!preg_match('/^(TOUSB|FROMUSB|TOLOCAL|FROMLOCAL|TOREMOTE|FROMREMOTE)$/', $direction)) {
    echo "Invalid direction\n";
    exit(1);
}
$compress = ($getStr('compress') === 'yes') ? 'yes' : 'no';
$delete = ($getStr('delete') === 'yes') ? 'yes' : 'no';
$remote_storage = (isset($_GET['remoteStorage']) && is_string($_GET['remoteStorage'])) ? $_GET['remoteStorage'] : 'none';
// flags is legitimately multi-word (space-joined UI checkboxes: "Music
// Videos ..."), consumed word-by-word by the script's case statement -- so
// quote each word instead of the whole string. The case *) branch stays the
// semantic validator for unknown tokens.
$flagWords = preg_split('/\s+/', $getStr('flags'), -1, PREG_SPLIT_NO_EMPTY);

// A restore can take Configuration's settings areas one at a time, as the JSON
// settings restore does: configArea is 'all', an area or an area/sub-area of
// backup.php's $system_config_areas ('everything', or none, is the plain copy
// of all the files).  The script then only stages the files ("Stage"), and
// backup.php reads the chosen areas from the stage and restores them, with the
// same Keep Network / Keep Player-Remote choices.
$configArea = $getStr('configArea');
$areaRestore = ($configArea !== '' && $configArea !== 'everything' && stripos($direction, 'FROM') === 0 &&
    in_array('Configuration', (array) $flagWords, true));
if ($areaRestore) {
    require_once __DIR__ . '/backup.php';
    // The areas the page lists: this player's, less $file_copy_area_omit.
    $areaParts = explode('/', $configArea, 2);
    $areaMain = $areaParts[0];
    $areaSub = isset($areaParts[1]) ? $areaParts[1] : null;
    if (!preg_match('/^[A-Za-z0-9_.-]+(\/[A-Za-z0-9_.:-]+)?$/', $configArea) ||
        !array_key_exists($areaMain, $system_config_areas) || ConfigAreaOmitted($configArea, $file_copy_area_omit) ||
        ($areaSub !== null && (!is_array($system_config_areas[$areaMain]['file']) ||
            !array_key_exists($areaSub, $system_config_areas[$areaMain]['file'])))) {
        echo "Invalid settings area\n";
        exit(1);
    }
    // All copies the whole media directory, the stage under tmp/ included
    // (with Delete extras, it removes it): one or the other.
    if (in_array('All', (array) $flagWords, true)) {
        echo "A settings area can't be restored together with All\n";
        exit(1);
    }
    // Its own stage, as each run has its own progress feed (below), so two
    // runs can't remove each other's.  Made here and passed to the script, so
    // the two can't disagree on where it is.
    $feedId = $getStr('feed');
    if (!preg_match('/^[A-Za-z0-9]{1,32}$/', $feedId)) {
        $feedId = bin2hex(random_bytes(6));
    }
    $stage = rtrim($settings['mediaDirectory'], '/') . '/tmp/filecopy-stage-' . $feedId;
    // Stages left by runs that were killed before they could remove theirs.
    // The change time: rsync gives a stage the backup folder's mtime, so a
    // live run's could look a day old.
    foreach (glob(rtrim($settings['mediaDirectory'], '/') . '/tmp/filecopy-stage*', GLOB_ONLYDIR) as $oldStage) {
        $mtime = @filectime($oldStage);
        if ($oldStage != $stage && $mtime !== false && $mtime < time() - 86400) {
            exec('sudo rm -rf -- ' . escapeshellarg($oldStage));
        }
    }
    $flagWords = array_map(function ($w) use ($stage) {
        return ($w === 'Configuration') ? 'Stage:' . $stage : $w;
    }, $flagWords);
}
$keepNetworkChoice = ($getStr('keepNetwork') !== 'no');
$keepPlayerRemoteChoice = ($getStr('keepPlayerRemote') !== 'no');
$flagsEscaped = implode(' ', array_map('escapeshellarg', (array)$flagWords));

// Each run has its own progress feed, so overlapping runs can't delete or mix
// each other's. The id comes from the dialog that polls it, else is random.
if (!isset($feedId)) {
    $feedId = $getStr('feed');
    if (!preg_match('/^[A-Za-z0-9]{1,32}$/', $feedId)) {
        $feedId = bin2hex(random_bytes(6));
    }
}
$tee_log_file = $logDirectory . "/fpp_backup_filecopy_" . $feedId . ".log";
// Feeds left by runs that were killed before they could remove theirs (and the
// old shared fpp_backup_filecopy.log). A day old can't be a live run's.
foreach (glob($logDirectory . "/fpp_backup_filecopy*.log") as $oldFeed) {
    $mtime = @filemtime($oldFeed); // another run may remove its feed meanwhile
    if ($mtime !== false && $mtime < time() - 86400) {
        @unlink($oldFeed);
    }
}

$output_header_start = "==================================================================================\n";
echo $output_header_start;
file_put_contents($tee_log_file, $output_header_start);

$command = "sudo stdbuf --output=L " . __DIR__ . "/../scripts/copy_settings_to_storage.sh " . escapeshellarg($getStr('storageLocation')) . " " . $path . " " . escapeshellarg($direction) . " " . escapeshellarg($remote_storage) . " " . escapeshellarg($compress) . " " . escapeshellarg($delete) . " " . $flagsEscaped;

// Breadcrumb the backup into the fppd.log timeline, like every other operation.
//
// The feed file has to keep its name and location for the duration of
// the run: it is not a log but a live progress FEED, polled once a second by
// backup.php (api/file/Logs/...) -- the ONE file under logs/ with a live reader.
// It only needs to exist FOR the run though, so the tail of this script writes
// the content into fppd.log and removes it. backup.php already relies on the
// file disappearing to detect completion (see CopyTimeoutError: "we rely on logs
// api returning a file not found error to signify the copy process ending").
$backupTarget = escapeshellcmd($direction) . ' ' . escapeshellcmd($getStr('storageLocation'));
FppdLogLine('copystorage.php', 'Backup', 'backup START: ' . $backupTarget . ' (detail: logs/' . basename($tee_log_file) . ', live)');

$output_command = "Command: " . $command . "\n";
echo $wrapped ? $output_command : htmlspecialchars($output_command);
file_put_contents($tee_log_file, $output_command, FILE_APPEND);

$output_header_end = "----------------------------------------------------------------------------------\n";
echo $output_header_end;
file_put_contents($tee_log_file, $output_header_end, FILE_APPEND);

// Explicit bash -o pipefail: system() otherwise runs this through /bin/sh
// (dash, no pipefail), so piping through "tee -a" would report tee's exit
// code -- which almost always succeeds regardless of whether the copy
// script itself failed -- rather than copy_settings_to_storage.sh's. With
// pipefail, the pipeline's reported status is the first stage that actually
// failed, so $backupRc (used below for the fppd.log FINISH line) means what
// it always claimed to.
// Unwrapped, the page is HTML, and the script repeats names from the request.
$asHtml = $wrapped ? '' : " | sed -u 's/&/\\&amp;/g; s/</\\&lt;/g; s/>/\\&gt;/g'";
system("/bin/bash -o pipefail -c " . escapeshellarg($command . " 2>&1 | tee -a " . $tee_log_file . $asHtml), $backupRc);
echo "\n";

sleep(2);

// The chosen settings areas, from the files the script staged.  Only from a
// copy that succeeded: a stage missing files would restore a partial area.
// The script leaves its end banner to this when it staged, and prints it.
if ($areaRestore) {
    $say = function ($text) use ($tee_log_file, $wrapped) {
        //Unwrapped, the page is HTML, and area names come from the backup's files
        echo $wrapped ? $text : htmlspecialchars($text);
        file_put_contents($tee_log_file, $text, FILE_APPEND);
    };
    if ($backupRc == 0) {
        $areaRc = 0;
        $say("\nRestoring settings area '" . $configArea . "' (keep network settings: " . ($keepNetworkChoice ? 'yes' : 'no') .
            ", keep player/remote settings: " . ($keepPlayerRemoteChoice ? 'yes' : 'no') . ")...\n");
        $restoreData = CollectBackupFromFolder($stage, 'File Copy restore of ' . $getStr('path'));
        doRestore($configArea, $restoreData, 'File Copy ' . $getStr('path'), $keepNetworkChoice, $keepPlayerRemoteChoice, 'filecopy');

        //One line per area (or sub-area) doRestore() tried, from its record.  An
        //area with sub-areas keeps their results one level down, and some such
        //areas also have a top-level SUCCESS, so look for the sub-areas first.
        $lines = array();
        $restored = array();
        //A failure is an attempt with a SUCCESS of false, as the page's result
        //box has it: an attempt with no SUCCESS had nothing to write (an
        //interface the backup has no config for).  ATTEMPT false is a record
        //kept as this player's own (another player's plugin privacy answers).
        $describe = function ($name, $info) use (&$lines, &$areaRc, &$restored) {
            if (!empty($info['SUCCESS'])) {
                $lines[] = "  " . $name . ": restored";
                $restored[] = $name;
            } else if (array_key_exists('ATTEMPT', $info) && $info['ATTEMPT'] === false) {
                $lines[] = "  " . $name . ": not restored (another player's; this player's own kept)";
            } else if (!empty($info['ATTEMPT']) && array_key_exists('SUCCESS', $info)) {
                $lines[] = "  " . $name . ": FAILED";
                $areaRc = 1;
            }
        };
        foreach ((array) $settings_restored as $area_key => $info) {
            if (!is_array($info)) {
                continue;
            }
            $subs = array_filter($info, 'is_array');
            if (!empty($subs)) {
                foreach ($subs as $sub_key => $sub_info) {
                    $describe($area_key . '/' . $sub_key, $sub_info);
                }
            } else if (array_key_exists('ATTEMPT', $info)) {
                $describe($area_key, $info);
            }
        }
        foreach ((array) $backup_errors as $error) {
            $lines[] = "  " . $error;
            $areaRc = 1;
        }
        //Nothing restored is not a failure: say why
        if (empty($lines)) {
            $lines[] = ($areaMain == 'network' && $keepNetworkChoice) ?
                "  Nothing restored: this player's network settings were kept (Keep this player's network settings is ticked)." :
                "  Nothing restored: the backup has nothing for that area, or it was made by an older FPP (choose Everything to copy its files as they are).";
        }
        $say(implode("\n", $lines) . "\n");

        //fppd runs the schedule it loaded; the other areas take the reboot doRestore() asks for
        $showSetupRestored = !empty(array_filter($restored, function ($name) {
            return strpos($name, 'show_setup/') === 0;
        }));
        if ($showSetupRestored) {
            SendCommand('R');
        }
        $backupRc = $areaRc;

        //The script's end banner, for how the restore ended (a failed copy
        //ended with it already)
        $banner = array();
        exec('/bin/bash ' . escapeshellarg(__DIR__ . '/../scripts/copy_settings_to_storage.sh') . ' --banner ' . escapeshellarg((string) $backupRc), $banner);
        $say(implode("\n", $banner) . "\n");
    }
    exec('sudo rm -rf -- ' . escapeshellarg($stage));
}

// $direction is the validated enum from above (re-reading raw $_GET here
// would fatal inside stripos on array input); $flags recoerced the same way.
$flags = $getStr('flags');
$isRestore = stripos($direction, 'FROM') === 0;
// From the flags the script ran with: a settings-area restore staged instead
// ("Stage"), and doRestore() sets these markers itself when it restores.
$hasConfig = in_array('Configuration', (array) $flagWords, true);
$hasPlugins = stripos($flags, 'Plugins') !== false;
$hasEeprom = stripos($flags, 'EEPROM') !== false;

// Restoring "Configuration", "Plugins", or "EEPROM" can bring in state from
// a box that doesn't match what's actually installed/running here --
// Service_* settings, packages, plugin binaries, cape hardware config, and
// more -- the same reconciliation an FPPOS reflash already needs. Rather
// than re-implementing pieces of that reconciliation ourselves (services
// were previously applied inline here; a plugin check was previously done
// inline too), just feed the restore into the exact same boot-time path a
// reflash already uses: handleBootActions() and checkInstallPackages()
// (FPPINIT_Config.cpp) already run every boot and no-op unless triggered, so
// this needs no new C++ -- just the same signal a reflash already produces.
// EEPROM restores don't strictly need BootActions/checkInstallPackages
// (cape hardware config, not packages/services), but setting them anyway
// costs nothing beyond a no-op boot pass, and it matches backup.php's
// virtualEEPROM area -- which gets the same unconditional treatment -- so
// there isn't a separate, narrower code path to maintain for this one case.
// Both markers require a full reboot, not just an fppd restart (fppinit
// start/postNetwork don't run on an fppd-only restart).
//
// Not gated on $backupRc === 0: a partial/failed copy still needs whatever
// DID land reconciled, same reasoning as backup.php's $restore_done-only gate.
// The exceptions are rc 90 (RC_REMOTE_MOUNT_FAILED in the script), returned
// when the remote host couldn't mount its device, and 91 (RC_REFUSED), when the
// script refused the run: nothing was copied.
//
// /fpp_restored, not the reflash's /fppos_upgraded (see backup.php).  The
// plugins themselves were installed on another box, so their fpp_install.sh
// never ran here and any native ones were built there: ask for a reinstall,
// as a reflash does.
$nothingCopied = in_array($backupRc, array(90, 91));
if ($isRestore && !$nothingCopied && ($hasConfig || $hasPlugins || $hasEeprom)) {
    WriteSettingToFile('rebootFlag', '1');
    WriteSettingToFile('BootActions', 'settings');
    exec('sudo touch /fpp_restored');
}
if ($isRestore && !$nothingCopied && $hasPlugins) {
    WriteSettingToFile('pluginReinstallNeededAfterOS', '1');
}

// fppd keeps the schedule it loaded: without this it ran the old one until the
// reboot a Configuration restore asks for.  Command presets reload themselves
// (a FileMonitor), and the holidays are rebuilt when user-holidays.json
// changes.  A stopped fppd reads the file when it starts.  (An area restore
// reloads it above, from the areas restored.)
if ($isRestore && !$nothingCopied && !empty(array_intersect(array('Configuration', 'All'), (array) $flagWords))) {
    require_once __DIR__ . '/commandsocket.php';
    SendCommand('R');
}

// Recorded in the plugin install history. An "All" restore replaces that file
// with the source's, so this entry, written after it, marks where the copy
// ends; "Plugins" brings in plugins outside the Plugin Manager, and
// "Configuration" replaces the settings file (plugin source flags included).
$copiedModes = array_values(array_intersect(array('All', 'Configuration', 'Plugins'), (array) $flagWords));
if ($isRestore && !$nothingCopied && !empty($copiedModes)) {
    require_once __DIR__ . '/common/pluginhistory.inc.php';
    AppendPluginHistory('', 'copied', array('modes' => $copiedModes, 'direction' => $direction));
}

// The run's output goes into the fppd.log timeline, and the progress file is
// then removed rather than kept as fpp_backup_filecopy_last.log.
//
// fpp_backup_filecopy_<feed>.log is a live progress FEED, not a log: it is
// polled once a second by backup.php while the copy runs (api/file/Logs/...),
// which is why it has to keep its name and location until the run ends.
// But it only ever needed to exist FOR the run. Renaming it to _last.log left a
// permanent file in logs/ holding exactly one backup -- the previous one was
// overwritten every time -- so it was simultaneously clutter AND a bad archive.
// fppd.log keeps every backup, is rotated, and is already in the Support Zip.
// A run is ~70 lines of rsync summaries (not per-file listings), so this costs
// the timeline very little.
if (is_readable($tee_log_file)) {
    FppdLogLine('copystorage.php', 'Backup', file_get_contents($tee_log_file));
    unlink($tee_log_file);
}
FppdLogLine('copystorage.php', 'Backup', 'backup FINISH: ' . $backupTarget . ' (rc=' . $backupRc . ')');
if (!$wrapped) {
    ?>

    ==========================================================================
    </pre>
        <a href='index.php'>Go to FPP Main Status Page</a><br>
    </body>

    </html>
<? } ?>
