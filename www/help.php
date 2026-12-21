<!DOCTYPE html>
<html lang="en">

<head>
    <?php
    include 'common/htmlMeta.inc';
    require_once('config.php');
    require_once('common.php');

    $helpPages = array(
        'help/pixeloverlaymodels.php' => 'Real-Time Pixel Overlay Models'
    );

    include 'common/menuHead.inc'; ?>
    <meta http-equiv="Content-Type" content="text/html; charset=UTF-8" />
    <title><?php echo $pageTitle; ?></title>
</head>

<body>
    <div id="bodyWrapper">
        <?php
        $activeParentMenuItem = 'help';
        include 'menu.inc';
        // Not menu.inc's $externalLinkClass: its dropdown-item is nowrap,
        // and these long links pushed the page wider than a phone.
        $helpLinkClass = $settings["hideExternalURLs"] ? "hiddenExternalLink" : "";
        ?>
        <div class="mainContainer">

            <h1 class="title">Help</h1>
            <div class="pageContent">
                <h2>Get Help</h2>
                <div class="row">
                    <div class="col-sm-12 col-md-6 col-xl-4">
                        <h3>Places to get help</h3>
                        <div class="backdrop">
                            <ul class="no-bullets">
                                <li><a class="<?= $helpLinkClass ?> link-to-fpp-manual"
                                        href="https://added-by-javascript.net" target="_blank" rel="noopener noreferrer"><i
                                            class="fas fa-book"></i>
                                        FPP has an extensive manual - FPP Manual <i
                                            class="fas fa-external-link-alt external-link"></i></a></li>
                                <li><a class="<?= $helpLinkClass ?>"
                                        href="https://www.facebook.com/groups/1554782254796752" target="_blank"
                                        rel="noopener noreferrer"><i class="fas fa-comments"></i> Got a question? Join
                                        the FPP Facebook group <i class="fas fa-external-link-alt external-link"></i></a>
                                </li>
                                <li><a class="<?= $helpLinkClass ?>" href="https://falconchristmas.com/forum"
                                        target="_blank" rel="noopener noreferrer"><i class="fas fa-comments"></i> or the
                                        FPP Forums <i class="fas fa-external-link-alt external-link"></i></a></li>
                                <li><a class="<?= $helpLinkClass ?>" href="https://xlights.org/zoom/" target="_blank"
                                        rel="noopener noreferrer"><i class="fas fa-headphones"></i> Prefer to talk? Join
                                        the xLights Zoom room <i class="fas fa-external-link-alt external-link"></i></a>
                                </li>
                                <li><a class="<?= $helpLinkClass ?>"
                                        href="https://github.com/FalconChristmas/fpp/issues" target="_blank"
                                        rel="noopener noreferrer"><i class="fas fa-bug"></i> Need to log a bug? - Issue
                                        Tracker <i class="fas fa-external-link-alt external-link"></i></a></li>
                                <li><a href="javascript:void(0);" onClick="DisplayErrorReportDialog();"><i
                                            class="fas fa-file-archive"></i> Something not working? Build and send a
                                        Diagnostic Report <span
                                            class="badge bg-body text-primary-emphasis border border-primary-subtle fw-normal ms-1">F8</span></a>
                                </li>
                            </ul>
                        </div>
                    </div>

                    <div class="col-sm-12 col-md-6 col-xl-4">
                        <h3>FPP API</h3>
                        <div class="backdrop">
                            <ul class="no-bullets">
                                <li>
                                    <a class="dropdown-item" href="/api/"><i class="fas fa-plug"></i> REST API
                                        Help</a>
                                </li>
                                <li>
                                    <a class="dropdown-item" href="commandhelp.php"><i class="fas fa-cubes"></i> FPP
                                        Commands Help</a>
                                </li>
                            </ul>
                        </div>
                    </div>

                    <div class="col-sm-12 col-md-6 col-xl-4">
                        <h3>Specific Topics</h3>
                        <div class="backdrop">
                            <ul>
                                <li><a href='javascript:void(0);'
                                        onClick="helpPage='help/backup.php'; DisplayHelp();">Backup & Restore</a></li>
                                <li><a href='javascript:void(0);'
                                        onClick="helpPage='help/channeloutputs.php'; DisplayHelp();">Channel
                                        Outputs</a></li>
                                <li><a href='javascript:void(0);'
                                        onClick="helpPage='help/dropdown-filter.php'; DisplayHelp();">Filtering Long
                                        Dropdowns</a></li>
                                <li><a href='javascript:void(0);' onClick="helpPage='help/gpio.php'; DisplayHelp();">GPIO
                                        Input Triggers</a></li>
                                <li><a href='javascript:void(0);' onClick="helpPage='help/mqtt.php'; DisplayHelp();">MQTT
                                        Integration</a></li>
                                <li><a href='javascript:void(0);'
                                        onClick="helpPage='help/networkconfig.php'; DisplayHelp();">Network Config</a>
                                </li>
                                <li><a href='javascript:void(0);'
                                        onClick="helpPage='help/outputprocessors.php'; DisplayHelp();">Output
                                        Processors</a></li>
                                <li><a href='javascript:void(0);'
                                        onClick="helpPage='help/pixeloverlaymodels.php'; DisplayHelp();">Real-Time Pixel
                                        Overlay Models</a></li>
                            </ul>
                        </div>
                    </div>
                </div>
            </div>
        </div>
        <?php include 'common/footer.inc'; ?>
    </div>
</body>

</html>