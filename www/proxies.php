<!DOCTYPE html>
<html lang="en">

<head>
    <?php
    include 'common/htmlMeta.inc';
    require_once 'config.php';
    include 'common/menuHead.inc';
    require_once "common.php";

    // Temp function to help migrate old configs prior to fpp v9:
    function MigrateOldProxiesIfNeeded()
    {
        global $settings;
        $mediaDirectory = $settings['mediaDirectory'];
        $oldFile = "$mediaDirectory/config/proxies";
        $newFile = "$mediaDirectory/config/proxy-config.conf";
        $renamedFile = "$mediaDirectory/config/proxies-safetodelete";

        // Check if old proxies file exists and new config is empty
        if (file_exists($oldFile) && (filesize($newFile) == 0 || trim(file_get_contents($newFile)) === "")) {
            $lines = file($oldFile, FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES);
            $filtered = [];
            $skipPatterns = [
                '/^RewriteEngine on$/',
                '/^RewriteBase \/proxy\/$/',
                '/^RewriteCond %{HTTP:Upgrade}     "websocket" \[NC\]$/',
                '/^RewriteCond %{HTTP:Connection}  "Upgrade" \[NC\]$/',
                '/^RewriteRule \^\(.*\)\/\(.*\)\$ "ws:\/\/\$1\/\$2" \[P\]$/',
                '/^RewriteRule \^\(.*\)\/\(.*\)\$  http:\/\/\$1\/\$2  \[P,L\]$/',
                '/^RewriteRule \^\(.*\)\$  \$1\/  \[R,L\]$/'
            ];
            foreach ($lines as $line) {
                $skip = false;
                foreach ($skipPatterns as $pattern) {
                    if (preg_match($pattern, $line)) {
                        $skip = true;
                        break;
                    }
                }
                if (!$skip) {
                    $filtered[] = $line;
                }
            }
            file_put_contents($newFile, implode("\n", $filtered) . "\n");
            // Rename the old proxies file instead of deleting
            rename($oldFile, $renamedFile);
        }
    }
    //run straight away
    MigrateOldProxiesIfNeeded();




    ?>
    <script type="text/javascript" src="js/validate.min.js?ref=<?= filemtime('js/validate.min.js'); ?>"></script>

    <style>
        .pendingDhcpProxy {
            background-color: #fff3cd !important;
            color: darkred !important;
        }
    </style>



    <title><? echo $pageTitle; ?></title>
</head>

