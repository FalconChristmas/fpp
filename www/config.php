<?php

require_once "common.php";

setlocale(LC_CTYPE, "en_US.UTF-8");

$SUDO = "sudo";
$debug = false;
$fppRfsVersion = "Unknown";

// Where $mediaDirectory came from, for the missing-media banner in menu.inc:
// the sentence naming the source, media_root.txt's exact bytes (null when
// there is no file, false when the web server cannot read it) and mkdir's
// error, all handed to common/mediaDiagnose.inc.php when the banner shows.
$mediaDirectorySource = "";
$mediaRootRaw = null;
$mediaDirectoryMkdirError = "";
if (file_exists(__DIR__ . "/media_root.txt")) {
    $mediaDirectorySource = "It is set by " . __DIR__ . "/media_root.txt";
    $mediaRootRaw = @file_get_contents(__DIR__ . "/media_root.txt");
    $mediaDirectory = trim((string) $mediaRootRaw);
    $fppHome = dirname($mediaDirectory);
} else if (is_dir("/home/fpp")) {
    $mediaDirectorySource = "There is no " . __DIR__ . "/media_root.txt, so the /home/fpp/media default is used";
    $fppHome = "/home/fpp";
    $mediaDirectory = "/home/fpp/media";
} else {
    $mediaDirectorySource = "There is no " . __DIR__ . "/media_root.txt and no /home/fpp, so a temporary folder is used";
    $fppHome = sys_get_temp_dir() . "/fpp";
    if (!is_dir($fppHome)) {
        mkdir($fppHome);
    }
    $mediaDirectory = $fppHome . "/fpp";
}
if (str_contains($mediaDirectory, "\0")) {
    // fopen(), mkdir() and most other filesystem calls throw a ValueError on
    // a NUL byte, which @ does not silence, so a path holding one would take
    // down every page and API call.  Make it a harmless path that does not
    // exist; the banner reports the real bytes from $mediaRootRaw.
    $mediaDirectory = str_replace("\0", "\\0", $mediaDirectory);
    $mediaDirectoryMkdirError = "not tried, the path contains a NUL byte";
} else if ($mediaDirectory == "" || $mediaDirectory[0] != '/') {
    // A relative path would be created under the web server's working
    // directory (inside /opt/fpp/www), pass is_dir(), and quietly collect
    // every setting and upload there.
    $mediaDirectoryMkdirError = "not tried, the path is not absolute";
} else if (!is_dir($mediaDirectory)) {
    // Recursive, because the usual shape of a wrong media_root.txt is a path
    // whose parent is missing too.  Silenced, because a path that cannot be
    // created is reported properly by the banner in menu.inc rather than as a
    // PHP warning printed into the middle of whatever page ran first.
    error_clear_last();
    if (!@mkdir($mediaDirectory, 0777, true)) {
        $mediaDirectoryMkdirError = preg_replace('/^mkdir\(\): /', '', error_get_last()['message'] ?? '');
    }
}
$settingsFile = $mediaDirectory . "/settings";

if (file_exists("/etc/fpp/rfs_version")) {
    $fppRfsVersion = trim(file_get_contents("/etc/fpp/rfs_version"));
}

if (file_exists(__DIR__ . "/fppversion.php")) {
    include_once __DIR__ . "/fppversion.php";
} else {
    include_once __DIR__ . "/fppunknown_versions.php";
}

// Allow overrides that we'll ignore from the git repository to make it
// easier to develop on machines configured differently than our current
// Pi image.
if (file_exists('.config.php')) {
    @include '.config.php';
}

// Settings array so we can stop making individual variables for each new setting
$settings = array();
$pluginSettings = array();
$themeInfo = array();

$themeInfo["FOOTER_URL"] = "https://www.falconplayer.com";
$themeInfo["FOOTER_URL_TEXT"] = "www.falconplayer.com";

$themeInfo["HEADER_LOGO1"] = "/images/redesign/falconlogo.svg";
$themeInfo["HEADER_LOGO2"] = "/images/redesign/fpp-logo.svg";

// FIXME, need to convert other settings below to use this array
$settings['fppMode'] = "player";

/**
 * The URL of a file under www/ with ?ref=<its mtime> added, as the pages give
 * their scripts and stylesheets.  Apache lets a browser keep such a URL for a
 * year without asking, since it changes whenever the file does; a file asked
 * for without one is revalidated.  Anything that is not a file under www/ (an
 * absolute URL, one with a query already, a missing file) comes back as is.
 */
function VersionedAssetURL($url)
{
    if (!is_string($url) || $url === '' || strpbrk($url, '?#') !== false ||
        preg_match('#^([a-z][a-z0-9+.-]*:|//)#i', $url)) {
        return $url;
    }
    $mtime = @filemtime(__DIR__ . '/' . ltrim($url, '/'));
    return ($mtime === false) ? $url : $url . '?ref=' . $mtime;
}

// Helper function for accessing the global settings array
function GetSettingValue($setting, $default = '', $prefix = '', $suffix = '')
{
    global $settings;

    if (isset($settings[$setting])) {
        if ($settings[$setting] != '') {
            return $prefix . $settings[$setting] . $suffix;
        } else {
            return $default;
        }

    }

    return $default;
}

/**
 * The directory ParseFileCached() keeps its files in, or '' when there is none
 * to be had.
 *
 * What is in it gets include'd, so it must not be in a directory the file API
 * serves by default: that rules out media/tmp, where FPP's JSON caches live
 * (MapDirectoryKey() gets "tmp" from GetDirSetting()).  /tmp is shared, so the
 * directory has to be our own and not writable by anyone else, or it is not
 * used.
 */
