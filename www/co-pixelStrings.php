<?php
function sortByLongName($a, $b)
{
    return strcmp($a['longName'], $b['longName']);
}

function readCapes($cd, $capes)
{
    global $settings;
    if (is_dir($cd)) {
        $files = scandir($cd);
        foreach ($files as $file) {
            $string = "";
            if (substr($file, 0, 1) == '.') {
                $string = "";
            } else {
                $string = file_get_contents($cd . $file);
                //            echo "/* file len " . strlen($string) . "*/\n";
                //            echo "/* ends with '" . substr($string, -4) . "' */\n";
            }

            if ($string != "") {
                $json = json_decode($string, true);
                $driver = $json['driver'] ?? '';
                // The RPIWS281X driver has been removed.  These capes are still described by
                // their EEPROMs but are driven by DPIPixels now, which each one ships a
                // matching "-DPIPixels" string config for.
                if ($driver == "RPIWS281X") {
                    continue;
                }


                if (isset($settings['cape-info']) && $settings['cape-info']['id'] == "Unsupported" && $json['numSerial'] != 0) {
                    // unsupported
                    continue;
                } else if (empty($currentCape) || (isset($json['capes']) && in_array($currentCape, $json['capes']))) {
                    echo json_encode($file, JSON_HEX_TAG | JSON_HEX_AMP | JSON_HEX_APOS | JSON_HEX_QUOT) . ": " . JsonForScript($string) . ",\n";
                    $file = str_replace('-v2.j', '.j', $file);
                    $file = str_replace('-v3.j', '.j', $file);
                    if (!isset($capes[$file])) {
                        $capes[$file] = $json;
                    }
                }
            }
        }
    }
    return $capes;
}
?>

