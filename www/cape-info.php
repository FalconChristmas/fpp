<?php
?>
<!DOCTYPE html>
<html lang="en">
<?php
include 'common/htmlMeta.inc';
require_once 'common.php';
require_once 'config.php';

$APIhost = SigningAPIHost();

$channelOutputDriver = "";

// Set either of these to 1 for testing
$printSigningUI = 0;
$offlineMode = 0;

// attempt to find a physical eeprom
$eepromFile = "/home/fpp/media/tmp/eeprom.bin";
if (!file_exists($eepromFile)) {
    $eepromFile = '';
}

$capeHardwareType = "Cape/Hat";
$currentCapeInfo = array();
if (isset($settings["cape-info"])) {
    $currentCapeInfo = $settings["cape-info"];
    if (isset($currentCapeInfo["hardwareType"])) {
        $capeHardwareType = $currentCapeInfo["hardwareType"];
    }

    $channelOutputDriver = '';
    // Pick the strings config the running platform actually uses, the same way
    // CapeUtils does.  Taking whichever file happens to exist reports the driver
    // from a stale config left behind by another controller -- a Pi with an old
    // co-bbbStrings.json would claim to be running BBB48String.
    $file = $settings['BeaglePlatform']
        ? '/home/fpp/media/config/co-bbbStrings.json'
        : '/home/fpp/media/config/co-pixelStrings.json';
    if (file_exists($file)) {
        $json = file_get_contents($file);
        $data = json_decode($json, true);
        if (isset($data['channelOutputs'])) {
            foreach ($data['channelOutputs'] as $co) {
                if (isset($co['type'])) {
                    if (($co['type'] == 'BBB48String') || ($co['type'] == 'DPIPixels') || ($co['type'] == 'BBShiftString')) {
                        $channelOutputDriver = $co['type'];
                    }
                }
            }
        }
    } else {
        $path = $mediaDirectory . "/tmp/strings/";
        if (is_dir($path)) {
            $files = scandir($path);
            foreach ($files as $file) {
                if (substr($file, 0, 1) != '.') {
                    $json = file_get_contents($path . $file);
                    $data = json_decode($json, true);
                    if (
                        (isset($data['driver'])) &&
                        (($data['driver'] == 'DPIPixels') ||
                            ($data['driver'] == 'BBB48String') ||
                            ($data['driver'] == 'BBShiftString'))
                    ) {
                        $channelOutputDriver = $data['driver'];
                        break;
                    }
                }
            }
        }
        if ($channelOutputDriver == '') {
            $path = $mediaDirectory . "/tmp/panels/";
            if (is_dir($path)) {
                $files = scandir($path);
                foreach ($files as $file) {
                    if (substr($file, 0, 1) != '.') {
                        $json = file_get_contents($path . $file);
                        $data = json_decode($json, true);
                        if (
                            (isset($data['driver'])) &&
                            (($data['driver'] == 'BBShiftPanel'))
                        ) {
                            $channelOutputDriver = $data['driver'];
                            break;
                        }
                    }
                }
            }
        }
        if ($channelOutputDriver == '') {
            $path = $mediaDirectory . "/tmp/pwm/";
            if (is_dir($path)) {
                $files = scandir($path);
                foreach ($files as $file) {
                    if (substr($file, 0, 1) != '.') {
                        $json = file_get_contents($path . $file);
                        $data = json_decode($json, true);
                        if (
                            (isset($data['driver'])) &&
                            (($data['driver'] == 'PCA9685'))
                        ) {
                            $channelOutputDriver = $data['driver'];
                            break;
                        }
                    }
                }
            }
        }
    }

    if (($channelOutputDriver == 'BBB48String') || ($channelOutputDriver == 'DPIPixels') || ($channelOutputDriver == 'BBShiftString') || ($channelOutputDriver == 'BBShiftPanel')) {
        $channelOutputDriverStr = "  This cape uses the $channelOutputDriver Channel Output driver.";
        if ($currentCapeInfo['serialNumber'] == 'FPP-INTERNAL') {
            if (isset($currentCapeInfo['verifiedKeyId'])) {
                $signingStatus = sprintf("Cape is using a virtual EEPROM signed with the '%s' key and the %s Channel Output driver.", $currentCapeInfo['verifiedKeyId'], $channelOutputDriver);
                if ($currentCapeInfo['verifiedKeyId'] == 'fp') {
                    $printSigningUI = 1;
                    if ((isset($currentCapeInfo['signed']['licensePorts'])) && ($currentCapeInfo['signed']['licensePorts'] >= 9999)) {
                        $signingStatus .= "  This cape is already licensed for it's full set of outputs.  The signing form is shown below in case the cape EEPROM needs to be re-signed.";
                    }
                } else {
                    $signingStatus .= "  This cape is licensed for it's full set of outputs.";
                }
            } else {
                if (isset($currentCapeInfo['validEepromLocation']) && !$currentCapeInfo['validEepromLocation']) {
                    $signingStatus .= "<b>WARNING: The location field specified in this EEPROM is invalid so the EEPROM is being treated as unsigned.</b>";
                } else {
                    $signingStatus = sprintf("Cape is using an <b>Unsigned</b> virtual EEPROM and the $channelOutputDriver Channel Output driver.");
                    $printSigningUI = 1;
                }
            }
        } else if (isset($currentCapeInfo['verifiedKeyId'])) {
            $signingStatus = sprintf("Cape EEPROM is signed using the '%s' key and uses the %s Channel Output driver.", $currentCapeInfo['verifiedKeyId'], $channelOutputDriver);
            if ($currentCapeInfo['verifiedKeyId'] == 'fp') {
                $printSigningUI = 1;
                if ((isset($currentCapeInfo['signed']['licensePorts'])) && ($currentCapeInfo['signed']['licensePorts'] >= 9999)) {
                    $signingStatus .= "  This cape is already licensed for an unlimited number of outputs.  The signing inputs are shown below in case the cape needs to be re-signed.";
                }
            } else {
                $signingStatus .= "  This cape is licensed for it's full set of outputs.";
            }
        } else {
            $signingStatus = "Cape is using an <b>Unsigned</b> EEPROM and the $channelOutputDriver Channel Output driver.";
            $printSigningUI = 1;
        }
    } else {
        $signingStatus = "This cape is not using any Channel Output drivers which need a signed EEPROM.  If you believe it should be, go to the Pixel Strings config page and re-save the string configs and check back here.";
    }
}