function ParsedFileCacheDir()
{
    static $cacheDir = null;
    if ($cacheDir !== null) {
        return $cacheDir;
    }
    $cacheDir = '';
    if (!function_exists('posix_geteuid')) {
        return $cacheDir;
    }
    $uid = posix_geteuid();
    $dir = sys_get_temp_dir() . '/fpp-php-cache-' . $uid;
    $st = @lstat($dir);
    if ($st === false) {
        @mkdir($dir, 0700); // another request may have just made it
        $st = @lstat($dir);
    }
    if ($st !== false && ($st['mode'] & 0170000) === 0040000 &&
        $st['uid'] === $uid && ($st['mode'] & 0022) === 0) {
        $cacheDir = $dir;
    }
    return $cacheDir;
}

/**
 * $parse($file), kept from one request to the next until $file changes.
 *
 * The result is stored as PHP source, so opcache serves it from shared memory
 * without parsing anything.  Any trouble with the cache just means $parse() is
 * called, as it would be without one.
 *
 * $parse must return arrays and scalars only, or null for a failure, which is
 * not stored.  $version is a string for whatever the result depends on besides
 * $file, such as the state of another file $parse reads: the copy is made again
 * when it differs.
 */
function ParseFileCached($file, $name, $parse, $version = '')
{
    $st = @stat($file);
    $dir = ParsedFileCacheDir();
    if ($st === false || $dir === '') {
        return $parse($file);
    }

    // ctime as well: an unpacked or copied file can keep its old mtime.
    $key = implode('|', array($file, $st['mtime'], $st['ctime'], $st['size'], $version));
    $cacheFile = $dir . '/' . $name . '-' . md5($file) . '.php';
    // opcache does not keep a file dated in the future, which a copy is once a
    // clock that was ahead has been put right.  Make that one again.
    if (is_file($cacheFile) && @filemtime($cacheFile) <= time()) {
        $cached = null;
        // A damaged copy without its "<?php" would be printed into the page.
        ob_start();
        try {
            $cached = @include $cacheFile;
        } catch (\Throwable $e) {
            // Damaged; replaced below.
        } finally {
            $printed = ob_get_clean();
        }
        if ($printed === '' && is_array($cached) && isset($cached['key'], $cached['data']) &&
            $cached['key'] === $key) {
            return $cached['data'];
        }
    }

    $data = $parse($file);

    // A file changed this second can change again without its times or size
    // showing it, so leave that one for a later request to store.
    if ($data === null || abs(time() - $st['ctime']) < 2) {
        return $data;
    }

    // Making the PHP source costs more than $parse() did, so do not do it for
    // nothing: not within a minute of a failed store (/tmp is full), nor when
    // no file can be made here at all.
    $failed = $cacheFile . '.failed';
    $failedAt = @filemtime($failed);
    $tmp = $cacheFile . '.' . getmypid() . '.tmp';
    if (($failedAt !== false && abs(time() - $failedAt) < 60) || !@touch($tmp)) {
        return $data;
    }

    // Write then rename so a reader never sees a half-written file.
    $php = '<?php return ' . var_export(array('key' => $key, 'data' => $data), true) . ";\n";
    $stored = @file_put_contents($tmp, $php) === strlen($php);
    // opcache does not keep a file less than two seconds old either.
    @touch($tmp, time() - 10);
    if (!$stored || !@rename($tmp, $cacheFile)) {
        @unlink($tmp);
        @touch($failed);
    } else if (function_exists('opcache_invalidate')) {
        @opcache_invalidate($cacheFile, true);
    }
    return $data;
}

$settingGroups = array();
$settingInfos = array();
$pluginSettingInfosLoaded = 0;

function LoadSettingInfos()
{
    global $settings;
    global $settingInfos;
    global $settingGroups;

    if (empty($settingInfos) || empty($settingGroups)) {
        $file = $settings['fppDir'] . '/www/settings.json';
        $parse = function ($file) {
            return json_decode(file_get_contents($file), true);
        };
        // Without opcache (the php command line) PHP would have to compile the
        // cached copy, which takes longer than decoding the JSON.
        $opcache = ini_get(in_array(PHP_SAPI, array('cli', 'phpdbg')) ? 'opcache.enable_cli' : 'opcache.enable');
        $data = $opcache ? ParseFileCached($file, 'settings', $parse) : $parse($file);
        $settingInfos = $data['settings'];
        $settingGroups = $data['settingGroups'];
    }
}

function LoadLocale()
{
    global $settings;
    $locale = array();

    if (!isset($settings['Locale'])) {
        $settings['Locale'] = 'Global';
    }

    $localeFile = $settings['fppDir'] . '/etc/locale/Global.json';
    if (file_exists($localeFile)) {
        $localeStr = file_get_contents($localeFile);
        $locale = json_decode($localeStr, true);
    }

    if ($settings['Locale'] != 'Global') {
        $localeFile = $settings['fppDir'] . '/etc/locale/' . $settings['Locale'] . '.json';
        if (file_exists($localeFile)) {
            $localeStr = file_get_contents($localeFile);
            $tmpLocale = json_decode($localeStr, true);

            // Merge holidays arrays properly instead of replacing
            if (isset($locale['holidays']) && isset($tmpLocale['holidays'])) {
                $tmpLocale['holidays'] = array_merge($locale['holidays'], $tmpLocale['holidays']);
            }

            $locale = array_merge($locale, $tmpLocale);
        }
    }

    $settings['locale'] = $locale;
}

function ApprovedCape($v)
{
    if (isset($v["vendor"])) {
        if (
            isset($v["vendor"]["name"]) && ($v["vendor"]["name"] == "Upgrade")
            && isset($v["designer"]) && ($v["designer"] == "Unknown")
        ) {
            return true;
        }
        if (isset($v["vendor"]["name"]) && ($v["vendor"]["name"] == 'FalconChristmas.com')) {
            return true;
        }
    }
    if (isset($v["verifiedKeyId"]) && $v["verifiedKeyId"] != "") {
        return true;
    }
    return false;
}