<script type="text/javascript">

    var KNOWN_CAPES = {
        <?php
        $virtualEEPROMDir = '';
        if ($settings['Platform'] == "Raspberry Pi") {
            $virtualEEPROMDir = $fppDir . '/capes/pi';
        } else if ($settings['BeaglePlatform']) {
            $virtualEEPROMDir = $fppDir . '/capes/bbb';
            if (strpos($settings['SubPlatform'], 'PocketBeagle') !== false) {
                $virtualEEPROMDir = $fppDir . '/capes/pb';
            }
        } else {
            $virtualEEPROMDir = $fppDir . '/capes/virtual';
        }

        $capes = array();
        $capes = readCapes($mediaDirectory . "/tmp/strings/", $capes);

        if (count($capes) == 0 || $settings["showAllOptions"] == 1) {
            if ($settings['Platform'] == "Raspberry Pi") {
                $capedir = $fppDir . "/capes/pi/strings/";
            } else if ($settings['BeaglePlatform']) {
                $capedir = $fppDir . "/capes/bbb/strings/";
                if (strpos($settings['SubPlatform'], 'PocketBeagle') !== false) {
                    $capedir = $fppDir . "/capes/pb/strings/";
                }
            } else {
                $capedir = $fppDir . "/capes/virtual/strings/";
            }
            $capes = readCapes($capedir, $capes);
        }
        usort($capes, 'sortByLongName');
        ?>
    }

    function isLicensedDriver(driver) {
        if ((driver == 'BBB48String') || (driver == 'DPIPixels') || (driver == 'BBShiftString'))
            return true;

        return false;
    }

    function showVirtualEEPROMSelect() {
        $('.capeTypeRow').hide();
        $('.capeEEPROMRow').show();
    }

    function downloadEEPROM() {
        window.location.href = "cape-info.php";
    }

    function cancelVirtualEEPROMSelect() {
        reloadPage();
    }

    function RemoveVirtualEEPROM() {
        DeleteFile("config", null, "cape-eeprom.bin", true);
        DeleteFile("config", null, "co-pixelStrings.json", true);
        DeleteFile("config", null, "co-bbbStrings.json", true);
        DeleteFile("tmp", null, "cape-info.json", true);
        SetRebootFlag();
        reloadPage();
    }

    function InstallFirmwareDone() {
        var txt = $('#InstallVirtualEEPROMText').val();
        var mismatch = ParseCapeFirmwareMismatch(txt);
        if (mismatch) {
            var msg = "Are you sure you want to install the virtual firmware for cape:\n" + mismatch.cape + "\n\nWith the virtual firmware for:\n" + mismatch.firmware + "\n";
            if (confirm(msg)) {
                var filename = $('#virtualEEPROM').val();
                $('#upgradeText').html('');
                StreamURL('upgradeCapeFirmware.php?force=true&resetDefaults=true&filename=' + encodeURIComponent(filename), 'InstallVirtualEEPROMText', 'ProgressDialogDone', 'ProgressDialogDone', 'POST', null, false, false);
                // The forced re-flash is now streaming; let its own callback enable
                // Close so the dialog can't be closed mid-flash.
                return;
            } else {
                reloadPage();
            }
        }
        EnableModalDialogCloseButton("InstallVirtualEEPROM");
    }

    function InstallFirmware() {
        var filename = $('#virtualEEPROM').val();

        if (filename == '') {
            alert('You must select a Virtual EEPROM from the list.');
            return;
        }

        DisplayProgressDialog("InstallVirtualEEPROM", "Install Cape Firmware");
        StreamURL('upgradeCapeFirmware.php?resetDefaults=true&filename=' + encodeURIComponent(filename), 'InstallVirtualEEPROMText', 'InstallFirmwareDone', 'InstallFirmwareDone', 'POST', null, false, false);
    }

    // Fallback driver for a cape that declares none of its own.
    //
    // BBB48String is a BeagleBone driver and libfpp-co-BBB48String.so is not
    // built for the Pi, so falling back to it there wrote a config naming a
    // driver that cannot load: ChannelOutputSetup has no remap for it, and an
    // enabled output would fail with "Plugin NOT found for type: BBB48String".
    // A Pi drives pixel strings with DPIPixels.
    var DEFAULT_STRING_DRIVER = <?= json_encode($settings['Platform'] == 'Raspberry Pi' ? 'DPIPixels' : 'BBB48String') ?>;

    function MapPixelStringType(type) {
        var subType = GetPixelStringCapeFileNameForSubType(type);
        if (KNOWN_CAPES[subType] && KNOWN_CAPES[subType].driver) {
            return KNOWN_CAPES[subType].driver;
        }
        return DEFAULT_STRING_DRIVER;
    }
    function MapPixelStringSubType(type) {
        return type;
    }
    function MapPixelStringSubTypeVersion(version) {
        return $('#PixelStringSubTypeVersion').val();
    }
    function GetPixelStringTiming() {
        return $('#PixelStringPixelTiming').val();
    }

    // ---- Port testing -------------------------------------------------
    // The Testing dropdown lights the ports ticked in the Test column (the
    // last one); the others keep their normal data (fppd's Output Specific
    // test takes a "ports" list).  Choosing a pattern with nothing ticked
    // ticks every port, so the boxes always show what is lit.  Ticking or
    // unticking while a test runs updates it in place.

    // Ticked ports that are on screen (an expansion that is turned off hides
    // its rows, and its ticks do not count), 0-based, ascending.
    function GetPixelTestPorts() {
        var ports = [];
        $('#PixelString .pixelTestPort:checked').each(function () {
            if ($(this).closest('tr').css('display') != 'none') {
                ports.push(parseInt($(this).attr('data-port')));
            }
        });
        return ports.sort(function (a, b) { return a - b; });
    }

    function UpdatePixelTestPortAll() {
        var boxes = $('#PixelString .pixelTestPort').filter(function () {
            return $(this).closest('tr').css('display') != 'none';
        });
        var ticked = boxes.filter(':checked').length;
        var all = $('#PixelTestPortAll');
        all.prop('checked', boxes.length > 0 && ticked == boxes.length);
        all.prop('indeterminate', ticked > 0 && ticked < boxes.length);
        $('#PixelTestPortsNote').text(ticked ? ('Ports ticked: ' + ticked) : '');
    }

    var pixelTestPortsTimer = null;
    // Until this time (ms) a status push may still describe the test as it
    // was before our last send, so it must not overwrite the ticks.
    var pixelTestPortsQuietUntil = 0;
    function PixelTestPortsChanged() {
        UpdatePixelTestPortAll();
        // re-issue a running test with the new ports; a short delay so a run
        // of quick taps sends once
        if ($('#PixelTestPatternType').val() != '0') {
            clearTimeout(pixelTestPortsTimer);
            pixelTestPortsTimer = setTimeout(function () {
                pixelTestPortsTimer = null;
                SetPixelTestPattern(true);
            }, 300);
        }
    }

    function PixelTestPortAllChanged() {
        var on = $('#PixelTestPortAll').is(':checked');
        $('#PixelString .pixelTestPort').each(function () {
            if ($(this).closest('tr').css('display') != 'none') {
                $(this).prop('checked', on);
            }
        });
        PixelTestPortsChanged();
    }

    // Follow the ports of a test that is running (started on another tab or
    // device, or before the table was rebuilt).  Only a change of the test is
    // applied, so it never undoes ticks made while nothing is running.
    var pixelTestPortsApplied = null;
    function ApplyPixelTestPortsFromStatus(force) {
        if (typeof lastStatusJSON === 'undefined' || !lastStatusJSON) return;
        // fppd pushes status every second.  While a tick is waiting to be
        // sent, or a send may not be reflected yet, a push can describe the
        // test as it was and would undo the tick.  Skip it without recording
        // it, so the first push after things settle is applied.
        if (!force && (pixelTestPortsTimer !== null || Date.now() < pixelTestPortsQuietUntil)) return;
        var tm = lastStatusJSON.testMode;
        var key = tm ? JSON.stringify(tm) : '';
        if (key === pixelTestPortsApplied && !force) return;
        pixelTestPortsApplied = key;
        if (!tm || !tm.enabled || tm.mode != 'Outputs' ||
            ['BBB Pixel Strings', 'DPI Pixels'].indexOf(String(tm.outputs)) === -1) {
            return;
        }
        // a test with no "ports" list lights every port
        var ports = Array.isArray(tm.ports) ? tm.ports.map(Number) : null;
        $('#PixelString .pixelTestPort').each(function () {
            $(this).prop('checked', ports === null || ports.indexOf(parseInt($(this).attr('data-port'))) !== -1);
        });
        UpdatePixelTestPortAll();
    }

    // fromTicks: re-issued because the ticks changed.  Unticking the last
    // port then lights nothing, as the boxes show.  Choosing a pattern with
    // nothing ticked ticks every port first: it tests every port, as it
    // always has, and the boxes now say so.
    function SetPixelTestPattern(fromTicks) {
        clearTimeout(pixelTestPortsTimer);
        pixelTestPortsTimer = null;
        // two status pushes' worth: one may already be on its way
        pixelTestPortsQuietUntil = Date.now() + 2000;
        var val = $("#PixelTestPatternType").val();
        if (val != "0") {
            <? if ($settings['BeaglePlatform']) { ?>
                var outputType = "BBB Pixel Strings";
            <? } else { ?>
                var outputType = "DPI Pixels";
            <? } ?>

            var args = ["2000", "Output Specific", outputType, val];
            var ports = GetPixelTestPorts();
            if (!ports.length && fromTicks !== true) {
                $('#PixelString .pixelTestPort').each(function () {
                    if ($(this).closest('tr').css('display') != 'none') {
                        $(this).prop('checked', true);
                    }
                });
                UpdatePixelTestPortAll();
                // sent without a list: every port, as before ticks existed
                // (and the status reports no list, which ticks them all)
            }
            if (ports.length || fromTicks === true) {
                args.push(JSON.stringify({ ports: ports }));
            }
            var data = JSON.stringify({ command: "Test Start", multisyncCommand: false, multisyncHosts: "", args: args });
            $.post("api/command", data
            ).done(function (data) {
            }).fail(function () {
            });
        } else {
            var data = '{"command":"Test Stop","multisyncCommand":false,"multisyncHosts":"","args":[]}';
            $.post("api/command", data
            ).done(function (data) {
            }).fail(function () {
            });
        }
    }

    var maxVirtualStringsPerOutput = 100;
    var selectedPixelStringRowId = "NothingSelected";

    // 'Clone String' only does anything with a string row selected, so the button
    // stays hidden until one is.  Route every change of the selection through here
    // so the button can never be left showing with nothing selected.
    function setSelectedPixelStringRow(id) {
        if (!id || !$('#' + id).length) {
            id = "NothingSelected";
        }
        selectedPixelStringRowId = id;
        $('#cloneStringButton').toggle(id != "NothingSelected");
    }

    function clearSelectedPixelStringRow() {
        $('#PixelString tr').removeClass('selectedEntry');
        setSelectedPixelStringRow("NothingSelected");
    }

    // Re-check the selection after rows have been removed or hidden underneath it.
    function revalidateSelectedPixelStringRow() {
        var row = $('#' + selectedPixelStringRowId);
        if (!row.length || row.css('display') == 'none') {
            clearSelectedPixelStringRow();
        }
    }

    // Rows belonging to an expansion that is turned off are hidden rather than
    // removed, so anything walking the table for clonable strings has to skip them.
    // (Checking the row's own display keeps this working while the table itself is
    // in a hidden tab.)
    function isClonableStringRow(tRow) {
        return (tRow.find('.vsPixelCount').length != 0) && (tRow.css('display') != 'none');
    }

    // Hide the Protocol column unless some port on this cape offers more than
    // one protocol.  A ws281x-only cape (all the BBB48String ones, DPI) would
    // otherwise get a column containing nothing but the word WS2811.  Driven
    // off the rows' own protocols attribute so a cape that declares its own
    // list is picked up without naming drivers here.
    // The controller's bit timing group.  Falls back to ws281x, which is what
    // every existing config is, so a config saved before this control existed
    // keeps working untouched.
    // Fill the timing group selector and show whichever timing control suits
    // the driver: BBShiftString takes its bit cell at runtime and so gets the
    // real groups; everything else keeps the compiled Normal/Slow pair.
    function SetupPixelStringTimingControl() {
        var sel = $('#PixelStringTimingGroup');
        if (sel.length && !sel.children().length) {
            sel.html(PIXEL_TIMING_GROUPS.map(function (g) {
                return "<option value='" + g.id + "'>" + g.label + "</option>";
            }).join(''));
        }
        var runtime = MapPixelStringType($('#PixelStringSubType').val()) == 'BBShiftString';
        sel.toggleClass('d-none', !runtime);
        $('#PixelStringPixelTiming').toggleClass('d-none', runtime);
    }

    function GetPixelStringTimingGroup() {
        var v = $('#PixelStringTimingGroup').val();
        return v ? v : 'ws281x';
    }

    // Changing the timing re-offers every port's protocol list.  A port set to
    // a protocol the new group does not contain is moved to that group's first
    // entry, because leaving it is exactly the unworkable mix this control
    // exists to prevent.
    function PixelStringTimingGroupChanged() {
        var allowed = pixelTimingGroupProtocols(GetPixelStringTimingGroup()).split(',');
        $('#PixelString tbody tr').each(function () {
            var row = $(this);
            row.attr('protocols', allowed.join(','));
            var sel = row.find('.vsProtocol');
            if (!sel.length) {
                return;
            }
            var cur = sel.val();
            var keep = allowed.indexOf(cur) >= 0 ? cur : allowed[0];
            if (sel.is('select')) {
                sel.html(allowed.map(function (x) {
                    return "<option value='" + x + "'" + (x == keep ? " selected" : "") + ">" + x.toUpperCase() + "</option>";
                }).join(''));
                sel.toggleClass('d-none', allowed.length <= 1);
            }
            sel.val(keep);
        });
        UpdateProtocolColumnVisibility();
        CalculatePixelStringMaxFPS();
    }

    function UpdateProtocolColumnVisibility() {
        var choice = false;
        $('#PixelString tbody tr').each(function () {
            if (($(this).attr('protocols') || '').split(',').length > 1) {
                choice = true;
                return false;
            }
        });
        $('body').toggleClass('noPixelProtocolColumn', !choice);
    }

    function pixelOutputProtocolSelect(protocols, protocol) {
        var result = "";
        var pixelProtocols = protocols.split(',');

        if (pixelProtocols.length == 0)
            pixelProtocols.push(protocol);

        result += "<select class='vsProtocol";
        if (pixelProtocols.length <= 1) {
            result += " d-none";
        }
        result += "'>\n";

        for (i = 0; i < pixelProtocols.length; i++) {
            result += "<option value='" + pixelProtocols[i] + "'";
            if (protocol == pixelProtocols[i])
                result += " selected";
            result += ">" + pixelProtocols[i].toUpperCase() + "</option>";
        }

        result += "</select>";
        if (pixelProtocols.length == 1) {
            result += pixelProtocols[0];
        }
        return result;
    }

    function pixelOutputTableInputDirection(reverse) {
        var result = "";

        result += "<td>";
        result += "<select class='form-select vsReverse'>";
        result += "<option value='0'>Forward</option>";
        result += "<option value='1'";
        if (reverse)
            result += " selected";
        result += ">Reverse</option>";
        result += "</select>";
        result += "</td>";

        return result;
    }

    function pixelOutputTableInputOrderOption(colorOrder, selectedColorOrder) {
        var result = "<option value='";
        result += colorOrder;
        result += "'";
        if (colorOrder == selectedColorOrder)
            result += " selected";
        result += ">" + colorOrder + "</option>";
        return result;
    }

    function pixelOutputTableInputOrder(colorOrder) {
        var result = "";
        <? if ($settings['BeaglePlatform']) { ?>
            var isChannelBased = true;
        <? } else { ?>
            var outtype = $('#PixelStringSubType').val();
            var driver = MapPixelStringType(outtype);
            var isChannelBased = (driver == 'DPIPixels');
        <? } ?>

        result += "<td>";
        result += "<select class='form-select vsColorOrder' onChange='updateItemEndChannel(this);'>";
        result += pixelOutputTableInputOrderOption('RGB', colorOrder);
        result += pixelOutputTableInputOrderOption('RBG', colorOrder);
        result += pixelOutputTableInputOrderOption('GBR', colorOrder);
        result += pixelOutputTableInputOrderOption('GRB', colorOrder);
        result += pixelOutputTableInputOrderOption('BGR', colorOrder);
        result += pixelOutputTableInputOrderOption('BRG', colorOrder);

        if (isChannelBased) {
            result += pixelOutputTableInputOrderOption('RGBW', colorOrder);
            result += pixelOutputTableInputOrderOption('RBGW', colorOrder);
            result += pixelOutputTableInputOrderOption('GBRW', colorOrder);
            result += pixelOutputTableInputOrderOption('GRBW', colorOrder);
            result += pixelOutputTableInputOrderOption('BGRW', colorOrder);
            result += pixelOutputTableInputOrderOption('BRGW', colorOrder);

            result += pixelOutputTableInputOrderOption('WRGB', colorOrder);
            result += pixelOutputTableInputOrderOption('WRBG', colorOrder);
            result += pixelOutputTableInputOrderOption('WGBR', colorOrder);
            result += pixelOutputTableInputOrderOption('WGRB', colorOrder);
            result += pixelOutputTableInputOrderOption('WBGR', colorOrder);
            result += pixelOutputTableInputOrderOption('WBRG', colorOrder);
            result += pixelOutputTableInputOrderOption('W', colorOrder);
        }
        result += "</select>";
        result += "</td>";

        return result;
    }

    function pixelOutputTableInputBrightness(brightness) {
        var result = "";

        result += "<td>";
        result += "<select class='form-select vsBrightness'>";

        var i = 100;
        for (i = 100; i >= 5; i -= 5) {
            result += "<option value='" + i + "'";
            if (brightness == i)
                result += " selected";
            result += ">" + i + "%</option>";
        }

        result += "</select>";
        result += "</td>";

        return result;
    }

    function removeVirtualString(item) {
        var tr = $(item).parent().parent();

        var id = tr.attr('id');

        // FIXME, do we need to do anything else other than this?
        tr.remove();

        revalidateSelectedPixelStringRow();
    }

    function addVirtualString(item) {
        var row = $(item).parent().parent();
        var type = row.attr('type');
        var oid = parseInt(row.attr('oid'));
        var pid = parseInt(row.attr('pid'));
        var hwLabel = parseInt(row.attr('hwlabel'));
        var protocols = row.attr('protocols');
        var protocol = row.find('.vsProtocol').val();
        var tbody = row.parent();
        var desc = row.find('.vsDescription').val();
        var str = "";

        // Find the highest string ID on this output
        var highest = 0;
        var i = maxVirtualStringsPerOutput;
        var highestId = "";
        for (i = maxVirtualStringsPerOutput; i >= 0; i--) {
            highestId = type + "_Output_" + oid + "_" + pid + "_" + i;
            if ($('#' + highestId).length) {
                highest = i;
                break;
            }
        }

        var sid = highest + 1;

        str += pixelOutputTableRow(type, protocols, protocol, oid, pid, sid, desc + sid, 1, 0, 1, 0, 'RGB', 0, 0, 0, 100, '1.0', '', hwLabel);

        $('#' + highestId).after(str);

        setupBankLimits();
    }

    //try to standardize rowid:
    //TODO: use this throughout, to make rowid format change easier
    function rowid(type, outid, portid, strid) {
        return type + "_Output_" + outid + "_" + portid + "_" + strid;
    }

    function preventNonNumericalInput(e) {
        e = e || window.event;
        var charCode = (typeof e.which == "undefined") ? e.keyCode : e.which;
        var charStr = String.fromCharCode(charCode);

        if (!charStr.match(/^[0-9]+$/))
            e.preventDefault();
    }

    function pixelOutputTableRow(type, protocols, protocol, oid, port, sid, description, startChannel, pixelCount, groupCount, reverse, colorOrder, startNulls, endNulls, zigZag, brightness, gamma, portPfx = "", hwLabel = "") {
        var result = "";
        var id = type + "_Output_" + oid + "_" + port + "_" + sid;

        if (hwLabel == "")
            hwLabel = "" + (port + 1);

        result += "<tr id='" + id + "' type='" + type + "' oid='" + oid + "' pid='" + port + "' sid='" + sid + "' protocols='" + protocols + "' hwlabel='" + hwLabel + "'>";

        if (groupCount == 0) {
            groupCount = 1;
        }
        if (sid) {
            result += "<td>&nbsp;<span data-bs-html='true' class='vsPortLabel d-none'>" + hwLabel + "" + portPfx + ")</span></td>";
            result += "<td class='pixelProtocolCell'><input type='hidden' class='vsProtocol' value='" + protocol + "'></td>";
            result += "<td class='pixelVStringCell'><button ";
            result += "class='circularButton circularButton-sm circularVirtualStringButton circularDeleteButton' onClick='removeVirtualString(this);'></button></td>";
        }
        else {
            result += "<td class='vsPortLabel text-center' data-bs-html='true' title=''>" + hwLabel + "" + portPfx + ")</td>";
            result += "<td class='pixelProtocolCell'>" + pixelOutputProtocolSelect(protocols, protocol) + "</td>";
            result += "<td class='pixelVStringCell'><button ";
            result += "class='circularButton circularButton-sm circularButton-visible circularVirtualStringButton circularAddButton' onClick='addVirtualString(this);'></button></td>";
        }

        result += "<td><input type='text' class='vsDescription' size='25' maxlength='60' value='" + EscapeHtmlAttr(description) + "'></td>";
        result += "<td><input type='number' class='vsStartChannel' data-bs-html='true' size='8' value='" + startChannel + "' min='1' max='<? echo FPPD_MAX_CHANNELS; ?>' onkeypress='preventNonNumericalInput(event)' onChange='updateItemEndChannel(this); sanityCheckOutputs();' onkeypress='this.onchange();' onpaste='this.onchange();' oninput='this.onchange();'></td>";
        result += "<td><input type='number' class='vsPixelCount' size='4' min='0' max='1600' onkeypress='preventNonNumericalInput(event)' value='" + pixelCount + "' onChange='updateItemEndChannel(this); sanityCheckOutputs();' onkeypress='this.onchange();' onpaste='this.onchange();' oninput='this.onchange();'></td>";
        result += "<td><input type='number' class='vsGroupCount' size='3' value='" + groupCount + "' min='1' max='1000' onkeypress='preventNonNumericalInput(event)' onChange='updateItemEndChannel(this); sanityCheckOutputs();'></td>";
        if (groupCount == 0) {
            groupCount = 1;
        }
        // The same whole-node count updateRowEndChannel() gives once the row is edited.
        result += "<td align='center' class='vsEndChannel'>" + (pixelCount == 0 ? 0 : startChannel + (colorOrder || "RGB").length * Math.ceil(pixelCount / groupCount) - 1) + "</td>";
        result += pixelOutputTableInputDirection(reverse);
        result += pixelOutputTableInputOrder(colorOrder);
        result += "<td><input type='number' class='vsStartNulls' size='2' value='" + startNulls + "' min='0' max='100' onkeypress='preventNonNumericalInput(event)'></td>";
        result += "<td><input type='number' class='vsEndNulls' size='2' value='" + endNulls + "' min='0' max='100' onkeypress='preventNonNumericalInput(event)'></td>";
        result += "<td><input type='number' class='vsZigZag' size='3' value='" + zigZag + "' min='0' max='1600' onkeypress='preventNonNumericalInput(event)'></td>";
        result += pixelOutputTableInputBrightness(brightness);
        result += "<td><input type='number' class='vsGamma' size='3' value='" + gamma + "' min='0.1' max='5.0' step='0.01'></td>";
        // One test tick box per physical port, in the last column (beside the
        // Testing dropdown above the table): on its first string row, and not
        // again on a smart receiver's B-F rows (they share the port).
        result += "<td class='pixelTestPortCell text-center'>";
        if (!sid && !oid) {
            result += "<input type='checkbox' class='form-check-input pixelTestPort' data-port='" + port + "' aria-label='Test port " + hwLabel + "' title='Test this port' onchange='PixelTestPortsChanged();'>";
        }
        result += "</td>";
        result += "</tr>\n";

        return result;
    }

    function setPixelStringsStartChannelOnNextRow() {
        if ($('#' + selectedPixelStringRowId).length) {
            var row = $('#' + selectedPixelStringRowId);
            var nextRow = row.closest('tr').next('tr');
            var startChannel = parseInt(row.find('.vsStartChannel').val()) || 1;
            var pixelCount = parseInt(row.find('.vsPixelCount').val()) || 0;
            var groupCount = parseInt(row.find('.vsGroupCount').val()) || 0;
            if (groupCount == 0) {
                groupCount = 1;
            }
            var pixelType = row.find('.vsColorOrder').val();
            var chanPerNode = (pixelType || "RGB").length;
            var nextStart = startChannel + (chanPerNode * pixelCount) / groupCount;

            $('#PixelString tr').removeClass('selectedEntry');

            while ((nextRow.find('.vsStartChannel').length == 0) && (nextRow.next('tr').length)) {
                nextRow = nextRow.next('tr');
            }
            if (!nextRow.is(":visible")) {
                nextRow = nextRow.next('tr');
            }

            nextRow.find('.vsStartChannel').val(nextStart);
            nextRow.addClass('selectedEntry');
            updateRowEndChannel(nextRow);

            setSelectedPixelStringRow(nextRow.attr('id'));

            sanityCheckOutputs();
        }
    }

    function updateRowEndChannel(row) {
        var startChannel = parseInt(row.find('.vsStartChannel').val()) || 1;
        var pixelCount = parseInt(row.find('.vsPixelCount').val()) || 0;
        var groupCount = parseInt(row.find('.vsGroupCount').val()) || 0;
        var pixelType = row.find('.vsColorOrder').val() || "RGB";
        var chanPerNode = (pixelType || "RGB").length;

        if (groupCount == 0) {
            groupCount = 1;
        }

        var stringChannels = chanPerNode * Math.ceil(pixelCount / groupCount);

        var newEnd = startChannel + stringChannels - 1;
        if (pixelCount == 0) {
            newEnd = 0;
        }

        row.find('.vsEndChannel').html(newEnd);
        //    selected_string_details(row);
    }

    function updateItemEndChannel(item) {
        var row = $(item).parent().parent();

        updateRowEndChannel(row);
    }

    //max pixel current:
    //use current instead of power so 5V vs 12V doesn't matter
    const pxAmps = {
        ws2811: 60e-3, //max current drawn by full-on px
        null_ws2811: 2e-3, //current drawn by off or null px; TODO: verify this
        //TODO: add more types as needed (APA102, LPD6803/8806, WS2801, etc)
    };

    //show details about currently selected pixel port:
    function selected_string_details(row) { //outputs, rowid) {
        let details = "";
        const pins = (GetPixelStringPins() || [])
            .map(hdr_pin => ({ hdr_pin, gpio_info: (selected_string_details.gpio || []).find(pin_info => pin_info.pin == hdr_pin) }));
        const outtype = $('#PixelStringSubType').val();
        const driver = MapPixelStringType(outtype);
        const is_dpi = driver == 'DPIPixels';
        const portid = row.attr("id").replace(/_\d+$/, "");
        row = $('#' + portid + "_0"); //start with first string on this port
        const portinx = +(portid.match(/(?:_)(\d+)$/) || [])[1]; //some rows don't have port label so get it from row id
        const protocol = row.find(".vsProtocol").val();
        const pxA = [pxAmps["null_" + protocol] || 0, pxAmps[protocol] || 0];
        const hdr_name = (pins[portinx] || {}).hdr_pin;
        // Only annotate with the GPIO number where that number is stable and known --
        // Pi P1 header pins.  Elsewhere gpio is absent from the pin info entirely, and
        // string-concatenating it produced a literal "GPIOundefined".
        const gpio_info = ((pins[portinx] || {}).gpio_info || {}).gpio;
        const gpio_label = (fppPinHasGpioNumbers(hdr_name) && gpio_info !== undefined && gpio_info !== null)
            ? "GPIO" + gpio_info + " on " : "";
        if (is_dpi) {
            //use on-screen values (might not be saved yet):
            let [numpx, maxA] = [0, 0];
            for (; ;) //add all strings on this port
            {
                const sPixelCount = parseInt(row.find('.vsPixelCount').val()) || 0;
                const sNullNodes = parseInt(row.find('.vsStartNulls').val()) || 0;
                const sEndNulls = parseInt(row.find('.vsEndNulls').val()) || 0;
                const sBrightness = parseInt(row.find('.vsBrightness').val()) || 100;
                numpx += sPixelCount + sNullNodes + sEndNulls;
                maxA += sPixelCount * sBrightness / 100 * pxA[1];
                maxA += (sPixelCount + sNullNodes + sEndNulls) * pxA[0]; //off + null px take power too
                row = row.closest('tr').next('tr');
                if ((row.attr("id") || "").replace(/_\d+$/, "") != portid) break;
            }
            const frtime = numpx ? numpx * 30e-6 + 1e-3 : 0; //allow 1 msec for refresh/latency, assume hsync/vsync don't add much overhead
            const port_fps = numpx ? 1 / frtime : 0;
            const cfg_fps = !numpx ? "" : //no output
                (port_fps < 20) ? "OVERRUN" : //will cause frame overrun
                    (port_fps < 40) ? "as 20" : "as 40"; //TODO: add other fps if supported
            details += `<b>Port ${portinx + 1} (${gpio_label}${hdr_name || "UNKNOWN PIN!"}):</b> ${plural(numpx)} pixel${plural()}, ${(frtime * 1e3).toFixed(3).replace(".000", "")} msec refresh${cfg_fps ? ` (config ${cfg_fps} fps)` : ""}, ${maxA.toFixed(1).replace(".0", "")} A max`;
        } else if (driver == 'BBShiftString') {
            details += `<b>Port ${portinx + 1}</b>`;
        } else {
            details += `<b>Port ${portinx + 1}`;
            if (hdr_name) {
                details += ` (${gpio_label}${hdr_name || "UNKNOWN PIN!"})`;
            }
            details += '</b>';
        }
        //    $("#pixel-string-details").html(details);
        return details;
    }

    //keep the Grammar Police happy :)
    function plural(n, multi, single) {
        if (n == null) return plural.suffix; //undef or null
        plural.suffix = (n != 1) ? multi || "s" : single || "";
        return n;
    }

    function setRowData(row, protocol, description, startChannel, pixelCount, groupCount, reverse, colorOrder, startNulls, endNulls, zigZag, brightness, gamma) {
        row.find('.vsProtocol').val(protocol);
        row.find('.vsDescription').val(description);
        row.find('.vsStartChannel').val(startChannel);
        row.find('.vsPixelCount').val(pixelCount);
        if (groupCount == 0) {
            groupCount = 1;
        }
        row.find('.vsGroupCount').val(groupCount);
        row.find('.vsReverse').val(reverse);
        row.find('.vsColorOrder').val(colorOrder);
        row.find('.vsStartNulls').val(startNulls);
        row.find('.vsEndNulls').val(endNulls);
        row.find('.vsZigZag').val(zigZag);
        row.find('.vsBrightness').val(brightness);
        row.find('.vsGamma').val(gamma);
        updateRowEndChannel(row);
    }

    function cloneSelectedString() {
        var row = $('#' + selectedPixelStringRowId);
        if (!row.length) {
            alert('Select the string to clone from first.');
            return;
        }
        // The selected row's place among the rows it is counted with, not its
        // rowIndex: that counts the header rows too, and how many of those
        // the table holds depends on its floating header.
        var bodyRows = row.parent().find('tr');
        var rowCount = bodyRows.length;
        var curRow = bodyRows.index(row.closest("tr"));
        var rowsAbove = 0;
        var rowsBelow = 0;

        // Calculate how many rows actually have string data on them
        for (var r = 0; r < rowCount; r++) {
            var tRow = bodyRows.eq(r);
            if (isClonableStringRow(tRow)) {
                if (r < curRow)
                    rowsAbove--;
                else if (r > curRow)
                    rowsBelow++;
            }
        }

        var clones = prompt('How many strings to clone from selected string?', rowsBelow);

        if (clones == null || clones == "" || clones == 0)
            return;

        clones = parseInt(clones);

        if ((clones > 0) && (clones > rowsBelow)) {
            alert('Max rows to clone going down is ' + rowsBelow);
            return;
        }
        if ((clones < 0) && (clones < rowsAbove)) {
            alert('Max rows to clone going up is ' + (0 - rowsAbove));
            return;
        }

        var mult = (clones < 0) ? -1 : 1;

        var sDescription = row.find('.vsDescription').val() || "";
        var sStartChannel = parseInt(row.find('.vsStartChannel').val()) || 1;
        var sPixelCount = parseInt(row.find('.vsPixelCount').val()) || 0;
        // Channels each clone consumes, the same way the End Channel column and
        // setPixelStringsStartChannelOnNextRow() work it out - it is not always 3
        // per pixel (RGBW is 4) and grouping packs several pixels into one set.
        var sGroupCount = parseInt(row.find('.vsGroupCount').val()) || 1;
        if (sGroupCount == 0) {
            sGroupCount = 1;
        }
        var sChannelsPerString = ((row.find('.vsColorOrder').val() || "RGB").length * sPixelCount) / sGroupCount;
        var startValue = parseInt((sDescription.match(/(\d+)$/) || ['1'])[0] || '0') + 1;
        var highValue = (mult * clones) + startValue - 1;

        var pad = '0';
        if (highValue < 9)
            pad = '0';
        else if (highValue < 99)
            pad = '00';
        else if (highValue < 999)
            pad = '000';
        else
            pad = '0000';

        sDescription = sDescription.replace(/(\d+)$/, '');
        row.find('.vsDescription').val(sDescription + (pad + (startValue - 1)).slice(-pad.length));

        var actRow = curRow + mult;
        for (var i = 0; i < Math.abs(clones) && (actRow >= 0) && (actRow < rowCount);) {
            var tRow = row.parent().find('tr').eq(actRow);
            if (isClonableStringRow(tRow)) {
                var max = tRow.find('.vsPixelCount').attr('max');
                var label = tRow.find('.vsPortLabel').html().replace(')', '');
                if (max < sPixelCount) {
                    alert('ERROR, port ' + label + ' only supports ' + max + ' pixels.');
                    return;
                }

                setRowData(tRow,
                    row.find('.vsProtocol').val(),
                    sDescription + (pad + (i + startValue)).slice(-pad.length),
                    sStartChannel + (sChannelsPerString * (i + 1)),
                    sPixelCount,
                    row.find('.vsGroupCount').val(),
                    row.find('.vsReverse').val(),
                    row.find('.vsColorOrder').val(),
                    row.find('.vsStartNulls').val(),
                    row.find('.vsEndNulls').val(),
                    row.find('.vsZigZag').val(),
                    row.find('.vsBrightness').val(),
                    row.find('.vsGamma').val());
                i++;
            }

            actRow += mult;
        }

        sanityCheckOutputs();
    }

    function getPixelStringOutputJSON() {
        var postData = {};
        postData.channelOutputs = [];

        $('#PixelString').each(function () {
            $this = $(this);

            var tableId = $this.attr('id');
            var enableId = tableId + '_enable';
            var output = {};

            output.type = MapPixelStringType($this.attr('type'));
            output.subType = MapPixelStringSubType($this.attr('type'));
            output.pinoutVersion = MapPixelStringSubTypeVersion($this.attr('type'));
            output.enabled = ($('#' + enableId).is(':checked')) ? 1 : 0;
            output.startChannel = 1;
            output.channelCount = -1;
            output.outputCount = parseInt($this.attr('ports'));
            output.pixelTiming = parseInt(GetPixelStringTiming());

            var outputs = [];
            for (var i = 0; i < output.outputCount; i++) {
                var port = {};
                port.portNumber = i;

                var mainrow = $('#' + output.type + "_Output_0_" + i + "_0");
                port.protocol = mainrow.find('.vsProtocol').val();
                var dtId = (i & 0xFC);
                var dt = $('#DifferentialType' + dtId);
                var mxId = 1;
                if (dt === undefined) {
                    mxId = 1;
                } else {
                    mxId = dt.val();
                    if (mxId === undefined) {
                        mxId = 1;
                    } else {
                        mxId = parseInt(mxId);
                        mxCnt = parseInt($('#DifferentialCount' + dtId).val());
                        if (mxId == 1) {
                            mxId += mxCnt - 1;
                        } else if (mxId == 2) {
                            mxId += mxCnt + 1;
                        } else if (mxId == 3) {
                            mxId = mxCnt + 9;
                        } else if (mxId == 4) {
                            // Falcon v4 (send-only)
                            mxId = mxCnt + 15;
                        }
                        port.differentialType = mxId;
                        if (mxId < 1) mxId = 1;
                    }
                }
                var et = $('#ExpansionType' + i);
                if (et !== undefined) {
                    var exptype = et.val();
                    if (exptype === undefined) {
                        exptype = 1;
                    } else {
                        exptype = parseInt(exptype);
                        port.expansionType = exptype;
                    }
                }

                for (var oid = 0; oid < mxId; oid++) {
                    var virtualStrings = [];
                    for (var j = 0; j < maxVirtualStringsPerOutput; j++) {
                        var id = output.type + "_Output_" + oid + "_" + i + "_" + j;

                        if ($('#' + id).length) {
                            var vs = {};

                            var row = $('#' + id);

                            if (!row.is(":visible")) {
                                vs.pixelCount = 0;
                                vs.description = "";
                                vs.startChannel = 0;
                                vs.groupCount = 0;
                                vs.reverse = 0;
                                vs.colorOrder = "RGB";
                                vs.nullNodes = 0;
                                vs.endNulls = 0;
                                vs.zigZag = 0;
                                vs.brightness = 100;
                                vs.gamma = "1.0";
                            } else {
                                vs.description = row.find('.vsDescription').val();
                                vs.startChannel = (parseInt(row.find('.vsStartChannel').val()) || 0) - 1;
                                vs.pixelCount = parseInt(row.find('.vsPixelCount').val()) || 0;
                                vs.groupCount = parseInt(row.find('.vsGroupCount').val()) || 0;
                                vs.reverse = parseInt(row.find('.vsReverse').val());
                                vs.colorOrder = row.find('.vsColorOrder').val();
                                vs.nullNodes = parseInt(row.find('.vsStartNulls').val()) || 0;
                                vs.endNulls = parseInt(row.find('.vsEndNulls').val()) || 0;
                                vs.zigZag = parseInt(row.find('.vsZigZag').val()) || 0;
                                vs.brightness = parseInt(row.find('.vsBrightness').val());
                                vs.gamma = row.find('.vsGamma').val();
                            }

                            virtualStrings.push(vs);
                        }
                    }
                    if (oid == 0) {
                        port.virtualStrings = virtualStrings;
                    } else if (oid == 1) {
                        port.virtualStringsB = virtualStrings;
                    } else if (oid == 2) {
                        port.virtualStringsC = virtualStrings;
                    } else if (oid == 3) {
                        port.virtualStringsD = virtualStrings;
                    } else if (oid == 4) {
                        port.virtualStringsE = virtualStrings;
                    } else if (oid == 5) {
                        port.virtualStringsF = virtualStrings;
                    }
                }

                outputs.push(port);
            }

            output.outputs = outputs;
            postData.channelOutputs.push(output);
        });

        return postData;
    }

    // ---- Rough max-frame-rate estimate --------------------------------------
    // A pixel port can drive roughly 800 RGB pixels (2400 channels) at 40fps, so
    // the slowest port (the one clocking the most channels) sets the ceiling.
    // (DPIPixels has an exact ceiling instead - see DPIMaxFPS() below.)
    // The channel accounting mirrors src/channeloutput/PixelString.cpp: null
    // pixels count, grouping does NOT reduce wire time, and smart receivers add
    // a per-chain overhead.  The Falcon remote cost is not in
    // PixelString.cpp; per the receiver table the whole controller's budget
    // drops ~90 pixels/port with v5 (bidirectional) remotes and ~30 with
    // send-only v4 remotes.
    // What a protocol costs on the wire, which is what the estimate actually
    // cares about - the config's channel count is a colour count, not a byte
    // count, and the two stop matching once the part is not 8 bits.
    //
    //   bytesPerChannel - sequence data is always 8 bits per channel, so a
    //     wider part does NOT consume more channels: the driver expands 8 bits
    //     to 16 (or 12) through the brightness/gamma curve on the way out.
    //     Only the shift time grows, which is exactly what this estimate is
    //     measuring, so it belongs here and nowhere else.
    //   preamble - constant leading bytes the protocol requires once per port,
    //     e.g. TM1814's C1/C2 constant current words (PixelString.cpp).
    //
    // Bit depths follow the pixel table in xLights (src-core/models/Pixels.cpp)
    // so both ends agree.  Only the single wire families are listed - the
    // clocked 2 wire parts are not driven by these outputs.  Entries for
    // protocols FPP cannot drive yet are harmless: nothing offers them in the
    // dropdown, and the estimate is right the day a driver lands.
    // Bit timing groups.  T0, T1 and the end of the bit cell are single latch
    // instants shared by every port on the PRU, so a controller can only run
    // one bit cell at a time - which is exactly why this is picked once for the
    // controller and then filters what each port may be set to.  Letting a
    // user select a mix that cannot work is the thing to avoid; the driver
    // warns about one, but it should never get that far.
    //
    // Each group is one exact bit cell, so every protocol in a group really is
    // interchangeable.  The timings mirror PixelString::protocolTiming(), which
    // is authoritative - the driver derives its own timing from the protocols,
    // so these two cannot drift apart without the driver warning.
    var PIXEL_TIMING_GROUPS = [
        { id: 'ws281x',  label: 'WS281x (800kHz)', t0: 320, t1: 750,  period: 1120 },
        { id: 'ucs1903', label: 'UCS1903 (400kHz)', t0: 500, t1: 2000, period: 2500 },
        { id: 'tm1803',  label: 'TM1803 (400kHz)',              t0: 750, t1: 1875, period: 2625 },
        { id: 'gw6205',  label: 'GW6205 (400kHz)',              t0: 750, t1: 1625, period: 2375 },
        { id: 'tm1804',  label: 'TM1804',         t0: 500, t1: 1000, period: 1500 },
        { id: 'sk6822',  label: 'SK6822',              t0: 375, t1: 1375, period: 1750 },
        { id: 'ucs1912', label: 'UCS1912',                      t0: 250, t1: 1250, period: 1625 },
        { id: 'ge8822',  label: 'GE8822',                       t0: 375, t1: 1000, period: 1375 }
    ];

    // Parts that are electrically a WS2811 at 800kHz: same bit cell, same
    // 1.25us period, so FPP drives them all with one timing and the choice is
    // a label rather than a behaviour.  Grouped as xLights groups them.
    //
    // tm1914 is still absent: it is inverted like the rest of the TM18xx family
    // and wants a mode select preamble, so it needs real support rather than a
    // place in a list.
    var PIXEL_PROTOCOLS_WS281X = [
        'ws2811', 'ws2812', 'ws2812b', 'ws2813', 'ws2815', 'ws2818',
        'sk6812', 'sk6813', 'sm16703', 'gs8206', 'gs8208',
        'tm1809', 'tm1812', 'ucs1904', 'ucs2903', 'apa104', 'apa106',
        // the RGBW members of the same family - colour order picks the
        // channel count, so these behave identically too
        'apa109', 'sk6812rgbw', 'sk6818', 'sm16704', 'ucs2904', 'ws2814'
    ].join(',');

    var PIXEL_PROTOCOL_WIRE = {
        'tm1814': { bytesPerChannel: 1, preamble: 8 },
        'tm1814a': { bytesPerChannel: 1, preamble: 8 },
        // 16 bit
        'ucs8903': { bytesPerChannel: 2, preamble: 0 },
        'ucs8904': { bytesPerChannel: 2, preamble: 0 },
        'ucs7604': { bytesPerChannel: 2, preamble: 0 },
        // 12 bit
        'sj1221': { bytesPerChannel: 1.5, preamble: 0 },
        'tls3001': { bytesPerChannel: 1.5, preamble: 0 },
        'tlc5973': { bytesPerChannel: 1.5, preamble: 0 }
    };
    // Which protocols each timing group offers.  The ws281x group also carries
    // the parts that differ in polarity or bit width rather than timing -
    // tm1814 (inverted) and ucs8903/8904 (16 bit) - because those really are
    // per port and can sit alongside plain ws2811 on one controller.
    var PIXEL_TIMING_PROTOCOLS = {
        'ws281x':  null,   // filled in below from PIXEL_PROTOCOLS_WS281X
        'ucs1903': 'ucs1903,ws2811slow',
        'tm1803':  'tm1803',
        'gw6205':  'gw6205',
        'tm1804':  'tm1804',
        'sk6822':  'sk6822,pl9823',
        'ucs1912': 'ucs1912',
        'ge8822':  'ge8822'
    };
    function pixelTimingGroupProtocols(id) {
        if (id == 'ws281x' || !PIXEL_TIMING_PROTOCOLS[id]) {
            return PIXEL_PROTOCOLS_WS281X + ',tm1814,tm1814a,ucs8903,ucs8904';
        }
        return PIXEL_TIMING_PROTOCOLS[id];
    }
    // which group a protocol belongs to, for validating a loaded config
    function pixelTimingGroupFor(protocol) {
        var p = (protocol || 'ws2811').toLowerCase();
        for (var id in PIXEL_TIMING_PROTOCOLS) {
            if (pixelTimingGroupProtocols(id).split(',').indexOf(p) >= 0) {
                return id;
            }
        }
        return 'ws281x';
    }

    function pixelProtocolWire(protocol) {
        var p = (protocol || 'ws2811').toLowerCase();
        // xLights spells the explicit wide modes "ucs8903 16 bit" / "ucs8904 (16)";
        // treat any such suffix as the same part
        p = p.replace(/\s*[\(]?16\s*bit[\)]?\s*$/, '').replace(/\s*\(16\)\s*$/, '').trim();
        return PIXEL_PROTOCOL_WIRE[p] || { bytesPerChannel: 1, preamble: 0 };
    }

    function pixelStringChannelsForStrings(strings, wire) {
        var chans = 0;
        if (!strings) {
            return 0;
        }
        var bpc = (wire || {}).bytesPerChannel || 1;
        for (var i = 0; i < strings.length; i++) {
            var vs = strings[i];
            var px = parseInt(vs.pixelCount) || 0;
            if (px <= 0) {
                continue;
            }
            // channelsPerNode == number of channels in the color order (RGB=3, RGBW=4)
            var cpn = (vs.colorOrder || 'RGB').length;
            var nulls = (parseInt(vs.nullNodes) || 0) + (parseInt(vs.endNulls) || 0);
            chans += (px + nulls) * cpn * bpc;
        }
        return chans;
    }

    // Total output channels for one physical port, matching PixelString::Init.
    // Smart-receiver marker/lead-in nodes are counted at 1 channel/node.
    function pixelStringPortChannels(port) {
        var rt = parseInt(port.differentialType) || 0;
        var receiverCount = 1;
        var type = 'none';
        var isV4 = false;
        if (rt) {
            if (rt <= 3) {
                receiverCount = rt; // v1 smart receivers
                type = 'v1';
            } else if (rt > 15) {
                receiverCount = rt - 15; // Falcon v4 (send-only) smart receivers
                type = 'v5';             // same channel accounting as v5
                isV4 = true;
            } else if (rt > 9) {
                receiverCount = rt - 9; // Falcon v5 smart receivers
                type = 'v5';
            } else {
                receiverCount = rt - 3; // v2 smart receivers
                type = 'v2';
            }
        }
        var labels = ['virtualStrings', 'virtualStringsB', 'virtualStringsC',
            'virtualStringsD', 'virtualStringsE', 'virtualStringsF'];
        var chans = 0;
        var anyChannels = false;
        // The smart-receiver lead-in and marker sizes below are raw wire bytes,
        // so they deliberately do NOT scale with the protocol's bit depth; only
        // the pixel data does.
        var wire = pixelProtocolWire(port.protocol);
        if (type == 'v1') {
            chans += 36; // VirtualString(0,0) lead-in: 0 + 18 + 18
        }
        var r0 = pixelStringChannelsForStrings(port.virtualStrings, wire);
        chans += r0;
        if (r0 > 0) {
            anyChannels = true;
        } else if (type == 'v1' || type == 'v2') {
            chans += 3; // AddNullPixelString(): 1 pixel * 3 channels
        }
        for (var p = 1; p < receiverCount; p++) {
            var before = chans;
            if (type == 'v1') {
                chans += (p == 1) ? 72 : (p == 2) ? 90 : 0; // VirtualString(p, p)
            } else if (type == 'v2') {
                chans += 10; // VirtualString(3, p): SMART_RECEIVER_V2_GAP
            }
            var rp = pixelStringChannelsForStrings(port[labels[p]], wire);
            chans += rp;
            if (rp > 0) {
                anyChannels = true;
            } else if (p != (receiverCount - 1)) {
                chans += 3; // keep an empty middle receiver alive
            } else {
                chans = before; // trailing empty receiver: send one fewer
            }
        }
        if (!anyChannels) {
            chans = 0;
        } else {
            // once per port, ahead of the pixel data (PixelString::Init)
            chans += wire.preamble;
        }
        return { channels: Math.ceil(chans), isV5: type == 'v5' && !isV4, isV4: isV4 };
    }

    // ---- DPIPixels frame-rate ceiling ---------------------------------------
    // DPIPixels is no longer a fixed 20/40fps framebuffer mode; it sizes the
    // framebuffer once to the longest string and then sets the rate per sequence
    // to min(sequenceRate, ceiling) by varying only the vertical blanking, so
    // the ceiling below is exact rather than a rule of thumb and a sequence
    // above it is clamped rather than dropping to the next fixed mode.
    // Mirrors DPIPixelsOutput::Init() (src/non-gpl/DPIPixels/DPIPixels.cpp) and
    // KMSFrameBuffer::GetMaxRefreshRate(): the pipeline is fixed at 1920 wide /
    // 38.4MHz by the vc4-kms-dpi-fpp overlay and each scanline carries 5
    // channels, so a frame is ceil(channels / 5) data lines plus the blank reset
    // tail plus the minimum vertical blanking.
    var DPI_PIXEL_CLOCK = 38400000;
    var DPI_HTOTAL = 1921; // hactive 1920 + hfp 0 + hsync 1 + hbp 0
    var DPI_CHANNELS_PER_ROW = 5;
    var DPI_RESET_ROWS = 8; // DPI_RESET_ROWS in DPIPixels.cpp
    var DPI_MIN_VBLANK_ROWS = 3; // KMS_MIN_VBLANK_LINES in KMSFrameBuffer.cpp
    var DPI_MAX_CHANNELS = 4800; // onOffMask[][4800] - 1600 pixels per string
    // Above this the ceiling is headroom no sequence will reach, so reporting a
    // number just reads as a promise; say it isn't the limit instead.
    var DPI_UNLIMITED_FPS = 120;

    function DPIMaxFPS(channels) {
        var chans = Math.min(channels, DPI_MAX_CHANNELS);
        var rows = Math.ceil(chans / DPI_CHANNELS_PER_ROW) + DPI_RESET_ROWS + DPI_MIN_VBLANK_ROWS;
        return Math.floor(DPI_PIXEL_CLOCK / (DPI_HTOTAL * rows));
    }

    var pixelStringMaxFPSTimer = null;
    function CalculatePixelStringMaxFPS() {
        // coalesce the bursts of change events fired while typing
        clearTimeout(pixelStringMaxFPSTimer);
        pixelStringMaxFPSTimer = setTimeout(CalculatePixelStringMaxFPSNow, 150);
    }
    function CalculatePixelStringMaxFPSNow() {
        var el = $('#pixelStringMaxFPS');
        if (el.length == 0) {
            return;
        }
        var data = getPixelStringOutputJSON();
        var maxPixels = 0;
        var maxChannels = 0;
        var worstPort = -1;
        var anyV5 = false;
        var anyV4 = false;
        var isDPI = false;
        for (var o = 0; o < data.channelOutputs.length; o++) {
            if (data.channelOutputs[o].type == 'DPIPixels') {
                isDPI = true;
            }
            var outs = data.channelOutputs[o].outputs || [];
            for (var i = 0; i < outs.length; i++) {
                var r = pixelStringPortChannels(outs[i]);
                if (r.isV5) {
                    anyV5 = true;
                }
                if (r.isV4) {
                    anyV4 = true;
                }
                // normalise to RGB-pixel-equivalents so the 800px/40fps rule and
                // the 90-pixel v4/v5 drop apply directly regardless of color order
                var px = r.channels / 3;
                if (px > maxPixels) {
                    maxPixels = px;
                    maxChannels = r.channels;
                    worstPort = outs[i].portNumber;
                }
            }
        }
        if (maxPixels <= 0) {
            el.html('');
            el.removeAttr('title');
            return;
        }

        var fps;
        var msg;
        if (isDPI) {
            // The longest string sizes the framebuffer, so it alone sets the
            // ceiling; the receiver overhead is already inside r.channels.
            fps = DPIMaxFPS(maxChannels);
            var where = '(longest port ' + (worstPort + 1) + ', ' + maxChannels + ' ch)';
            if (fps >= DPI_UNLIMITED_FPS) {
                msg = 'String length is not a frame-rate limit ' + where;
            } else {
                msg = 'Runs up to ' + fps + ' fps ' + where;
            }
            el.attr('title', 'DPI output follows the sequence frame rate up to a ceiling of ' + fps +
                ' fps, set by the longest string (' + maxChannels + ' channels on port ' + (worstPort + 1) +
                '). Faster sequences are clamped to it; changing rate needs no reboot.');
        } else {
            // v5 remotes cost ~90 pixels of budget (config packet + query/listen
            // windows); send-only v4 remotes only cost the config packet, ~30
            var budget = maxPixels + (anyV5 ? 90 : (anyV4 ? 30 : 0));
            // 32000 is the ws281x rule of thumb, 800 RGB pixels at 40fps, and
            // it bakes in that cell's 1120ns bit.  A slower part clocks the
            // same bytes over a longer bit, so the ceiling scales straight
            // down with the period - without this a 400kHz group would be
            // reported at roughly twice the frame rate it can really do.
            var period = 1120;
            for (var gi = 0; gi < PIXEL_TIMING_GROUPS.length; gi++) {
                if (PIXEL_TIMING_GROUPS[gi].id == GetPixelStringTimingGroup()) {
                    period = PIXEL_TIMING_GROUPS[gi].period;
                }
            }
            fps = Math.floor(32000 * (1120 / period) / budget);
            // no bit period in the message: the Pixel Timing selector sits
            // right beside it and already names the group, and the extra text
            // widens the header bar enough to wrap it onto two lines
            msg = 'Supports &asymp;' + (fps > 999 ? '&gt;999' : fps) + ' fps max (longest port ' + (worstPort + 1);
            if (anyV5) {
                msg += ', -90px for v5 remotes';
            } else if (anyV4) {
                msg += ', -30px for v4 remotes';
            }
            msg += ')';
            el.removeAttr('title');
        }
        el.html(msg);
    }

    var PixelStringLoaded = false;

    function GetPixelStringCapeFileNameForSubType(mainType) {
        var subType = "";
        var ver = $('#PixelStringSubTypeVersion').val();
        if (ver == "2.x") {
            subType += "-v2";
        }
        if (ver == "3.x") {
            subType += "-v3";
        }
        subType += ".json";
        var type = mainType + subType;
        while (!KNOWN_CAPES[type]) {
            if (subType == "-v3.json") {
                subType = "-v2.json";
                ver = "2.x";
                $('#PixelStringSubTypeVersion').val("2.x")
            } else if (subType == "-v2.json") {
                subType = ".json";
                $('#PixelStringSubTypeVersion').val("1.x")
                ver = "1.x";
            } else {
                return type;
            }
            type = mainType + subType;
        }
        return type;
    }
    function IsPixelStringDriverType(type) {
        return type == "BBShiftString" || type == "BBB48String" || type == 'spixels' || type == 'RPIWS281X' || type == 'DPIPixels';
    }
    function GetPixelStringCapeFileName() {
        var mainType = $('#PixelStringSubType').val();
        if (!mainType || mainType == "") {
            var first = Object.keys(KNOWN_CAPES)[0];
            if (first) {
                $('#PixelStringSubType').val(KNOWN_CAPES[first].name);
                mainType = KNOWN_CAPES[first].name;
            }
        }
        return GetPixelStringCapeFileNameForSubType(mainType);
    }


    function GetPixelStringRequiresVersion() {
        var mainType = $('#PixelStringSubType').val();
        var v2SubType = mainType + "-v2.json";
        var v3SubType = mainType + "-v3.json";
        mainType += ".json";
        var count = 0;
        if (KNOWN_CAPES[mainType] != null) {
            count++;
        }
        if (KNOWN_CAPES[v2SubType] != null) {
            count++;
        }
        if (KNOWN_CAPES[v3SubType] != null) {
            count++;
        }
        if (count <= 1) {
            return false;
        }
        return true;
    }

    function GetPixelStringRows() {
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val) {
            return (val["outputs"] || []).length;
        }
        return -1;
    }

    function CheckCapeType(type, subType) {
        subType = GetPixelStringCapeFileNameForSubType(subType);
        if (KNOWN_CAPES[subType] != null) {
            if (KNOWN_CAPES[subType]['driver'] != null) {
                return KNOWN_CAPES[subType]['driver'];
            }
        }
        return type;
    }

    // The RPIWS281X driver has been removed and its capes are driven by DPIPixels now.  The
    // matching DPIPixels string config uses the same pins, so point an old config at it and a
    // Save will write the migrated output back out.  Mirrors setupChannelOutputs() in
    // src/boot/FPPINIT_Config.cpp, which migrates the config on disk at boot.
    var RPIWS281X_SUBTYPE_MAP = {
        // The rPi-28D's third output was ws2801 over SPI which DPI cannot drive.  The 4 output
        // variant drives CN1's clock and data pins as WS281x instead.
        'rPi-28D': 'rPi-28D-DPIPixels-4',
        'PiHat': 'PiHat-DPIPixels',
        'rPi-MFC': 'rPi-MFC-DPIPixels'
    };

    function MigrateRPIWS281XOutput(output) {
        if (output.type != 'RPIWS281X') {
            return;
        }
        output.type = 'DPIPixels';

        var subType = (output.subType == "" || output.subType == null) ? 'PiHat' : output.subType;
        if (RPIWS281X_SUBTYPE_MAP[subType]) {
            output.subType = RPIWS281X_SUBTYPE_MAP[subType];
        } else if (KNOWN_CAPES[subType + '-DPIPixels.json']) {
            // A cape we don't have an explicit mapping for that ships a DPIPixels variant
            output.subType = subType + '-DPIPixels';
        }

        for (var o = 0; output.outputs != null && o < output.outputs.length; o++) {
            if (output.outputs[o].protocol == 'ws2801') {
                output.outputs[o].protocol = 'ws2811';
            }
        }
    }


    //get array of header pin#s indexed by port#:
    //NOTE: used by non-BBB capes as well
    function GetPixelStringPins() {
        const subType = GetPixelStringCapeFileName();
        var capeInfo = KNOWN_CAPES[subType];

        if (capeInfo) {
            for (var i = 0; i < capeInfo.outputs.length; i++) {
                if (capeInfo.outputs[i].hasOwnProperty('sharedOutput')) {
                    capeInfo.outputs[i] = capeInfo.outputs[capeInfo.outputs[i].sharedOutput];
                }
            }
            return capeInfo.outputs && (capeInfo.outputs || []).map(info => info.pin);
        }
        return [];
    }

    function GetPixelStringProtocols(p) {
        var subType = GetPixelStringCapeFileName();
        if (KNOWN_CAPES[subType]) {
            var val = KNOWN_CAPES[subType];
            if (val["outputs"][p]["protocols"]) {
                return val["outputs"][p]["protocols"].join(",");
            }
            if (val["protocols"]) {
                return val["protocols"].join(",");
            }
            // Only the protocols of the controller's selected bit timing, so a
            // combination that cannot physically work is never offered - the
            // three latch instants are shared by every port on the PRU, so
            // there is no such thing as a per-port bit cell.
            //
            // Within a group the choice is real but cheap: the ws281x group
            // lists the parts that are electrically a WS2811 (so someone who
            // bought an SK6812 finds "sk6812" rather than having to know it is
            // a WS2811 in disguise, named as xLights names them), plus tm1814
            // (inverted) and ucs8903/8904 (16 bit), which differ per port
            // rather than in timing.
            //
            // Other drivers share one idle level and one timing across every
            // port, and only get the list a cape explicitly declares.
            if (val["driver"] == "BBShiftString") {
                return pixelTimingGroupProtocols(GetPixelStringTimingGroup());
            }
        }
        return "ws2811";
    }
    function GetPixelStringDefaultProtocol(p) {
        var subType = GetPixelStringCapeFileName();
        if (KNOWN_CAPES[subType]) {
            var val = KNOWN_CAPES[subType];
            if (val["outputs"][p]["protocols"]) {
                return val["outputs"][p]["protocols"][0];
            }
            if (val["protocols"]) {
                return val["protocols"][0];
            }
        }
        return "ws2811";
    }
    function GetStringHWLabel(p) {
        p += 1;
        var subType = GetPixelStringCapeFileName();
        var group = {};
        if (KNOWN_CAPES[subType]) {
            var val = KNOWN_CAPES[subType];
            if (p <= val['outputs'].length && "label" in val['outputs'][p - 1])
                return val['outputs'][p - 1]['label'];

            for (instance of val["groups"]) {
                if ((p >= instance['start']) &&
                    (p < (instance['start'] + instance['count']))) {
                    group = instance;
                }
            }
        }

        if (group.hasOwnProperty('portStart'))
            p = group['portStart'] + (p - group['start']);

        if (group.hasOwnProperty('portPrefix'))
            p = group['portPrefix'] + p;

        return p;
    }
    function GetGroupLabel(subType, s) {
        s = s + 1;
        var subType = GetPixelStringCapeFileName();
        if (KNOWN_CAPES[subType]) {
            var val = KNOWN_CAPES[subType];
            for (instance of val["groups"]) {
                if ((s == instance["start"]) && instance.hasOwnProperty('label')) {
                    return instance['label'];
                }
            }
        }
        return '';
    }
    function GetGroupPortStart(subType, s) {
        s = s + 1;
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val) {
            for (instance of val["groups"]) {
                if ((s == instance["start"]) && instance.hasOwnProperty('portStart')) {
                    return instance['portStart'];
                }
            }
        }
        return 0;
    }
    function ShouldAddBreak(subType, s) {
        s = s + 1;
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val) {
            for (instance of val["groups"]) {
                if (s == instance["start"]) {
                    return true;
                }
            }
        }
        return false;
    }
    function IsDifferential(subType, s) {
        s = s + 1;
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val) {
            for (instance of val["groups"]) {
                if (s == instance["start"]) {
                    return instance["type"] == "differential";
                }
            }
        }
        return false;
    }
    function SupportsSmartReceivers(subType) {
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val && val.hasOwnProperty("supportsSmartReceivers")) {
            return val["supportsSmartReceivers"];
        }
        return false;
    }
    function SupportsFalconV4SmartReceivers(subType) {
        // send-only config packets work on any BBShiftString or BBB48String cape.
        // BBB48String capes' string configs leave "driver" out (it is the default
        // driver), so fall back to that default rather than requiring the key.
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val) {
            var driver = val["driver"] || DEFAULT_STRING_DRIVER;
            return driver == "BBShiftString" || driver == "BBB48String";
        }
        return false;
    }
    function SupportsFalconV5SmartReceivers(subType) {
        // the full bidirectional protocol needs the cape's PRU listeners
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val && val.hasOwnProperty("driver") && val["driver"] == "BBShiftString") {
            return val.hasOwnProperty("falconV5ListenerConfig");
        }
        return false;
    }
    function IsExpansion(subType, s) {
        s = s + 1;
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val) {
            for (instance of val["groups"]) {
                if (s == instance["start"]) {
                    return instance["type"] == "expansion";
                }
            }
        }
        return false;
    }
    // Ports in the expansion group starting at port s (0-based), 16 if not given.
    function ExpansionGroupCount(s) {
        var num = 16;
        var val = KNOWN_CAPES[GetPixelStringCapeFileName()];
        if (val) {
            for (var instance of val["groups"]) {
                if ((s + 1) == instance["start"] && instance["type"] == "expansion" && instance.hasOwnProperty("count")) {
                    num = instance["count"];
                }
            }
        }
        return num;
    }
    function IsDifferentialExpansion(isExpansion, expansionType, s) {
        if (isExpansion && expansionType == 1) {
            return (s % 4) == 0;
        }
        return false;
    }

    function HasSerial(subType) {
        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (val && val.hasOwnProperty('numSerial')) {
            return val["numSerial"] > 0;
        }
        return 0;
    }


    function BBB48SerialTypeChanged() {
        if ($('#BBBSerialMode').val() == 'DMX') {
            $('#DMXNumChannelOutput').show();
            ShowTableWrapper('BBBSerial_Output');
        } else if ($('#BBBSerialMode').val() == 'Pixelnet') {
            $('#DMXNumChannelOutput').hide();
            ShowTableWrapper('BBBSerial_Output');
        } else {
            $('#DMXNumChannelOutput').hide();
            HideTableWrapper('BBBSerial_Output');
        }
    }

    function SetupBBBSerialPorts() {
        var subType = $('#PixelStringSubType').val();

        var subType = GetPixelStringCapeFileName();
        var val = KNOWN_CAPES[subType];
        if (HasSerial(subType)) {
            $('#BBBSerialOutputs').show();
            maxPorts = val["serial"].length;
            for (var i = 1; i <= 8; i++) {
                if (i <= maxPorts)
                    $('#BBBSerialOutputRow' + i).show();
                else
                    $('#BBBSerialOutputRow' + i).hide();
            }
        } else {
            $('#BBBSerialOutputs').hide();
        }

    }

    function addSerialOutputJSON(postData) {
        var config = new Object();
        var startChannel = 999999;
        var endChannel = 1;

        config.type = "BBBSerial";
        config.enabled = 0;
        config.pinoutVersion = MapPixelStringSubTypeVersion($this.attr('type'));
        config.subType = $('#BBBSerialMode').val();
        config.startChannel = 0;
        config.channelCount = 0;
        config.device = $('#PixelStringSubType').val();
        config.outputs = [];

        if (config.subType != 'off')
            config.enabled = 1;

        if (!$('#PixelString_enable').is(":checked"))
            config.enabled = 0;

        if ($('#BBBSerialSelect').is(":hidden"))
            config.enabled = 0;


        var count = 0;
        var i = 1;
        for (i = 1; i <= 8; i++) {
            var output = new Object();
            var ai = '\\[' + i + '\\]';

            output.outputNumber = i - 1;
            output.startChannel = parseInt($('#BBBSerialStartChannel' + i).val()) || 0;
            if (output.startChannel > 0) {
                count = count + 1;
            }

            if (output.startChannel < startChannel)
                startChannel = output.startChannel;

            output.outputType = config.subType;

            if (config.subType == 'DMX')
                output.channelCount = parseInt($('#BBBSerialNumDMXChannels').val()) || 512;
            else
                output.channelCount = 4096;

            var maxOutputChannel = output.startChannel + output.channelCount - 1;
            if (maxOutputChannel > endChannel)
                endChannel = maxOutputChannel;

            config.outputs.push(output);
        }

        config.startChannel = startChannel;
        config.channelCount = endChannel - startChannel + 1;

        if (config.enabled == 0 || count == 0) {
            //add a hint to BBB48String that the serial isn't being used so it can
            //use the PRU if it wants to
            postData.channelOutputs[0].serialInUse = false;
        }
        postData.channelOutputs.push(config);
        return postData;
    }
    function PixelStringExpansionTypeChanged(port) {
        var num = ExpansionGroupCount(port);
        var subType = GetPixelStringCapeFileName();
        var dt = $('#ExpansionType' + port);
        var val = parseInt(dt.val());
        var type = MapPixelStringType($('#PixelStringSubType').val());

        if (val == 0 || val == -1) {
            //droping to standard/none... need to set everything to non-smart first
            for (var x = 0; x < num; x++) {
                PixelStringDifferentialTypeChangedTo((port + x), 0, 0);
            }
            for (var x = 0; x < num; x++) {
                if ($('#ROW_RULER_DIFFERENTIAL_' + (port + x)).length) {
                    var tr = $('#ROW_RULER_DIFFERENTIAL_' + (port + x));
                    tr.remove();
                }
                if (val == -1) {
                    $('#' + type + '_Output_0_' + (port + x) + '_0').hide();
                } else {
                    $('#' + type + '_Output_0_' + (port + x) + '_0').show();
                }
            }
            revalidateSelectedPixelStringRow();

        } else {
            //going to differential, need to add receiver type selections
            for (var x = 0; x < num; x += 4) {
                $('#' + type + '_Output_0_' + (port + x) + '_0').show();
                $('#' + type + '_Output_0_' + (port + x + 1) + '_0').show();
                $('#' + type + '_Output_0_' + (port + x + 2) + '_0').show();
                $('#' + type + '_Output_0_' + (port + x + 3) + '_0').show();
                var o = port + x;
                var str = "<tr id='ROW_RULER_DIFFERENTIAL_" + o + "'><td colSpan='16'>";
                str += "<div class='d-flex align-items-center gap-2' style='font-size:0.7em; white-space: nowrap;'>";
                str += "<hr class='m-0' style='flex:0 0 40px;'><span>Differential Receiver: ";

                str += "<select id='DifferentialType" + o + "' onChange='PixelStringDifferentialTypeChanged(" + o + ");'>";
                str += "<option value='0' selected> Standard</option>";
                if (SupportsSmartReceivers(subType)) {
                    str += "<option value='1'>Smart v1</option>";
                    str += "<option value='2'>Smart v2</option>";
                    if (SupportsFalconV4SmartReceivers(subType)) {
                        str += "<option value='4'>Falcon v4</option>";
                    }
                    if (SupportsFalconV5SmartReceivers(subType)) {
                        str += "<option value='3'>Falcon v5</option>";
                    }
                }
                str += "</select>";
                str += "&nbsp;<select id='DifferentialCount" + o + "' onChange='PixelStringDifferentialTypeChanged(" + o + ");' style='display: none;'>";
                str += "<option value='1' selected>1 Smart Receiver</option>";
                str += "<option value='2'>2 Smart Receivers</option>";
                str += "<option value='3'>3 Smart Receivers</option>";
                str += "</select>";
                str += "</span><hr class='flex-grow-1 m-0'></div></td>";
                str += "</tr>";
                $('#' + type + '_Output_0_' + o + '_0').before(str);
            }
        }
    }
    function PixelStringDifferentialTypeChanged(port) {
        var dt = $('#DifferentialType' + port);
        var val = parseInt(dt.val());
        var dc = $('#DifferentialCount' + port);
        var cval = parseInt(dc.val());
        if (val > 0) {
            var len = $('#DifferentialCount' + port + ' option').length;
            if (val == 1 && len > 3) {
                $("#DifferentialCount" + port + " option[value='4']").remove();
                $("#DifferentialCount" + port + " option[value='5']").remove();
                $("#DifferentialCount" + port + " option[value='6']").remove();
            } else if (val >= 2 && len < 6) {
                dc.append('<option value="4">4 Smart Receivers</option>');
                dc.append('<option value="5">5 Smart Receivers</option>');
                dc.append('<option value="6">6 Smart Receivers</option>');
            }
            var len = $('#DifferentialCount' + port + ' option').length;
            if (cval >= len) {
                dc.val(len);
            }
            dc.show();
        } else {
            dc.hide();
        }
        var cval = parseInt(dc.val());
        if (val == 0 || cval == 0) {
            cval = 1;
        }
        PixelStringDifferentialTypeChangedTo(port, val, cval);

        sanityCheckOutputs();
    }
    function PixelStringDifferentialTypeChangedTo(port, tp, count) {
        var protocols = GetPixelStringProtocols(port);
        var protocol = GetPixelStringDefaultProtocol(port);
        var type = MapPixelStringType($('#PixelStringSubType').val());
        if (count == 0) {
            count = 1;
        }
        for (var x = count; x < 7; x++) {
            // remove the excess differentials
            if ($('#ROW_RULER_DIFFERENTIAL_' + port + '_' + x).length) {
                var tr = $('#ROW_RULER_DIFFERENTIAL_' + port + '_' + x);
                tr.remove();
            }
            for (var i = 0; i < 4; i++) {
                for (var j = 0; j < maxVirtualStringsPerOutput; j++) {
                    var id = type + '_Output_' + x + '_' + (port + i) + '_' + j;
                    if ($('#' + id).length) {
                        var row = $('#' + id);
                        row.remove();
                    }
                }
            }
        }
        for (var x = 0; x < count; x++) {
            var label = "";
            if (tp >= 1) {
                if (x == 0) {
                    label = "A";
                } else if (x == 1) {
                    label = "B";
                } else if (x == 2) {
                    label = "C";
                } else if (x == 3) {
                    label = "D";
                } else if (x == 4) {
                    label = "E";
                } else if (x == 5) {
                    label = "F";
                }
            }
            // add rows if needed
            var tr = $('#ROW_RULER_DIFFERENTIAL_' + port + '_' + x);
            if (x > 0 && !tr.length) {
                var j = 0;
                for (var j = maxVirtualStringsPerOutput - 1; j > 0; j--) {
                    var id = type + '_Output_' + x + '_' + (port + 3) + '_' + j;
                    if ($('#' + id).length) {
                        break;
                    }
                }
                var str = "<tr id='ROW_RULER_DIFFERENTIAL_" + port + "_" + x + "'><td colSpan='16'><hr></td></tr>";
                for (var y = 0; y < 4; y++) {
                    var hwLabel = GetStringHWLabel(port + y);
                    str += pixelOutputTableRow(type, protocols, protocol, x, (port + y), 0, '', 1, 0, 1, 0, 'RGB', 0, 0, 0, 100, "1.0", label, hwLabel);
                }
                $('#' + type + '_Output_' + (x - 1) + '_' + (port + 3) + '_' + j).after(str);
            } else {
                if (tp >= 1) {
                    for (var y = 0; y < 4; y++) {
                        var newLabel = GetStringHWLabel(port + y) + label + ")";
                        $('#' + type + '_Output_' + x + '_' + (port + y) + '_0 td:first').html(newLabel);
                    }
                } else {
                    for (var y = 0; y < 4; y++) {
                        var newLabel = GetStringHWLabel(port + y) + ")";
                        $('#' + type + '_Output_' + x + '_' + (port + y) + '_0 td:first').html(newLabel);
                    }
                }
            }
        }
    }

    function populatePixelStringOutputs(data) {
        if ("channelOutputs" in data) {
            for (var opi = 0; opi < data.channelOutputs.length; opi++) {
                var output = data.channelOutputs[opi];
                var type = output.type;
                if (IsPixelStringDriverType(type)) {
                    if (output.enabled) {
                        $("#tab-strings-LI").show();
                    }

                    $('#PixelString_enable').prop('checked', output.enabled);
                    var subType = output.subType;
                    type = CheckCapeType(type, subType);
                    $('#PixelStringSubType').val(subType);
                    var version = output.pinoutVersion;
                    if (version == '3.x') {
                        $('#PixelStringSubTypeVersion').val("3.x");
                    } else if (version == '2.x') {
                        $('#PixelStringSubTypeVersion').val("2.x");
                    } else {
                        $('#PixelStringSubTypeVersion').val("1.x");
                    }
                    SetupBBBSerialPorts();

                    if (GetPixelStringRequiresVersion()) {
                        $('#PixelStringSubTypeVersion').show();
                        $('#versionTag').show();
                    } else {
                        $('#PixelStringSubTypeVersion').hide();
                        $('#versionTag').hide();
                    }
                    // Both drivers have a bit timing choice, they just differ in
                    // how far it goes: BBB48String compiles one of two cells
                    // into its PRU code, BBShiftString takes any cell at
                    // runtime.  SetupPixelStringTimingControl() picks which of
                    // the two selects inside this block to show.
                    if (type == "BBB48String" || type == "BBShiftString") {
                        $('#BBPixelTiming').show();
                    } else {
                        $('#BBPixelTiming').hide();
                    }
                    if ((type == 'BBB48String') || (type == 'DPIPixels') || (type == 'BBShiftString')) {
                        $('#PixelTestPatternDiv').show();
                    } else {
                        $('#PixelTestPatternDiv').hide();
                    }

                    if (document.getElementById("PixelStringSubType").length == 1) {
                        $('#PixelStringSubType').hide();
                        document.getElementById("PixelStringSubTypeSpan").textContent = subType;
                        $('#PixelStringSubTypeSpan').show();
                    } else {
                        $('#PixelStringSubType').show();
                        $('#PixelStringSubTypeSpan').hide();
                    }


                    var pixelTiming = 0;
                    if ('pixelTiming' in output) {
                        pixelTiming = output.pixelTiming;
                    }
                    $('#PixelStringPixelTiming').val(pixelTiming);
                    SetupPixelStringTimingControl();
                    // The group is not stored: it is implied by the protocols
                    // the ports are set to, so the control can never disagree
                    // with what the driver will actually do.
                    var outs = output.outputs || [];
                    var grp = 'ws281x';
                    for (var gi = 0; gi < outs.length; gi++) {
                        if (outs[gi].protocol) {
                            grp = pixelTimingGroupFor(outs[gi].protocol);
                            if (grp != 'ws281x') {
                                break;
                            }
                        }
                    }
                    $('#PixelStringTimingGroup').val(grp);

                    $('#PixelString tbody').html("");
                    clearSelectedPixelStringRow();

                    var outputCount = GetPixelStringRows();
                    var sourceOutputCount = output.outputCount;
                    if (output.outputs != null) {
                        sourceOutputCount = output.outputs.length;
                    }
                    if (outputCount < 0) {
                        outputCount = sourceOutputCount;
                    }

                    var str = "";

                    var expansions = [];
                    var expansionType = 0;
                    var inExpansion = false;
                    var expansionEnd = 0;

                    $('#PixelString').attr('type', output.subType);
                    $('#PixelString').attr('ports', outputCount);

                    for (var o = 0; o < outputCount; o++) {
                        var protocols = GetPixelStringProtocols(o);
                        var defProtocol = GetPixelStringDefaultProtocol(o);
                        var port = { "differentialType": 0, "expansionType": 0 };
                        var loops = 1;
                        if (o < sourceOutputCount) {
                            port = output.outputs[o];
                        }
                        if (inExpansion && o >= expansionEnd) {
                            inExpansion = false;
                        }
                        var needsABreak = ShouldAddBreak(subType, o);
                        if (needsABreak || (o == 0 && IsDifferential(subType, o)) || IsDifferentialExpansion(inExpansion, expansionType, o) || IsExpansion(subType, o)) {
                            var groupLabel = GetGroupLabel(subType, o);
                            if (groupLabel != '') {
                                str += "<tr><td colspan='16'><h2 class='divider'><span>" + groupLabel + "</span></h2></td></tr>";
                            }
                            if (IsExpansion(subType, o)) {
                                expansionType = port["expansionType"];
                                if (expansionType == null) {
                                    expansionType = data["defaultExpansionType"];
                                    if (expansionType == null) {
                                        expansionType = 0;
                                    }
                                }
                                str += "<tr><td colSpan='2'><hr></td>";
                                // hidden along with the Protocol column, so the
                                // select stays under Description either way
                                str += "<td class='pixelProtocolCell'></td>";
                                str += "<td style='font-size:0.7em; text-align:left; white-space: nowrap;'>Expansion Type: ";


                                str += "<select id='ExpansionType" + o + "' onChange='PixelStringExpansionTypeChanged(" + o + ");'>";
                                str += "<option value='-1'" + (expansionType == -1 ? " selected" : "") + ">None</option>";
                                str += "<option value='0'" + (expansionType == 0 ? " selected" : "") + ">Standard</option>";
                                str += "<option value='1'" + (expansionType == 1 ? " selected" : "") + ">Differential</option>";
                                str += "</select></td><td colSpan='12'><hr></td>";
                                str += "</tr>";
                                if (expansionType == -1) {
                                    expansions.push(o);
                                }
                                inExpansion = true;
                                expansionEnd = o + ExpansionGroupCount(o);
                            }
                            if (IsDifferential(subType, o) || IsDifferentialExpansion(inExpansion, expansionType, o)) {
                                str += "<tr id='ROW_RULER_DIFFERENTIAL_" + o + "'><td colSpan='16'>";
                                str += "<div class='d-flex align-items-center gap-2' style='font-size:0.7em; white-space: nowrap;'>";
                                str += "<hr class='m-0' style='flex:0 0 40px;'><span>Differential Receiver: ";


                                var supportSmart = SupportsSmartReceivers(subType);
                                var supportFalconv4 = supportSmart ? SupportsFalconV4SmartReceivers(subType) : false;
                                var supportFalconv5 = supportSmart ? SupportsFalconV5SmartReceivers(subType) : false;
                                var diffType = 0;
                                if (supportSmart && port.hasOwnProperty("differentialType"))
                                    diffType = port["differentialType"];

                                var diffCount = 0;
                                if (diffType > 1 && diffType < 4) {
                                    diffCount = diffType;
                                    diffType = 1;
                                } else if (diffType > 15) {
                                    diffCount = diffType - 15;
                                    diffType = 4;
                                    if (!supportFalconv4) {
                                        diffType = 2;
                                    }
                                } else if (diffType > 9) {
                                    diffCount = diffType - 9;
                                    diffType = 3;
                                    if (!supportFalconv5) {
                                        // no listeners on this cape: these have always
                                        // effectively been send-only, show them as v4
                                        diffType = supportFalconv4 ? 4 : 2;
                                    }
                                } else if (diffType > 3) {
                                    diffCount = diffType - 3
                                    diffType = 2;
                                }
                                str += "<select id='DifferentialType" + o + "' onChange='PixelStringDifferentialTypeChanged(" + o + ");'>";
                                str += "<option value='0'" + (diffType == 0 ? " selected" : "") + ">Standard</option>";
                                if (supportSmart) {
                                    str += "<option value='1'" + (diffType == 1 ? " selected" : "") + ">Smart v1</option>";
                                    str += "<option value='2'" + (diffType == 2 ? " selected" : "") + ">Smart v2</option>";
                                    if (supportFalconv4) {
                                        str += "<option value='4'" + (diffType == 4 ? " selected" : "") + ">Falcon v4</option>";
                                    }
                                    if (supportFalconv5) {
                                        str += "<option value='3'" + (diffType == 3 ? " selected" : "") + ">Falcon v5</option>";
                                    }
                                }
                                str += "</select>";
                                str += "&nbsp;<select id='DifferentialCount" + o + "' onChange='PixelStringDifferentialTypeChanged(" + o + ");'";
                                if (diffType == 0) {
                                    str += "style=' display: none;'";
                                }
                                str += ">"
                                str += "<option value='1'" + (diffCount <= 1 ? " selected" : "") + ">1 Smart Receiver</option>";
                                str += "<option value='2'" + (diffCount == 2 ? " selected" : "") + ">2 Smart Receivers</option>";
                                str += "<option value='3'" + (diffCount == 3 ? " selected" : "") + ">3 Smart Receivers</option>";
                                if (diffType >= 2) {
                                    str += "<option value='4'" + (diffCount == 4 ? " selected" : "") + ">4 Smart Receivers</option>";
                                    str += "<option value='5'" + (diffCount == 5 ? " selected" : "") + ">5 Smart Receivers</option>";
                                    str += "<option value='6'" + (diffCount == 6 ? " selected" : "") + ">6 Smart Receivers</option>";
                                }
                                str += "</select>";

                                str += "</span><hr class='flex-grow-1 m-0'></div></td>";
                                str += "</tr>";

                                if (diffType >= 1) {
                                    loops = diffCount;
                                }
                            }
                        }
                        if (loops > 1) {
                            var protocol = defProtocol;
                            if (port["protocol"]) {
                                protocol = port["protocol"];
                            }

                            for (var l = 0; l < loops; l++) {
                                var pfx = "A";
                                if (l == 1) {
                                    pfx = "B";
                                } else if (l == 2) {
                                    pfx = "C";
                                } else if (l == 3) {
                                    pfx = "D";
                                } else if (l == 4) {
                                    pfx = "E";
                                } else if (l == 5) {
                                    pfx = "F";
                                }
                                if (l != 0) {
                                    str += "<tr id='ROW_RULER_DIFFERENTIAL_" + o + "_" + l + "'><td colSpan='16'><hr></td></tr>";
                                }

                                for (var sr = 0; sr < 4; sr++) {
                                    var o2 = o + sr;
                                    if (o2 < sourceOutputCount) {
                                        var port = output.outputs[o2];
                                        var strings = port.virtualStrings;
                                        if (l == 1) {
                                            strings = port.virtualStringsB;
                                        } else if (l == 2) {
                                            strings = port.virtualStringsC;
                                        } else if (l == 3) {
                                            strings = port.virtualStringsD;
                                        } else if (l == 4) {
                                            strings = port.virtualStringsE;
                                        } else if (l == 5) {
                                            strings = port.virtualStringsF;
                                        }

                                        if (strings != null && strings.length > 0) {
                                            for (var v = 0; v < strings.length; v++) {
                                                var vs = strings[v];

                                                var endNulls = vs.hasOwnProperty("endNulls") ? vs.endNulls : 0;
                                                var hwLabel = GetStringHWLabel(o2);
                                                str += pixelOutputTableRow(type, protocols, protocol, l, o2, v, vs.description, vs.startChannel + 1, vs.pixelCount, vs.groupCount, vs.reverse, vs.colorOrder, vs.nullNodes, endNulls, vs.zigZag, vs.brightness, vs.gamma, pfx, hwLabel);
                                            }
                                        } else {
                                            var hwLabel = GetStringHWLabel(o2);
                                            str += pixelOutputTableRow(type, protocols, protocol, l, o2, 0, '', 1, 0, 1, 0, 'RGB', 0, 0, 0, 100, "1.0", pfx, hwLabel);
                                        }
                                    } else {
                                        var hwLabel = GetStringHWLabel(o2);
                                        str += pixelOutputTableRow(type, protocols, protocol, l, o2, 0, '', 1, 0, 1, 0, 'RGB', 0, 0, 0, 100, "1.0", pfx, hwLabel);
                                    }
                                }
                            }
                            o += 3;
                        } else {
                            if (o < sourceOutputCount && output.outputs[o].virtualStrings != null) {
                                var port = output.outputs[o];
                                for (var v = 0; v < port.virtualStrings.length; v++) {
                                    var vs = port.virtualStrings[v];

                                    var protocol = defProtocol;
                                    if (port["protocol"]) {
                                        protocol = port["protocol"];
                                    }
                                    var endNulls = vs.hasOwnProperty("endNulls") ? vs.endNulls : 0;
                                    var hwLabel = GetStringHWLabel(o);
                                    str += pixelOutputTableRow(type, protocols, protocol, 0, o, v, vs.description, vs.startChannel + 1, vs.pixelCount, vs.groupCount, vs.reverse, vs.colorOrder, vs.nullNodes, endNulls, vs.zigZag, vs.brightness, vs.gamma, '', hwLabel);
                                }
                            } else {
                                var hwLabel = GetStringHWLabel(o);
                                str += pixelOutputTableRow(type, protocols, defProtocol, 0, o, 0, '', 1, 0, 1, 0, 'RGB', 0, 0, 0, 100, "1.0", '', hwLabel);
                            }
                        }
                    }

                    $('#PixelString tbody').append(str);
                    UpdateProtocolColumnVisibility();
                    // a rebuilt table has no ticks: take them from a running test
                    ApplyPixelTestPortsFromStatus(true);

                    expansions.forEach(function (r) {
                        PixelStringExpansionTypeChanged(r);
                    });

                    $('#PixelString').on('mousedown', 'tr', function (event, ui) {
                        $('#PixelString tr').removeClass('selectedEntry');
                        if ($(this).find('.vsPixelCount').length != 0) {
                            $(this).addClass('selectedEntry');
                            setSelectedPixelStringRow($(this).attr('id'));
                            //selected_string_details($(this)); //output.outputs, selectedPixelStringRowId);
                        } else {
                            setSelectedPixelStringRow("NothingSelected");
                        }
                    });
                    setTimeout(function () {
                        $('td.vsPortLabel').each(function () {
                            $(this).attr("data-bs-html", "true");
                            $(this).attr("data-bs-original-title", selected_string_details($(this).parent()));
                            $(this).tooltip();
                        });
                    }, 250);

                    //setTimeout(pinTableHeader, 500);

                    var key = GetPixelStringCapeFileNameForSubType(subType);
                    var val = KNOWN_CAPES[key];
                    if (val && val.hasOwnProperty('notes')) {
                        $('.capeNotes').show();
                        $('#capeNotes').html(val.notes);
                    } else {
                        $('.capeNotes').hide();
                        $('#capeNotes').html('');
                    }

                    setTimeout(setupPixelLimits, 100);
                }
                if (type == 'BBBSerial') {
                    var subType = output.subType;

                    if (!HasSerial(output.device)) {
                        subType = "off";
                        $('#BBBSerialOutputs').hide();
                    }
                    $('#BBBSerialMode').val(subType);
                    var outputs = output.outputs;
                    if (subType == "DMX") {
                        if (outputs[0].channelCount > 0 && outputs[0].channelCount < 513) {
                            $('#BBBSerialNumDMXChannels').val(outputs[0].channelCount);
                        } else {
                            $('#BBBSerialNumDMXChannels').val("512");
                        }
                        $('#DMXNumChannelOutput').show();
                    } else {
                        $('#BBBSerialNumDMXChannels').val("512");
                        $('#DMXNumChannelOutput').hide();
                    }
                    if (subType == "off") {
                        HideTableWrapper('BBBSerial_Output');
                    } else {
                        ShowTableWrapper('BBBSerial_Output');
                    }
                    if (outputs) {
                        for (var i = 0; i < outputs.length; i++) {
                            var outputNumber = outputs[i].outputNumber + 1;
                            var startChannel = outputs[i].startChannel || 1;
                            $('#BBBSerialStartChannel' + outputNumber).val(startChannel);
                        }
                    }
                }
            }
        }

        CalculatePixelStringMaxFPS();
    }

    function ValidateBBBStrings(data) {
        if ("channelOutputs" in data) {
            PixelStringLoaded = true;
            for (var i = 0; i < data.channelOutputs.length; i++) {
                var output = data.channelOutputs[i];
                MigrateRPIWS281XOutput(output);
                var type = output.type;
                if (IsPixelStringDriverType(type)) {
                    if (output.subType == "") {
                        if (output.type == "spixels") {
                            output.subType = "spixels";
                        }
                        if (output.type == "DPIPixels") {
                            output.subType = "DPIPixels-24";
                        }
                    }
                    var fn = GetPixelStringCapeFileNameForSubType(output.subType);
                    if (KNOWN_CAPES[fn] == null) {
                        fn = KNOWN_CAPES[Object.keys(KNOWN_CAPES)[0]];
                        if (fn) {
                            output.subType = fn.name;
                            if (typeof fn.pinoutVersion !== 'undefined') {
                                output.pinoutVersion = fn.pinoutVersion;
                            }
                        }
                    } else {
                        fn = KNOWN_CAPES[fn];
                        if (typeof fn.pinoutVersion !== 'undefined') {
                            output.pinoutVersion = fn.pinoutVersion;
                        }
                    }
                } else if (type == 'BBBSerial') {
                    var fn = GetPixelStringCapeFileNameForSubType(output.device);
                    if (KNOWN_CAPES[fn] == null) {
                        fn = KNOWN_CAPES[Object.keys(KNOWN_CAPES)[0]];
                        if (fn) {
                            output.device = fn.name;
                            if (typeof fn.pinoutVersion !== 'undefined') {
                                output.pinoutVersion = fn.pinoutVersion;
                            }
                        }
                    } else {
                        fn = KNOWN_CAPES[fn];
                        if (typeof fn.pinoutVersion !== 'undefined') {
                            output.pinoutVersion = fn.pinoutVersion;
                        }
                    }
                }
            }
        }
    }

    <?

    function getLicensedOutputs()
    {
        global $settings;

        if (isset($settings['cape-info']) && isset($settings['cape-info']['verifiedKeyId'])) {
            if ($settings['cape-info']['verifiedKeyId'] != 'fp') {
                return 9999;
            } else if (isset($settings['cape-info']['signed']['licensePorts'])) {
                return intval($settings['cape-info']['signed']['licensePorts']);
            }
        }
        if ($settings['Platform'] == "Raspberry Pi") {
            // Two strings driven directly off the Pi's GPIO header is what the old RPIWS281X
            // driver provided for free, so DPI has to keep providing it.  More than two
            // outputs still requires a license.  Mirrors DPIPixelsOutput::Init().
            return 2;
        }
        return 0;
    }

    $licensedOutputs = getLicensedOutputs();
    ?>

    var licensedOutputs = <?= $licensedOutputs ?>;
    var capeLimitWarning = '';
    <?
    if (isset($settings['cape-info']) && ($settings['cape-info']['id'] == "Unsupported")) {
        echo "capeLimitWarning = 'Unsupported string cape.  Ports are limitted to 200 pixels, no virtual strings, and no DMX.';\n";
    }
    ?>

    function sanityCheckOutputs() {
        var ok = true;
        var outtype = $('#PixelStringSubType').val();
        var driver = MapPixelStringType(outtype);
        var rowCount = $('#PixelString tbody').find('tr').length;
        var tbody = $('#PixelString tbody');

        var outputCount = 0;
        $('#PixelString').each(function () {
            $this = $(this);
            outputCount = parseInt($this.attr('ports'));
        });

        var pixelsPerOutput = [];
        var startChannels = [];
        var endChannels = [];
        var pixelCounts = [];
        var pids = [];
        var scTitles = [];
        var pcTitles = [];
        var pcNodes = [];
        var scNodes = [];
        var pcMaxes = [];
        var labels = [];
        for (i = 0; i < outputCount; i++) {
            pixelsPerOutput[i] = 0;
        }

        var isLicensed = isLicensedDriver(driver);

        /////////////////////////////////////////////////////////////////////

        // Collect the start/end pairs and total pixel counts by pid
        for (r = 0; r < rowCount; r++) {
            var tRow = $('#PixelString tbody').find('tr').eq(r);

            startChannels[r] = 0;
            endChannels[r] = 0;
            pixelCounts[r] = 0;
            pcMaxes[r] = 0;
            scTitles[r] = "";
            pcTitles[r] = "";
            pids[r] = -1;
            labels[r] = "";
            pcNodes[r] = null;
            scNodes[r] = null;

            if (tRow.find('.vsPixelCount').length != 0) {
                var scNode = tRow.find('.vsStartChannel');
                scNodes[r] = scNode;
                scNode.removeClass("inputWarning");
                startChannels[r] = parseInt(scNode.val());

                var pcNode = tRow.find('.vsPixelCount');
                pcNodes[r] = pcNode;
                pcNode.removeClass("inputError");
                pixelCounts[r] = parseInt(pcNode.val());
                pcMaxes[r] = parseInt(pcNode.attr("max"));

                endChannels[r] = parseInt(tRow.find('.vsEndChannel').html());

                var pid = parseInt(tRow.attr('pid'));
                pixelsPerOutput[pid] += pixelCounts[r];
                pids[r] = pid;

                labels[r] = tRow.find('.vsPortLabel').html().replace(')', '');

                pcNodes[r].attr("data-bs-original-title", '');
                scNodes[r].attr("data-bs-original-title", '');
            }
        }

        /////////////////////////////////////////////////////////////////////
        // Check licensed outputs and error if too many pixels on unlicensed outputs
        if (isLicensedDriver(driver) && (licensedOutputs < outputCount)) {
            for (r = 0; r < rowCount; r++) {
                if (pids[r] != -1) {
                    var pid = pids[r];
                    if (((pid + 1) > licensedOutputs) && (pixelsPerOutput[pid] > 50)) {
                        pcTitles[r] = 'Cape is licensed for ' + licensedOutputs + ' outputs.  Unlicensed Outputs may only use 50 pixels.';
                        pcNodes[r].addClass('inputError');
                        ok = false;
                    }
                }
            }
        }

        /////////////////////////////////////////////////////////////////////
        // Error if using banks and limits exceeded
        var subType = GetPixelStringCapeFileName();
        if (KNOWN_CAPES[subType] && KNOWN_CAPES[subType].pixelLimits) {
            for (limit of KNOWN_CAPES[subType].pixelLimits) {
                if (limit.type == 'banks') {
                    for (b = 0; b < limit.banks.length; b++) {
                        var bankLimit = parseInt($('#bank' + (b + 1) + 'Size').html());
                        for (i = 0; i < outputCount; i++) {

                            if (limit.banks[b].includes(i) && pixelsPerOutput[i] > bankLimit) {
                                for (r = 0; r < rowCount; r++) {
                                    if (pcNodes[r] != null) {
                                        var pid = pids[r];
                                        if (pid == i) {
                                            var title = pcTitles[r];
                                            if (title != '')
                                                title += '<br>';
                                            title += 'This output is part of a Virtual String or Smart Receiver chain that exceeds the bank size';
                                            pcTitles[r] = title;
                                            pcNodes[r].addClass('inputError');
                                        }
                                    }
                                }

                                ok = false;
                            }
                        }
                    }
                }
            }
        }

        /////////////////////////////////////////////////////////////////////
        // Error if pixelCount is higher than max
        for (r = 0; r < rowCount; r++) {
            if (pixelCounts[r] > pcMaxes[r]) {
                var title = pcTitles[r];
                if (title != '')
                    title += '<br>';
                title += 'Output Pixel Count exceeds max';
                pcTitles[r] = title;
                pcNodes[r].addClass('inputError');
            }
        }

        // Warn on Overlapping channel ranges
        // Check for overlap
        for (i = 0; i < rowCount; i++) {
            if (startChannels[i] && endChannels[i]) {
                for (j = 0; j < rowCount; j++) {
                    if ((i < j) &&
                        (pixelCounts[i] && pixelCounts[j]) &&
                        (startChannels[i] || endChannels[i] || startChannels[j] || endChannels[j]) &&
                        (((startChannels[i] >= startChannels[j]) && (startChannels[i] <= endChannels[j])) ||
                            ((endChannels[i] >= startChannels[j]) && (endChannels[i] <= endChannels[j])) ||
                            ((startChannels[j] >= startChannels[i]) && (startChannels[j] <= endChannels[i])) ||
                            ((endChannels[j] >= startChannels[i]) && (endChannels[j] <= endChannels[i])))) {

                        var iTitle = scTitles[i];
                        var jTitle = scTitles[j];

                        if (scTitles[i] != '')
                            scTitles[i] += '<br>';
                        if (scTitles[j] != '')
                            scTitles[j] += '<br>';

                        var iLabel = labels[i];
                        var jLabel = labels[j];
                        var newTitle = '';
                        if (iLabel != jLabel)
                            newTitle = 'Channels for outputs ' + iLabel + ' and ' + jLabel + ' overlap.';
                        else
                            newTitle = 'Channels for Virtual Strings on output ' + iLabel + ' overlap.';

                        scTitles[i] += newTitle;
                        scTitles[j] += newTitle;
                        scNodes[i].addClass('inputWarning');
                        scNodes[j].addClass('inputWarning');
                    }
                }
            }
        }

        for (r = 0; r < rowCount; r++) {
            if (startChannels[r] && endChannels[r]) {
                pcNodes[r].tooltip();
                scNodes[r].tooltip();
                pcNodes[r].attr("data-bs-original-title", pcTitles[r]);
                scNodes[r].attr("data-bs-original-title", scTitles[r]);

            }
        }

        CalculatePixelStringMaxFPS();
        return ok;
    }

    function ToggleCapeLicenseWarningVisibility() {
        if (settings.hasOwnProperty('HideLicenseWarning') && (parseInt(settings['HideLicenseWarning']) == 1)) {
            SetSetting('HideLicenseWarning', '0', 0, 0, true);
            $('#capeWarningsSpan').hide();
            $('#capeWarningsDiv').show();
        } else {
            SetSetting('HideLicenseWarning', '1', 0, 0, true);
            $('#capeWarningsSpan').show();
            $('#capeWarningsDiv').hide();
        }
    }

    function displayCapeLimits() {
        <?
        if (!isset($settings['cape-info']) || !isset($settings['cape-info']['name'])) {
            echo "return;\n";
        }
        ?>
        var outtype = $('#PixelStringSubType').val();
        var driver = MapPixelStringType(outtype);

        $('#capeLimits').hide();
        $('#capeWarningsSpan').hide();
        $('#capeWarningsDiv').hide();
        $('#capeWarningsMessageBottom').hide();

        if ((driver != 'BBB48String') && (driver != 'DPIPixels') && (driver != "BBShiftString"))
            return;

        if (capeLimitWarning != '') {
            $('#capeLimits').show();
            $('#capeLimits').html(capeLimitWarning);
        }

        var outputCount = 0;
        $('#PixelString').each(function () {
            $this = $(this);
            outputCount = parseInt($this.attr('ports'));

            if (licensedOutputs < outputCount) {
                var message = '';
                if (licensedOutputs == 0) {
                    message = "This cape EEPROM is not signed.  Output will be limited to 50 Pixels Per Output and Smart Receiver support is disabled.  See the <a href='cape-info.php'>Cape Info</a> page for more details.";
                } else {
                    message = 'This cape is licensed for ' + licensedOutputs + ' out of ' + outputCount + ' outputs. ';
                    message += 'Outputs higher than ' + licensedOutputs + ' will be limited to 50 Pixels Per Output and will not support Smart Receivers.';
                }

                $('#capeWarningsMessageBottom').html(message);
                $('#capeWarningsMessageBottom').show();
                $('#capeWarningsMessage').html(message);

                if (!settings.hasOwnProperty('HideLicenseWarning') || (settings['HideLicenseWarning'] == '0')) {
                    $('#capeWarningsDiv').show();
                } else {
                    $('#capeWarningsSpan').show();
                }
            }
        });

    }

    function setupBankLimits() {
        var rowCount = $('#PixelString  tbody').find('tr').length;
        var subType = GetPixelStringCapeFileName();
        if (KNOWN_CAPES[subType] && KNOWN_CAPES[subType].pixelLimits) {
            for (limit of KNOWN_CAPES[subType].pixelLimits) {
                for (b = 0; b < limit.banks.length; b++) {
                    var sname = 'bank' + (b + 1) + 'Size';
                    var bankLimit = parseInt($('#' + sname).html());
                    SetSetting(sname, bankLimit, 0, 0, true);
                    for (r = 0; r < rowCount; r++) {
                        var tRow = $('#PixelString tbody').find('tr').eq(r);
                        if (tRow.find('.vsPixelCount').length != 0) {
                            var pid = parseInt(tRow.attr('pid'));
                            if (licensedOutputs > pid) {
                                if (limit.banks[b].includes(pid)) {
                                    tRow.find('.vsPixelCount').attr('max', bankLimit);
                                    tRow.find('.vsGroupCount').attr('max', bankLimit);
                                    tRow.find('.vsZigZag').attr('max', bankLimit);
                                }
                            } else {
                                tRow.find('.vsPixelCount').attr('max', 50);
                                tRow.find('.vsGroupCount').attr('max', 50);
                                tRow.find('.vsZigZag').attr('max', 50);
                            }
                        }
                    }
                }
            }
        }

        sanityCheckOutputs();
    }

    function setupPixelLimits() {
        var subType = GetPixelStringCapeFileName();
        var rowCount = $('#PixelString tbody').find('tr').length;
        $('#bankSliderDiv').hide();
        if (KNOWN_CAPES[subType] && KNOWN_CAPES[subType].hasOwnProperty('pixelLimits')) {
            for (limit of KNOWN_CAPES[subType].pixelLimits) {
                if (licensedOutputs && (limit.type == 'banks')) {
                    var bankSizes = [0, 0, 0];
                    var savedValues = false;
                    for (b = 0; b < bankSizes.length; b++) {
                        if (settings.hasOwnProperty('bank' + (b + 1) + 'Size')) {
                            bankSizes[b] = parseInt(settings['bank' + (b + 1) + 'Size']);
                            savedValues = true;
                        }
                    }
                    if (!savedValues) {
                        for (r = 0; r < rowCount; r++) {
                            var tRow = $('#PixelString tbody').find('tr').eq(r);
                            if (tRow.find('.vsPixelCount').length != 0) {
                                var pid = parseInt(tRow.attr('pid'));
                                var pixels = parseInt(tRow.find('.vsPixelCount').val());
                                for (b = 0; b < limit.banks.length; b++) {
                                    if ((limit.banks[b].includes(pid)) && (pixels > bankSizes[b])) {
                                        bankSizes[b] = pixels;
                                    }
                                }
                            }
                        }
                    }

                    if (limit.banks.length == 2) {
                        $('#bank1Size').html(bankSizes[0]);
                        $('#bank2Size').html(bankSizes[1]);
                        $('#bankSlider').slider({
                            range: 'max',
                            min: 1,
                            max: limit.limit - 1,
                            value: bankSizes[0],
                            slide: function (event, ui) {
                                var bank1Limit = parseInt(ui.value);
                                var bank2Limit = limit.limit - 1 - bank1Limit;
                                $('#bank1Size').html(bank1Limit);
                                $('#bank2Size').html(bank2Limit);
                            },
                            stop: function (event, ui) {
                                setupBankLimits();
                            }
                        });
                        $('#bankSliderDiv').show();
                    } else if (limit.banks.length == 3) {
                        $('#bank1Size').html(bankSizes[0]);
                        $('#bank2Size').html(bankSizes[1]);
                        $('#bank3Size').html(limit.limit - (bankSizes[0] + bankSizes[1] + 2));
                        $('.bank3Class').show();
                        $('#bankSlider').slider({
                            range: true,
                            min: 1,
                            max: limit.limit - 2,
                            values: [bankSizes[0], (bankSizes[0] + bankSizes[1])],
                            slide: function (event, ui) {
                                var bank1Limit = parseInt(ui.values[0]);
                                var bank2Limit = parseInt(ui.values[1]) - bank1Limit;
                                var bank3Limit = limit.limit - 2 - bank2Limit - bank1Limit;
                                $('#bank1Size').html(bank1Limit);
                                $('#bank2Size').html(bank2Limit);
                                $('#bank3Size').html(bank3Limit);
                            },
                            stop: function (event, ui) {
                                setupBankLimits();
                            }
                        });
                        $('#bankSliderDiv').show();
                    } else {
                        $('#bankSliderDiv').html('<b>ERROR: This cape is configured for ' + limit.banks.length + ' banks but the UI only supports a max of 3</b>');
                        $('#bankSliderDiv').show();
                    }
                    setTimeout(setupBankLimits, 500);
                }
            }
        } else {
            var outtype = $('#PixelStringSubType').val();
            var driver = MapPixelStringType(outtype);
            for (r = 0; r < rowCount; r++) {
                var tRow = $('#PixelString tbody').find('tr').eq(r);
                if (tRow.find('.vsPixelCount').length != 0) {
                    var pid = parseInt(tRow.attr('pid'));
                    if (!isLicensedDriver(driver) || (pid < licensedOutputs)) {
                        tRow.find('.vsPixelCount').attr('max', 1600);
                        tRow.find('.vsGroupCount').attr('max', 1600);
                        tRow.find('.vsZigZag').attr('max', 1600);
                    } else {
                        tRow.find('.vsPixelCount').attr('max', 50);
                        tRow.find('.vsGroupCount').attr('max', 50);
                        tRow.find('.vsZigZag').attr('max', 50);
                    }
                }
            }

            sanityCheckOutputs();
        }
    }

    <? if ($settings['BeaglePlatform']) { ?>
        var PIXEL_STRING_FILE_NAME = "co-bbbStrings";
    <? } else { ?>
        var PIXEL_STRING_FILE_NAME = "co-pixelStrings";
    <? } ?>

    function PixelStringSubTypeChanged() {
        SetSetting('HideLicenseWarning', '0', 0, 0, true);

        if (PixelStringLoaded) {
            $.getJSON("api/channel/output/" + PIXEL_STRING_FILE_NAME, function (data) {
                for (var i = 0; i < data.channelOutputs.length; i++) {
                    if (IsPixelStringDriverType(data.channelOutputs[i].type)) {
                        data.channelOutputs[i].type = MapPixelStringType($('#PixelStringSubType').val());
                        data.channelOutputs[i].subType = $('#PixelStringSubType').val();
                    }
                    if (data.channelOutputs[i].type == 'BBBSerial') {
                        data.channelOutputs[i].device = $('#PixelStringSubType').val();
                    }
                }
                ValidateBBBStrings(data);
                populatePixelStringOutputs(data)
            });
        } else {
            var defaultData = {};
            defaultData.channelOutputs = [];
            var output = {};
            output.type = MapPixelStringType($('#PixelStringSubType').val());
            output.subType = $('#PixelStringSubType').val();
            <?
            if (count($capes) > 0 && isset($capes[0]['pinoutVersion'])) {
                echo 'output.pinoutVersion = "' . $capes[0]['pinoutVersion'] . '";';
            } else {
                ?>
                output.pinoutVersion = "1.x";
                <?
            }
            ?>
            defaultData.channelOutputs.push(output);
            populatePixelStringOutputs(defaultData);
        }
        displayCapeLimits();
    }

    //get uploaded xLights models:
    <?
    define("xLights_MODELS", $mediaDirectory . "/upload/xlights_rgbeffects.xml");
    $models_err = "";
    clearstatcache(true); // is this needed?
    $models_json = "";
    if (file_exists(xLights_MODELS)) {
        $models_str = file_get_contents(xLights_MODELS);
    } else {
        $models_str = "";
    }
    if ($models_str == "") {
        $models_err = "xlights_rgbeffect.xml not found.  Please upload it from your xLights folder.";
    } else {
        $sv_errh = libxml_use_internal_errors(true); //enable user error handling
        $models_xml = simplexml_load_string($models_str);
        if (!$models_xml) {
            foreach (libxml_get_errors() as $error) {
                $models_err = $models_err . "\n" . $error;
            }
        }

        libxml_clear_errors();
        libxml_use_internal_errors($sv_errh);
        $models_json = json_encode($models_xml);
    }
    if (!$models_json || $models_json == "") {
        $models_json = "{}";
    }

    ?>
    const xlmodels = <? echo $models_json; ?>;
    const xlmodels_err = "<? echo $models_err; ?>";
    //xLights removed the generic parm1/parm2/parm3 model attributes in favor of
    //per-model-type named attributes.  Older show folders still carry parm2, so try
    //the named attributes first and fall back.  Matching on the attribute name rather
    //than DisplayAs is deliberate: the same xLights change also split combined values
    //("Tree 360") into a base plus a modifier ("Tree" + TreeDegrees), so a DisplayAs
    //lookup table would need maintaining in two places.  These are the names that
    //replaced parm2 specifically, so the pixel count matches what parm2 used to give.
    const XL_PARM2_NAMES = ["NodesPerString", "NodesPerArch", "NodesPerCane", "NodesPerArm", "CubeHeight", "SideNodes", "CustomHeight"];

    function xlNodeCount(attrs) {
        //a custom model carries its node layout directly
        if (attrs.CustomModel)
            return attrs.CustomModel.split(/[;,]/).filter(node => node !== "").length;

        for (const name of XL_PARM2_NAMES)
            if (attrs[name])
                return +attrs[name];

        return attrs.parm2 ? +attrs.parm2 : 0; //pre-rename show folders
    }

    //xlate xLights models into Pixel Strings:
    function importStrings() {
        const outtype = $('#PixelStringSubType').val(); //"DPI24Hat"
        const driver = MapPixelStringType(outtype); //"DPIPixel"
        if (xlmodels_err) { alert(xlmodels_err); return; }
        xlmodels.models.model
            .map((model, inx) => {
                const attrs = model["@attributes"];
                const name = attrs.name;
                const starch = +attrs.StartChannel.replace(/![^:]+:/, "");
                const numpx = xlNodeCount(attrs);
                return Object.assign(model, { inx, attrs, name, starch, numpx });
            })
            .sort((lhs, rhs) => lhs.starch - rhs.starch)
            .forEach(model => {
                const ctlr = (model.ControllerConnection || {})["@attributes"] || {};
                const [port, protocol, order, maxbr] = [ctlr.Port || model.inx, ctlr.protocol || "ws2811", ctlr.colorOrder || "RGB", ctlr.brightness || 100];
                //	console.log("import model", {outtype, driver, protocol, name: model.name, starch: model.starch, numpx: model.numpx, port, order, maxbr});
                for (let substr = 0; ; ++substr) { //populate blank or create new string
                    const rid = rowid(driver, 0, port - 1, substr);
                    let row = $('#' + rid);
                    if (!row.length && substr) { //create new substring
                        addVirtualString($('#' + rowid(driver, 0, port - 1, substr - 1)).find(".vsPixelCount"));
                        row = $('#' + rid);
                    }
                    if (!row.length) throw "can't find row " + rid;
                    if (+row.find(".vsPixelCount").val() || 0) continue; //skip populated strings
                    setRowData(row,
                        protocol, //row.find('.vsProtocol').val(),
                        model.name,
                        model.starch,
                        model.numpx,
                        1, //row.find('.vsGroupCount').val(),
                        "0", //"Forward", //row.find('.vsReverse').val(),
                        order, //row.find('.vsColorOrder').val(),
                        0, //row.find('.vsStartNulls').val(),
                        0, //row.find('.vsEndNulls').val(),
                        0, //row.find('.vsZigZag').val(),
                        maxbr.toString(),
                        1.0); //row.find('.vsGamma').val());
                    //            const paranoid = row.find('.vsPixelCount').val();
                    //            if (paranoid != model.numpx) throw "update pixelCount failed: " + typeof(paranoid) + " " + JSON.stringify(paranoid) + " " + typeof row.find(".vsPixelCount") + " " + JSON.stringify(row.find(".vsPixelCount"));
                    return;
                }
            });
        $(window).trigger('resize'); //kludge: force table to repaint
    }

    function loadPixelStringOutputs() {
        var defaultData = {};
        defaultData.channelOutputs = [];
        var output = {};
        output.type = DEFAULT_STRING_DRIVER;
        <?
        if (isset($capes["F8-B"])) {
            echo 'output.subType = "F8-B";';
        } else if (count($capes) > 0) {
            echo 'output.subType = "' . $capes[0]['name'] . '";';
            if (isset($capes[0]['pinoutVersion'])) {
                echo 'output.pinoutVersion = "' . $capes[0]['pinoutVersion'] . '";';
            } else {
                echo 'output.pinoutVersion = "1.x";';
            }
            if (isset($capes[0]['driver'])) {
                echo "output.type = \"" . $capes[0]['driver'] . "\";";
            }
        } else {
            echo 'output.subType = "";';
            echo 'output.pinoutVersion = "1.x";';
        }
        ?>
        defaultData.channelOutputs.push(output);


        <? if ($settings['BeaglePlatform']) { ?>
            var output = {};
            output.type = 'BBBSerial';
            <?
            if (count($capes) == 0 || isset($capes["F8-B"])) {
                echo 'output.subType = "F8-B";';
            } else {
                echo 'output.subType = "' . $capes[0]['name'] . '";';
                if (isset($capes[0]['pinoutVersion'])) {
                    echo 'output.pinoutVersion = "' . $capes[0]['pinoutVersion'] . '";';
                }
            }
            ?>
            output.subType = 'off';
            defaultData.channelOutputs.push(output);
        <? } ?>

        // The defaults drawn first have the cape disabled and no strings, so
        // Save stays off until the saved config replaces them (issue #3124).
        $('#savePixelStringsButton').prop('disabled', true);
        populatePixelStringOutputs(defaultData);
        $.getJSON("api/channel/output/" + PIXEL_STRING_FILE_NAME, function (data) {
            ValidateBBBStrings(data);
            populatePixelStringOutputs(data)
            displayCapeLimits();
            $('#savePixelStringsButton').prop('disabled', false);
        }).fail(function (jqXHR) {
            if (jqXHR.status == 404) {
                // Nothing saved yet (new cape, Reset Config): the defaults are the config.
                $('#savePixelStringsButton').prop('disabled', false);
                return;
            }
            $.jGrowl("Unable to load the Pixel String configuration, so Save is disabled to keep it from being overwritten.  Click Revert to try again.", { themeState: 'danger', sticky: true });
        });
    }
    function savePixelStringOutputs() {
        if (!sanityCheckOutputs()) {
            alert('Errors found, please check highlighted cells for issues.  Warnings are highlighted in orange and Errors in red.');
            return;
        }

        var postData = getPixelStringOutputJSON();

        <? if ($settings['BeaglePlatform']) { ?>
            postData = addSerialOutputJSON(postData);
        <? } ?>

        $.post("api/channel/output/" + PIXEL_STRING_FILE_NAME, JSON.stringify(postData)).done(function (data) {
            $.jGrowl("Pixel String Output Configuration Saved", { themeState: 'success' });
            common_ViewPortChange();

            // Auto-disable testing mode when output configs change
            if (typeof disableTestModeIfActive === 'function') {
                disableTestModeIfActive();
            }
        }).fail(function () {
            DialogError("Save Pixel String Outputs", "Save Failed");
        });
    }


    function populateCapeList() {
        var select = document.getElementById("PixelStringSubType");
        var option;
        <?
        foreach ($capes as $x => $x_value) {
            ?>
            option = document.createElement("option");
            option.text = '<? print_r($x_value["longName"]) ?>';
            option.value = '<? print_r($x_value["name"]) ?>';
            select.appendChild(option);
            <?
        }
        ?>
    }

    function pinTableHeader() {
        var zp = $.Zebra_Pin($('#PixelString thead'), {
            contained: true,
            top_spacing: zebraPinSubContentTop,
            onPin: function (scroll, $element) {
                var hrow = $('#PixelString thead.Zebra_Pin tr:first');
                var drow = $('#PixelString tbody tr:nth-child(2)');
                for (var i = 1; i <= hrow.find('th').length; i++) {
                    hrow.find('th:nth-child(' + i + ')').css('width', drow.find('td:nth-child(' + i + ')').outerWidth());
                }
            }
        });
    }

    $(document).ready(function () {
        <?
        if (
            (isset($settings['cape-info'])) &&
            ((in_array('all', $currentCapeInfo["provides"])) ||
                (in_array('strings', $currentCapeInfo["provides"])))
        ) {
            ?>
            if (currentCapeName != "" && currentCapeName != "Unknown") {
                $('.capeNamePixels').html(currentCapeName);
                $('.capeTypeLabel').html("Cape Config");
            }
            <?
        }
        ?>

        $.get('/api/gpio')
            .done(data => selected_string_details.gpio = data)
            .fail(err => $.jGrowl('Error: Unable to retrieve GPIO pin info.', { themeState: 'danger' }));
        populateCapeList();
        // Follow whatever pixel test fppd reports as running (from any tab or
        // device), so the dropdown never reads "Off" over a live test.
        if (typeof SyncTestModeSelect === 'function') {
            SyncTestModeSelect('PixelTestPatternType', ['BBB Pixel Strings', 'DPI Pixels']);
        }
        if (typeof OnSystemStatusChange === 'function') {
            OnSystemStatusChange(function () { ApplyPixelTestPortsFromStatus(false); });
        }
        loadPixelStringOutputs();
        // keep the max-fps estimate live as color order / null nodes / etc. change
        $('#PixelString').on('change', 'input, select', CalculatePixelStringMaxFPS);
        // recompute when the Strings tab is opened (data is fully loaded by then)
        $('#stringTab-tab').on('shown.bs.tab', CalculatePixelStringMaxFPS);
    });