// Can this device reach the signing API?
//
// Only asked when the signing UI is actually going to be drawn. This used to run
// on EVERY view of this page, before anything about the cape had been read --
// so a player whose cape needs no signing (any cape not on a licensed output
// driver, and any cape signed with a vendor key) still announced itself to
// api.falconplayer.com every time somebody opened the page to see which cape
// they had. $offlineMode is read only from inside `if ($printSigningUI)` blocks,
// so nothing else wanted the answer.
if ($printSigningUI) {
    $curl = curl_init("https://$APIhost/js/internetTest.js");
    curl_setopt($curl, CURLOPT_HEADER, 0);
    curl_setopt($curl, CURLOPT_CONNECTTIMEOUT, 5);
    curl_setopt($curl, CURLOPT_TIMEOUT, 5);
    curl_setopt($curl, CURLOPT_USERAGENT, getFPPVersion());
    curl_setopt($curl, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    $request_content = curl_exec($curl);
    $rc = curl_getinfo($curl, CURLINFO_RESPONSE_CODE);
    curl_close($curl);

    if ($rc != 200) {
        $offlineMode = 1;
    }
}

?>

<head>
    <?php
    include 'common/menuHead.inc';
    ?>
    <meta http-equiv="Content-Type" content="text/html; charset=UTF-8" />
    <script language="Javascript">
        // Define API host for use in JavaScript
        var apiHost = <?php echo json_encode($APIhost); ?>;

        // Open the shared EEPROM sign/voucher progress dialog. Built via the standard
        // DoModalDialog helper (not the legacy fppDialog shim); the footer button starts
        // as a disabled "Please Wait" and is flipped to "Close" by EnableUpgradeDialogButton.
        function OpenUpgradeDialog(title) {
            DoModalDialog({
                id: 'upgradePopup',
                title: title,
                class: 'modal-lg modal-dialog-scrollable',
                backdrop: 'static',
                keyboard: false,
                noClose: true,
                body: "<textarea class='w-100' style='height: 55vh; min-height: 200px;' disabled id='upgradeText'></textarea>",
                buttons: {
                    Close: {
                        text: 'Please Wait',
                        disabled: true,
                        id: 'upgradeDialogButton',
                        class: 'btn-secondary',
                        click: function () {
                            CloseUpgradeDialog(false);
                        }
                    }
                }
            });
            // DoModalDialog reuses an existing modal without rebuilding its footer,
            // so explicitly reset the button to "Please Wait" on every open.
            ResetUpgradeDialogButton();
        }

        function CloseUpgradeDialog(reload = false) {
            CloseModalDialog('upgradePopup');
            if (reload)
                location.reload();
        }

        // Reset the upgrade dialog's single footer button to its disabled
        // "Please Wait" state each time the dialog is opened.
        function ResetUpgradeDialogButton() {
            $('#upgradeDialogButton').prop('disabled', true).text('Please Wait');
        }

        // Enable the button as "Close" once the operation finishes. On success the
        // page reloads on close (reload=true); on error it just closes (reload=false).
        function EnableUpgradeDialogButton(reload) {
            $('#upgradeDialogButton')
                .prop('disabled', false)
                .text('Close')
                .off('click')
                .on('click', function () {
                    CloseUpgradeDialog(reload);
                });
        }



        function RestoreFirmwareDone() {
            var txt = $('#RestoreEEPROMText').val();
            var mismatch = ParseCapeFirmwareMismatch(txt);
            if (mismatch) {
                var msg = "Are you sure you want to replace the firmware for cape:\n" + mismatch.cape + "\n\nWith the firmware for:\n" + mismatch.firmware + "\n";
                if (confirm(msg)) {
                    var filename = $('#backupFile').val();
                    var resetDefaults = $('#resetDefaultsConfig').is(':checked') ? '&resetDefaults=true' : '';
                    $('#RestoreEEPROMText').html('');
                    StreamURL('upgradeCapeFirmware.php?force=true&filename=' + encodeURIComponent(filename) + resetDefaults, 'RestoreEEPROMText', 'ProgressDialogDone', 'ProgressDialogDone', 'POST', null, false, false);
                    // The forced re-flash is now streaming; let its own callback enable
                    // Close so the dialog can't be closed mid-flash.
                    return;
                }
            }
            EnableModalDialogCloseButton("RestoreEEPROM");
        }

        function RestoreFirmware() {
            var filename = $('#backupFile').val();
            var resetDefaults = $('#resetDefaultsConfig').is(':checked') ? '&resetDefaults=true' : '';

            DisplayProgressDialog("RestoreEEPROM", "Restore Cape Firmware");
            StreamURL('upgradeCapeFirmware.php?filename=' + encodeURIComponent(filename) + resetDefaults, 'RestoreEEPROMText', 'RestoreFirmwareDone', 'RestoreFirmwareDone', 'POST', null, false, false);
        }

        function UpgradeFirmwareDone() {
            var txt = $('#UpgradeEEPROMText').val();
            var mismatch = ParseCapeFirmwareMismatch(txt);
            if (mismatch) {
                var msg = "Are you sure you want to replace the firmware for cape:\n" + mismatch.cape + "\n\nWith the firmware for:\n" + mismatch.firmware + "\n";
                if (confirm(msg)) {
                    var eepromFile = $('#eepromVendorCapeVersions').val();
                    let firmware = document.getElementById("firmware").files[0];
                    var resetDefaults = $('#resetDefaultsConfig').is(':checked') ? '&resetDefaults=true' : '';

                    let formData = new FormData();

                    if (eepromFile != '') {
                        formData.append("filename", eepromFile);
                    } else {
                        formData.append("firmware", firmware);
                    }

                    $('#UpgradeEEPROMText').html('');
                    StreamURL('upgradeCapeFirmware.php?force=true' + resetDefaults, 'UpgradeEEPROMText', 'ProgressDialogDone', 'ProgressDialogDone', 'POST', formData, false, false);
                    // The forced re-flash is now streaming; let its own callback enable
                    // Close so the dialog can't be closed mid-flash.
                    return;
                }
            }
            EnableModalDialogCloseButton("UpgradeEEPROM");
        }
        function UpgradeFirmware(force = false) {
            var eepromFile = $('#eepromVendorCapeVersions').val();
            let firmware = document.getElementById("firmware").files[0];
            if ((eepromFile == '') && (firmware == "" || firmware == null)) {
                alert('You must choose a downloadable file from the list or pick a local file to upload.');
                return;
            }

            let formData = new FormData();

            if (eepromFile != '') {
                formData.append("filename", eepromFile);
            } else {
                formData.append("firmware", firmware);
            }

            var opts = [];
            if (force)
                opts.push('force=true');
            if ($('#resetDefaultsConfig').is(':checked'))
                opts.push('resetDefaults=true');
            var queryString = opts.length > 0 ? '?' + opts.join('&') : '';

            DisplayProgressDialog("UpgradeEEPROM", "Upgrade Cape Firmware");
            StreamURL('upgradeCapeFirmware.php' + queryString, 'UpgradeEEPROMText', 'UpgradeFirmwareDone', 'UpgradeFirmwareDone', 'POST', formData, false, false);
        }

        var eepromList = [];
        var hasPhysicalEEPROM = <? echo $eepromFile == '' ? "false" : "true" ?>;

        // The currently-installed cape (from /home/fpp/media/tmp/cape-info.json) so the EEPROM
        // upgrade dropdowns can default to it.  See issue #2564.
        var currentCapeName = "<?= htmlspecialchars($currentCapeInfo['name'] ?? '', ENT_QUOTES) ?>";
        var currentCapeVendor = "<?= htmlspecialchars($currentCapeInfo['vendor']['name'] ?? '', ENT_QUOTES) ?>";
        var currentCapeHWVersion = "<?= htmlspecialchars($currentCapeInfo['version'] ?? '', ENT_QUOTES) ?>";
        var currentCapeEEPROMVersion = "<?= htmlspecialchars($currentCapeInfo['eepromVersion'] ?? '', ENT_QUOTES) ?>";

        // The vendor lists name each image with a free-form label.  The shapes in use are
        //   "Hardware Version 4.1 / EEPROM 4.1.2"         -- hardware and EEPROM version
        //   "1.1 (White)", "3.0 (PocketBeagle2)", "3.0.1" -- hardware version (+ variant)
        //   "2.0/2.1 (White)", "1.0-1.2 (White)", "1.x"   -- a set/range of hardware versions
        // Returns {hw, eeprom, suffix}; hw is '' when the label can't be read.
        function parseEEPROMVersionLabel(label) {
            label = (label || '').toString().trim();
            var m = label.match(/^Hardware\s+Version\s+(\S+)\s*\/\s*EEPROM\s+(\S+)\s*(.*)$/i);
            if (m) {
                return { hw: m[1], eeprom: m[2], suffix: m[3].trim() };
            }
            m = label.match(/^v?(\d[\d.x\/-]*)\s*(.*)$/i);
            if (m) {
                return { hw: m[1], eeprom: '', suffix: m[2].trim() };
            }
            return { hw: '', eeprom: '', suffix: label };
        }
        function versionParts(v) {
            return v.split('.').map(function (p) { return parseInt(p, 10) || 0; });
        }
        // Compare a against b over b's number of components ("3.0.1" vs "3.0" is 0).
        function compareVersionPrefix(a, b) {
            var pa = versionParts(a), pb = versionParts(b);
            for (var i = 0; i < pb.length; i++) {
                var x = pa[i] || 0;
                if (x != pb[i]) {
                    return x < pb[i] ? -1 : 1;
                }
            }
            return 0;
        }
        // Does a label's hardware spec ("1.x", "2.0/2.1", "1.0-1.2", "4.1") cover version hw?
        function eepromHWSpecMatches(spec, hw) {
            if (spec == '' || hw == '') {
                return false;
            }
            var alts = spec.split('/');
            for (var i = 0; i < alts.length; i++) {
                var alt = alts[i];
                if (alt == '') {
                    continue;
                }
                var range = alt.split('-');
                if (range.length == 2) {
                    if (compareVersionPrefix(hw, range[0]) >= 0 && compareVersionPrefix(hw, range[1]) <= 0) {
                        return true;
                    }
                } else if (/\.x$/i.test(alt)) {
                    var prefix = alt.slice(0, -2);
                    if (hw == prefix || hw.indexOf(prefix + '.') === 0) {
                        return true;
                    }
                } else if (compareVersionPrefix(alt, hw) == 0) {
                    return true;
                }
            }
            return false;
        }
        // Colour variants (OLED type) that the cape info can't tell apart.
        function isEEPROMColorSuffix(suffix) {
            return /white|blue|yellow/i.test(suffix);
        }
        function eepromSuffixNamesPlatform(suffix) {
            var s = normalizeEEPROMVendorName(suffix);
            if (s == '') {
                return false;
            }
            var names = [settings["Variant"], settings["CapeVariant"], settings["Platform"]];
            for (var i = 0; i < names.length; i++) {
                var n = normalizeEEPROMVendorName(names[i]);
                if (n != '' && s.indexOf(n) >= 0) {
                    return true;
                }
            }
            return false;
        }
        // In Basic UI Level the hardware (vendor/cape) is locked to the installed cape; only the
        // firmware version may be changed.  Advanced+ (uiLevel >= 1) allows changing the hardware.
        var eepromHardwareLocked = (parseInt(settings['uiLevel']) || 0) < 1;
        // Tracks whether we managed to auto-select the installed vendor+cape; if not we leave the
        // dropdowns fully selectable so the user is never locked out of an unknown/older cape.
        var eepromCurrentVendorSelected = false;
        var eepromCurrentCapeSelected = false;
        // How closely the auto-selected vendor's name matched (see eepromVendorNamesMatch()), and
        // which one it was: a closer match arriving later replaces it unless the user has since
        // picked another.
        var eepromCurrentVendorMatch = 0;
        var eepromAutoVendor = '';

        // Normalize a vendor name for loose matching: lowercase, alphanumerics only.  The vendor
        // name baked into a cape's EEPROM is often a fuller form than the vendor-list name -- e.g.
        // "Kulp Lights LLC" vs "Kulp Lights", or "Wired Watts" vs the list's "Wired Watts.com" --
        // and the same vendor has shipped capes under both spellings, so an exact compare misses
        // them.  See issue #2564.
        function normalizeEEPROMVendorName(name) {
            return (name || '').toString().toLowerCase().replace(/[^a-z0-9]/g, '');
        }
        // 2 if the names are equal, 1 if one is a prefix of the other, 0 if neither.  The real-world
        // differences are all trailing suffixes ("LLC", ".com"), so prefix matching catches them
        // without the false positives that arbitrary substring matching could cause.  Equal beats
        // a prefix: the vendor lists arrive in any order, and one vendor's name can be a prefix of
        // another's.
        function eepromVendorNamesMatch(listName, capeVendor) {
            var a = normalizeEEPROMVendorName(listName);
            var b = normalizeEEPROMVendorName(capeVendor);
            if (a == '' || b == '') {
                return 0;
            }
            if (a == b) {
                return 2;
            }
            return (a.indexOf(b) === 0 || b.indexOf(a) === 0) ? 1 : 0;
        }
        var eepromIndexURL = 'https://raw.githubusercontent.com/FalconChristmas/fpp-data/master/eepromVendors.json';
        function addEEPROMVendorList(eepromjson) {
            if (typeof eepromjson === 'string') {
                eepromjson = JSON.parse(eepromjson);
            }
            var vendName = eepromjson.name;
            if ("url" in eepromjson) {
                vendName += " (" + eepromjson.url + ")";
            }
            if (vendName in eepromList) {
                return; // already added by the other path
            }
            eepromList[vendName] = eepromjson["capes"];
            var options = "<option value='" + EscapeHtmlAttr(vendName) + "'>" + EscapeHtml(vendName) + '</option>';
            $('#eepromVendorList').append(options);
            $('#eepromVendorList').removeAttr('disabled');
            $('#eepromVendorList').show();
            // Default the dropdowns to the currently-installed cape (issue #2564).
            // Vendor files load asynchronously, so attempt the match as each arrives,
            // keeping the closest one.
            var match = currentCapeVendor != '' ? eepromVendorNamesMatch(eepromjson.name, currentCapeVendor) : 0;
            if (match > eepromCurrentVendorMatch
                && (!eepromCurrentVendorSelected || $('#eepromVendorList').val() == eepromAutoVendor)) {
                eepromCurrentVendorSelected = true;
                eepromCurrentVendorMatch = match;
                eepromAutoVendor = vendName;
                // The installed cape is looked for again in this vendor's list, and the
                // hardware locked again only if it is there.
                eepromCurrentCapeSelected = false;
                $('#eepromVendorList').prop('disabled', false);
                $('#eepromHardwareLockedNote').hide();
                $('#eepromVendorList').val(vendName).trigger("change");
            }
        }
        // Browser-side fetch of the vendor lists named in an index object.
        // Needs the vendor host in the CSP connect-src (see
        // ManageApacheContentPolicy.sh) and CORS on the vendor host.
        function fetchEEPROMVendorListsDirect(index, skipURLs) {
            for (var vendor in index["vendors"]) {
                var url = index["vendors"][vendor].url;
                if (url && url != "" && skipURLs.indexOf(url) < 0) {
                    $.get(url, addEEPROMVendorList);
                }
            }
        }
        function GetDownloadableEEPROMList() {
            // Two ways to reach the vendor lists, because either side may be the
            // one without internet: an offline show box is driven from an online
            // laptop or phone, while a box that is online may be talking to a
            // browser whose CSP/CORS rules block the vendor hosts.  So ask the box
            // first (api/cape/eeprom/vendors fetches everything server-side, no
            // CSP or CORS involved) and fall back to fetching directly from the
            // browser for whatever the box could not get: individual vendor lists
            // it reported errors for, or the whole index if the box is offline.
            $.get('api/cape/eeprom/vendors').done(function (data) {
                if (typeof data === 'string') {
                    data = JSON.parse(data);
                }
                var got = [];
                for (var i = 0; i < data.vendors.length; i++) {
                    addEEPROMVendorList(data.vendors[i]);
                    got.push(data.vendors[i].listURL);
                }
                if (data.errors && data.errors.length) {
                    console.info('EEPROM vendor lists the box could not fetch, trying from the browser: ' + data.errors.join('; '));
                }
                if (data.index) {
                    fetchEEPROMVendorListsDirect(data.index, got);
                } else {
                    $.get(eepromIndexURL, function (index) {
                        if (typeof index === 'string') {
                            index = JSON.parse(index);
                        }
                        fetchEEPROMVendorListsDirect(index, got);
                    });
                }
            }).fail(function () {
                $.get(eepromIndexURL, function (index) {
                    if (typeof index === 'string') {
                        index = JSON.parse(index);
                    }
                    fetchEEPROMVendorListsDirect(index, []);
                });
            });
        }

        function eepromVendorListChanged() {
            var vendor = $('#eepromVendorList').val();
            if (vendor in eepromList) {
                var eepromVendorCape = $('#eepromVendorCapes');
                eepromVendorCape.empty();
                var capes = eepromList[vendor];
                var matchedCurrentCape = false;
                for (cape in capes) {
                    var capeObj = capes[cape];
                    var valid = true;
                    if ("location" in capeObj) {
                        if (hasPhysicalEEPROM && capeObj.location == "virtual") {
                            valid = false;
                        }
                        if (!hasPhysicalEEPROM && capeObj.location == "eeprom") {
                            valid = false;
                        }
                    }
                    if ("platforms" in capeObj) {
                        // A cape may be listed by exact model (Variant) or by the
                        // compatibility class several models share (CapeVariant --
                        // the BeagleBone Black family, or both PocketBeagle 2 boards).
                        var plat = capeObj.platforms;
                        var match = plat.includes(settings["Variant"])
                            || plat.includes(settings["CapeVariant"]);
                        // The Beagle platforms deliberately do not fall back to
                        // Platform: the PocketBeagle sits on the "BeagleBone Black"
                        // platform but takes a different set of capes.
                        if (!match
                            && settings["Platform"] != "BeagleBone Black"
                            && settings["Platform"] != "BeagleBone 64") {
                            match = plat.includes(settings["Platform"]);
                        }
                        if (!match) {
                            valid = false;
                        }
                    }
                    if (valid) {
                        var option = "<option value='" + cape + "'>" + cape + "</option>";
                        eepromVendorCape.append(option);
                        eepromVendorCape.removeAttr('disabled');
                        if (cape == currentCapeName) {
                            matchedCurrentCape = true;
                        }
                    }
                }
                // Default the Cape/Hat dropdown to the installed cape (issue #2564).
                if (!eepromCurrentCapeSelected && currentCapeName != '' && matchedCurrentCape) {
                    eepromCurrentCapeSelected = true;
                    eepromVendorCape.val(currentCapeName);
                    UpdateEEPROMHardwareLock();
                }
            } else {
                $('#eepromVendorCapes').empty();
                $('#eepromVendorCapes').append("<option>-- Select Vendor --</option>");
                $('#eepromVendorCapes').prop('disabled', true);
            }
            eepromVendorCapeChanged();
        }
        // Once the installed vendor+cape have been auto-selected, lock the hardware dropdowns in
        // Basic UI Level so only the firmware version can be changed.  Advanced+ leaves them
        // editable, and an unmatched/unknown cape stays fully selectable (never locked out).
        function UpdateEEPROMHardwareLock() {
            if (eepromHardwareLocked && eepromCurrentVendorSelected && eepromCurrentCapeSelected) {
                $('#eepromVendorList').prop('disabled', true);
                $('#eepromVendorCapes').prop('disabled', true);
                $('#eepromHardwareLockedNote').show();
            }
        }
        function eepromVendorCapeChanged() {
            var vendor = $('#eepromVendorList').val();
            if (vendor in eepromList) {
                var capeName = $('#eepromVendorCapes').val();
                var eepromVendorCapeVersions = $('#eepromVendorCapeVersions');
                eepromVendorCapeVersions.empty();
                $('#eepromVersionMatchNote').hide().text('');
                if (capeName in eepromList[vendor]) {
                    var entries = [];
                    for (v in eepromList[vendor][capeName]["versions"]) {
                        let ver = eepromList[vendor][capeName]["versions"][v];
                        var valid = true;
                        if ("platforms" in ver) {
                            if (!ver.platforms.includes(settings["Platform"])
                                && !ver.platforms.includes(settings["Variant"])
                                && !ver.platforms.includes(settings["CapeVariant"])) {
                                valid = false;
                            }
                        }
                        if (valid) {
                            entries.push({ label: v, url: ver.url, parsed: parseEEPROMVersionLabel(v) });
                        }
                    }
                    PopulateEEPROMVersions(eepromVendorCapeVersions, entries,
                        currentCapeName != '' && capeName == currentCapeName && vendor == eepromAutoVendor);
                } else {
                    $('#eepromVendorCapeVersions').append("<option value=''>-- Select Vendor/Cape --</option>");
                    $('#eepromVendorCapeVersions').prop('disabled', true);
                }
            } else {
                $('#eepromVendorCapeVersions').empty();
                $('#eepromVendorCapeVersions').append("<option value=''>-- Select Vendor/Cape --</option>");
                $('#eepromVendorCapeVersions').prop('disabled', true);
            }
            eepromVendorCapeVersionChanged();
        }
        // Fill the Version dropdown.  For the installed cape, the images whose label covers the
        // installed hardware version are grouped first and the newest of them is pre-selected;
        // the rest stay available (a cape flashed with the wrong image reports the wrong
        // hardware version, and has to be able to get back).
        function PopulateEEPROMVersions(select, entries, isInstalledCape) {
            var matches = [];
            var others = [];
            var installedEntry = null;
            for (var i = 0; i < entries.length; i++) {
                var e = entries[i];
                if (isInstalledCape && eepromHWSpecMatches(e.parsed.hw, currentCapeHWVersion)) {
                    matches.push(e);
                    if (currentCapeEEPROMVersion != '' && e.parsed.eeprom == currentCapeEEPROMVersion) {
                        installedEntry = e;
                    }
                } else {
                    others.push(e);
                }
            }
            function makeOption(e) {
                var text = e.label + (e === installedEntry ? ' (installed)' : '');
                e.option = $('<option>').val(e.url).text(text);
                return e.option;
            }
            if (entries.length) {
                select.removeAttr('disabled');
            }
            if (matches.length == 0) {
                for (var i = 0; i < entries.length; i++) {
                    select.append(makeOption(entries[i]));
                }
                return;
            }

            // Narrow to the most likely image: the platform's own build if there is one, then
            // the installed image's variant, or failing that one without a colour variant.
            var cands = matches;
            var plat = cands.filter(function (e) { return eepromSuffixNamesPlatform(e.parsed.suffix); });
            if (plat.length) {
                cands = plat;
            }
            if (installedEntry && cands.indexOf(installedEntry) >= 0) {
                cands = cands.filter(function (e) { return e.parsed.suffix == installedEntry.parsed.suffix; });
            } else {
                var noColor = cands.filter(function (e) { return !isEEPROMColorSuffix(e.parsed.suffix); });
                if (noColor.length) {
                    cands = noColor;
                }
            }
            var suffixes = {};
            cands.forEach(function (e) { suffixes[e.parsed.suffix] = true; });
            var ambiguous = Object.keys(suffixes).length > 1;

            if (ambiguous) {
                select.append($('<option>').val('').text('-- Select Version --'));
            }
            var hwLabel = 'hardware ' + currentCapeHWVersion;
            var group = $('<optgroup>').attr('label', 'Matches installed ' + hwLabel);
            matches.forEach(function (e) { group.append(makeOption(e)); });
            select.append(group);
            if (others.length) {
                group = $('<optgroup>').attr('label', 'Other versions');
                others.forEach(function (e) { group.append(makeOption(e)); });
                select.append(group);
            }

            var note;
            if (ambiguous) {
                select.val('');
                note = 'More than one image matches ' + hwLabel + '; pick the one for your cape (e.g. its display colour).';
            } else {
                cands[cands.length - 1].option.prop('selected', true);
                note = matches.length == 1
                    ? 'Selected the image for the installed ' + hwLabel + '.'
                    : 'Selected the newest of the ' + matches.length + ' images for the installed ' + hwLabel + '.';
            }
            $('#eepromVersionMatchNote').text(note).show();
        }
        function eepromVendorCapeVersionChanged() {
            var notes = '';
            var vendor = $('#eepromVendorList').val();
            var url = $('#eepromVendorCapeVersions').val();
            var ver = $('#eepromVendorCapeVersions').text();
            if (vendor in eepromList) {
                var capeName = $('#eepromVendorCapes').val();
                if (capeName in eepromList[vendor]) {
                    for (v in eepromList[vendor][capeName]["versions"]) {
                        let versionObj = eepromList[vendor][capeName]["versions"][v];
                        if (versionObj.url == url) {
                            if ("notes" in versionObj) {
                                notes = versionObj.notes;
                            }
                            break;
                        }
                    }
                }
            }

            $('#eepromVendorVersionNotes').html(notes);
            if (notes == '') {
                $('#eepromVendorVersionNotesLabel').hide();
            } else {
                $('#eepromVendorVersionNotesLabel').show();
            }
            if (url == '') {
                $('#UpdateFirmware').removeClass('btn-success');
                $('#UpdateFirmware').attr('disabled', 'disabled');
            } else {
                $('#firmware').val('');
                $('#UpdateFirmware').addClass('btn-success');
                $('#UpdateFirmware').removeAttr('disabled');
            }
        }

        function firmwareChanged() {
            $('#eepromVendorList').val('').trigger("change");;

            if ($('#filename').val() == '') {
                $('#UpdateFirmware').removeClass('btn-success');
                $('#UpdateFirmware').attr('disabled', 'disabled');
            } else {
                $('#UpdateFirmware').addClass('btn-success');
                $('#UpdateFirmware').removeAttr('disabled');
            }
        }

        function backupChanged() {
            if ($('#backupFile').val() == '') {
                $('#RestoreFirmware').removeClass('btn-success');
                $('#RestoreFirmware').attr('disabled', 'disabled');
            } else {
                $('#RestoreFirmware').addClass('btn-success');
                $('#RestoreFirmware').removeAttr('disabled');
            }
        }

        function RedeemVoucher() {
            var voucherNumber = $('#voucherNumber').val().toUpperCase();
            var fname = $('#voucherFName').val();
            var lname = $('#voucherLName').val();
            var email = $('#voucherEmail').val();
            var password = $('#voucherPassword').val();
            var alphanumeric = /^[\p{L}\p{N}]+$/u;
            var passwordAllowed = /^[-\p{L}\p{N}_#@!\$%^&*()]+$/u;

            if (voucherNumber == 'SUDCAEPP') {
                alert("Thank you for reading the FPP Manual, but voucher ID 'SUDCAEPP' is for documentation use only and is not valid.  Please enter a valid voucher ID.");
                return;
            }

            if (!(/^[-A-Z0-9]+$/.test(voucherNumber))) {
                alert('Invalid Voucher Number.  The Voucher Number field should contain only the letters, numbers, and hypens.');
                return;
            }

            if (!fname.match(alphanumeric)) {
                alert('Invalid characters in first name.');
                return;
            }

            if (!lname.match(alphanumeric)) {
                alert('Invalid characters in last name.');
                return;
            }

            if (!validateEmail(email)) {
                alert('Invalid Email address.');
                return;
            }

            if ((!password.match(passwordAllowed)) || (password.length < 8)) {
                alert('Invalid characters in password or length too short.  Passwords should be at least 8 characters long and may contain only letters, numbers, and any of the following characters         -_#@!\$%^&*()');
                return;
            }

            $('#voucherNumber').val(voucherNumber); // Save the toUpperCase()-ed value
            var url = 'api/cape/eeprom/voucher';

            OpenUpgradeDialog("Redeem Voucher");
            $('#upgradeText').html('Voucher Redemption Status:\n');

            $('#upgradeText').append('- Contacting API to redeem voucher\n');

            data = {};
            data.voucher = voucherNumber;
            data.first_name = fname;
            data.last_name = lname;
            data.email = email;
            data.password = password;

            dataStr = JSON.stringify(data);

            $.ajax({
                url: url,
                type: 'POST',
                data: dataStr,
                contentType: 'application/json',
                async: true,
                dataType: 'json',
                success: function (data) {
                    if (data.Status == 'OK') {
                        $('#upgradeText').append('- Voucher Redeemed Successfully\n');
                        $('#upgradeText').append('  - Order Number: ' + data.order + '\n');
                        $('#upgradeText').append('  - License Key: ' + data.key + '\n');
                        $('#upgradeText').append('\nProceeding to sign EEPROM with new order and key info.\n\n');

                        SetSetting('voucherRedeemed', '1', true);

                        SignEEPROMHelper(data.key, data.order, true);
                    } else {
                        $('#upgradeText').append('\nERROR redeeming voucher:\n\n' + data.Message);
                        EnableUpgradeDialogButton(false);
                    }
                },
                error: function () {
                    $('#upgradeText').append('\nERROR calling signing API\n');
                    EnableUpgradeDialogButton(false);
                }
            });
        }

        function DownloadOfflineSigningFile() {
            var order = $('#offlineOrderNumber').val();
            var orderRegex = /^[0-9]+$/;
            var key = $('#offlineLicenseKey').val().toUpperCase();
            var keyRegex = /^FPPAFK-[a-zA-Z0-9]{6}-[a-zA-Z0-9]{6}-[a-zA-Z0-9]{6}-[a-zA-Z0-9]{6}$/;

            if (!orderRegex.test(order)) {
                alert('Invalid Order Number.  The Order Number field should contain only the numbers 0-9.');
                return;
            }

            if (!keyRegex.test(key)) {
                alert("Invalid License Key Format.  The License Key should match the format 'FPPAFK-XXXXXX-XXXXXX-XXXXXX-XXXXXX' where the X's may be any letter or number.");
                return;
            }

            $('#offlineLicenseKey').val(key); // Save the toUpperCase()-ed value

            // Update values on the other tab
            $('#licenseKey').val(key);
            $('#orderNumber').val(order);

            location.href = 'api/cape/eeprom/signingFile/' + key + '/' + order;
        }

        function SignEEPROMViaBrowser() {
            var order = $('#orderNumber').val();
            var orderRegex = /^[0-9]+$/;
            var key = $('#licenseKey').val().toUpperCase();
            var keyRegex = /^FPPAFK-[a-zA-Z0-9]{6}-[a-zA-Z0-9]{6}-[a-zA-Z0-9]{6}-[a-zA-Z0-9]{6}$/;

            if (!orderRegex.test(order)) {
                alert('Invalid Order Number.  The Order Number field should contain only the numbers 0-9.');
                return;
            }

            if (!keyRegex.test(key)) {
                alert("Invalid License Key Format.  The License Key should match the format 'FPPAFK-XXXXXX-XXXXXX-XXXXXX-XXXXXX' where the X's may be any letter or number.");
                return;
            }

            $('#licenseKey').val(key); // Save the toUpperCase()-ed value
            var url = 'api/cape/eeprom/signingData/' + key + '/' + order;

            OpenUpgradeDialog("Sign Cape EEPROM");
            $('#upgradeText').html('Signing Status:\n');

            $('#upgradeText').append('- Downloading signing packet from FPP\n');

            $.ajax({
                url: url,
                type: 'GET',
                data: '',
                async: true,
                dataType: 'json',
                success: function (data) {
                    if (data.hasOwnProperty('key')) {
                        $('#upgradeText').append('- Uploading signing packet to signing API\n');
                        $.ajax({
                            url: 'https://' + apiHost + '/api/fpp/eeprom/sign',
                            type: 'POST',
                            contentType: 'application/json',
                            data: JSON.stringify(data),
                            async: true,
                            dataType: 'json',
                            success: function (data) {
                                if (data.Status == 'OK') {
                                    $('#upgradeText').append('- Received signed packet back from signing API\n');
                                    $('#upgradeText').append('- Uploading signed packet to FPP\n');
                                    $.ajax({
                                        url: 'api/cape/eeprom/signingData',
                                        type: 'POST',
                                        contentType: 'application/json',
                                        data: JSON.stringify(data),
                                        async: true,
                                        dataType: 'json',
                                        success: function (data) {
                                            if (data.Status == 'OK') {
                                                SetRebootFlag();
                                                $('#upgradeText').append('- Signing Complete.  Please reboot.\n');
                                                EnableUpgradeDialogButton(true);
                                            } else {
                                                $('#upgradeText').append('\nERROR processing signed packet: ' + data.Message + '\n');
                                                EnableUpgradeDialogButton(false);
                                            }
                                        },
                                        error: function () {
                                            $('#upgradeText').append('\nERROR uploading signed packet\n');
                                            EnableUpgradeDialogButton(false);
                                        }
                                    });
                                    // END of second nested AJAX call
                                } else {
                                    $('#upgradeText').append('\nERROR signing packet: ' + data.Message + '\n');
                                    EnableUpgradeDialogButton(false);
                                }
                            },
                            error: function () {
                                $('#upgradeText').append('\nERROR uploading signing packet\n');
                                EnableUpgradeDialogButton(false);
                            }
                        });
                        // END of first nested AJAX call
                    } else {
                        $('#upgradeText').append('\nERROR retrieving signing packet: ' + data.Message + '\n');
                        EnableUpgradeDialogButton(false);
                    }
                },
                error: function () {
                    $('#upgradeText').append('\nERROR retrieving signing packet from FPP\n');
                    EnableUpgradeDialogButton(false);
                }
            });
        }

        function SignEEPROMHelper(key, order, redirect = false) {
            var url = 'api/cape/eeprom/sign/' + key + '/' + order;

            $('#upgradeText').append('- Contacting API to sign EEPROM\n');

            $.ajax({
                url: url,
                type: 'POST',
                data: '',
                async: true,
                dataType: 'json',
                success: function (data) {
                    if (data.Status == 'OK') {
                        SetRebootFlag();
                        $('#upgradeText').append('- Signing Complete.  Please reboot.\n\nYou may also check the <b>EEPROM Signature</b> tab prior to reboot to confirm the EEPROM was signed.');
                        EnableUpgradeDialogButton(true);
                    } else {
                        $('#upgradeText').append('\nERROR signing EEPROM:\n\n' + data.Message);
                        EnableUpgradeDialogButton(false);
                    }
                },
                error: function () {
                    $('#upgradeText').append('\nERROR calling signing API\n');
                    EnableUpgradeDialogButton(false);
                }
            });
        }

        function SignEEPROM() {
            var order = $('#orderNumber').val();
            var orderRegex = /^[0-9]+$/;
            var key = $('#licenseKey').val().toUpperCase();
            var keyRegex = /^FPPAFK-[A-Z0-9]{6}-[A-Z0-9]{6}-[A-Z0-9]{6}-[A-Z0-9]{6}$/;

            if (!orderRegex.test(order)) {
                alert('Invalid Order Number.  The Order Number field should contain only the numbers 0-9.');
                return;
            }

            if (!keyRegex.test(key)) {
                alert("Invalid License Key Format.  The License Key should match the format 'FPPAFK-XXXXXX-XXXXXX-XXXXXX-XXXXXX' where the X's may be any letter or number.");
                return;
            }

            $('#licenseKey').val(key); // Save the toUpperCase()-ed value

            OpenUpgradeDialog("Sign Cape EEPROM");
            $('#upgradeText').html('Signing Status:\n');

            SignEEPROMHelper(key, order);
        }

        function UploadSignedPacket() {
            let signingPacket = document.getElementById("signingPacket").files[0];
            if (signingPacket == "" || signingPacket == null) {
                return;
            }
            let formData = new FormData();
            formData.append("signingPacket", signingPacket);

            $.ajax({
                url: 'api/cape/eeprom/signingData',
                method: 'POST',
                data: formData,
                async: true,
                contentType: false,
                processData: false,
                dataType: 'json',
                success: function (data) {
                    if (data.Status == 'OK') {
                        location.href = 'cape-info.php#eeprom-signature';
                        reloadPage();
                    } else {
                        alert('ERROR getting EEPROM signing data: ' + data.Message);
                    }
                },
                error: function () {
                    $.jGrowl('Error getting EEPROM signing data', { themeState: 'danger' });
                }
            });
        }

        var keysVisible = 0;
        function ToggleKeyVisibility() {
            if (keysVisible) {
                keysVisible = 0;
                $('#keyVisibilityIcon').removeClass('fa-eye-slash');
                $('#keyVisibilityIcon').addClass('fa-eye');
                $('.keyHidden').show();
                $('.keyShow').hide();
            } else {
                keysVisible = 1;
                $('#keyVisibilityIcon').addClass('fa-eye-slash');
                $('#keyVisibilityIcon').removeClass('fa-eye');
                $('.keyHidden').hide();
                $('.keyShow').show();
            }
        }

        // Is the signing API reachable from THIS BROWSER?
        //
        // The device could not reach it (that is the only way we get here), but
        // the browser may well be able to: a show network with no route out,
        // administered from a laptop that has one, is an ordinary layout and the
        // online signing UI works fine through it.
        //
        // This used to load https://<host>/js/internetTest.js as a <script> and
        // check for a global it defined -- which meant executing code from
        // another host, on every view of this page, in an admin UI that has no
        // authentication by default. A reachability test does not need to run
        // anybody's code: a no-cors fetch resolves when the host answered and
        // rejects when it did not, which is the same yes/no. It also moves the
        // host from script-src to connect-src, where it already was.
        function TestInternet() {
            fetch('https://' + apiHost + '/js/internetTest.js?ref=' + Date.now(),
                { mode: 'no-cors', cache: 'no-store' })
                .then(function () {
                    // Opaque response: we cannot read it, and do not need to.
                    $('.internetOnly').show();
                })
                .catch(function () {
                    // Unreachable from here either -- leave the online blocks
                    // hidden and let the user take the Offline Signing tab.
                });
        }

        $(document).ready(function () {
            GetDownloadableEEPROMList();
            <?php if ($printSigningUI && $offlineMode) { ?>
                // Only when the signing UI is drawn AND the device itself could
                // not reach the API. Otherwise there is nothing for the answer
                // to change, and the page contacts nobody.
                TestInternet();
            <?php } ?>
        });

    </script>
    <title><? echo $pageTitle; ?></title>
    <style>
        .no-close .ui-dialog-titlebar-close {
            display: none
        }
    </style>
</head>

<body>
    <div id="bodyWrapper">
        <?php
        $activeParentMenuItem = 'help';
        include 'menu.inc';
        ?>
        <div class="mainContainer">
            <div class="title"><?= $capeHardwareType ?> Info</div>
            <div class="pageContent">
                <?
                if (isset($settings["cape-info"])) {
                    ?>
                    <div>
                        <div style="overflow: hidden; padding: 10px;">
                            <div class='eepromTabs'>
                                <div id='eepromManager'>
                                    <ul id='eepromManagerTabs' class="nav nav-pills pageContent-tabs" role="tablist">
                                        <li class='nav-item'>
                                            <a class="nav-link active" id="eeprom-about-tab" data-bs-toggle="pill"
                                                href="#eeprom-about" role="tab" aria-controls="eeprom-about"
                                                aria-selected="true">
                                                About
                                            </a>
                                        </li>
                                        <li class='nav-item'>
                                            <a class="nav-link" id="eeprom-signature-tab" data-bs-toggle="pill"
                                                href="#eeprom-signature" role="tab" aria-controls="eeprom-signature">
                                                EEPROM Signature
                                            </a>
                                        </li>
                                        <?php
                                        if ($printSigningUI) {
                                            if ($offlineMode) {
                                                ?>
                                                <li class='nav-item'>
                                                    <a class="nav-link" id="eeprom-offline-tab" data-bs-toggle="pill"
                                                        href="#eeprom-offline" role="tab" aria-controls="eeprom-offline">
                                                        Offline Signing
                                                    </a>
                                                </li>
                                                <?php
                                            } else if (((!isset($settings['voucherRedeemed'])) || ($settings['voucherRedeemed'] != '1')) && ((!isset($currentCapeInfo['verifiedKeyId'])) || ($currentCapeInfo['verifiedKeyId'] != 'fp'))) {
                                                ?>
                                                    <li class='nav-item'>
                                                        <a class="nav-link" id="eeprom-voucher-tab" data-bs-toggle="pill"
                                                            href="#eeprom-voucher" role="tab" aria-controls="eeprom-voucher">
                                                            Voucher Redemption
                                                        </a>
                                                    </li>
                                                <?php
                                            }
                                        }
                                        ?>
                                        <li class='nav-item'>
                                            <a class="nav-link" id="eeprom-upgrade-tab" data-bs-toggle="pill"
                                                href="#eeprom-upgrade" role="tab" aria-controls="eeprom-upgrade">
                                                EEPROM Upgrade
                                            </a>
                                        </li>
                                    </ul>

                                    <div class="tab-content" id="eepromTabsContent">

                                        <div class="tab-pane fade show active" id="eeprom-about" role="tabpanel"
                                            aria-labelledby="eeprom-about-tab">

                                            <h2>About <?= $capeHardwareType ?> </h2>
                                            <div class="container-fluid">
                                                <div class="row">
                                                    <div class='<? if (isset($currentCapeInfo['vendor'])) {
                                                        echo "aboutLeft col-md";
                                                    } else {
                                                        echo "aboutAll";
                                                    } ?> '>
                                                        <table class='tblAbout'>
                                                            <tr>
                                                                <td><b>Name:</b></td>
                                                                <td width="100%"><? echo htmlspecialchars($currentCapeInfo['name'], ENT_QUOTES, 'UTF-8') ?></td>
                                                            </tr>
                                                            <?php
                                                            if (isset($currentCapeInfo['version'])) {
                                                                echo "<tr><td><b>Hardware Version:</b></td><td>" . htmlspecialchars($currentCapeInfo['version'], ENT_QUOTES, 'UTF-8') . "</td></tr>";
                                                            }
                                                            if (isset($currentCapeInfo['eepromVersion'])) {
                                                                echo "<tr><td><b>EEPROM Version:</b></td><td>" . htmlspecialchars($currentCapeInfo['eepromVersion'], ENT_QUOTES, 'UTF-8') . "</td></tr>";
                                                            }
                                                            if (isset($currentCapeInfo['serialNumber'])) {
                                                                echo "<tr><td><b>Serial&nbsp;Number:</b></td><td>" . htmlspecialchars($currentCapeInfo['serialNumber'], ENT_QUOTES, 'UTF-8') . "</td></tr>";
                                                            }
                                                            if (isset($currentCapeInfo['designer'])) {
                                                                echo "<tr><td><b>Designer:</b></td><td>" . htmlspecialchars($currentCapeInfo['designer'], ENT_QUOTES, 'UTF-8') . "</td></tr>";
                                                            }
                                                            if ((isset($currentCapeInfo['verifiedKeyId'])) && (($channelOutputDriver == 'BBB48String') || ($channelOutputDriver == 'DPIPixels') || ($channelOutputDriver == 'BBShiftString'))) {
                                                                $key = $currentCapeInfo['verifiedKeyId'];
                                                                if ($key == 'fp') {
                                                                    if (isset($currentCapeInfo['signed']['licensePorts'])) {
                                                                        echo "<tr><td><b>Licensed&nbsp;Outputs:</b></td><td>" . htmlspecialchars($currentCapeInfo['signed']['licensePorts'], ENT_QUOTES, 'UTF-8') . " ('fp' key)</td></tr>";
                                                                    } else {
                                                                        echo "<tr><td><b>Licensed&nbsp;Outputs:</b></td><td>Unknown, licensePorts setting does not exist ('fp' key)</td></tr>";
                                                                    }
                                                                } else {
                                                                    echo "<tr><td><b>Licensed&nbsp;Outputs:</b></td><td>Unlimited ('$key' key)</td></tr>";
                                                                }
                                                            } else if (($channelOutputDriver == 'BBB48String') || ($channelOutputDriver == 'DPIPixels') || ($channelOutputDriver == 'BBShiftString')) {
                                                                echo "<tr><td><b>Licensed&nbsp;Outputs:</b></td><td>None, cape EEPROM is not signed.</td></tr>";
                                                            }
                                                            // The channel output driver is a fact about how THIS BOX is
                                                            // configured to drive pixels, not about the cape -- it is read
                                                            // from the pixel string config, which exists whether or not a
                                                            // cape is involved and even when the output is disabled.  On a
                                                            // cape that drives nothing (an audio/OLED/RTC hat declaring
                                                            // "provides": []) attributing it here is simply wrong, and it
                                                            // was: one reported "Output Driver: BBB48String" on a Pi.
                                                            //
                                                            // Licensed Outputs above is deliberately NOT gated the same
                                                            // way: it describes the cape's own signature, which
                                                            // getLicensedOutputs() applies to whatever driver the box does
                                                            // run, so it stays meaningful for a cape with no outputs.
                                                            $capeDrivesOutputs = true;
                                                            if (isset($currentCapeInfo['provides']) && is_array($currentCapeInfo['provides'])) {
                                                                // Absent means unknown, so keep reporting; an explicit list
                                                                // that names no outputs means it really has none.
                                                                $capeDrivesOutputs = count(array_intersect(
                                                                    array('strings', 'panels', 'pwm'),
                                                                    $currentCapeInfo['provides'])) > 0;
                                                            }
                                                            if ($channelOutputDriver != '' && $capeDrivesOutputs) {
                                                                echo "<tr><td><b>Output&nbsp;Driver:</b></td><td>" . $channelOutputDriver . "</td></tr>";
                                                            }
                                                            if (((!isset($currentCapeInfo['verifiedKeyId'])) || ($currentCapeInfo['verifiedKeyId'] == 'fp')) && isset($currentCapeInfo['eepromLocation'])) {
                                                                $locationMsg = '';
                                                                if (isset($currentCapeInfo['validEepromLocation']) && !$currentCapeInfo['validEepromLocation']) {
                                                                    $locationMsg = ' - <b>Warning:</b> Location flag specified in EEPROM<br>does not match actual EEPROM location.';
                                                                }

                                                                $location = 'Physical';
                                                                if (preg_match('/cape-eeprom.bin/', $currentCapeInfo['eepromLocation'])) {
                                                                    $location = 'File';
                                                                }
                                                                echo "<tr><td valign='top'><b>EEPROM&nbsp;Location:</b></td><td>$location$locationMsg</td></tr>";
                                                            }
                                                            if (isset($currentCapeInfo['description'])) {
                                                                // Escaped whatever the cape claims to be: vendor and
                                                                // description come from any EEPROM, signed or not.
                                                                // Some that FPP ships hold a link: show its text only.
                                                                $description = preg_replace('/<\/?a\b[^>]*>/i', '', $currentCapeInfo['description']);
                                                                echo "<tr><td colspan=\"2\" class=\"text-break\">" . htmlspecialchars($description, ENT_QUOTES | ENT_SUBSTITUTE) . "</td></tr>";
                                                            }
                                                            ?>
                                                        </table>
                                                    </div>
                                                    <?php
                                                    if (isset($currentCapeInfo['vendor'])) {
                                                        ?>
                                                        <div class='aboutRight col-md'>
                                                            <table class='tblAbout'>
                                                                <tr>
                                                                    <td><b>Vendor&nbsp;Name:</b></td>
                                                                    <td><? echo htmlspecialchars($currentCapeInfo['vendor']['name']) ?></td>
                                                                </tr>
                                                                <?php
                                                                // Every value in this block comes from the EEPROM, so each
                                                                // one is escaped for where it lands.  The link and the logo
                                                                // URL come from CapeVendorUrls(), the one place that decides
                                                                // when the serial goes with them.
                                                                $h = function ($v) {
                                                                    return htmlspecialchars((string) $v, ENT_QUOTES);
                                                                };
                                                                $vendorUrls = CapeVendorUrls($currentCapeInfo, $settings);
                                                                $landing = $vendorUrls['landing'];
                                                                if (isset($currentCapeInfo['vendor']['url'])) {
                                                                    $url = $currentCapeInfo['vendor']['url'];
                                                                    echo "<tr><td><b>Vendor&nbsp;URL:</b></td><td><a href=\"" . $h($landing) . "\">" . $h($url) . "</a></td></tr>";
                                                                }
                                                                if (isset($currentCapeInfo['vendor']['phone'])) {
                                                                    echo "<tr><td><b>Phone&nbsp;Number:</b></td><td>" . $h($currentCapeInfo['vendor']['phone']) . "</td></tr>";
                                                                }
                                                                if (isset($currentCapeInfo['vendor']['email']) && !$settings['hideExternalURLs']) {
                                                                    echo "<tr><td><b>E-mail:</b></td><td><a href=\"mailto:" . $h($currentCapeInfo['vendor']['email']) . "\">" . $h($currentCapeInfo['vendor']['email']) . "</a></td></tr>";
                                                                }
                                                                if (isset($currentCapeInfo['vendor']['forum']) && !$settings['hideExternalURLs']) {
                                                                    $forum = $currentCapeInfo['vendor']['forum'];
                                                                    $forumHref = preg_match('#^https?://#i', $forum) ? $forum : '';
                                                                    echo "<tr><td><b>Support Forum:</b></td><td><a href=\"" . $h($forumHref) . "\">" . $h($forum) . "</a></td></tr>";
                                                                }
                                                                if ($vendorUrls['image'] != '') {
                                                                    echo "<tr><td colspan=\"2\"><a href=\"" . $h($landing) . "\"><img style='max-height: 90px; max-width: 300px;' src=\"" . $h($vendorUrls['image']) . "\" alt=\"Cape Logo\"></a></td></tr>";
                                                                }
                                                                ?>
                                                            </table>
                                                        </div>
                                                        <?
                                                    }
                                                    ?>
                                                </div>
                                            </div>
                                        </div>
                                        <div class="tab-pane fade show" id="eeprom-signature" role="tabpanel"
                                            aria-labelledby="eeprom-signature-tab">
                                            <div class="container-fluid">
                                                <div class="row">
                                                    <div class="aboutAll col-md">
                                                        <?php
                                                        if (isset($settings["cape-info"])) {
                                                            echo $signingStatus . "<br>";
                                                            ?>
                                                            <br>
                                                            <table>
                                                                <?php
                                                                $printBreak = 0;
                                                                if (isset($currentCapeInfo['signed'])) {
                                                                    if (isset($currentCapeInfo['signed']['licensePorts'])) {
                                                                        $outputs = $currentCapeInfo['signed']['licensePorts'];
                                                                        if ($outputs == 9999) {
                                                                            $outputs = "Unlimited";
                                                                        }

                                                                        echo "<tr><td><b>Licensed Outputs:</b></td><td>$outputs</td></tr>";
                                                                    }

                                                                    if (isset($currentCapeInfo['signed']['licenseKey'])) {
                                                                        if (gettype($currentCapeInfo['signed']['licenseKey']) == "string") {
                                                                            echo "<tr><td><b>License Key: <i class='fas fa-eye' id='keyVisibilityIcon' onClick='ToggleKeyVisibility();'></i></b></td><td class='keyShow' style='display: none;'>" . $currentCapeInfo['signed']['licenseKey'] . "</td><td class='keyHidden'>******-******-******-******-******</td></tr>";
                                                                        } else {
                                                                            $first = 1;
                                                                            foreach ($currentCapeInfo['signed']['licenseKey'] as $key) {
                                                                                if ($first) {
                                                                                    echo "<tr><td><b>License Keys: <i class='fas fa-eye' id='keyVisibilityIcon' onClick='ToggleKeyVisibility();'></i></b></td><td class='keyShow' style='display: none;'>$key</td><td class='keyHidden'>******-******-******-******-******</td></tr>\n";
                                                                                    $first = 0;
                                                                                } else {
                                                                                    echo "<td></td><td class='keyShow' style='display: none;'>$key</td><td class='keyHidden'>******-******-******-******-******</td></tr>\n";
                                                                                }
                                                                            }
                                                                        }
                                                                    }

                                                                    if ($currentCapeInfo['serialNumber'] == 'FPP-INTERNAL') {
                                                                        if (isset($currentCapeInfo['signed']['capeSerial'])) {
                                                                            echo "<tr><td><b>Licensed Serial:</b></td><td>" . $currentCapeInfo['signed']['capeSerial'] . "</td></tr>";
                                                                        }

                                                                        if (isset($currentCapeInfo['signed']['deviceSerial'])) {
                                                                            echo "<tr><td><b>Licensed Device:</b></td><td>" . $currentCapeInfo['signed']['deviceSerial'] . "</td></tr>";
                                                                        }

                                                                    }

                                                                    if (isset($currentCapeInfo['signed']['signTime'])) {
                                                                        echo "<tr><td><b>EEPROM Signed at:</b></td><td>" . date('Y-m-d h:i:s A T', $currentCapeInfo['signed']['signTime']) . "</td></tr>";
                                                                    }

                                                                    $printBreak = 1;
                                                                }
                                                                ?>
                                                            </table>
                                                            <?php
                                                            if ($printBreak) {
                                                                echo "<br>\n";
                                                            }

                                                            if ($printSigningUI) {
                                                                if (!isset($currentCapeInfo['verifiedKeyId'])) {
                                                                    echo "<b>NOTE: This cape is using an unsigned EEPROM and the $channelOutputDriver Channel Output driver which operates in a limited manner until the EEPROM is signed.  Pixel outputs will be limited to 50 pixels per output and smart receivers will be disabled.</b><br><br>\n";
                                                                }

                                                                ?>
                                                                You may sign the EEPROM using a license key purchased from <a
                                                                    href='https://shop.FalconPlayer.com'
                                                                    target='_blank'>https://shop.FalconPlayer.com</a>. Once you have
                                                                purchased a license key, enter the Order Number and License Key
                                                                below.
                                                                <?php
                                                                if ($offlineMode) {
                                                                    echo "If <b>neither</b> your FPP instance or your browser can reach the internet, you will need to use the 'Offline Signing' tab.  ";
                                                                }

                                                                ?>
                                                                <br>

                                                                <table <?php if ($offlineMode) {
                                                                    echo "class='internetOnly' style='display: none;'";
                                                                }
                                                                ?>>
                                                                    <tr>
                                                                        <td><b>Order Number:</b></td>
                                                                        <td><input id='orderNumber' type='password' size=12
                                                                                maxlength=10 value=''>
                                                                            <i class='fas fa-eye' id='orderNumberHideShow'
                                                                                onClick='TogglePasswordHideShow("orderNumber");'></i>
                                                                        </td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td><b>License Key:</b></td>
                                                                        <td><input id='licenseKey' type='password' size=36
                                                                                maxlength=34
                                                                                placeholder='FPPAFK-XXXXXX-XXXXXX-XXXXXX-XXXXXX'>
                                                                            <i class='fas fa-eye' id='licenseKeyHideShow'
                                                                                onClick='TogglePasswordHideShow("licenseKey");'></i>
                                                                        </td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td></td>
                                                                        <td><input type='button' class='buttons' value='Sign EEPROM'
                                                                                onClick='<?php if ($offlineMode) {
                                                                                    echo "SignEEPROMViaBrowser";
                                                                                } else {
                                                                                    echo "SignEEPROM";
                                                                                }
                                                                                ?>();'></td>
                                                                    </tr>
                                                                </table>

                                                                <br>
                                                                <b>NOTES:</b>
                                                                <ul>
                                                                    <li>For capes with a physical EEPROM chip, the signature will be
                                                                        written to the EEPROM chip. For capes using virtual EEPROM
                                                                        files, the file will be signed. This signed virtual EEPROM
                                                                        file is preserved across fppos upgrades, but if you
                                                                        reinstall FPP from scratch on the SD card, you will need to
                                                                        re-sign the virtual EEPROM file.</li>
                                                                    <li>If you receive errors activating a license key, email <a
                                                                            href='mailto: support@falconplayer.com'>support@falconplayer.com</a>
                                                                        with information regarding your order number and license
                                                                        key.</li>
                                                                </ul>
                                                                <?php
                                                            }
                                                        } else {
                                                            echo "No EEPROM info found.";
                                                        }
                                                        ?>

                                                    </div>
                                                </div>
                                            </div>
                                        </div>
                                        <?php
                                        if ($printSigningUI) {
                                            if ($offlineMode) {
                                                ?>
                                                <div class="tab-pane fade show" id="eeprom-offline" role="tabpanel"
                                                    aria-labelledby="eeprom-offline-tab">
                                                    <div class="container-fluid">
                                                        <div class="row">
                                                            <div class="aboutAll col-md">

                                                                <h3>Step #1: Download Signing Packet</h3>
                                                                <table>
                                                                    <tr>
                                                                        <td><b>Order Number:</b></td>
                                                                        <td><input id='offlineOrderNumber' type='password' size=12
                                                                                maxlength=10 value=''>
                                                                            <i class='fas fa-eye' id='offlineOrderNumberHideShow'
                                                                                onClick='TogglePasswordHideShow("offlineOrderNumber");'></i>
                                                                        </td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td><b>License Key:</b></td>
                                                                        <td><input id='offlineLicenseKey' type='password' size=36
                                                                                maxlength=34
                                                                                placeholder='FPPAFK-XXXXXX-XXXXXX-XXXXXX-XXXXXX'>
                                                                            <i class='fas fa-eye' id='offlineLicenseKeyHideShow'
                                                                                onClick='TogglePasswordHideShow("offlineLicenseKey");'></i>
                                                                        </td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td colspan='2'><input type='button' class='buttons'
                                                                                value='Download Offline Signing Packet'
                                                                                onClick='DownloadOfflineSigningFile();'></td>
                                                                    </tr>
                                                                </table>
                                                                Clicking the download button will prompt you to save a file called
                                                                'cape-signing-<?= $settings['HostName'] ?>.bin'. Some browsers may
                                                                be
                                                                setup to automatically save downloaded files. If you are not
                                                                prompted to save the file, check your Download directory for the
                                                                file.

                                                                <hr>
                                                                <h3>Step #2: Get the packet signed.</h3>
                                                                Switch the laptop or other device you are currently using to a
                                                                network which can access the internet and go to <a
                                                                    href='https://shop.falconplayer.com/offline-signing'
                                                                    target='_blank'>https://shop.falconplayer.com/offline-signing</a>
                                                                and upload the signing packet. Return to this page after you have
                                                                downloaded the signed packet and then complete step #3. <b>NOTE:</b>
                                                                The above link should open in a new tab in your browser so you can
                                                                return to this tab after signing the packet.<br>
                                                                <hr>
                                                                <h3>Step #3: Upload signed packet back to FPP</h3>
                                                                <input type="file" name="signingPacket" id="signingPacket"
                                                                    style='padding-left: 0px;' /><br>
                                                                <input class='buttons' type='button' value='Upload Signed Packet'
                                                                    onClick='UploadSignedPacket();'>
                                                            </div>
                                                        </div>
                                                    </div>
                                                </div>
                                                <?php
                                            } else if ((!isset($settings['voucherRedeemed'])) || ($settings['voucherRedeemed'] != '1')) {
                                                ?>
                                                    <div class="tab-pane fade show" id="eeprom-voucher" role="tabpanel"
                                                        aria-labelledby="eeprom-voucher-tab">
                                                        <div class="container-fluid">
                                                            <div class="row">
                                                                <div class="aboutAll col-md">
                                                                    If you have a License Key voucher, you may use this page to redeem
                                                                    the voucher for a License Key
                                                                    to enable full functionality of your cape.<br>
                                                                    <br>
                                                                    <b>NOTE: If you do not already have an account at
                                                                        <a
                                                                            href='https://shop.FalconPlayer.com'>https://shop.FalconPlayer.com</a>,
                                                                        one will be automatically
                                                                        created for you using the email address and password provided.
                                                                        If you already have an account,
                                                                        you must supply the password for that account below.
                                                                    </b>

                                                                    <table>
                                                                        <tr>
                                                                            <td><b>Voucher Number:</b></td>
                                                                            <td><input id='voucherNumber' type='password' size=18
                                                                                    maxlength=16 value=''>
                                                                                <i class='fas fa-eye' id='voucherNumberHideShow'
                                                                                    onClick='TogglePasswordHideShow("voucherNumber");'></i>
                                                                            </td>
                                                                        </tr>
                                                                        <tr>
                                                                            <td><b>First Name:</b></td>
                                                                            <td><input id='voucherFName' type='text' size=36
                                                                                    maxlength=34></td>
                                                                        </tr>
                                                                        <tr>
                                                                            <td><b>Last Name:</b></td>
                                                                            <td><input id='voucherLName' type='text' size=36
                                                                                    maxlength=34></td>
                                                                        </tr>
                                                                        <tr>
                                                                            <td><b>Email:</b></td>
                                                                            <td><input id='voucherEmail' type='text' size=36
                                                                                    maxlength=34></td>
                                                                        </tr>
                                                                        <tr>
                                                                            <td><b>Password:</b></td>
                                                                            <td><input id='voucherPassword' type='password' size=36
                                                                                    maxlength=34 value=''>
                                                                                <i class='fas fa-eye' id='voucherPasswordHideShow'
                                                                                    onClick='TogglePasswordHideShow("voucherPassword");'></i>
                                                                            </td>
                                                                        </tr>
                                                                        <tr>
                                                                            <td colspan='2'><input type='button' class='buttons'
                                                                                    value='Redeem Voucher' onClick='RedeemVoucher();'>
                                                                            </td>
                                                                        </tr>
                                                                    </table>
                                                                </div>
                                                            </div>
                                                        </div>
                                                    </div>
                                                <?php
                                            }
                                        }
                                        ?>

                                        <div class="tab-pane fade show" id="eeprom-upgrade" role="tabpanel"
                                            aria-labelledby="eeprom-upgrade-tab">
                                            <h2>EEPROM Upgrade / Restore</h2>
                                            <div class="container-fluid">
                                                <div class="row">
                                                    <div class="aboutLeft col-md-8">
                                                        Select a downloadable EEPROM image or a local file to upgrade EEPROM
                                                        firmware:<br>
                                                        <div>
                                                            <table>
                                                                <tbody>
                                                                    <?php
                                                                    // The installed versions, so picking the matching image
                                                                    // doesn't mean flipping back to the About tab.
                                                                    $installedParts = array();
                                                                    if (isset($currentCapeInfo['version'])) {
                                                                        $installedParts[] = "Hardware " . htmlspecialchars($currentCapeInfo['version'], ENT_QUOTES, 'UTF-8');
                                                                    }
                                                                    if (isset($currentCapeInfo['eepromVersion'])) {
                                                                        $installedParts[] = "EEPROM " . htmlspecialchars($currentCapeInfo['eepromVersion'], ENT_QUOTES, 'UTF-8');
                                                                    }
                                                                    if (isset($currentCapeInfo['name'])) {
                                                                        ?>
                                                                        <tr>
                                                                            <td><b>Installed:</b></td>
                                                                            <td id='eepromInstalledVersion'>
                                                                                <?= htmlspecialchars($currentCapeInfo['name'], ENT_QUOTES, 'UTF-8') ?>
                                                                                <?= count($installedParts) ? " &mdash; " . implode(", ", $installedParts) : "" ?>
                                                                            </td>
                                                                        </tr>
                                                                        <?php
                                                                    }
                                                                    ?>
                                                                    <tr>
                                                                        <td><b>Vendor:</b></td>
                                                                        <td><select id='eepromVendorList' class='w-100' disabled
                                                                                onChange='eepromVendorListChanged();'>
                                                                                <option value=''>-- Select Vendor --
                                                                                </option>
                                                                            </select></td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td><b>Cape/Hat:</b></td>
                                                                        <td><select id='eepromVendorCapes' class='w-100' disabled
                                                                                onChange='eepromVendorCapeChanged();'>
                                                                                <option value=''>-- Select Cape --</option>
                                                                            </select>
                                                                            <div id='eepromHardwareLockedNote'
                                                                                style='display: none; font-style: italic;'>
                                                                                Locked to the installed cape. Set UI Level
                                                                                to Advanced to change the cape hardware.
                                                                            </div>
                                                                        </td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td><b>Version:</b></td>
                                                                        <td><select id='eepromVendorCapeVersions' class='w-100' disabled
                                                                                onChange='eepromVendorCapeVersionChanged();'>
                                                                                <option value=''>-- Select Version --
                                                                                </option>
                                                                            </select>
                                                                            <div id='eepromVersionMatchNote'
                                                                                style='display: none; font-style: italic;'>
                                                                            </div>
                                                                        </td>
                                                                    </tr>
                                                                    <tr>
                                                                        <td>
                                                                            <div id="eepromVendorVersionNotesLabel"
                                                                                class="style: hidden">
                                                                                <b>Notes:</b>
                                                                            </div>
                                                                        </td>
                                                                        <td>
                                                                            <div id='eepromVendorVersionNotes'>
                                                                            </div>
                                                                        </td>
                                                                    </tr>
                                                                </tbody>
                                                            </table>

                                                        </div>

                                                        <br>
                                                        <input type="file" name="firmware" id="firmware"
                                                            style='padding-left: 0px;' onChange='firmwareChanged();'><br>
                                                        <br>
                                                        <div class="callout callout-warning">
                                                            <b>Reset Configuration to Defaults:</b> When checked, upgrading
                                                            the
                                                            EEPROM will replace existing channel output configurations and
                                                            default
                                                            settings with the defaults from the new firmware image. Network
                                                            settings
                                                            will not be affected. Uncheck this option if you wish to keep
                                                            your
                                                            current configuration.<br><br>
                                                            <label>
                                                                <input type="checkbox" id="resetDefaultsConfig" checked>
                                                                Reset configuration to defaults from new firmware
                                                            </label>
                                                        </div>
                                                        <br>
                                                        <input type='button' class="buttons" value='Upgrade'
                                                            onClick='UpgradeFirmware();' id='UpdateFirmware' disabled>
                                                    </div>
                                                    <div class="aboutRight col-md-4">
                                                        Select a backup EEPROM firmware to restore:<br>
                                                        <select id='backupFile' class='mw-100' onChange='backupChanged();'>
                                                            <option value=''>-- Choose a backup EEPROM to restore --
                                                            </option>
                                                            <?php
                                                            $files = scandir('/home/fpp/media/upload/', SCANDIR_SORT_DESCENDING);
                                                            foreach ($files as $file) {
                                                                if (preg_match('/^cape-eeprom-Backup-.*\.bin$/', $file)) {
                                                                    $restoreDisabled = '';
                                                                    printf("<option value='%s'>%s</option>\n", $file, $file);
                                                                }
                                                            }
                                                            ?>
                                                        </select><br>
                                                        <input type='button' class="buttons" value='Restore'
                                                            onClick='RestoreFirmware();' id='RestoreFirmware' disabled
                                                            style='margin-top: 0.33rem !important;'><br>
                                                    </div>
                                                </div>
                                                <br>
                                                Firmware backups are automatically created whenever an EEPROM is
                                                upgraded or signed. You may delete old backups from the
                                                <a href='filemanager.php#tab-uploads'>File Manager</a>.
                                            </div>
                                        </div>
                                    </div>
                                </div>
                            </div>

                        </div>
                    </div>
                </div>
                <?
                } else {
                    if ($eepromFile != '') {
                        ?>
                    <div class="tab-pane fade show" id="eeprom-upgrade" role="tabpanel" aria-labelledby="eeprom-upgrade-tab">
                        <h2>EEPROM Install</h2>
                        <div class="container-fluid">
                            <div class="row">
                                <div class="aboutLeft col-md">
                                    Your cape appears to have an unprogrammed physical EEPROM installed. Select a
                                    downloadable EEPROM image or a local file to program the EEPROM:<br>
                                    <div class="callout callout-warning">
                                        IMPORTANT: EEPROM Version selected below must match hardware version of your
                                        specific cape.
                                    </div>
                                    <div><b>Vendor:</b>&nbsp;
                                        <select id='eepromVendorList' class='mw-100' disabled onChange='eepromVendorListChanged();'>
                                            <option value=''>-- Select Vendor --</option>
                                        </select>&nbsp;&nbsp;
                                        <b>Cape/Hat:</b>&nbsp;
                                        <select id='eepromVendorCapes' class='mw-100' disabled onChange='eepromVendorCapeChanged();'>
                                            <option value=''>-- Select Cape --</option>
                                        </select>&nbsp;&nbsp;
                                        <b>Version:</b>&nbsp;
                                        <select id='eepromVendorCapeVersions' class='mw-100' disabled
                                            onChange='eepromVendorCapeVersionChanged();'>
                                            <option value=''>-- Select Version --</option>
                                        </select>&nbsp;&nbsp;
                                    </div>
                                    </br>
                                    <input type="file" name="firmware" id="firmware" style='padding-left: 0px;'
                                        onChange='firmwareChanged();'><br>
                                    <input type='button' class="buttons" value='Upgrade' onClick='UpgradeFirmware(true);'
                                        id='UpdateFirmware' disabled>
                                </div>
                            </div>
                        </div>
                    </div>
                    <?
                    } else {
                        ?>
                    <h3>No Cape or Hat EEPROM found.</h3>

                    Unable to find a physical or virtual EEPROM. If you have a cape without a physical EEPROM installed,
                    you will need to select a virtual EEPROM from the Pixel Strings Channel Output configuration page.
                    <div class="callout callout-warning">
                        IMPORTANT: EEPROM Version selected below must match hardware version of your specific cape.
                    </div>
                    <?
                    }
                }
                ?>
        </div>
        <?php
        include 'common/footer.inc';

        // A cape whose signature verifies but is not attached to identifiable
        // hardware is reported to the vendor from the device and from here.  The
        // browser half exists for a device with no route out that is administered
        // from a laptop that has one -- an ordinary show-network layout, and the
        // only case the device half cannot cover.  The request must therefore be
        // made by the browser, not proxied through PHP.
        //
        // Returns "" for the common case of no cape, a cape bound to real
        // hardware, hideExternalURLs, or a notification already delivered inside
        // the repeat interval, so nothing below is emitted at all.
        require_once 'capeLicense.inc';
        $capeLicenseURL = capeLicenseDueURL($currentCapeInfo);
        if ($capeLicenseURL != "") {
            ?>
            <script>
                // After the page's own load event: an outbound request to a host
                // that is unreachable (the normal state of an offline show box)
                // must not hold up anything the user came here to see.
                window.addEventListener('load', function () {
                    var report = function (delivered) {
                        fetch('api/cape/licenseCheck', {
                            method: 'POST',
                            headers: { 'Content-Type': 'application/json' },
                            body: JSON.stringify({ delivered: delivered })
                        });
                    };
                    // no-cors because vendor hosts do not send
                    // Access-Control-Allow-Origin.  The response is opaque, which
                    // is fine: what is being recorded is that the request reached
                    // the vendor, and a rejected promise is the only thing that
                    // says it did not.
                    fetch(<?= json_encode($capeLicenseURL) ?>, { mode: 'no-cors', cache: 'no-store' })
                        .then(function () { report(true); })
                        .catch(function () { report(false); });
                });
            </script>
            <?php
        }
        ?>
    </div>
</body>

</html>