// Set some defaults
$fppMode = "player";
$fppDir = dirname(dirname(__FILE__));
$bootDirectory = file_exists("/boot/firmware") ? "/boot/firmware" : "/boot";
$pluginDirectory = $mediaDirectory . "/plugins";
$configDirectory = $mediaDirectory . "/config";
$docsDirectory = $fppDir . "/docs";
$musicDirectory = $mediaDirectory . "/music";
$sequenceDirectory = $mediaDirectory . "/sequences";
$playlistDirectory = $mediaDirectory . "/playlists";
$eventDirectory = $mediaDirectory . "/events";
$videoDirectory = $mediaDirectory . "/videos";
$imageDirectory = $mediaDirectory . "/images";
$effectDirectory = $mediaDirectory . "/effects";
$scriptDirectory = $mediaDirectory . "/scripts";
$logDirectory = $mediaDirectory . "/logs";
$uploadDirectory = $mediaDirectory . "/upload";
$virtualDisplayAssetsDirectory = $mediaDirectory . "/virtualdisplay_assets";
$universeFile = $mediaDirectory . "/universes";
$scheduleFile = $mediaDirectory . "/schedule";
$bytesFile = $mediaDirectory . "/bytesReceived";
$outputProcessorsFile = $mediaDirectory . "/config/outputprocessors.json";
$exim4Directory = $mediaDirectory . "/exim4";
$timezoneFile = $mediaDirectory . "/timezone";
$volume = 0;
$emailenable = "0";
$emailguser = "";
$emailgpass = "";
$emailfromtext = "";
$emailtoemail = "";

if ($debug) {
    error_log("DEFAULTS:");
    error_log("fppDir: $fppDir");
    error_log("fppMode: $fppMode");
    error_log("settings: $settingsFile");
    error_log("media: $mediaDirectory");
    error_log("music: $musicDirectory");
    error_log("event: $eventDirectory");
    error_log("video: $videoDirectory");
    error_log("sequence: $sequenceDirectory");
    error_log("playlist: $playlistDirectory");
    error_log("effects: $effectDirectory");
    error_log("scripts: $scriptDirectory");
    error_log("logs: $logDirectory");
    error_log("uploads: $uploadDirectory");
    error_log("plugins: $pluginDirectory");
    error_log("universe: $universeFile");

    error_log("schedule: $scheduleFile");
    error_log("outputProcessors: $outputProcessorsFile");
    error_log("bytes: $bytesFile");
    error_log("volume: $volume");
    error_log("emailenable: $emailenable");
    error_log("emailguser: $emailguser");
    error_log("emailfromtext: $emailfromtext");
    error_log("emailtoemail: $emailtoemail");
}

$settings['HostDescription'] = '';
$settings['fppBinDir'] = $fppDir . '/src';
$settings['wwwDir'] = $fppDir . '/www';

$settings['Platform'] = false;
if (file_exists("/etc/fpp/platform")) {
    $settings['Platform'] = trim(file_get_contents("/etc/fpp/platform"));
}

if (file_exists($mediaDirectory . "/tmp/cape-info.json")) {
    $cape_info = json_decode(file_get_contents($mediaDirectory . "/tmp/cape-info.json"), true);
    $settings['cape-info'] = $cape_info;
}

$settings['statsPublishUrl'] = "https://fppstats.falconchristmas.com/api/upload";
$settings['statsFile'] = "/tmp/fpp_stats.json";
$settings['Variant'] = $settings['Platform'];
$settings['SubPlatform'] = "";
$settings['OSImagePrefix'] = "";

