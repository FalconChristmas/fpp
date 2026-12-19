<?

$lastUpdate = time();
$applyUpdate = true;
$wrapped = 0;
$baseFile = "unknown";
$keepOptFPP = 0;

if (isset($_GET['os'])) {
    $baseFile = basename($_GET['os']); // strip path components
    // Only allow safe filename characters (alphanumeric, hyphens, underscores, dots)
    if (!preg_match('/^[a-zA-Z0-9._-]+$/', $baseFile)) {
        echo "Invalid OS filename\n";
        exit(1);
    }
}

// Download Only is its own 'os-download' run, so it can't keep an older open
// os-upgrade run "fresh" (#3187).
$logOp = 'os-upgrade';
if (isset($_GET['downloadOnly'])) {
    $applyUpdate = false;
    $logOp = 'os-download';
}

if (isset($_GET['wrapped'])) {
    $wrapped = 1;
}

if (isset($_GET['keepOptFPP'])) {
    $keepOptFPP = 1;
}

// Validated before the lock, so a bad URL never takes it.
$osIsUrl = isset($_GET['os']) && preg_match('/^https?:/', $_GET['os']);
if ($osIsUrl) {
    // Defense in depth: reject non-http(s) / malformed URLs before wget
    if (!filter_var($_GET['os'], FILTER_VALIDATE_URL) || !preg_match('#^https?://#i', $_GET['os'])) {
        echo "Invalid OS URL\n";
        exit(1);
    }
    $baseFile = basename($_GET['os']);
    if (!preg_match('/^[a-zA-Z0-9._-]+$/', $baseFile)) { echo 'Invalid filename'; exit(1); }
}

$skipJSsettings = 1;
require_once "common.php";
// Shared operation logging -> logs/fpp_system_upgrades.log. The OS upgrade ends in a
// reboot that replaces the whole root filesystem, so the streamed dialog is
// otherwise the ONLY record of it: close the window (or lose the tab to the
// reboot) and a failed flash leaves nothing behind to diagnose. logs/ lives on
// the media tree, which upgradeOS-part2.sh's rsync never touches (it copies only
// bin etc lib opt root sbin usr var), so this log survives the image swap.
require_once "common/oplog.inc.php";
// Atomic server-side update lock (see common/updateLock.inc.php).
require_once "common/updateLock.inc.php";

// Before any output so a refusal is a 409 (downloadOnly too: it writes upload/<file>).
if ($osIsUrl || (isset($_GET['os']) && !isset($_GET['downloadOnly']))) {
    UpdateLockAcquireOrConflict($logOp, $baseFile);
}

if (!$wrapped) {
    echo "<html>\n";
    echo "<head>\n";
}

DisableOutputBuffering();

// Finish once started, even if the browser goes away: a closed tab must not stop
// PHP at the next echo.  part1/part2 survive behind their tee, but the sync and
// reboot below would be skipped, leaving the box running on a replaced root.
ignore_user_abort(true);

// Emit a "===== <message> =====" stage header, matching the shell helper
// logStage() in scripts/common (and the same helper in manualUpdate.php), so the
// streaming FPP OS Upgrade dialog can drive its status line from PHP-side phases
// too. The upgradeOS-part1/part2 scripts emit their own stages during the long
// filesystem copy. Reads as a section header in the log and doubles as the
// machine-parsed progress marker (see ParseLastStageMarker() in www/js/fpp.js).
function logStage($msg)
{
    global $baseFile, $logOp;
    echo "===== $msg =====\n";
    UpgradeLog($logOp, $baseFile, "===== $msg =====");
}