<body>

    <script language="Javascript">



        let initialProxiesState = [];

        function getCurrentProxiesState() {
            let state = [];
            $(".proxyRow").each(function () {
                let ip = $(this).find(".ipaddress").val() || "";
                let desc = $(this).find(".description").val() || "";
                state.push({ host: ip, description: desc });
            });
            return state;
        }

        function proxiesStateChanged() {
            let current = getCurrentProxiesState();
            if (current.length !== initialProxiesState.length) return true;
            for (let i = 0; i < current.length; i++) {
                if (current[i].host !== initialProxiesState[i].host ||
                    current[i].description !== initialProxiesState[i].description) {
                    return true;
                }
            }
            return false;
        }

        function UpdateLink(row) {
            var val = document.getElementById('ipRow' + row).value;
            var proxyLink = "";
            if (!(isValidHostname(val) || isValidIpAddress(val))) {
                proxyLink = "Must be either valid IP address or Valid Hostname"
            } else {
                <? if (!$settings['hideExternalURLs']) { ?>
                    proxyLink = "<a href='proxy/" + val + "'>" + val + "</a>";
                <? } ?>
            }
            document.getElementById('linkRow' + row).innerHTML = proxyLink;
        }

        function AddNewProxy() {
            var currentRows = $("#proxyTable > tbody > tr").length

            $('#proxyTable tbody').append(
                "<tr id='row'" + currentRows + " class='fppTableRow proxyRow' tabindex='0'>" +
                "<td>" + (currentRows + 1) + "</td>" +
                "<td><input id='ipRow" + currentRows + "' class='ipaddress' type='text' size='40' oninput='UpdateLink(" + (currentRows) + ")'></td>" +
                "<td><input id='descRow" + currentRows + "' class='description' type='text' size='40' oninput='UpdateLink(" + (currentRows) + ")' value=''></td>" +
                "<td id='linkRow" + currentRows + "'> </td>" +
                "</tr>");

            checkProxiesDirty();
            float_fppStickyThead();
        }

        function AddProxyForHost(host, description = "") {
            var currentRows = $("#proxyTable > tbody > tr").length

            $('#proxyTable tbody').append(
                "<tr id='row'" + currentRows + " class='fppTableRow proxyRow' tabindex='0'>" +
                "<td>" + (currentRows + 1) + "</td>" +
                "<td><input id='ipRow" + currentRows + "' class='ipaddress' type='text' size='40' oninput='UpdateLink(" + (currentRows) + ")' value='" + EscapeHtmlAttr(host) + "'></td>" +
                "<td><input id='descRow" + currentRows + "' class='description' type='text' size='40' oninput='UpdateLink(" + (currentRows) + ")' value='" + EscapeHtmlAttr(description) + "'></td>" +
                "<td id='linkRow" + currentRows + "'>" +
                <? if (!$settings['hideExternalURLs']) { ?>
                    "<a target='_blank' href='proxy/" + host + "'>" + host + "</a>" +
                <? } ?>
                "</td></tr>");
        }

        function AddProxyForDHCPHost(host, description = "") {
            var currentRows = $("#DHCPproxyTable > tbody > tr").length;

            let descCellId = "dhcpDesc_" + host.replace(/\./g, "_");

            $("#DHCPproxyTable tbody").append(
                "<tr class=''>" +
                "<td>" + (currentRows + 1) + "</td>" +
                "<td>&nbsp;&nbsp;&nbsp;" + host + "</td>" +
                "<td id='" + descCellId + "'>&nbsp;&nbsp;&nbsp;" + EscapeHtml(description) + "</td>" +
                "<td>" +
                <? if (!$settings['hideExternalURLs']) { ?>
                    "<a target='_blank' href='proxy/" + host + "/'>" + host + "</a>" +
                <? } ?>
                "</td></tr>"
            );
        }

        // Name a DHCP client that didn't answer as an FPP: the type and name
        // MultiSync has for it, else the description saved for it, if any.
        function DescribeDHCPClient(proxy, multiSyncRequest) {
            multiSyncRequest.always(function (data, status) {
                // fppd may be stopped: carry on without its list
                var systems = (status === 'success' && data && data.systems) || [];
                // An address that changed hands or name is listed once for each,
                // until the old one times out: the newest is the best guess.
                var newest = null;
                systems.forEach(function (s) {
                    if (s.address === proxy.host && (!newest || s.lastSeen >= newest.lastSeen)) {
                        newest = s;
                    }
                });

                var cell = $("#dhcpDesc_" + proxy.host.replace(/\./g, "_"));
                // typeId 0 is a device MultiSync could not identify
                if (newest && newest.typeId > 0) {
                    var name = newest.hostname;
                    cell.text("DHCP (" + newest.type +
                        (name && name !== proxy.host ? ": " + name : "") + ")");
                } else if (!(proxy.description || '').trim()) {
                    cell.text("DHCP - not identified");
                }
            });
        }

        function RenumberColumns(tableName) {
            var id = 1;
            $('#' + tableName + ' tbody tr').each(function () {
                $this = $(this);
                $this.find("td:first").html(id);
                id++;
            });
        }

        function DeleteSelectedProxy() {
            if (tableInfo.selected >= 0) {
                $('#proxyTable tbody tr:nth-child(' + (tableInfo.selected + 1) + ')').remove();
                tableInfo.selected = -1;
                SetButtonState("#btnDelete", "disable");
                RenumberColumns("proxyTable");
            }
            checkProxiesDirty();
            float_fppStickyThead();
        }

        function showSaveAlertIcon() {
            //console.log("Showing Save Alert Icon");
            if ($("#btnSave .save-alert-icon").length === 0) {
                $("#btnSave").prepend('<span class="save-alert-icon" style="color:white;margin-right:5px;"><i class="fas fa-exclamation-triangle"></i></span>');
                //$("#btnSave").addClass("fas fa-exclamation-triangle");
            }
        }

        function hideSaveAlertIcon() {
            //console.log("Hiding Save Alert Icon");
            $("#btnSave .save-alert-icon").remove();
        }


        function SetProxies() {
            //console.log("Setting Proxies");
            var formStr = "<form action='proxies.php' method='post' id='proxyForm'>";

            var json = new Array();

            if ($(".proxyRow").length == 0) {
                $.ajax({
                    url: 'api/proxies',
                    type: 'DELETE',
                    async: true,
                    dataType: 'json',
                    success: function (data) {
                        $.jGrowl('All proxies removed successfully', { themeState: 'success' });
                        location.reload();
                    },
                    error: function () {
                        $.jGrowl('Error: Failed to remove all proxies', { themeState: 'danger' });
                    }
                });
            } else {
                $(".proxyRow").each(function () {
                    var ip = $(this).find(".ipaddress").val();
                    if (ip === undefined || ip === null || ip === '') { ip = ""; }
                    if (isValidHostname(ip) || isValidIpAddress(ip)) {
                        var desc = $(this).find(".description").val();
                        if (desc === undefined || desc === null || desc === '') {
                            desc = "";
                        }
                        json.push({
                            "host": ip,
                            "description": desc
                        });
                    }
                });
                console.log("Proxies to send:", json);
                $.ajax({
                    url: 'api/proxies',
                    type: 'POST',
                    async: true,
                    dataType: 'json',
                    contentType: 'application/json',
                    data: JSON.stringify(json, null, 2),
                    success: function (data) {
                        $.jGrowl('All proxies saved successfully', { themeState: 'success' });
                        initialProxiesState = getCurrentProxiesState();
                        hideSaveAlertIcon();
                        location.reload();
                    },
                    error: function () {
                        $.jGrowl('Error: Failed to save all proxies', { themeState: 'danger' });
                    }
                });
            }
        }

        function checkProxiesDirty() {
            if (proxiesStateChanged()) {
                showSaveAlertIcon();
            } else {
                hideSaveAlertIcon();
            }
        }

        var tableInfo = {
            tableName: "proxyTable",
            selected: -1,
            enableButtons: ["btnDelete"],
            disableButtons: []
        };

        $(document).ready(function () {

            SetupSelectableTableRow(tableInfo);

            $.ajax({
                url: 'api/proxies',
                type: 'GET',
                async: true,
                dataType: 'json',
                success: function (data) {
                    proxyInfos = data;
                    for (var i = 0; i < proxyInfos.length; i++) {
                        if (proxyInfos[i].dhcp) {
                            AddProxyForDHCPHost(proxyInfos[i].host, proxyInfos[i].description);
                        } else {
                            AddProxyForHost(proxyInfos[i].host, proxyInfos[i].description);
                        }
                    }

                    var multiSyncRequest = null;
                    for (var i = 0; i < proxyInfos.length; i++) {
                        if (proxyInfos[i].dhcp) {
                            multiSyncRequest = multiSyncRequest || $.getJSON('api/fppd/multiSyncSystems');
                            (function (proxy) {
                                let ip = proxy.host;
                                let descCellId = "dhcpDesc_" + ip.replace(/\./g, "_");
                                $.ajax({
                                    url: "proxy/" + ip + "/api/system/info",
                                    type: "GET",
                                    dataType: "json",
                                    success: function (data) {
                                        if (data && data.HostName) {
                                            let cell = $("#" + descCellId);
                                            // Set Description for DHCP
                                            cell.text("DHCP (FPP Instance: " + data.HostName + ")");
                                        } else {
                                            DescribeDHCPClient(proxy, multiSyncRequest);
                                        }
                                    },
                                    error: function () {
                                        // Set Description when not FPP
                                        DescribeDHCPClient(proxy, multiSyncRequest);
                                    }
                                });
                            })(proxyInfos[i]);
                        }
                    }
                    initialProxiesState = getCurrentProxiesState();

                    // Rows were populated asynchronously after the sticky thead was
                    // first floated on the (then empty) table, so re-float now that the
                    // real rows exist to avoid a duplicated header until the first scroll.
                    float_fppStickyThead();
                },
                error: function () {
                    $.jGrowl('Error: Unable to get list of proxies', { themeState: 'danger' });
                }
            });
            $("#proxyTable").on("input", ".ipaddress, .description", checkProxiesDirty);

            const proxyTableBody = document.querySelector("#proxyTable tbody");
            if (proxyTableBody) {
                const observer = new MutationObserver(function (mutationsList, observer) {
                    // Check if any proxyRow was added or removed
                    let changed = false;
                    mutationsList.forEach(mutation => {
                        mutation.addedNodes.forEach(node => {
                            if (node.classList && node.classList.contains("proxyRow")) changed = true;
                        });
                        mutation.removedNodes.forEach(node => {
                            if (node.classList && node.classList.contains("proxyRow")) changed = true;
                        });
                    });
                    if (changed) checkProxiesDirty();
                });

                observer.observe(proxyTableBody, { childList: true });
            }
        });
    </script>


    <div id="bodyWrapper">
        <?php
        $activeParentMenuItem = 'status';
        include 'menu.inc'; ?>
        <div class="mainContainer">
            <div class="title">Proxied Hosts</div>
            <div class="pageContent">

                <div id="proxies" class="settings">

                    <div class="row tablePageHeader">
                        <div class="col-md">
                            <h2>Proxied Hosts (Manually Maintained)</h2>
                        </div>
                        <div class="col-md-auto ms-lg-auto">
                            <div class="form-actions">

                                <input type=button value='Delete' onClick='DeleteSelectedProxy();'
                                    data-btn-enabled-class="btn-outline-danger" id='btnDelete' class='disableButtons'>
                                <button type=button value='Add' onClick='AddNewProxy();'
                                    class='buttons btn-outline-success'><i class="fas fa-plus"></i> Add</button>
                                <button id="btnSave" type=button value='Save' onClick='SetProxies();'
                                    class='buttons btn-success ml-1'>Save</button>

                            </div>
                        </div>
                    </div>
                    <hr>

                    <div class="fppTableWrapper fppTableWrapperAsTable">
                        <div class='fppTableContents fppFThScrollContainer' role="region" aria-labelledby="proxyTable"
                            tabindex="0">
                            <table id="proxyTable" class="fppSelectableRowTable fppStickyTheadTable">
                                <thead>
                                    <tr>
                                        <th>#</td>
                                        <th>IP/HostName</td>
                                        <th>Description</td>
                                        <th>
                                            <? if (!$settings['hideExternalURLs']) { ?>
                                                Link
                                            <? } ?>
                                        </th>
                                    </tr>
                                </thead>
                                <tbody>
                                </tbody>
                            </table>
                        </div>
                    </div>


                    <div class="col-md">
                        <h2>DHCP Proxied Hosts (Auto Populated)</h2>
                    </div>


                    <div class="fppTableWrapper fppTableWrapperAsTable">
                        <div class='fppTableContents fppFThScrollContainer' role="region"
                            aria-labelledby="DHCPproxyTable" tabindex="0">
                            <table id="DHCPproxyTable" class="fppSelectableRowTable fppStickyTheadTable">
                                <thead>
                                    <tr>
                                        <th>#</td>
                                        <th>IP/HostName</td>
                                        <th>Description</td>
                                        <th>
                                            <? if (!$settings['hideExternalURLs']) { ?>
                                                Link
                                            <? } ?>
                                        </th>
                                    </tr>
                                </thead>
                                <tbody>
                                </tbody>
                            </table>
                        </div>
                    </div>

                    <div class="backdrop">
                        <b>Notes:</b>
                        <p>This is a list of ip/hostnames for which we can reach their HTTP configuration pages via
                            proxy through this FPP instance.
                        <p>
                        <p>For example, if this FPP instance is used as a wireless proxy to another e1.31 controller
                            where FPP communicates to the "show network" via the WIFI adapter and to the controller via
                            the ethernet adapter, you can put the IP address of the e1.31 controller here and access the
                            configuration pages by proxy without having to setup complex routing tables.
                        </p>
                    </div>
                </div>

            </div>
        </div>
        <?php include 'common/footer.inc'; ?>
    </div>



</body>

</html>