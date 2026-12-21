<?

$wrapped = 0;

if (isset($_GET['wrapped'])) {
    $wrapped = 1;
}

// Checked before anything is sent: once output has started (buffering is off
// below) http_response_code() can no longer change the status, and the
// refusal reached the client as a 200.
$rawVersion = $_GET['version'] ?? '';
// Allow branch/tag/SHA names (e.g. master, v10.0, HEAD, a1b2c3d4) — letters, numbers, _, ., -, / only, no .. or leading -.
if (!preg_match('/^[A-Za-z0-9_.\/-]+$/', $rawVersion) || strpos($rawVersion, '..') !== false || $rawVersion === '' || $rawVersion[0] === '-') {
    http_response_code(400);
    echo "Invalid version";
    exit(0);
}
$version = $rawVersion;

$skipJSsettings = 1;
require_once "common.php";
// Atomic server-side update lock (see common/updateLock.inc.php).
require_once "common/updateLock.inc.php";

DisableOutputBuffering();

// Hold the update lock for the whole checkout+rebuild so a concurrent
// starter gets 409 instead of stacking a second mutation on top. Also
// survive a closed tab mid-run like the other update endpoints.
ignore_user_abort(true);

UpdateLockAcquireOrConflict('fpp-version-checkout', $version);
// After the lock, so its 409 is not lost behind the page's first bytes either.
if (!$wrapped) {
    echo "<html>\n";
}
if (!$wrapped) {
    ?>
<head>
<title>
Checkout specific Git version
</title>
</head>
<body>
<h2>Checkout specific Git version</h2>
Version: <?echo ($version); ?><br>
<pre>
<?
} else {
    echo "Checkout specific Git version\n";
    echo "Version: $version\n";
}

?>
==========================================================================
Switching versions:
<?
system($SUDO . " " . escapeshellarg($fppDir . "/scripts/git_checkout_version") . " " . escapeshellarg($version), $switchStatus);
if ($switchStatus === 0) {
    $switchResult = "Switch complete, you may need to reload the page for changes to be visible.";
} else if ($switchStatus === 5) {
    $switchResult = "Switch FAILED at a configuration step.  The version was changed, but some features or fixes may not work.  FPP will try it again at the next update.  If it keeps happening, please report it and include a Diagnostic Report.";
} else if ($switchStatus === 3) {
    $switchResult = "Switch FAILED.  The version was changed, but FPP could not be built, so it may not run.  See the errors above.";
} else {
    $switchResult = "Switch FAILED.  FPP may not be on the version you chose.  See the errors above, then try again.";
}
?>
==========================================================================
<?
if (!$wrapped) {
    ?>
</pre>
<?= $switchResult ?><br>
<a href='index.php'>Go to FPP Main Status Page</a><br>
<a href='about.php'>Go back to FPP System Upgrade page</a><br>
</body>
</html>
<?
} else {
    echo $switchResult . "\n";
}
?>
