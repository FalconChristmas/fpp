<?php
$skipJSsettings = 1;
// This script regenerates the Content Security Policy (CSP) for Apache. It exists so that JS can call the URL and regenerate the CSP without needing to reload the page.
require_once "config.php";
require_once "common.php";


$script_path = $fppDir . "/scripts/ManageApacheContentPolicy.sh";

// $SUDO, not "sudo": it is empty on macOS, where the web server runs as the
// user and a sudo with no terminal fails (or would ask for a password).
$output = shell_exec($SUDO . " bash " . escapeshellarg($script_path) . " regenerate 2>&1");

//echo "<pre>$output</pre>";
?>