</script>

<div id='tab-PixelString'>
    <div id='divPixelString'>

        <div class="row tableTabPageHeader capeTypeRow">
            <div class="col-md">
                <h2><span class='capeNamePixels'>String Capes</span> </h2>
            </div>
            <div class="col-md-auto ml-lg-auto">
                <div class="form-actions">

                    <?
                    if (!isset($settings['cape-info']) || !isset($settings['cape-info']['name']) || file_exists($mediaDirectory . '/config/cape-eeprom.bin')) {
                        $eepromFile = "/home/fpp/media/tmp/eeprom.bin";
                        if (file_exists($eepromFile)) {
                            echo "<input type='button' class='buttons' onClick='downloadEEPROM();' value='Download/Install EEPROM'>\n";
                        }
                        if (file_exists($mediaDirectory . '/config/cape-eeprom.bin')) {
                            echo "<input type='button' class='buttons' onClick='showVirtualEEPROMSelect();' value='Change Virtual EEPROM'>\n";
                        } else {
                            echo "<input type='button' class='buttons' onClick='showVirtualEEPROMSelect();' value='Install Virtual EEPROM'>\n";
                        }
                    }

                    if (isset($settings['cape-info'])) {

                        echo "<input type='button' class='buttons' onClick='loadPixelStringOutputs();' value='Revert'>\n";
                        echo "<input type='button' id='cloneStringButton' class='buttons' style='display: none;' onClick='cloneSelectedString();' value='Clone String'>\n";
                        if (file_exists($mediaDirectory . "/upload/xlights_rgbeffects.xml")) {
                            echo "<input type='button' class='buttons' onClick='importStrings();' value='Import Strings'>\n";
                        }
                        // Off until loadPixelStringOutputs() has the saved config: before
                        // that the page shows its defaults, and saving them wipes it.
                        echo "<input type='button' id='savePixelStringsButton' class='buttons btn-success ms-1' onClick='savePixelStringOutputs();' value='Save' disabled>\n";
                    }
                    ?>
                </div>
            </div>
        </div>
        <div class="backdrop tableOptionsForm capeEEPROMRow" style='display: none;'>
            <div class="row">
                <div class="col-md-auto">
                    <div>
                        <b>Virtual EEPROM:</b>
                        <select id='virtualEEPROM'>
                            <option value=''>-- Choose a Virtual EEPROM --</option>
                            <?
                            $virtName = '';
                            if (file_exists('/home/fpp/media/config/cape-eeprom.bin')) {
                                $edata = file_get_contents('/home/fpp/media/config/cape-eeprom.bin');
                                $virtName = unpack('a26', substr($edata, 6, 26));
                            }

                            $files = scandir($virtualEEPROMDir);
                            foreach ($files as $file) {
                                // Most of the eeproms don't work on pi 5
                                if (str_contains($settings["SubPlatform"], "Raspberry Pi 5") || str_contains($settings["SubPlatform"], "Raspberry Pi Compute Module 5")) {
                                    if (str_contains($file, "spixels") || str_contains($file, "rPi-")) {
                                        // Skip spixels and rPi- eeproms on pi 5 as they won't work
                                        continue;
                                    }
                                }

                                if (preg_match('/-eeprom.bin$/', $file)) {
                                    $base = preg_replace('/-eeprom.bin/', '', $file);

                                    if ($virtName != '') {
                                        $edata = file_get_contents($virtualEEPROMDir . '/' . $file);
                                        $tmpName = unpack('a26', substr($edata, 6, 26));
                                        if ($virtName == $tmpName) {
                                            $selected = 'selected';
                                        } else {
                                            $selected = '';
                                        }

                                    } else {
                                        $selected = ($base == 'PiHat') ? 'selected' : '';
                                    }
                                    printf("<option value='$virtualEEPROMDir/$file' %s>$base</option>\n", $selected);
                                }
                            }
                            ?>
                        </select>
                        &nbsp;
                        <? if (file_exists('/home/fpp/media/config/cape-eeprom.bin')) { ?>
                            <input type='button' class='buttons' value='Remove Existing' onClick='RemoveVirtualEEPROM();'>
                        <? } ?>
                        <input type='button' class='buttons' value='Cancel' onClick='cancelVirtualEEPROMSelect();'>
                        <input type='button' class='buttons btn-success' value='Install' onClick='InstallFirmware();'>
                        <? if (file_exists('/home/fpp/media/config/cape-eeprom.bin')) { ?>
                            <br><br>
                            <h3>Warning, changing or removing the virtual EEPROM will clear any current string configuration
                                information and may trigger a reboot.</h3>
                        <? } ?>
                    </div>
                </div>
            </div>
        </div>
        <div class="backdrop tableOptionsForm capeTypeRow" <? if (!isset($settings['cape-info'])) {
            echo " style='display: none;'";
        }
        ?>>
            <div class="row">
                <div class="col-md-auto">
                    <div class="backdrop-dark form-inline enableCheckboxWrapper">

                        <div><b>Enable <span class='capeNamePixels'>String Cape</span>:</b></div>
                        <div><input id='PixelString_enable' type='checkbox'></div>

                    </div>
                </div>
                <div class="col-md-auto form-inline">
                    <div><b><span class='capeTypeLabel'>Cape Type</span>:&nbsp;</b></div>
                    <div><select id='PixelStringSubType' onChange='PixelStringSubTypeChanged();' <? if (isset($settings['cape-info']) && isset($settings['cape-info']['capeTypeTip'])) { ?>
                                title="<?= $settings['cape-info']['capeTypeTip'] ?>" <? } ?>></select><span
                            id='PixelStringSubTypeSpan'> </span></div>

                </div>
                <div class="col-md-auto form-inline">
                    <div><b id='versionTag'>Version: </b></div>
                    <div><select id='PixelStringSubTypeVersion'>
                            <option value='1.x'>1.x</option>
                            <option value='2.x'>2.x</option>
                            <option value='3.x'>3.x</option>
                        </select>
                    </div>
                </div>
                <div class="col-md-auto form-inline">
                    <div id="BBPixelTiming">
                        <b>Pixel Timing:</b>
                        <select id='PixelStringPixelTiming'>
                            <option value="0">Normal (ws281x)</option>
                            <option value="1">Slow (1903)</option>
                        </select>
                        <!-- BBShiftString takes its bit cell at runtime, so it
                             offers the real timing groups instead of the two
                             compiled ones above.  Options are filled from
                             PIXEL_TIMING_GROUPS. -->
                        <select id='PixelStringTimingGroup' class='d-none' onChange='PixelStringTimingGroupChanged();'></select>
                    </div>
                </div>

                <!-- Elastic: see .pixelStringHeaderNote in fpp.css. -->
                <div class="col-auto form-inline d-flex align-items-center justify-content-end pixelStringHeaderNote">
                    <small id="pixelStringMaxFPS" class="text-muted text-end"></small>
                </div>

                <div class="col-md-auto form-inline ms-auto">
                    <div id="PixelTestPatternDiv">
                        <b>Testing:</b>
                        <select id='PixelTestPatternType' class='form-select d-inline-block w-auto align-middle ms-1' onchange='SetPixelTestPattern();'>
                            <option value='0'>Off</option>
                            <option value='1'>Port Number</option>
                            <option value='2'>Pixel Count by Port</option>
                            <option value='3'>Pixel Count by String</option>
                            <option value='4'>Red Fade</option>
                            <option value='5'>Green Fade</option>
                            <option value='6'>Blue Fade</option>
                            <option value='7'>White Fade</option>
                        </select>
                        <small id='PixelTestPortsNote' class='text-muted ms-1' title='Only the ticked ports show the test.'></small>
                    </div>
                </div>
            </div>
        </div>
        <div id='divPixelStringData' class='capeTypeRow' <? if (!isset($settings['cape-info'])) {
            echo " style='display: none;'";
        }
        ?>>
            <div>
                <span id="pixel-string-details" class="text-muted text-start d-block" style="float: left;"></span>
                <small class="text-muted text-end pt-2 d-block">
                    Press F2 to auto set the start channel on the next row.<br>
                    <span class='capeNotes' style='display: none;'><a href='#capeNotes'>View Cape Configuration
                            Notes</a><br></span>
                    <span id='capeWarningsSpan' style='display: none;'><a href='#'
                            onClick='ToggleCapeLicenseWarningVisibility();' class='warning-text'>View Cape
                            Warnings</a><br></span>
                </small>

                <div id='capeLimits' class='alert alert-danger' style='display: none;'></div>
                <div id='capeWarningsDiv' class='alert alert-info' style='display: none;'>
                    <input type='button' class='buttons btn-success' value='Hide'
                        onClick="ToggleCapeLicenseWarningVisibility();" style='float: right;'>
                    <span id='capeWarningsMessage'></span>
                </div>

                <div id='bankSliderDiv' style='display: none;'>
                    <b>This cape config uses banks of outputs which share max pixel counts.</b>
                    <table>
                        <tr>
                            <td><b>Bank 1 Size:</b></td>
                            <td id='bank1Size'>0</td>
                            <td style='width: 50px;'></td>
                            <td class='bank2Class'><b>Bank 2 Size:</b></td>
                            <td id='bank2Size' class='bank2Class'>0</td>
                            <td style='width: 50px;'></td>
                            <td class='bank3Class' style='display: none;'><b>Bank 3 Size:</b></td>
                            <td id='bank3Size' class='bank3Class' style='display: none;'>0</td>
                        </tr>
                    </table>
                    <div id='bankSlider'></div>
                </div>

                <div id='pixelOutputs'>
                    <div class='fppTableWrapper'>
                        <div class='fppTableContents fppFThScrollContainer' role='region' aria-labelledby='PixelString'
                            tabindex='0'>
                            <table id='PixelString' class='fppSelectableRowTable fppStickyTheadTable'>
                                <thead>
                                    <tr>
                                        <th>Port</th>
                                        <th class='pixelProtocolCell'>Protocol</th>
                                        <th class='pixelVStringCell'>&nbsp;</th>
                                        <th>Description</th>
                                        <th>Start<br>Channel</th>
                                        <th>Pixel<br>Count</th>
                                        <th>Group<br>Count</th>
                                        <th>End<br>Channel</th>
                                        <th>Direction</th>
                                        <th>Color<br>Order</th>
                                        <th>Start<br>Nulls</th>
                                        <th>End<br>Nulls</th>
                                        <th>Zig<br>Zag</th>
                                        <th>Bright-<br>ness</th>
                                        <th>Gamma</th>
                                        <th class='pixelTestPortCell' title='Ports to test. Choosing a Testing pattern with none ticked ticks them all.'>Test<br><input type='checkbox' class='form-check-input' id='PixelTestPortAll' aria-label='Test all ports' onchange='PixelTestPortAllChanged();'></th>
                                    </tr>
                                </thead>
                                <tbody>
                                    <!-- skeleton table framework for floatThead to work - actual html within tbody here loaded during page load -->
                                </tbody>
                            </table>
                            <b>Mouse over the Port Number for additional Port details.</b><br>
                        </div>
                    </div>
                </div>

                <br>
                <div id='BBBSerialOutputs'>
                    <table>

                        <tr id='BBBSerialSelect'>
                            <td><b>Serial Mode:</b></td>
                            <td><select id='BBBSerialMode' onChange='BBB48SerialTypeChanged();'>
                                    <option value='off'>Disabled</option>
                                    <option value='DMX'>DMX</option>
                                    <option value='Pixelnet'>Pixelnet</option>
                                </select>
                            </td>
                            <td>&nbsp;</td>
                            <td>
                                <div id="DMXNumChannelOutput">Num&nbsp;DMX&nbsp;Channels:&nbsp;<input
                                        id='BBBSerialNumDMXChannels' size='6' maxlength='6' value='512'></div>
                            </td>
                        </tr>
                    </table>
                    <div class='fppTableWrapper fppTableWrapperAsTable hidden'>
                        <div class='fppTableContents serialOutputContents' role="region"
                            aria-labelledby="BBBSerial_Output" tabindex="0">
                            <table ports='8' id='BBBSerial_Output' class="fppSelectableRowTable">
                                <thead>
                                    <tr>
                                        <th>#</th>
                                        <th>Start<br>Channel</th>
                                    </tr>
                                </thead>
                                <tbody>
                                    <tr id='BBBSerialOutputRow1'>
                                        <td>1</td>
                                        <td><input id='BBBSerialStartChannel1' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow2'>
                                        <td>2</td>
                                        <td><input id='BBBSerialStartChannel2' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow3'>
                                        <td>3</td>
                                        <td><input id='BBBSerialStartChannel3' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow4'>
                                        <td>4</td>
                                        <td><input id='BBBSerialStartChannel4' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow5'>
                                        <td>5</td>
                                        <td><input id='BBBSerialStartChannel5' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow6'>
                                        <td>6</td>
                                        <td><input id='BBBSerialStartChannel6' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow7'>
                                        <td>7</td>
                                        <td><input id='BBBSerialStartChannel7' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                    <tr id='BBBSerialOutputRow8'>
                                        <td>8</td>
                                        <td><input id='BBBSerialStartChannel8' type='number' min='1'
                                                max='<?= FPPD_MAX_CHANNELS ?>' value='1'></td>
                                    </tr>
                                </tbody>
                            </table>
                        </div>
                    </div>
                </div>
            </div>
        </div>

    </div>
</div>
<div id='capeWarningsMessageBottom' class='capeTypeRow' style='display: none;'></div>
<a name='capeNotes'></a>
<span class='capeNotes capeTypeRow' style='display: none;'><b>Cape Configuration Notes:</b><br></span>
<span class='capeNotes capeTypeRow' id='capeNotes' style='display: none;'></span>