if ($settings['Platform'] == false) {
    $settings['Platform'] = exec("uname -s");
    $settings['Variant'] = $settings['Platform'];
}
$settings['HostName'] = 'FPP';
$settings["IsDesktop"] = false;
if (file_exists("/etc/fpp/desktop")) {
    $settings["IsDesktop"] = true;
}
$settings['BeaglePlatform'] = false;
// Is64Bit is true on any 64-bit FPP build (Pi64, BB64, future arm64 boards).
// Use this in plugin/PHP code that needs to gate on 64-bit binary slots
// rather than asking "am I a Pi?" / "am I a Beagle?".
$settings['Is64Bit'] = (PHP_INT_SIZE === 8);
if ($settings['Platform'] == "Raspberry Pi") {
    $settings['OSImagePrefix'] = $settings['Is64Bit'] ? "Pi64" : "Pi";
    $settings['LogoLink'] = "http://raspberrypi.org/";
    $settings['SubPlatform'] = trim(file_get_contents("/sys/firmware/devicetree/base/model"));

    if (preg_match('/Pi Model A Rev/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Model A";
        $settings['Logo'] = "Raspberry_Pi_A.svg";
    } else if (preg_match('/Pi Model B Rev/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Model B";
        $settings['Logo'] = "Raspberry_Pi_B.svg";
    } else if (preg_match('/Pi Model A Plus/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Model A+";
        $settings['Logo'] = "Raspberry_Pi_Aplus.svg";
    } else if (preg_match('/Pi Model B Plus/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Model B+";
        $settings['Logo'] = "Raspberry_Pi_Bplus.svg";
    } else if (preg_match('/Pi 2 Model B/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Pi 2 Model B";
        $settings['Logo'] = "Raspberry_Pi_2.svg";
    } else if (preg_match('/Pi 3 Model B Plus/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Pi 3 Model B+";
        $settings['Logo'] = "Raspberry_Pi_3Bplus.svg";
    } else if (preg_match('/Pi 3 Model A Plus/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Pi 3 Model A+";
        $settings['Logo'] = "Raspberry_Pi_3Aplus.svg";
    } else if (preg_match('/Pi 3 Model B/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Pi 3 Model B";
        $settings['Logo'] = "Raspberry_Pi_3.svg";
    } else if (preg_match('/Pi 4/', $settings['SubPlatform']) || preg_match('/Pi Compute Module 4/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Pi 4";
        $settings['Logo'] = "Raspberry_Pi_4.svg";
    } else if (preg_match('/Pi 5/', $settings['SubPlatform']) || preg_match('/Pi Compute Module 5/', $settings['SubPlatform'])) {
        $settings['Variant'] = "Pi 5";
        $settings['Logo'] = "Raspberry_Pi_5.svg";
    } else if (preg_match('/Pi Zero 2 W/', $settings['SubPlatform'])) {
        $settings['Variant'] = "PiZero 2 W";
        $settings['Logo'] = "Raspberry_Pi_Zero2W.svg";
    } else if (preg_match('/Pi Zero 2/', $settings['SubPlatform'])) {
        $settings['Variant'] = "PiZero 2";
        $settings['Logo'] = "Raspberry_Pi_Zero2.svg";
    } else if (preg_match('/Pi Zero W/', $settings['SubPlatform'])) {
        $settings['Variant'] = "PiZero W";
        $settings['Logo'] = "Raspberry_Pi_ZeroW.svg";
    } else if (preg_match('/Pi Zero/', $settings['SubPlatform'])) {
        $settings['Variant'] = "PiZero";
        $settings['Logo'] = "Raspberry_Pi_Zero.svg";
    } else if ($settings['SubPlatform'] == "V2P-CA15") {
        $settings['Variant'] = "qemu";
        $settings['Logo'] = "QEMU_Logo.png";
        $settings['LogoLink'] = "http://qemu.org/";
    } else {
        $settings['Variant'] = "UNKNOWN";
        $settings['Logo'] = "Raspberry_Pi_Logo.svg";
    }
} else if ($settings['Platform'] == "BeagleBone 64") {
    $settings['OSImagePrefix'] = "BB64";
    $settings['LogoLink'] = "http://beagleboard.org/";
    $settings['BBB_Tethering'] = "1";
    $settings['SubPlatform'] = trim(file_get_contents("/proc/device-tree/model"));
    $settings['BeaglePlatform'] = true;
    // The device-tree model reads "BeagleBoard.org PocketBeagle2" on both the
    // base board and the industrial one, so it cannot tell them apart.  Only
    // the industrial has eMMC populated -- the base board ships with the
    // footprint empty -- and mmcblk0 is the eMMC slot on this platform (the SD
    // card is always mmcblk1), so its presence identifies the board.  The
    // storage UI already treats /dev/mmcblk0 as "the eMMC" the same way.
    //
    // The authoritative answer is the board ID in the on-board EEPROM ("PB2I"
    // vs "PB20" at offset 46), which is what SD/BB64-AutoFlash.sh uses, but
    // that costs an i2c read on every page load to pick a logo.
    if (file_exists("/dev/mmcblk0")) {
        $settings['Variant'] = "PocketBeagle 2 Industrial";
        $settings['Logo'] = "beagle_pocket_2i.svg";
    } else {
        $settings['Variant'] = "PocketBeagle 2";
        $settings['Logo'] = "beagle_pocket_2.svg";
    }
    // Both boards take the same capes, so they share one entry in the vendor
    // cape catalogs.  'Variant' names the board; 'CapeVariant' names the cape
    // compatibility class, which is what those catalogs key off -- and which
    // keeps the unspaced spelling those catalogs already use.
    $settings['CapeVariant'] = "PocketBeagle2";
} else if ($settings['Platform'] == "BeagleBone Black") {
    $settings['OSImagePrefix'] = "BBB";
    $settings['LogoLink'] = "http://beagleboard.org/";
    $settings['BBB_Tethering'] = "1";
    $settings['SubPlatform'] = trim(file_get_contents("/proc/device-tree/model"));
    $settings['BeaglePlatform'] = true;
    if (preg_match('/PocketBeagle/', $settings['SubPlatform'])) {
        $settings['Variant'] = "PocketBeagle";
        $settings['Logo'] = "beagle_pocket.svg";
    } else if (preg_match('/Green Wireless/', $settings['SubPlatform'])) {
        $settings['Variant'] = "BeagleBone Green Wireless";
        $settings['Logo'] = "beagle_greenwifi.svg";
    } else if (preg_match('/Green/', $settings['SubPlatform'])) {
        $settings['Variant'] = "BeagleBone Green";
        $settings['Logo'] = "beagle_green.svg";
    } else if (preg_match('/Black Wireless/', $settings['SubPlatform'])) {
        $settings['Variant'] = "BeagleBone Black Wireless";
        $settings['Logo'] = "beagle_blackwifi.svg";
    } else if (preg_match('/BeagleBone Black/', $settings['SubPlatform'])) {
        $settings['Variant'] = "BeagleBone Black";
        $settings['Logo'] = "beagle_black.svg";
    } else if (preg_match('/SanCloud BeagleBone Enhanced/', $settings['SubPlatform'])) {
        $settings['Variant'] = "SanCloud BeagleBone Enhanced";
        $settings['Logo'] = "beagle_sancloud.svg";
    } else {
        $settings['Variant'] = "UNKNOWN";
        $settings['Logo'] = "beagle_logo.svg";
    }
    // The Green / Wireless / SanCloud boards are all cape-compatible with the
    // BeagleBone Black and share its single entry in the vendor cape catalogs,
    // which list no names of their own -- without this they match nothing and
    // the cape list comes up empty.  The PocketBeagle is on the same platform
    // but takes a different set of capes, so it keeps its own name, and an
    // unrecognized board gets no capes rather than a guess at its pinout.
    if ($settings['Variant'] != "PocketBeagle" && $settings['Variant'] != "UNKNOWN") {
        $settings['CapeVariant'] = "BeagleBone Black";
    }
} else if ($settings['Platform'] == "Debian" || $settings['Platform'] == "Ubuntu" || $settings['Platform'] == "Mint" || $settings['Platform'] == "Armbian" || $settings['Platform'] == "OrangePi") {
    if (file_exists("/etc/fpp/container")) {
        $settings['SubPlatform'] = "Docker";
    } else {
        if (file_exists("/proc/device-tree/model")) {
            $settings['SubPlatform'] = trim(file_get_contents("/proc/device-tree/model"));
        }
    }
    $settings['Variant'] = $settings['SubPlatform'];
    if (preg_match('/Orange/', $settings['SubPlatform'])) {
        $settings['Logo'] = "orangepi_logo.png";
        $settings['LogoLink'] = "http://www.orangepi.org/";
    } else if (preg_match('/Pine/', $settings['SubPlatform'])) {
        $settings['Logo'] = "pine64_logo.png";
        $settings['LogoLink'] = "https://www.pine64.org/";
    } else if (preg_match('/ODROID/', $settings['SubPlatform'])) {
        $settings['Logo'] = "odroid_logo.gif";
        $settings['LogoLink'] = "http://www.hardkernel.com/main/main.php";
    } else if (preg_match('/Banana/', $settings['SubPlatform'])) {
        $settings['Logo'] = "debian_logo.svg";
        $settings['LogoLink'] = "http://www.banana-pi.com/eindex.asp";
    } else if ($settings['Platform'] == "Debian") {
        $settings['Logo'] = "debian_logo.svg";
        $settings['LogoLink'] = "https://www.debian.org/";
    } else if ($settings['Platform'] == "Ubuntu") {
        $settings['Logo'] = "ubuntu_logo.png";
        $settings['LogoLink'] = "https://ubuntu.com/";
    } else if ($settings['Platform'] == "Mint") {
        $settings['Logo'] = "mint_logo.png";
        $settings['LogoLink'] = "https://linuxmint.com/";
    } else {
        $settings['Logo'] = "debian_logo.svg";
        $settings['LogoLink'] = "https://www.armbian.com/";
    }
} else if ($settings['Platform'] == "PogoPlug") {
    $settings['Logo'] = "pogoplug_logo.png";
    $settings['LogoLink'] = "";
} else if ($settings['Platform'] == "ODROID") {
    $settings['Logo'] = "odroid_logo.gif";
    $settings['LogoLink'] = "http://www.hardkernel.com/main/main.php";
} else if ($settings['Platform'] == "Pine64") {
    $settings['Logo'] = "pine64_logo.png";
    $settings['LogoLink'] = "https://www.pine64.org/";
} else if ($settings['Platform'] == "CHIP") {
    $settings['Logo'] = "chip_logo.png";
    $settings['LogoLink'] = "http://www.getchip.com/";
} else if (file_exists("/etc/fpp/container")) {
    $settings['SubPlatform'] = $settings['Platform'];
    $settings['Variant'] = $settings['Platform'];
    $settings['Platform'] = "Docker";
    $settings['Logo'] = "debian_logo.svg";
    $settings['LogoLink'] = "https://www.debian.org/";
} else if ($settings['Platform'] == "Fedora") {
    $settings['Logo'] = "fedora_logo.svg";
    $settings['LogoLink'] = "https://getfedora.org/";
} else if ($settings['Platform'] == "Linux") {
    $settings['Logo'] = "tux_logo.png";
    $settings['LogoLink'] = "http://www.linux.com/";
} else if ($settings['Platform'] == "FreeBSD") {
    $settings['Logo'] = "freebsd_logo.png";
    $settings['LogoLink'] = "http://www.freebsd.org/";
} else if ($settings['Platform'] == "qemu") {
    $settings['Logo'] = "QEMU_Logo.png";
    $settings['LogoLink'] = "http://qemu.org/";
} else if ($settings['Platform'] == "Darwin") {
    $settings['Platform'] = "MacOS";
    $settings['Logo'] = "Apple-Logo.png";
    $settings['LogoLink'] = "http://apple.com/";
    $settings['Variant'] = trim(shell_exec("sw_vers -productVersion"));
    $SUDO = "";
    $settings["IsDesktop"] = true;
} else {
    $settings['Logo'] = "";
    $settings['LogoLink'] = "";
}

// Cape compatibility class, matched against the "platforms" lists in the vendor
// cape catalogs.  On most boards this is just the model, so default it to
// 'Variant'; platforms where several models share one set of capes (e.g. the
// PocketBeagle 2 and PocketBeagle 2 Industrial) set it above.
if (!isset($settings['CapeVariant'])) {
    $settings['CapeVariant'] = $settings['Variant'];
}

$fd = @fopen($settingsFile, "r");
if ($fd) {
    flock($fd, LOCK_SH);
    do {
        global $settings;
        global $fppMode, $volume, $settingsFile;
        global $mediaDirectory, $musicDirectory, $sequenceDirectory, $playlistDirectory;
        global $eventDirectory, $videoDirectory, $scriptDirectory, $logDirectory, $exim4Directory;
        global $pluginDirectory, $emailenable, $emailguser, $emailgpass, $emailfromtext, $emailtoemail;
        global $universeFile, $scheduleFile, $bytesFile, $outputProcessorsFile;

        // Parse the file, assuming it exists
        $data = fgets($fd);
        $split = explode("=", $data, 2);
        if (count($split) < 2) {
            if ($debug) {
                error_log("not long enough");
            }

            continue;
        }

        $key = trim($split[0]);
        $value = trim($split[1]);

        // Stored values are usually plain strings wrapped in one pair of
        // quotes (added by WriteSettingToFile), which are stripped here.
        // Values that are JSON objects or arrays keep their quotes: objects
        // are stored bare, while arrays are stored wrapped in one outer pair
        // (e.g. the keyBindings setting), so only that outer pair is removed.
        if (!json_object_validate($value) && !json_array_validate($value)) {
            $inner = remove_outer_quotes($value);
            if ($inner !== $value && (json_object_validate($inner) || json_array_validate($inner))) {
                $value = $inner;
            } else {
                $value = preg_replace("/\"/", "", $value);
            }
        }

        if ($key != "") {
            // If we have a Directory setting that doesn't
            // end in a slash, then add one
            if (
                (preg_match("/Directory$/", $key)) &&
                (!preg_match("/\/$/", $value))
            ) {
                $value .= "/";
            }

            $settings[$key] = $value;
        }

        switch ($key) {
            case "fppMode":
                if ($value == "master") {
                    $fppMode = "player";
                    $settings["MultiSyncEnabled"] = "1";
                    $settings[$key] = "player";
                } else if ($value == "bridge") {
                    $fppMode = "player";
                    $settings[$key] = "player";
                } else {
                    $fppMode = $value;
                }
                break;
            case "volume":
                $volume = $value;
                break;
            case "settingsFile":
                $settingsFile = $value;
                break;
            case "mediaDirectory":
                $mediaDirectory = $value . "/";
                break;
            case "musicDirectory":
                $musicDirectory = $value . "/";
                break;
            case "eventDirectory":
                $eventDirectory = $value . "/";
                break;
            case "videoDirectory":
                $videoDirectory = $value . "/";
                break;
            case "sequenceDirectory":
                $sequenceDirectory = $value . "/";
                break;
            case "playlistDirectory":
                $playlistDirectory = $value . "/";
                break;
            case "effectDirectory":
                $effectDirectory = $value . "/";
                break;
            case "logDirectory":
                $logDirectory = $value . "/";
                break;
            case "uploadDirectory":
                $uploadDirectory = $value . "/";
                break;
            case "pluginDirectory":
                $pluginDirectory = $value . "/";
                break;
            case "scriptDirectory":
                $scriptDirectory = $value . "/";
                break;
            case "universeFile":
                $universeFile = $value;
                break;
            case "scheduleFile":
                $scheduleFile = $value;
                break;
            case "bytesFile":
                $bytesFile = $value;
                break;
            case "outputProcessorsFile":
                $outputProcessorsFile = $value;
                break;
            case "exim4Directory":
                $exim4Directory = $value . "/";
                break;
            case "emailenable":
                $emailenable = $value;
                break;
            case "emailguser":
                $emailguser = $value;
                break;
            case "emailfromtext":
                $emailfromtext = $value;
                break;
            case "emailtoemail":
                $emailtoemail = $value;
                break;
        }
    } while ($data != null);
    flock($fd, LOCK_UN);
    fclose($fd);
}

// An empty UpgradeSource means the default, github.com, as scripts/git_pull
// reads it.  Left set, every reader here took "" for a custom mirror.
if (isset($settings['UpgradeSource']) && trim($settings['UpgradeSource']) === '') {
    unset($settings['UpgradeSource']);
}

if ($settings["IsDesktop"]) {
    $settings["HostName"] = explode(".", gethostname())[0];
}

// HTML-escaped once here: every page echoes it straight into <title>.
$pageTitle = "FPP - " . htmlspecialchars($settings['HostName'], ENT_QUOTES, 'UTF-8');
if ($settings['HostName'] == "FPP") {
    $pageTitle = "Falcon Player - FPP";
}

$settings['fppMode'] = $fppMode;
$settings['fppDir'] = $fppDir;
$settings['playlistDirectory'] = $playlistDirectory;
$settings['pluginDirectory'] = $pluginDirectory;
$settings['mediaDirectory'] = $mediaDirectory;
$settings['bootDirectory'] = $bootDirectory;
$settings['configDirectory'] = $mediaDirectory . "/config";
$settings['channelOutputsJSON'] = $mediaDirectory . "/config/channeloutputs.json";
$settings['co-other'] = $mediaDirectory . "/config/co-other.json";
$settings['co-pixelStrings'] = $mediaDirectory . "/config/co-pixelStrings.json";
$settings['co-bbbStrings'] = $mediaDirectory . "/config/co-bbbStrings.json";
$settings['co-pwm'] = $mediaDirectory . "/config/co-pwm.json";
$settings['universeOutputs'] = $mediaDirectory . "/config/co-universes.json";
$settings['universeInputs'] = $mediaDirectory . "/config/ci-universes.json";
$settings['dmxInputs'] = $mediaDirectory . "/config/ci-dmx.json";
$settings['model-overlays'] = $mediaDirectory . "/config/model-overlays.json";
$settings['scheduleJsonFile'] = $mediaDirectory . "/config/schedule.json";
$settings['scriptDirectory'] = $scriptDirectory;
$settings['sequenceDirectory'] = $sequenceDirectory;
$settings['musicDirectory'] = $musicDirectory;
$settings['videoDirectory'] = $videoDirectory;
$settings['imageDirectory'] = $imageDirectory;
$settings['effectDirectory'] = $effectDirectory;
$settings['eventDirectory'] = $eventDirectory;
$settings['logDirectory'] = $logDirectory;
$settings['uploadDirectory'] = $uploadDirectory;
$settings['virtualDisplayAssetsDirectory'] = $virtualDisplayAssetsDirectory;
$settings['docsDirectory'] = $docsDirectory;
$settings['fppRfsVersion'] = $fppRfsVersion;
$settings['exim4Directory'] = $exim4Directory;
$settings['emailenable'] = $emailenable;
$settings['emailguser'] = $emailguser;
$settings['emailfromtext'] = $emailfromtext;
$settings['emailtoemail'] = $emailtoemail;
$settings['outputProcessorsFile'] = $outputProcessorsFile;

/*
 * Load setting info and default values from www/settings.json
 */
LoadSettingInfos();

foreach ($settingInfos as $key => $obj) {
    if (isset($obj['default'])) {
        if (!isset($settings[$key])) {
            #error_log($key . " " . $obj['default']);
            $settings[$key] = $obj['default'];
        }
    }
}

if ((isset($settings['masqUIPlatform'])) && ($settings['masqUIPlatform'] != '')) {
    $settings['Platform'] = $settings['masqUIPlatform'];
}

if (!isset($settings['restartFlag'])) {
    $settings['restartFlag'] = 0;
}

if (!isset($settings['rebootFlag'])) {
    $settings['rebootFlag'] = 0;
}

// A reboot flag is a request to something that runs at boot: FPPINIT reads it,
// reboots and clears it.  That never happens on macOS, so a flag raised there --
// by a restore, an upgrade script, or an older wizard -- stays raised for good,
// with the banner, the "See Alert" scroll button and api/system/status all
// reporting a reboot that nothing is ever going to perform or retract.  fpp.js
// already refuses to raise one there (SetRebootFlag); this applies the same rule
// to a value that is already in the file.
if ($settings['Platform'] == 'MacOS') {
    $settings['rebootFlag'] = 0;
}

$settings['hideExternalURLs'] = false;
$localIps = array('127.0.0.1', "::1");

if ((isset($settings['Kiosk'])) && ($settings['Kiosk'] == 1) && in_array($_SERVER['REMOTE_ADDR'], $localIps)) {
    $settings['LogoLink'] = '';
    $settings['hideExternalURLs'] = true;
}

if (isset($_SERVER['HTTP_HIDE_EXTERNAL_LINKS']) && ($_SERVER['HTTP_HIDE_EXTERNAL_LINKS'] == "true")) {
    $settings['LogoLink'] = '';
    $settings['hideExternalURLs'] = true;
}

putenv("SCRIPTDIR=$scriptDirectory");
putenv("MEDIADIR=$mediaDirectory");
putenv("LOGDIR=$logDirectory");
putenv("SETTINGSFILE=$settingsFile");

if ($debug) {
    error_log("SET:");
    error_log("fppDir: $fppDir");
    error_log("fppMode: $fppMode");
    error_log("settings: $settingsFile");
    error_log("media: $mediaDirectory");
    error_log("music: $musicDirectory");
    error_log("event: $eventDirectory");
    error_log("video: $videoDirectory");
    error_log("sequence: $sequenceDirectory");
    error_log("playlist: $playlistDirectory");
    error_log("effects: $effectDirectory");
    error_log("scripts: $scriptDirectory");
    error_log("logs: $logDirectory");
    error_log("uploads: $uploadDirectory");
    error_log("plugins: $pluginDirectory");
    error_log("universe: $universeFile");

    error_log("schedule: $scheduleFile");
    error_log("outputProcessors: $outputProcessorsFile");
    error_log("bytes: $bytesFile");
    error_log("volume: $volume");
    error_log("emailenable: $emailenable");
    error_log("emailguser: $emailguser");
    error_log("emailfromtext: $emailfromtext");
    error_log("emailtoemail: $emailtoemail");
}

// Temporary UI Level override: lets a Basic-level user unlock Advanced fields
// for a short window (via a client-side cookie) without changing the
// persisted uiLevel setting. Cookie holds the unix expiry timestamp.
if (!defined('UI_LEVEL_OVERRIDE_MINUTES')) {
    define('UI_LEVEL_OVERRIDE_MINUTES', 15);
}
$uiLevelOverrideActive = false;
$uiLevelOverrideMinsLeft = 0;
if (
    intval($settings['uiLevel']) < 1 &&
    isset($_COOKIE['fppUiLevelOverrideExp']) &&
    intval($_COOKIE['fppUiLevelOverrideExp']) > time()
) {
    $uiLevelOverrideActive = true;
    $uiLevelOverrideMinsLeft = max(0, ceil((intval($_COOKIE['fppUiLevelOverrideExp']) - time()) / 60));
    $settings['uiLevel'] = 1;
}

$uiLevel = $settings['uiLevel'];

//Set the default timezone in PHP to match the currently set system timezone
date_default_timezone_set($settings['TimeZone']);
// After the zone and $logDirectory are set, so its fppd.log line lands in the
// right file with the same local time as fppd's own lines.
NoteDeprecatedStateChangingGet();

//
// Didn't want to wait and check if ntp is synced
// (takes too long). These dates will periodically need updated
//
$year = date('Y');
if ($year < 2024 || $year > 2030) {
    # Probably no internet
    define('MINYEAR', date('Y') - 20);
    define('MAXYEAR', date('Y') + 40);
} else {
    define('MINYEAR', date('Y') - 2);
    define('MAXYEAR', date('Y') + 5);
}

//Load the Interface locale
LoadLocale();

/////////////////////////////////////////////////////////////////////////////
function GetDirSetting($dir)
{
    $dir = strtolower($dir); // Support both cases

    if ($dir == "sequences") {
        return GetSettingValue('sequenceDirectory');
    } else if ($dir == "music") {
        return GetSettingValue('musicDirectory');
    } else if ($dir == "videos") {
        return GetSettingValue('videoDirectory');
    } else if ($dir == "images") {
        return GetSettingValue('imageDirectory');
    } else if ($dir == "effects") {
        return GetSettingValue('effectDirectory');
    } else if ($dir == "scripts") {
        return GetSettingValue('scriptDirectory');
    } else if ($dir == "logs") {
        return GetSettingValue('logDirectory');
    } else if ($dir == "uploads" || $dir == "upload") {
        return GetSettingValue('uploadDirectory');
    } else if ($dir == "docs") {
        return GetSettingValue('docsDirectory');
    } else if ($dir == "boot") {
        return GetSettingValue('bootDirectory');
    } else if ($dir == "config") {
        return GetSettingValue('configDirectory');
    } else if ($dir == "jsonbackups") {
        return GetSettingValue('configDirectory') . "/backups";
    } else if ($dir == "jsonbackupsalternate") {
        //Folder Location on the alternate store under which the backups are stored
        $fileCopy_BackupPath = 'Automatic_Backups';

        //build out the path to the alternative location as it's slightly custom
        return "/mnt/tmp/" . $fileCopy_BackupPath . "/config/backups";
    } else if ($dir == 'tmp') {
        return GetSettingValue('mediaDirectory') . '/tmp';
    } else if ($dir == 'crashes') {
        return GetSettingValue('mediaDirectory') . '/crashes';
    } else if ($dir == 'backups') {
        return GetSettingValue('mediaDirectory') . '/backups';
    } else if ($dir == 'playlists') {
        return GetSettingValue('playlistDirectory');
    } else if ($dir == 'plugins') {
        return GetSettingValue('pluginDirectory');
    } else if ($dir == 'virtualdisplay_assets') {
        return GetSettingValue('virtualDisplayAssetsDirectory');
    }
    return "";
}

if (file_exists($pluginDirectory)) {
    $handle = opendir($pluginDirectory);
    if ($handle) {
        $first = 1;
        while (($plugin = readdir($handle)) !== false) {
            if (!in_array($plugin, array('.', '..'))) {
                // Old naming convention ${MENU}_menu.inc
                $themeInc = $pluginDirectory . "/" . $plugin . "/theme.inc.php";
                if (file_exists($themeInc)) {
                    include $themeInc;
                }
            }
        }
    }
}

/////////////////////////////////////////////////////////////////////////////

// A setting the browser must never be sent: a declared password field, and
// the two credentials settings.json doesn't declare.  The settings API's
// read and every page's JS settings array go by this one test.
function IsSecretSetting($key)
{
    global $settingInfos;
    LoadSettingInfos();
    return (isset($settingInfos[$key]['type']) && $settingInfos[$key]['type'] === 'password') ||
        in_array($key, array('emailgpass', 'secret'), true);
}

// Print a page's JS settings array: what settings.json exposes to the page
// (or to "all"), and, until every setting is declared, the undeclared ones.
// Never a secret, whatever its declaration says.
function PrintJSSettings($pageName)
{
    global $settings, $settingInfos;
    foreach ($settings as $key => $value) {
        if (IsSecretSetting($key)) {
            continue;
        }
        $note = "";
        if (!isset($settingInfos[$key])) {
            $note = " // Needs proper defintion in JSON";
        } else if (!isset($settingInfos[$key]["exposedAsJSToPages"]) ||
            !(in_array($pageName, $settingInfos[$key]["exposedAsJSToPages"]) || in_array("all", $settingInfos[$key]["exposedAsJSToPages"]))) {
            continue;
        }
        $js = is_array($value) ? json_encode($value) : json_encode((string) $value);
        printf("\tsettings[%s] = %s;%s\n", json_encode((string) $key), $js, $note);
    }
}

// $skipJSsettings is set in a few places
// to prevent this JavaScript from being printed
//
// HTTP discovery looks for the string "Falcon Player - FPP" in the resulting HTML
// so we'll make sure it's in a comment so that discovery will work
if (!isset($skipJSsettings)) {
    ?>
    <!--Falcon Player - FPP-->
    <script type="text/javascript">
        // Standard Common JS Variables
        MINYEAR = <? echo MINYEAR; ?>;
        MAXYEAR = <? echo MAXYEAR; ?>;
        var FPP_FULL_VERSION = '<? echo getFPPVersion(); ?>';
        var FPP_VERSION = '<? echo getFPPVersionFloatStr(); ?>';
        var FPP_MAJOR_VERSION = <? echo getFPPMajorVersion(); ?>;
        var FPP_MINOR_VERSION = <? echo getFPPMinorVersion(); ?>;
        var FPP_VERSION_FLOAT = <? echo getFPPVersionFloat(); ?>;
        <? if (getFPPPatchVersion() == "") { ?>
            var FPP_PATCH_VERSION = 0;
        <? } else { ?>
            var FPP_PATCH_VERSION = <? echo getFPPPatchVersion(); ?>;
        <? } ?>

        <? $pageName = str_ireplace('.php', '', basename($_SERVER['PHP_SELF'])); ?>
        var pageName = <?= json_encode($pageName) ?>;

        var helpPage = <?= json_encode(basename($_SERVER['PHP_SELF'])) ?>;
        if (pageName == "plugin") {
            // REQUEST_URI is attacker-controlled (path+query): encode as JS
            // string literals rather than interpolating raw, or a crafted
            // query breaks out of the quotes into script execution. Plain
            // json_encode (no UNESCAPED flags): the default \/ and \uXXXX
            // escapes keep the value identical while also defeating the
            // literal closing-script-tag sequence for the HTML parser.
            var pluginPage = <?= json_encode(preg_replace('/.*page=/', '', $_SERVER['REQUEST_URI'])) ?>;
            var pluginBase = <?= json_encode(preg_replace("/^\//", "", preg_replace('/page=.*/', '', $_SERVER['REQUEST_URI']))) ?>;
            helpPage = pluginBase + "nopage=1&page=help/" + pluginPage;
        }
        else {
            helpPage = "help/" + helpPage;
        }


        // Dynamic JS Settings Array with settings which need to be exposed on a page by page basis to browser
        var settings = new Array();
        <?
        PrintJSSettings($pageName);
        ?>


    </script>
    <?
}

// Put variables here that we don't want in the JavaScript settings array
// $settings['key'] = "value";

?>