function downloadImage($localFile): bool
{
    echo "==========================================================================\n";
    echo "Downloading OS Image:\n";
    // Validate URL before SSRF; keep http/https only — matches UI contract.
    $rawUrl = $_GET['os'] ?? '';
    if (!filter_var($rawUrl, FILTER_VALIDATE_URL) || !preg_match('#^https?://#i', $rawUrl)) {
        echo "Invalid OS URL\n";
        return false;
    }
    $ch = curl_init();
    curl_setopt($ch, CURLOPT_FILE, $localFile);
    curl_setopt($ch, CURLOPT_URL, $rawUrl);
    curl_setopt($ch, CURLOPT_HEADER, 0);
    curl_setopt($ch, CURLOPT_CONNECTTIMEOUT, 10); // Connect in 10 seconds or less
    curl_setopt($ch, CURLOPT_TIMEOUT, 86400); // 1 Day Timeout to transfer
    curl_setopt($ch, CURLOPT_FOLLOWLOCATION, true);
    curl_setopt($ch, CURLOPT_PROGRESSFUNCTION, 'progress');
    curl_setopt($ch, CURLOPT_NOPROGRESS, false); // needed to make progress function work
    curl_setopt($ch, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    $result = curl_exec($ch);

    if ($result) {
        echo ("Download complete...\n");
        return true;
    } else {
        echo ("Download aborted!\n");
        $applyUpdate = false;
        $msg = curl_error($ch);
        echo ("Error Message: $msg");
    }
    return false;
}

if (!$wrapped) {
    ?>

    <title>
        FPP OS Upgrade
    </title>
    </head>

    <body>
        <h2>FPP OS Upgrade</h2>
        Image: <? echo htmlspecialchars($_GET['os'] ?? '', ENT_QUOTES | ENT_SUBSTITUTE, 'UTF-8'); ?><br>
        <pre><?
} else {
    echo "\nFPP OS Upgrade\n";
    echo "Image: " . htmlspecialchars($_GET['os'] ?? '', ENT_QUOTES | ENT_SUBSTITUTE, 'UTF-8') . "\n";
}

if ($osIsUrl) {

    // For now, we'll fork wget to get the file.   There is an issue with OpenSSL combined with the cURL built into PHP
    // on certain versions of debian (which includes what was shipped with FPP 8.5) which is causing very
    // slow transfers if using the above curl_easy stuff.

    // If an "Upgrade Source" other than github.com is configured (another FPP
    // instance on the LAN), pull the .fppos from that mirror's uploads dir
    // instead of re-downloading from GitHub. This matches the source setting
    // already honored by the FPP-software update path (scripts/git_pull). The
    // mirror is only a candidate; if it fails we fall back to the GitHub URL.
    global $settings;
    $upgradeSource = isset($settings['UpgradeSource']) ? $settings['UpgradeSource'] : 'github.com';
    $urls = array($_GET['os']);
    if ($upgradeSource != '' && $upgradeSource != 'github.com'
        && preg_match('#^https?://github\.com/#i', $_GET['os'])) {
        // $baseFile is the whitelist-validated basename() from above, safe to interpolate.
        array_unshift($urls, "http://" . fppUrlHostPort($upgradeSource) . "/api/file/uploads/" . $baseFile);
    }

    // Open the persistent run BEFORE the (potentially very long) image
    // download so other browsers report the update for its full lifetime,
    // and before the first stage so the stage is never empty mid-download.
    // upgradeOS-part1.sh emits its own outer START afterwards; the activity
    // endpoint treats that as a continuation of this run (stable runId).
    // A Download Only opens an os-download run instead, closed by its FINISH below.
    UpgradeLog($logOp, $baseFile, "===== $logOp START: " . $baseFile . " =====");
    if (isset($_GET['downloadOnly'])) {
        $osDownloadStarted = true;
    } else {
        $osUpgradeActivityStarted = true;
    }
    logStage("Downloading OS image");
    $rc = 1;
    foreach ($urls as $idx => $url) {
        // Validate each URL (including mirror) before shell use
        if (!filter_var($url, FILTER_VALIDATE_URL) || !preg_match('#^https?://#i', $url)) {
            UpgradeLog($logOp, $baseFile, "Skipping invalid URL: " . $url);
            continue;
        }
        if (count($urls) > 1) {
            if ($idx == 0) {
                UpgradeEchoLog($logOp, $baseFile, "Downloading from local FPP mirror {$upgradeSource}...\n");
            } else {
                UpgradeEchoLog($logOp, $baseFile, "Mirror download failed, falling back to GitHub...\n");
            }
        }
        // --progress=dot:giga (not bar:force): the output of this command is
        // passthru'd straight into the browser's streamed <pre>, not a terminal.
        // The bar style redraws one line via \r, which has nowhere to "redraw" in
        // a streamed HTML response -- passthru() just forwards every \r-terminated
        // update as more bytes appended to the page, so the dialog fills up with a
        // new line per update. dot:giga instead emits real \n-terminated summary
        // lines at large (1GB-per-row) intervals, which suits both the streamed
        // dialog and an OS-image-sized download.
        // The LAN mirror gets two quick tries, GitHub its 20.
        $isMirror = (count($urls) > 1 && $idx == 0);
        $maxTries = $isMirror ? 2 : 20;
        $mirrorOpts = $isMirror ? "--tries=1 --connect-timeout=10 --read-timeout=30 " : "";
        $command = "sudo wget -c --quiet --show-progress --progress=dot:giga " . $mirrorOpts . escapeshellarg($url) . " -O " . escapeshellarg("/home/fpp/media/upload/$baseFile") . " 2>&1";
        $retryCount = 0;
        while ($retryCount < $maxTries && $rc != 0) {
            // The command carries the caller's URL, and some viewers render this
            // stream as HTML (the page itself, About's upgrade dialog): no tags.
            echo "Running command: " . str_replace(array('<', '>'), array('&lt;', '&gt;'), $command) . "\n";
            // The URL (not the \r-heavy progress bar that passthru streams to the
            // browser) is what matters on disk: which mirror was used, and how many
            // attempts it took. A 20-deep retry loop silently burning through
            // attempts was previously indistinguishable from a first-try success.
            UpgradeLog($logOp, $baseFile, "Downloading " . $url . " (attempt " . ($retryCount + 1) . " of " . $maxTries . ")");
            passthru($command, $rc);
            $retryCount++;
        }
        UpgradeLog($logOp, $baseFile, "wget rc=" . $rc . " after " . $retryCount . " attempt(s) from " . $url);
        if ($rc == 0) {
            break;
        }
    }
    if ($rc != 0) {
        UpgradeEchoLog($logOp, $baseFile, "Download aborted!\n");
        $applyUpdate = false;
    } else {
        UpgradeEchoLog($logOp, $baseFile, "Download complete...\n");
    }

    /*
    $localFile = fopen("/home/fpp/media/upload/$baseFile", "wb");

    if (!downloadImage($localFile)) {
        echo "Failed to download image, retrying.\n";
        fclose($localFile);
        unlink("/home/fpp/media/upload/$baseFile");
        $localFile = fopen("/home/fpp/media/upload/$baseFile", "wb");
        downloadImage($localFile);
    }
    fclose($localFile);
    */
}

$full_fppos_path = "/home/fpp/media/upload/$baseFile";

// Open the run for local-image / pre-apply failure paths too (the download
// path above already opened it; the flag keeps exactly one PHP-side START).
// Every early abort below then pairs with the terminal Failed marker in the
// wrapped !$applyUpdate branch, so re-attached viewers see the outcome
// instead of a stale open run. downloadOnly opens no os-upgrade run, nor
// do direct hits with no ?os= (no upgrade intent: avoids START/Failed
// noise flipping the banner for a mere page load).
if ((!isset($osUpgradeActivityStarted) || !$osUpgradeActivityStarted) && !isset($_GET['downloadOnly']) && isset($_GET['os'])) {
    UpgradeLog('os-upgrade', $baseFile, "===== os-upgrade START: " . $baseFile . " =====");
    $osUpgradeActivityStarted = true;
}

if (!file_exists($full_fppos_path)) {
    UpgradeEchoLog($logOp, $baseFile, "File does not exist, aborting: $full_fppos_path\n");
    $applyUpdate = false;
} else if (filesize($full_fppos_path) == 0) {
    UpgradeEchoLog($logOp, $baseFile, "File is empty, aborting: $full_fppos_path\n");
    $applyUpdate = false;
} else {
    UpgradeLog($logOp, $baseFile, "Image ready: $full_fppos_path (" . filesize($full_fppos_path) . " bytes)");
}

// The fppos upgrade re-flashes the running root filesystem in place
// (upgradeOS-part2.sh rsync's bin etc lib opt root sbin usr var over the live
// root, with the running OS still on disk). If free space is low, that copy can
// die partway through and a half-written root cannot boot. Refuse to start
// unless the root filesystem has room for the image plus the new OS being
// written; the UI-side 200MB guard in about.php is not enforced server-side and
// is too small for the actual copy.
if ($applyUpdate) {
    $imageSize = filesize($full_fppos_path);
    $rootFree = disk_free_space("/");
    $requiredFree = 2 * $imageSize;
    if ($rootFree !== false && $rootFree < $requiredFree) {
        UpgradeEchoLog('os-upgrade', $baseFile, sprintf(
            "Not enough free space on the root filesystem to apply %s: %s bytes free, %s bytes required (2x the image size).\n",
            $baseFile,
            number_format($rootFree),
            number_format($requiredFree)
        ));
        UpgradeLog('os-upgrade', $baseFile, "Aborting - insufficient free space on root filesystem");
        $applyUpdate = false;
    }
}

if ($applyUpdate) {
    // The run was already opened above (download path) or at the file
    // checks (local-image path); part1 emits its own START next.
    logStage("Applying OS image");

    # Ensure /proc/sysrq-trigger is writable by fpp for reboot later.  Do it now whilst libraries are all good
    system($SUDO . " chmod a+w /proc/sysrq-trigger");

    $TMP_FILE = "/home/fpp/media/tmp/upgradeOS-part1.sh";
    echo ("Checking for previous $TMP_FILE\n");
    if (file_exists($TMP_FILE)) {
        echo ("Cleaning up from previous upgradeOS\n");
        system($SUDO . " rm $TMP_FILE");
    }
    copy("$fppDir/SD/upgradeOS-part1.sh", $TMP_FILE);
    if ($keepOptFPP) {
        system($SUDO . " touch /home/fpp/media/tmp/keepOptFPP");
    } else {
        system($SUDO . " rm /home/fpp/media/tmp/keepOptFPP");
    }
    chmod($TMP_FILE, 0775);
    #system($SUDO . " stdbuf --output=L --error=L $TMP_FILE /home/fpp/media/upload/$baseFile");
    $return_code = 0;
    // keepOptFPP decides whether the running /opt/fpp survives the image copy --
    // the difference between "upgraded the OS" and "upgraded the OS and replaced
    // FPP", which is the first thing worth knowing when a box comes back wrong.
    UpgradeLog('os-upgrade', $baseFile, "Running upgradeOS-part1.sh (keepOptFPP=" . ($keepOptFPP ? "1" : "0") . ")");
    // part1 installs its own tee onto fpp_system_upgrades.log and captures part2's
    // chroot'd output too, so its lines are logged by the script side.
    // 2>&1: system() streams only stdout, and part1 only folds stderr into it
    // when logs/ is writable. Errors such as chroot's "Exec format error" for an
    // image of the wrong architecture otherwise land in the apache error log,
    // leaving the dialog with no sign that the copy never ran.
    system($SUDO . " $TMP_FILE /home/fpp/media/upload/$baseFile 2>&1", $return_code);
    UpgradeLog('os-upgrade', $baseFile, "upgradeOS-part1.sh rc=" . $return_code);
} else {
    UpgradeEchoLog($logOp, $baseFile, "Skipping update\n");
}

if (!empty($osDownloadStarted)) {
    $downloadRc = ($rc == 0 && file_exists($full_fppos_path) && filesize($full_fppos_path) > 0) ? 0 : 1;
    UpgradeLog($logOp, $baseFile, "===== os-download FINISH: " . $baseFile . " (rc=" . $downloadRc . ") =====");
}

if (!$wrapped) {
    // Non-streaming mode has no status line to drive, so log the outcome without
    // echoing a stage marker into the HTML. A Download Only closed its run above.
    if (!isset($_GET['downloadOnly'])) {
        UpgradeLog('os-upgrade', $baseFile, ($applyUpdate && ($return_code == 0)) ? "===== Rebooting =====" : "===== Upgrade Failed =====");
    }
    ?></pre>
        ==========================================================================
        <? if ($applyUpdate && ($return_code == 0)) { ?>
        <b>Rebooting.....Close this window and refresh the screen. It might take a minute or so for FPP to reboot</b>
        <? } else if ($applyUpdate) { ?>
        <b>FPP UPGRADE FAILED. The system will not reboot; see the output above.</b><br>
        <? } ?>
        <a href='index.php'>Go to FPP Main Status Page</a><br>
        <a href='about.php'>Go back to FPP Upgrade page</a><br>
    </body>

    </html>
    <?
} else if ($applyUpdate && ($return_code == 0)) {
    logStage("Rebooting");
    echo "Rebooting.....Close this window and refresh the screen. It might take a minute or so for FPP to reboot\n";
} else if (!$applyUpdate) {
    // Close the PHP-side run opened above so re-attached viewers see the
    // outcome instead of a stale open run. downloadOnly is not a failure
    // (its os-download run was closed above).
    if (!isset($_GET['downloadOnly']) && !empty($osUpgradeActivityStarted)) {
        UpgradeLog('os-upgrade', $baseFile, "===== Upgrade Failed =====");
    }
    echo "==========================================================================\n";
} else {
    logStage("Upgrade Failed");
    echo "FPP UPGRADE FAILED\n";
    echo "==========================================================================\n";
}
while (@ob_end_flush())
    ;
flush();
session_write_close();

if ($applyUpdate && ($return_code == 0)) {
    # End the response now: the sysrq reboot below never closes it.
    if (function_exists('fastcgi_finish_request')) {
        fastcgi_finish_request();
    }

    sleep(3);

    # Flush the log (and anything else still dirty) before the sysrq reboot
    # below: "echo b" is an IMMEDIATE reset that does not sync, so without this
    # the tail of fpp_system_upgrades.log -- exactly the part describing the reboot we
    # are about to do -- can be lost from the page cache. part1 syncs before it
    # returns, but the PHP-side lines are written after that.
    #
    # sysrq "s" (kernel-level sync), NOT system("sync"): part2 has just rsynced a
    # new root filesystem over the running one, so /bin/sync and the libraries it
    # needs may no longer be loadable. That is the whole reason 593cda7dd replaced
    # `shutdown -r now` with the sysrq write below, and pre-chmods the trigger at
    # the top of this block "whilst libraries are all good". "echo" is a shell
    # builtin, so this needs no binary the reboot below does not already need, and
    # it goes through the same trigger: sync is sysrq bit 16 and reboot is bit 128,
    # both set in Debian's default kernel.sysrq of 438 -- if one is unavailable the
    # reboot itself would not work either. Do NOT "simplify" this back to sync(1).
    # sysrq "s" only queues the sync, so fsync the logs in-process first and give
    # the queued sync time before "b" (#3187: the log tail came back as NULs).
    foreach (array('fpp_system_upgrades.log', 'fppd.log') as $logName) {
        $logFh = @fopen(OpLogDir() . '/' . $logName, 'r');
        if ($logFh) {
            @fsync($logFh);
            fclose($logFh);
        }
    }
    system("echo s > /proc/sysrq-trigger");
    sleep(3);

    # Force reboot the system, try a variety of methods
    # to see if one will properly trigger
    system("echo b > /proc/sysrq-trigger");

    sleep(1);
    system("echo b | sudo tee /proc/sysrq-trigger");

    sleep(1);
    system("shutdown -r now");
}

function progress($resource, $download_size, $downloaded, $upload_size, $uploaded)
{
    global $lastUpdate;
    global $filename;
    $now = time();
    if ($now <= $lastUpdate) {
        return;
    } else {
        $delta = 1;
        if ($download_size > 0) {
            $delta = 5;
        }
        $lastUpdate = $now + $delta;

    }

    if ($download_size > 0) {
        echo ("Progress: ");
        echo intval($downloaded / $download_size * 100);
        echo ("%");
    } else {
        echo ("Finding Remote Host");
    }
    echo ("\n");

    flush();
}
?>
