<!DOCTYPE html>
<html>

<head>
    <?php
    include 'common/htmlMeta.inc';
    require_once 'config.php';
    require_once 'common.php';

    include 'common/menuHead.inc';
    ?>
    <link rel="stylesheet" href="css/fpp-system-design.css?ref=<?php echo filemtime('css/fpp-system-design.css'); ?>">
    <title><? echo $pageTitle; ?></title>
    <?php
    $fppVersion = getFPPVersion();
    $localGitVersion = get_local_git_version();
    $fppVersionDisplay = getFPPVersionDisplay();

    $uploadDirectory = $mediaDirectory . "/upload";
    $freeSpace = disk_free_space($uploadDirectory);
    $osUpdateFiles = getFileList($uploadDirectory, "fppos");

    if (file_exists("/proc/cpuinfo")) {
        $serialNumber = exec("sed -n 's/^Serial.*: //p' /proc/cpuinfo", $output, $return_val);
        if ($return_val != 0) {
            unset($serialNumber);
        }
    }
    if ((!isset($serialNumber) || $serialNumber == "") && strpos($settings['SubPlatform'], 'PocketBeagle2') !== false) {
        $serialNumber = exec("dd if=/sys/bus/i2c/devices/0-0050/eeprom count=16 skip=40 bs=1 2>/dev/null", $output, $return_val);
        if ($return_val != 0) {
            unset($serialNumber);
        }
    }
    unset($output);
    ?>
    <script>
        var osAssetMap = {};
        var fppUpdateAvailable = false;
        var osUpgradeAvailable = false;
        var osListFailed = false; // The list of OS images could not be fetched
        // True until the list has answered; with too little free space it is not asked for
        var osListPending = <?php echo $freeSpace > 1000000000 ? 'true' : 'false'; ?>;
        var forceOsUpgradeTest = false; // Test mode flag - prevents PopulateOSSelect from overwriting
        var currentOSRelease = null;
        var currentFPPVersion = null;

        /**
         * An image is "local" (already on disk) when it is not a downloadable
         * GitHub/source asset. Files inserted from osUpdateFiles aren't in
         * osAssetMap and are always on disk; assets in the map carry a
         * `downloaded` flag from the releases API.
         */
        function isOSImageLocal(os) {
            return (os in osAssetMap) ? !!osAssetMap[os].downloaded : true;
        }

        /**
         * Build the installed-OS baseline used to decide "is an upgrade available".
         * The installed OS *image* records only a build date (rfs_version ->
         * "v2026-06"), so the version comes from the installed FPP *software*
         * version (advancedView.Version) and the image date is used only as a
         * tiebreaker. Returns null if the version can't be parsed so callers can
         * fall back to the old presence-based check.
         */
        function parseInstalledOSBaseline() {
            if (!currentFPPVersion) return null;
            // Master/dev builds report the minor as "x" (e.g. "10.x-master-822-g...").
            // Accept that form so we still return a usable baseline instead of falling
            // back to the naive presence check.
            var vm = currentFPPVersion.match(/(\d+)\.(?:(\d+)|x)(?:\.(\d+))?/i);
            if (!vm) return null;
            // "v2026-10 (64bit)", or "v2026-10b (64bit)" for a second image the
            // same month (see osRebuildLevel()).
            var dm = currentOSRelease ? currentOSRelease.match(/(\d{4})-?(\d{2})([a-z])?/i) : null;
            return {
                major: parseInt(vm[1]),
                // An "x" minor means a dev build that is ahead of every stable release
                // of the same major, so treat it as effectively-infinite. Major still
                // compares normally, so a newer major release is still flagged.
                minor: vm[2] !== undefined ? parseInt(vm[2]) : Number.MAX_SAFE_INTEGER,
                patch: vm[3] !== undefined ? parseInt(vm[3]) : 0,
                dateNum: dm ? parseInt(dm[1] + dm[2]) : 0,
                rebuild: dm ? osRebuildLevel(dm[3]) : 0
            };
        }

        /**
         * Check if any available OS in the dropdown is newer than installed.
         * Version trumps image date: compare major.minor.patch first (reusing the
         * same parseOSFilename() the dropdown sort uses), and only when the version
         * matches, use the image build date as the tiebreaker. This keeps the
         * "OS upgrade available" banner consistent with the version-sorted list.
         */
        function checkForNewerOS() {
            var baseline = parseInstalledOSBaseline();
            if (!baseline) {
                // Can't determine installed version. Fall back to a presence check,
                // but count only non-nightly images so nightlies (which never justify
                // the banner) can't trip it on their own.
                var stableCount = 0;
                $('#osSelect option').each(function () {
                    if (this.value !== '' && !/nightly/i.test(this.text)) stableCount++;
                });
                return stableCount > 0;
            }

            var hasNewerOS = false;
            $('#osSelect option').each(function () {
                if (this.value === '') return;
                // Nightly builds are listed for dev users but should not
                // trigger the "OS upgrade available" banner.
                if (/nightly/i.test(this.text)) return;

                var info = parseOSFilename(this.text);
                var candPatch = info.patch !== null ? info.patch : 0;
                var newer;
                if (info.major !== baseline.major) {
                    newer = info.major > baseline.major;
                } else if (info.minor !== baseline.minor) {
                    newer = info.minor > baseline.minor;
                } else if (candPatch !== baseline.patch) {
                    newer = candPatch > baseline.patch;
                } else {
                    // Same version -- a prerelease of the installed version is not
                    // an upgrade; otherwise a newer build date is, or a later
                    // rebuild of the same month (2026-10b over 2026-10).
                    newer = !info.prereleaseType &&
                        (info.dateNum > baseline.dateNum ||
                            (info.dateNum === baseline.dateNum && info.rebuild > baseline.rebuild));
                }
                if (newer) {
                    hasNewerOS = true;
                    return false;
                }
            });

            return hasNewerOS;
        }

        var osImagePrefix = '<?= $settings['OSImagePrefix'] ?>';
        var is64BitDevice = <?= !empty($settings['Is64Bit']) ? 'true' : 'false' ?>;

        function matchesDeviceOSBuild(filename) {
            var name = filename || '';
            var has64Marker = /(^|[-_])(64|64bit|aarch64|arm64)([-_.]|$)/i.test(name);
            var has32Marker = /(^|[-_])(32|32bit|armv7|armv7l|armhf|arm32)([-_.]|$)/i.test(name);

            if ((osImagePrefix === 'Pi' || osImagePrefix === 'Pi64') && !/^(Pi|Pi64)-/i.test(name)) {
                return false;
            }
            if ((osImagePrefix === 'BBB' || osImagePrefix === 'BB64') && !/^(BBB|BB64)-/i.test(name)) {
                return false;
            }
            if (osImagePrefix !== 'Pi' && osImagePrefix !== 'Pi64' && osImagePrefix !== 'BBB' && osImagePrefix !== 'BB64' && !name.startsWith(osImagePrefix + '-')) {
                return false;
            }

            if (has64Marker && !is64BitDevice) {
                return false;
            }
            if (has32Marker && is64BitDevice) {
                return false;
            }

            if (!has64Marker && !has32Marker) {
                if (is64BitDevice && (osImagePrefix === 'Pi64' || osImagePrefix === 'BB64')) {
                    return name.startsWith(osImagePrefix + '-');
                }
                if (!is64BitDevice && (osImagePrefix === 'Pi' || osImagePrefix === 'BBB')) {
                    return name.startsWith(osImagePrefix + '-');
                }
            }

            return true;
        }

        /**
         * A second OS image built in the same month carries a letter after the
         * month (2026-10b, then 2026-10c; build-images.yml picks it), so the
         * players already on that month's image are offered it. No letter, or
         * "a", is the month's first image: 0; "b" is 1, and so on.
         */
        function osRebuildLevel(letter) {
            if (!letter) return 0;
            return Math.max(0, letter.toLowerCase().charCodeAt(0) - 97);
        }

        /**
         * Parse an FPPOS filename into sortable components.
         * Handles patterns like:
         *   Pi64-10.0-beta2_2025-07.fppos
         *   Pi-9.5.3_2025-07.fppos
         *   BBB-9.0_2025-07b.fppos
         *   Pi64-nightly-20250706.fppos
         * The optional " (download)" suffix is stripped before parsing.
         */
        function parseOSFilename(filename) {
            var name = filename.replace(/\s*\(download\)\s*$/i, '');
            var result = {
                platform: '',
                nightly: false,
                major: 0,
                minor: 0,
                patch: null,
                prereleaseType: null,
                prereleaseNum: null,
                rebuild: 0,
                dateNum: 0,
                raw: name
            };

            var platMatch = name.match(/^(Pi64|Pi|BB64|BBB)-/i);
            if (!platMatch) {
                result.platform = name.split('-')[0] || 'zzz';
                return result;
            }
            result.platform = platMatch[1];

            var rest = name.substring(platMatch[0].length).replace(/\.fppos$/i, '');

            if (/nightly/i.test(rest)) {
                result.nightly = true;
                var ndm = rest.match(/(\d{4})-?(\d{2})(\d{2})?/);
                if (ndm) {
                    result.dateNum = parseInt(ndm[1] + (ndm[3] || ndm[2]));
                }
                return result;
            }

            var verMatch = rest.match(/^(\d+)\.(\d+)(?:\.(\d+))?/);
            if (!verMatch) return result;
            result.major = parseInt(verMatch[1]);
            result.minor = parseInt(verMatch[2]);
            if (verMatch[3] !== undefined) {
                result.patch = parseInt(verMatch[3]);
            }

            var afterVersion = rest.substring(verMatch[0].length);
            var preMatch = afterVersion.match(/^-(alpha|beta|rc)(\d*)/i);
            if (preMatch) {
                result.prereleaseType = preMatch[1].toLowerCase();
                result.prereleaseNum = preMatch[2] !== '' ? parseInt(preMatch[2]) : 0;
            }

            var dateMatch = rest.match(/_(\d{4})-?(\d{2})(\d{2})?/);
            if (dateMatch) {
                result.dateNum = parseInt(dateMatch[1] + (dateMatch[3] || dateMatch[2]));
            }

            var revMatch = name.match(/_\d{4}-?\d{2}(?:\d{2})?([a-z])\.fppos$/i);
            result.rebuild = osRebuildLevel(revMatch ? revMatch[1] : '');

            return result;
        }

        /**
         * Compare two FPPOS filenames for sorting.
         * Order: nightly first, then by version (desc), final > prerelease,
         * rebuild > original, then Pi64 > Pi > BB64 > BBB, then date desc.
         */
        function compareOSFilenames(a, b) {
            var infoA = parseOSFilename(a);
            var infoB = parseOSFilename(b);

            if (infoA.nightly && !infoB.nightly) return -1;
            if (!infoA.nightly && infoB.nightly) return 1;
            if (infoA.nightly && infoB.nightly) {
                return infoB.dateNum - infoA.dateNum;
            }

            if (infoA.major !== infoB.major) return infoB.major - infoA.major;
            if (infoA.minor !== infoB.minor) return infoB.minor - infoA.minor;

            var patchA = infoA.patch !== null ? infoA.patch : -1;
            var patchB = infoB.patch !== null ? infoB.patch : -1;
            if (patchA !== patchB) return patchB - patchA;

            var prereleaseOrder = { 'alpha': 3, 'beta': 2, 'rc': 1 };
            var preA = infoA.prereleaseType ? (prereleaseOrder[infoA.prereleaseType] || 99) : -1;
            var preB = infoB.prereleaseType ? (prereleaseOrder[infoB.prereleaseType] || 99) : -1;
            if (preA !== preB) return preA - preB;

            if (infoA.prereleaseNum !== infoB.prereleaseNum) {
                return (infoB.prereleaseNum || 0) - (infoA.prereleaseNum || 0);
            }

            if (infoA.rebuild !== infoB.rebuild) return infoB.rebuild - infoA.rebuild;

            var platformOrder = { 'Pi64': 0, 'Pi': 1, 'BB64': 2, 'BBB': 3 };
            var platA = platformOrder[infoA.platform] !== undefined ? platformOrder[infoA.platform] : 99;
            var platB = platformOrder[infoB.platform] !== undefined ? platformOrder[infoB.platform] : 99;
            if (platA !== platB) return platA - platB;

            return infoB.dateNum - infoA.dateNum;
        }

        // Cached git origin log data
        var gitOriginLogCache = null;

        /**
         * Fetch git origin log with caching
         */
        function fetchGitOriginLog(callback, forceRefresh) {
            if (!forceRefresh && gitOriginLogCache !== null) {
                callback(gitOriginLogCache);
                return;
            }

            // forceRefresh is an explicit request for fresh data; otherwise the
            // player reuses a fetch from the last few minutes.
            $.get('api/git/originLog' + (forceRefresh ? '?refresh=1' : ''), function (data) {
                gitOriginLogCache = data;
                callback(data);
            }).fail(function () {
                callback(null);
            });
        }

        function buildGitLogTableHtml(data, options) {
            options = options || {};
            var showDate = options.showDate || false;
            var commitWidth = options.commitWidth || '80px';
            var authorWidth = options.authorWidth || '150px';
            var dateWidth = options.dateWidth || '150px';
            var colspan = showDate ? 4 : 3;
            var emptyHtml = options.emptyHtml || '<tr><td colspan="' + colspan + '" class="text-center">No entries found</td></tr>';

            var html = '<table class="table table-striped table-sm">';
            html += '<thead><tr>';
            html += '<th width="' + commitWidth + '">Commit</th>';
            html += '<th width="' + authorWidth + '">Author</th>';
            if (showDate) {
                html += '<th width="' + dateWidth + '">Date</th>';
            }
            html += '<th>Message</th></tr></thead>';
            html += '<tbody>';

            if (data && data.rows && data.rows.length > 0) {
                data.rows.forEach(function (row) {
                    html += '<tr>';
                    // Text from whoever pushed to the tracked branch, shown before updating.
                    html += '<td><code>' + EscapeHtml(String(row.hash).substring(0, 8)) + '</code></td>';
                    html += '<td>' + EscapeHtml(row.author) + '</td>';
                    if (showDate) {
                        html += '<td class="fpp-text-date">' + EscapeHtml(row.date || '') + '</td>';
                    }
                    html += '<td>' + EscapeHtml(row.msg) + '</td>';
                    html += '</tr>';
                });
            } else {
                html += emptyHtml;
            }

            html += '</tbody></table>';
            return html;
        }

        /**
         * Get commit count from cached or fresh git log data
         */
        function getGitCommitCount(callback) {
            fetchGitOriginLog(function (data) {
                var count = (data && data.rows) ? data.rows.length : 0;
                callback(count);
            });
        }

        function setGitCommitCount(count) {
            $('#commitCount').text(count);
            $('#commitCountStandard').text(count);
            $('#fppVersionIndicator .fpp-version-indicator__label')
                .html('<i class="fas fa-search"></i> ' + count + ' changes behind');
        }

        // Helper: Show a loading modal with spinner
        function ShowLoadingModal(id, title, modalClass) {
            DoModalDialog({
                id: id,
                title: title,
                body: '<div class="text-center"><i class="fas fa-spinner fa-spin"></i> Loading...</div>',
                class: modalClass || 'modal-lg',
                keyboard: true,
                backdrop: true
            });
        }

        // Set a quiet status dot (.fpp-upd-dot) on a version-info row.
        //   kind: 'ok' (up to date) | 'update' (available) | 'required' | 'unknown'
        function setVersionStatusDot(id, kind, text) {
            var cls = 'fpp-upd-dot';
            if (kind === 'ok' || kind === 'unknown') {
                cls += ' fpp-upd-dot--ok';
            } else if (kind === 'required') {
                cls += ' fpp-upd-dot--required';
            }
            // 'update' -> base (amber) dot
            $('#' + id).attr('class', cls).text(text);
        }

        // Keep the OS version status dot in sync with the detected OS upgrade
        // state so it doesn't contradict the banners/recommendation card. The
        // current-OS pill in the card header stays neutral (version text only).
        function updateOSVersionStatusBadge() {
            if (isMajorVersionUpgrade) {
                setVersionStatusDot('osVersionStatusBadge', 'required', 'Upgrade Required');
            } else if (osUpgradeAvailable) {
                setVersionStatusDot('osVersionStatusBadge', 'update', 'Upgrade Available');
            } else if (isEndOfLife) {
                setVersionStatusDot('osVersionStatusBadge', 'required', 'Upgrade Required');
            } else if (osListFailed) {
                setVersionStatusDot('osVersionStatusBadge', 'unknown', 'Check Failed');
            } else {
                setVersionStatusDot('osVersionStatusBadge', 'ok', 'Up to Date');
            }
        }

        // Single source of truth for which upgrade path is recommended, so the
        // status dot, subtitles, button styling, and card coordination can't
        // drift out of sync. Returns 'fpp' | 'os' | null.
        //   - Major version upgrades and any available OS upgrade -> 'os'
        //     (the OS image ships a fresh FPP, so an FPP update first is wasted).
        //   - FPP update available with OS current -> 'fpp'.
        function getRecommendedPath() {
            if (needsRebuild) {
                // Nothing installed to compare or upgrade -- rebuilding what's
                // checked out is the only thing that makes this box work again.
                return 'fpp';
            }
            if (isMajorVersionUpgrade || osUpgradeAvailable) {
                return 'os';
            }
            if (fppUpdateAvailable) {
                return 'fpp';
            }
            return null;
        }

        // Coordinated semantic layout: highlight the recommended card in amber
        // end-to-end and fade the card that doesn't apply in the current state.
        //   recommended: 'fpp' | 'os' | null
        function setCoordinatedCards(recommended) {
            // Until the update check has answered, "not recommended" only means
            // "not known yet", so the FPP card is not faded on a verdict that has
            // not been reached (the OS side can render first).  Nor is it faded
            // while it still offers an update for the installed version: that
            // button is live even when the OS path is the recommended one.
            $('#fppCard')
                .toggleClass('is-recommended', recommended === 'fpp')
                .toggleClass('is-disabled', recommended !== 'fpp' && !updateCheckPending && !sameBranchUpdateAvailable);
            $('#osCard')
                .toggleClass('is-recommended', recommended === 'os')
                .toggleClass('is-disabled', recommended !== 'os');
            // Re-derive the engaged (un-faded) state after (re)coordinating, so a
            // reset/repopulated dropdown can't leave the card un-faded with nothing
            // selected.
            syncOSCardEngaged();
        }

        // State-specific card subtitles, so each card describes what applies now
        // instead of a generic line (e.g. the OS card reads "OS is current" while
        // an FPP update is the recommended path).
        function updateCardSubtitles() {
            var $fpp = $('#fppCardSubtitle');
            if (needsRebuild) {
                $fpp.text('FPP is not built, or its program files are damaged. Rebuild to restore the FPP daemon.');
            } else if (isMajorVersionUpgrade) {
                $fpp.text('Cannot upgrade across major versions from here. Use the OS upgrade instead.' +
                    (sameBranchUpdateAvailable ? ' Updates for your current version can still be installed.' : ''));
            } else if (fppUpdateAvailable && osUpgradeAvailable) {
                $fpp.text('An FPP update is available, but the OS upgrade below already includes a fresh FPP build.');
            } else if (fppUpdateAvailable && branchUpgradeData && branchUpgradeData.branchUpgradeVersion) {
                $fpp.text('FPP ' + branchUpgradeData.branchUpgradeVersion + ' is available. Safe and quick (2-5 min).' +
                    (sameBranchUpdateAvailable ? ' To stay on your current version, you can install just its latest fixes instead.' : ''));
            } else if (fppUpdateAvailable) {
                $fpp.text('New commits are available on your current branch. Safe and quick.');
            } else if (isEndOfLife) {
                // Current major version is unsupported and no in-branch update is
                // offered -- don't claim "up to date"; the only path is an OS upgrade.
                $fpp.text('This version has reached End of Life. Upgrade the OS to a supported release.');
            } else if (updateCheckPending) {
                $fpp.text('Checking for available updates...');
            } else if (updateCheckFailed) {
                $fpp.text('Could not reach the update servers. Check the network connection and reload to try again.');
            } else {
                $fpp.text('FPP is up to date. No new commits or releases available.');
            }

            var $os = $('#osCardSubtitle');
            if (isMajorVersionUpgrade) {
                var majorTarget = (branchUpgradeData && branchUpgradeData.branchUpgradeVersion)
                    ? 'FPP ' + branchUpgradeData.branchUpgradeVersion : 'the new major version';
                // Without the list, only an image already on this player can be offered.
                $os.text(osListFailed && !checkForNewerOS()
                    ? 'An OS upgrade is required to install ' + majorTarget + ', but the list of OS images could not be loaded. Check the network connection and reload to try again.'
                    : 'Required to install ' + majorTarget + '. Your settings and media are preserved.');
            } else if (fppUpdateAvailable && osUpgradeAvailable) {
                $os.text('A new OS image is available. Recommended -- it includes a fresh FPP build.');
            } else if (osUpgradeAvailable) {
                $os.text('A new OS image is available. Includes security patches and dependency updates.');
            } else if (isEndOfLife) {
                // EOL but no matching image is listed yet, or the list did not
                // load -- don't claim the OS is "current" (that contradicts the
                // End of Life call to upgrade).
                $os.text('An OS upgrade is required to reach a supported release' + (osListPending
                    ? '. Checking for OS images...'
                    : osListFailed
                        ? ', but the list of OS images could not be loaded. Check the network connection and reload to try again.'
                        : ', but no compatible image is listed for this board yet.'));
            } else if (osListFailed) {
                $os.text('Could not get the list of OS images. Check the network connection and reload to try again.');
            } else {
                $os.text('OS is current. No new image available.');
            }
        }

        // Keep the FPP/OS action buttons styled consistently with availability:
        //   updates available -> yellow (warning), no updates -> gray (secondary).
        function updateActionButtonStyles() {
            var $fpp = $('#fppUpdateButton');
            // Amber (recommended) only when the FPP update is the recommended path.
            // Major upgrades force the OS route, and when an OS upgrade is also
            // available we recommend that instead -- so the FPP button stays gray
            // to match its de-emphasized card in those cases.
            if (getRecommendedPath() === 'fpp') {
                $fpp.removeClass('fpp-btn--success fpp-btn--secondary').addClass('fpp-btn--warning');
            } else {
                $fpp.removeClass('fpp-btn--success fpp-btn--warning').addClass('fpp-btn--secondary');
            }

            var $os = $('#osUpgradeButton');
            if (osUpgradeAvailable) {
                $os.removeClass('fpp-btn--secondary fpp-btn--success').addClass('fpp-btn--warning');
            } else {
                $os.removeClass('fpp-btn--warning fpp-btn--success').addClass('fpp-btn--secondary');
            }
        }

        // Check upgrade scenarios, pick the recommended path, and coordinate the
        // banners + cards around it (amber flows from the recommendation banner
        // into the recommended card).
        function checkUpgradeRecommendation() {
            updateOSVersionStatusBadge();
            updateActionButtonStyles();

            var recommended = getRecommendedPath(); // 'fpp' | 'os' | null

            if (needsRebuild) {
                // A rebuild is the only path that fixes this box; don't dress an OS
                // image up as the recommendation or claim an update is available.
                $('#upgradeRecommendationBanner').hide();
                $('#osRecommendedBadge').hide();
                $('#fppRecommendedBadge').hide();
                $('#fppUpdateBanner').hide();
                $('#osUpdateBanner').hide();
            } else if (isMajorVersionUpgrade) {
                // Major version upgrades REQUIRE an OS upgrade. The OS banner is
                // already configured in UpdateVersionInfo(); recommend OS here.
                $('#upgradeRecommendationBanner').hide();
                $('#fppRecommendedBadge').hide();
                $('#osRecommendedBadge').show();
            } else if (fppUpdateAvailable && osUpgradeAvailable) {
                // Both available (non-major). The OS image ships with a fresh FPP,
                // so an FPP update first is wasted work -- recommend the OS upgrade.
                $('#upgradeRecommendationTitle').text('Recommended: Upgrade OS First');
                $('#upgradeRecommendationMessage').text(
                    'Both a software update and OS upgrade are available. We recommend the ' +
                    'OS upgrade -- it ships with a fresh FPP build, so a separate FPP update ' +
                    'beforehand is unnecessary. Always backup your configuration first!'
                );
                $('#osRecommendedBadge').show();
                $('#fppRecommendedBadge').hide();
                $('#upgradeRecommendationBanner').show();
                $('#osUpdateBanner').hide();
                $('#fppUpdateBanner').hide();
            } else if (osUpgradeAvailable) {
                // FPP is up to date, but an OS upgrade is available.
                $('#upgradeRecommendationBanner').hide();
                $('#fppRecommendedBadge').hide();
                $('#osRecommendedBadge').show();
                $('#osUpdateBanner')
                    .removeClass('fpp-banner--success')
                    .addClass('fpp-banner--warning')
                    .show();
                $('#osUpdateBanner .fpp-banner__title').text('Operating System Upgrade Available');
                $('#osUpdateBanner .fpp-banner__message').text(
                    'A newer OS version is available. OS upgrades include security patches, new hardware support, and system improvements. Always backup first!'
                );
                $('#osUpdateBanner .fpp-banner__icon i').removeClass('fa-arrow-circle-up').addClass('fa-exclamation-triangle');
            } else if (fppUpdateAvailable) {
                // FPP update available, OS current -- FPP update is the recommended path.
                $('#upgradeRecommendationBanner').hide();
                $('#osRecommendedBadge').hide();
                $('#fppRecommendedBadge').show();
                $('#osUpdateBanner').hide();
            } else {
                // Everything up to date.
                $('#upgradeRecommendationBanner').hide();
                $('#fppRecommendedBadge').hide();
                $('#osRecommendedBadge').hide();
                $('#osUpdateBanner').hide();
            }

            setCoordinatedCards(recommended);
            updateCardSubtitles();
            updateOSRebootWarning();
            // Last so an in-progress update wins over the recommendation
            // styling (busy bars, disabled sections).
            renderUpdateActivityState();
        }

        // Reboot warning: show it whenever an OS upgrade is the action at hand --
        // either an upgrade is detected, or the user has manually selected an image
        // (advanced "Show All Platforms"/"Show Legacy OS" flow enables the upgrade
        // button independently of osUpgradeAvailable).
        function updateOSRebootWarning() {
            var imageSelected = $('#osSelect').val() !== '' && $('#osSelect').val() != null;
            $('#osRebootWarning').toggle(!!osUpgradeAvailable || imageSelected);
        }

        function GetGitOriginLog() {
            ShowLoadingModal('gitOriginLogModal', 'Pending Git Changes');

            var emptyHtml = '<tr><td colspan="4" class="text-center">' +
                '<div class="alert alert-info mb-0">' +
                '<i class="fas fa-info-circle"></i> ' +
                'Unable to determine pending changes. This may occur when working with feature branches or forks. ' +
                'You can still update to get the latest changes using the "Update FPP Now" button.' +
                '</div></td></tr>';

            fetchGitOriginLog(function (data) {
                if (data === null) {
                    $('#gitOriginLogModal .modal-body').html('<div class="alert alert-danger">Failed to load git changes</div>');
                    return;
                }

                var html = buildGitLogTableHtml(data, {
                    showDate: true,
                    dateWidth: '110px',
                    emptyHtml: emptyHtml
                });

                $('#gitOriginLogModal .modal-body').html(html);

                // The header's count came from a page-load fetch that may be a few
                // minutes old; keep it in step with what the dialog just listed.
                if (data.rows && data.rows.length > 0) {
                    setGitCommitCount(data.rows.length);
                }
            }, true); // force refresh
        }

        // Track what type of update is available
        // The update check runs after the page has rendered and can take several
        // seconds on a cold cache (every reboot, every upgrade), so nothing may
        // commit to "up to date" until it has answered.  That premature verdict
        // -- faded card, "Up to Date" button -- is what used to sit on screen
        // until the user reloaded.
        var updateCheckPending = true;
        // api/system/updateStatus could not reach fppstats or the git remote.
        // Its "no update" fields are then unknown, not a verdict.
        var updateCheckFailed = false;
        var branchUpgradeData = null;
        var isMajorVersionUpgrade = false;
        // A newer release is offered AND the installed branch has new commits of
        // its own. The main button only offers the new release, so a second one
        // lets the user stay on their version and just take its latest fixes.
        var sameBranchUpdateAvailable = false;
        var isEndOfLife = false;
        // No local version (cleaned/never-built tree): nothing can be compared, so
        // the only action this card can offer is a rebuild of what's checked out.
        var needsRebuild = false;

        // Replace any still-shimmering async placeholders with a neutral "--"
        // so a failed/partial status response can't leave them animating forever.
        function clearVersionSkeletons() {
            $('#osVersionValue, #osReleaseValue, #kernelValue, #osCurrentVersionBadge').each(function () {
                if ($(this).find('.fpp-skeleton').length) {
                    $(this).text('--');
                }
            });
        }

        // Refreshes the version rows and the FPP upgrade card.  The update
        // status itself comes from the one shared check in fpp.js, never from a
        // request of our own -- see requestFppUpdateStatus().
        //   forceRefresh: re-run the update check rather than re-rendering the
        //   answer already published (after an upgrade changes the installed version).
        function UpdateVersionInfo(forceRefresh) {
            // Fetch system status for version info
            $.get('api/system/status', function (data) {
                if (data.advancedView) {
                    if (data.advancedView.Version) {
                        $('#fppVersionValue').text(data.advancedView.Version);
                        currentFPPVersion = data.advancedView.Version;
                    }
                    if (data.advancedView.Platform) {
                        $('#platformValue').text(data.advancedView.Platform);
                    }
                    if (data.advancedView.Variant) {
                        $('#variantValue').text(data.advancedView.Variant);
                    }
                    if (data.advancedView.Mode) {
                        $('#modeValue').text(data.advancedView.Mode);
                    }
                    if (data.advancedView.HostName) {
                        $('#hostnameValue').text(data.advancedView.HostName);
                    }
                    if (data.advancedView.HostDescription) {
                        $('#hostDescValue').text(data.advancedView.HostDescription);
                    }
                    if (data.advancedView.OSVersion) {
                        $('#osVersionValue').text(data.advancedView.OSVersion);
                        $('#osCurrentVersionBadge').text(data.advancedView.OSVersion);
                        currentOSRelease = data.advancedView.OSVersion;
                        if ($('#osSelect option').length > 1) {
                            osUpgradeAvailable = checkForNewerOS();
                        }
                    }
                    if (data.advancedView.OSRelease) {
                        $('#osReleaseValue').text(data.advancedView.OSRelease);
                    }
                    if (data.advancedView.Kernel) {
                        $('#kernelValue').text(data.advancedView.Kernel);
                    }

                    if (data.advancedView.LocalGitVersion) {
                        $('#localGitValue').text(data.advancedView.LocalGitVersion);
                        $('#localGitShort').text(data.advancedView.LocalGitVersion);
                    }

                    $('#osVersionStatusBadge').show();
                }
                // These fields are populated only here; clear any that this
                // response didn't fill so they don't shimmer indefinitely.
                clearVersionSkeletons();
            }).fail(clearVersionSkeletons);

            requestFppUpdateStatus(forceRefresh);
        }

        // Drives the update check through fpp.js's shared FPP_UPDATE_STATE
        // instead of fetching api/system/updateStatus ourselves.  That endpoint
        // is served from a stale-while-revalidate cache (common.php's
        // file_cache()): while one request is out on the network refreshing it,
        // every other request is handed the *previous* payload.  Two fetches a
        // few hundred milliseconds apart -- this card's and the navbar icon's --
        // could therefore land on opposite verdicts in a single page load, which
        // is what made this page say "Up to Date" under a lit update icon.  One
        // check, one answer, every view rendering the same object.
        //   forceRefresh: re-run the check even if it already answered (after an
        //   upgrade completes, the previous answer describes the old version).
        function requestFppUpdateStatus(forceRefresh) {
            if (typeof checkForFppUpdate !== 'function') {
                return;
            }
            if (!forceRefresh && FPP_UPDATE_STATE.answered) {
                // Already answered this page load (the navbar check got there
                // first) -- render what every other view is already showing.
                renderUpdateStatus(FPP_UPDATE_STATE);
                return;
            }
            // Coalesces with any check already in flight; the result reaches us
            // through fpp:updateStatusChanged either way.
            checkForFppUpdate();
        }

        // Every published update check re-renders this card, so it always agrees
        // with the navbar icon and the menu banner.
        $(document).on('fpp:updateStatusChanged', function (e, state) {
            renderUpdateStatus(state);
        });

        // Renders the FPP upgrade card from a published FPP_UPDATE_STATE.
        function renderUpdateStatus(updateData) {
            updateCheckPending = false;
            // checked:false means no update source answered, so the "no
            // update" fields are unknown rather than a verdict.  fpp.js
            // schedules the retry for everyone.
            updateCheckFailed = (updateData.checked === false);

            // Test mode: force OS upgrade available regardless of which
            // FPP-update path we land in below.
            if (updateData.forceOsUpgradeAvailable) {
                osUpgradeAvailable = true;
                forceOsUpgradeTest = true;
            }

            var isAdvancedView = settings['uiLevel'] && (parseInt(settings['uiLevel']) >= 1);

            // With no local version there is nothing to compare against, so the
            // per-uiLevel version rows are replaced by a single rebuild row.
            needsRebuild = updateData.versionUnknown || false;

            if (needsRebuild) {
                $('#fppVersionStandard').hide();
                $('#fppVersionAdvanced').hide();
            } else if (isAdvancedView) {
                $('#fppVersionStandard').hide();
                $('#fppVersionAdvanced').show();
            } else {
                $('#fppVersionStandard').show();
                $('#fppVersionAdvanced').hide();
            }
            $('#fppVersionRebuild').toggle(needsRebuild);

            // Hide all standard view states
            $('#fppVersionStandardBranchUpgrade, #fppVersionStandardCommitUpdate, #fppVersionStandardCurrent').hide();
            // Reset the major-version callout; re-shown only on the major path below.
            $('#fppMajorCallout').hide();
            // Re-shown only on the branch-upgrade paths below.
            sameBranchUpdateAvailable = false;
            $('#fppBranchUpdateButton').addClass('d-none');

            // Check for End of Life status
            isEndOfLife = updateData.isEndOfLife || false;
            if (isEndOfLife) {
                $('#eolCurrentVersion').text('v<?= getFPPMajorVersion() ?>');
                $('#eolLatestVersion').text('v' + updateData.latestMajorVersion);
                $('#eolBanner').show();
            } else {
                $('#eolBanner').hide();
            }

            if (needsRebuild) {
                // FPP has never been built here (or the tree was cleaned), so
                // there is no version to upgrade *from*. Offer the rebuild that
                // actually fixes this box instead of an unverifiable "upgrade".
                branchUpgradeData = null;
                fppUpdateAvailable = false;
                isMajorVersionUpgrade = false;

                $('#fppUpdateBanner').hide();
                setVersionStatusDot('fppVersionStatusBadge', 'required', 'Rebuild Required');

                $('#fppUpdateButton').prop('disabled', false);
                $('#fppUpdateButtonText').text('Rebuild FPP');

            } else if (updateData.branchUpgradeAvailable) {
                // Branch upgrade available - takes priority
                branchUpgradeData = updateData;
                fppUpdateAvailable = true;

                isMajorVersionUpgrade = updateData.isMajorVersionUpgrade || false;

                // The current branch can still have fixes of its own -- on a major
                // upgrade (which needs an OS image) more than ever.
                if (updateData.commitUpdateAvailable && updateData.currentBranch) {
                    sameBranchUpdateAvailable = true;
                    $('#fppBranchUpdateButtonText').text('Update to latest ' + updateData.currentBranch);
                    $('#fppBranchUpdateButton').removeClass('d-none');
                }

                if (isMajorVersionUpgrade) {
                    // Major version upgrades REQUIRE OS upgrade
                    $('#fppMajorCallout').show();
                    $('#fppUpdateBanner').hide();

                    // Show OS banner (amber = the recommended path)
                    $('#osUpdateBanner')
                        .removeClass('fpp-banner--success')
                        .addClass('fpp-banner--warning')
                        .show();
                    $('#osUpdateBanner .fpp-banner__title').text('FPP ' + updateData.branchUpgradeVersion + ' Available - OS Upgrade Required');
                    $('#osUpdateBanner .fpp-banner__message').html(
                        'A new major version of FPP is available! Major version upgrades require a fresh OS image. ' +
                        'Please <a href="backup.php">backup your configuration</a> first, then select the matching OS image below.'
                    );
                    $('#osUpdateBanner .fpp-banner__icon i').removeClass('fa-exclamation-triangle').addClass('fa-arrow-circle-up');

                    setVersionStatusDot('fppVersionStatusBadge', 'required', 'OS Upgrade Required');
                    // Signal that OS upgrade path should be used
                    osUpgradeAvailable = true;

                    // Standard view: show that OS upgrade is needed
                    $('#fppVersionStandardBranchUpgrade').show();
                    $('#fppTargetVersion').text('FPP ' + updateData.branchUpgradeVersion);
                    // Add visual indication that this requires OS upgrade
                    setVersionStatusDot('fppStandardBranchDot', 'required', 'Requires OS Upgrade');

                    // Advanced view
                    $('#fppVersionIndicator').show();
                    $('#fppVersionCurrent').hide();
                    $('#remoteGitShort').text(updateData.branchUpgradeTarget);
                    $('#commitCount').parent().hide();

                    // Disable FPP update button as users must use OS upgrade
                    $('#fppUpdateButton').prop('disabled', true);
                    $('#fppUpdateButtonText').text('Use OS Upgrade');
                } else {
                    // Minor version branch upgrade
                    $('#fppUpdateBanner').show();
                    setVersionStatusDot('fppVersionStatusBadge', 'update', 'Upgrade Available');

                    // Standard view: show branch upgrade
                    $('#fppVersionStandardBranchUpgrade').show();
                    $('#fppTargetVersion').text('FPP ' + updateData.branchUpgradeVersion);
                    // Reset the shared dot (major path sets it to "Requires OS Upgrade").
                    setVersionStatusDot('fppStandardBranchDot', 'update', 'Update available');

                    $('#fppVersionIndicator')
                        .attr('onclick', 'HandleFPPUpdate();')
                        .attr('title', 'Click to see release notes')
                        .show();
                    $('#fppVersionIndicator .fpp-version-indicator__label')
                        .html('<i class="fas fa-file-alt"></i> Click to see release notes');
                    $('#fppVersionCurrent').hide();
                    $('#remoteGitShort').text(updateData.branchUpgradeTarget);

                    // Update button text for branch upgrade
                    $('#fppUpdateButton').prop('disabled', false);
                    $('#fppUpdateButtonText').text('Upgrade to ' + updateData.branchUpgradeTarget);
                }

            } else if (updateData.commitUpdateAvailable) {
                // Commit update available (same version, new commits)
                branchUpgradeData = null;
                fppUpdateAvailable = true;
                isMajorVersionUpgrade = false;

                $('#remoteGitShort').text(updateData.remoteCommit.substring(0, 9));
                $('#fppUpdateBanner').show();
                setVersionStatusDot('fppVersionStatusBadge', 'update', 'Update Available');

                // Standard view: show commit update (no version arrow)
                $('#fppVersionStandardCommitUpdate').show();

                // Advanced view:  commit updates show git log
                $('#fppVersionIndicator')
                    .attr('onclick', 'GetGitOriginLog();')
                    .attr('title', 'Click to preview changes')
                    .show();
                $('#fppVersionCurrent').hide();

                // Fetch commit count and update label
                getGitCommitCount(function (count) {
                    if (count > 0) {
                        setGitCommitCount(count);
                    }
                });

                // Button text for commit update
                $('#fppUpdateButton').prop('disabled', false);
                $('#fppUpdateButtonText').text('Update FPP Now');

            } else {
                // Up to date
                branchUpgradeData = null;
                fppUpdateAvailable = false;
                isMajorVersionUpgrade = false;

                $('#fppUpdateBanner').hide();
                // Don't hide OS banner here - let checkUpgradeRecommendation() handle it
                // based on whether osUpgradeAvailable is set
                if (updateCheckFailed) {
                    // No source answered, so this is "unknown", not "up to date".
                    setVersionStatusDot('fppVersionStatusBadge', 'unknown', 'Check Failed');
                } else {
                    setVersionStatusDot('fppVersionStatusBadge', 'ok', 'Up to Date');
                }

                // When up to date: disable button for basic users, keep enabled for advanced
                if (isAdvancedView) {
                    $('#fppUpdateButton').prop('disabled', false);
                    $('#fppUpdateButtonText').text('Update FPP Now');
                } else {
                    $('#fppUpdateButton').prop('disabled', true);
                    $('#fppUpdateButtonText').text(updateCheckFailed ? 'Check Failed' : 'Up to Date');
                }

                // Standard view
                $('#fppVersionStandardCurrent').show();

                // Advanced view
                $('#fppVersionIndicator').hide();
                $('#fppVersionCurrent').show();

                // A failed check leaves the version, without the tick and "You're up to date!"
                $('#fppVersionStandardCurrent, #fppVersionCurrent')
                    .find('i, .fpp-version-indicator__label').toggle(!updateCheckFailed);
            }

            checkUpgradeRecommendation();
        }

        // Which side of this page is busy, from the shared update-activity
        // state (js/fpp-update.js). 'fpp' covers update/upgrade/branch-switch/
        // version-checkout runs, 'os' is an OS upgrade, null when idle.
        function AboutBusySide() {
            if (typeof UpdateActivityBusySide === 'function') {
                return UpdateActivityBusySide();
            }
            return null;
        }

        // Applies the per-section busy states for an in-progress update, and
        // clears the parts busy mode owns when idle. Runs after every card
        // render (checkUpgradeRecommendation, OSSelectChanged) and on every
        // activity change, so neither render can clobber the other: while
        // busy this always runs last and wins; while idle it only clears what
        // busy mode owns (bars, hidden buttons, checkbox/select disables) and
        // leaves disabled/text/fade to the recommendation render, which the
        // busy-to-idle transition refreshes (see onUpdateActivityForAbout).
        function renderUpdateActivityState() {
            var side = AboutBusySide();
            var activity = (typeof fppUpdateActivity !== 'undefined') ? fppUpdateActivity : null;
            var fppBusy = side === 'fpp';
            var osBusy = side === 'os';
            var stage = activity && activity.stage ? ' — ' + activity.stage : '';

            // .fpp-version-indicator is a flex row; jQuery .toggle()/.show()
            // would flatten it to display:block, so set flex explicitly.
            $('#fppBusyBar').css('display', fppBusy ? 'flex' : 'none');
            $('#osBusyBar').css('display', osBusy ? 'flex' : 'none');
            if (fppBusy) {
                $('#fppBusyText').text((activity.kind || 'FPP update') + ' in progress' + stage);
            }
            if (osBusy) {
                $('#osBusyText').text((activity.kind || 'OS upgrade') + ' in progress' + stage);
            }

            if (!fppBusy && !osBusy) {
                // Idle: clear only what busy mode owns (bars, inline hides,
                // checkbox/select disables). Button disabled/text and card
                // fade belong to the recommendation render, which the
                // busy-to-idle transition refreshes; untouched here so an
                // interleaved render is never clobbered.
                $('#fppUpdateButton, #fppBranchUpdateButton').css('display', '');
                $('#osUpgradeButton, #osDownloadButton, #osReleaseNotesButton').css('display', '');
                $('#osSelect, #allPlatforms, #LegacyOS, #keepOptFPP').prop('disabled', false);
                return;
            }

            // Updating section: actions collapse to the busy bar's View
            // Status; the other section's controls are disabled and faded.
            if (fppBusy) {
                $('#fppUpdateButton, #fppBranchUpdateButton').hide();
                $('#osSelect, #osUpgradeButton, #osDownloadButton, #osReleaseNotesButton, #allPlatforms, #LegacyOS, #keepOptFPP')
                    .prop('disabled', true);
                $('#osCard').addClass('is-disabled');
            }
            if (osBusy) {
                $('#osUpgradeButton, #osDownloadButton, #osReleaseNotesButton').hide();
                $('#fppUpdateButton, #fppBranchUpdateButton').hide();
                $('#fppUpdateButton, #fppBranchUpdateButton').prop('disabled', true);
                $('#fppCard').addClass('is-disabled');
            }
        }

        // Activity subscription for this page: re-apply section states on
        // every change, and when a run ends refresh the whole card state
        // (versions changed, so the recommendation render must re-run --
        // same as the starter's done-callback does via UpdateVersionInfo).
        var lastUpdateBusySide = null;
        function onUpdateActivityForAbout() {
            var side = AboutBusySide();
            if (lastUpdateBusySide && !side) {
                lastUpdateBusySide = null;
                renderUpdateActivityState();
                if (typeof OSSelectChanged === 'function') {
                    OSSelectChanged();
                }
                if (typeof UpdateVersionInfo === 'function') {
                    UpdateVersionInfo(true);
                }
                return;
            }
            lastUpdateBusySide = side;
            renderUpdateActivityState();
        }
        if (typeof FPPUpdate_OnActivity === 'function') {
            FPPUpdate_OnActivity(onUpdateActivityForAbout);
        }

        // Handle FPP update button click - route to appropriate action
        function HandleFPPUpdate() {
            if (AboutBusySide() === 'os') {
                $.jGrowl('An OS upgrade is in progress. Wait for it to finish before updating FPP.', { themeState: 'warning' });
                return;
            }
            if (needsRebuild) {
                // No version to diff against and no release notes to show -- just
                // rebuild. manualUpdate.php is the same script the upgrade uses.
                UpgradeFPP('FPP Rebuild');
            } else if (branchUpgradeData && branchUpgradeData.branchUpgradeAvailable) {
                // Branch upgrade: show release notes modal with upgrade button
                ViewReleaseNotes(branchUpgradeData.branchUpgradeVersion);
            } else {
                // Commit update: direct update
                UpgradeFPP();
            }
        }

        // The upgrade is a single long stream with no item count, so instead of
        // an "X of N" bar we surface which stage is running -- most useful during
        // the multi-minute compile, when the log otherwise goes quiet. Stages are
        // declared by the scripts via logStage() and parsed generically; this
        // callback just binds the latest stage to this dialog's status line.
        // SetProgressDialogStatus replaces the .modal-title, so we keep the
        // dialog's title as a prefix to preserve its identity.
        var fppUpgradeTitle = 'FPP Upgrade';

        function FPPUpgradeProgress(response) {
            var stage = ParseLastStageMarker(response);
            if (stage != '')
                SetProgressDialogStatus('fppUpgrade', fppUpgradeTitle + ' — ' + stage);
        }

        function UpgradeFPP(title) {
            // Direct onclick path (same-branch button) bypasses HandleFPPUpdate's
            // guard, so refuse here too rather than stacking onto an OS upgrade.
            if (AboutBusySide() === 'os') {
                $.jGrowl('An OS upgrade is in progress. Wait for it to finish before updating FPP.', { themeState: 'warning' });
                return;
            }
            fppUpgradeTitle = title || 'FPP Upgrade';
            // Instant feedback: the header icon, banner, and card states below
            // react at once instead of waiting for the next server poll. The
            // first real poll transparently takes over from this placeholder.
            if (typeof FPPUpdate_MarkStarted === 'function') {
                FPPUpdate_MarkStarted('fpp');
            }
            DisplayProgressDialog('fppUpgrade', fppUpgradeTitle);
            // Let the starter detach mid-run: the banner + status warning keep
            // a way back to the live log (see js/fpp-update.js).
            if (typeof FPPUpdate_AddHideButton === 'function') {
                FPPUpdate_AddHideButton('fppUpgrade');
            }
            SetProgressDialogStatus('fppUpgrade', fppUpgradeTitle + ' — Starting…');
            StreamURL('manualUpdate.php?wrapped=1', 'fppUpgradeText', 'FPPUpgradeDone', 'FPPUpgradeDone', 'POST', null, null, true, false, 'FPPUpgradeProgress'); // trailing arg: generic stage-status hook
        }

        function FPPUpgradeDone() {
            EnableModalDialogCloseButton("fppUpgrade");
            // The installed version just changed, so the answer already published
            // describes the old one -- force a fresh check rather than re-render it.
            UpdateVersionInfo(true);
        }

        function PopulateOSSelect() {
            <?php if ($freeSpace > 1000000000) { ?>

                var allPlatforms = '';
                if ($('#allPlatforms').is(':checked')) {
                    allPlatforms = 'api/git/releases/os/all';
                } else {
                    allPlatforms = 'api/git/releases/os';
                }

                //cleanup previous load values
                $('#osSelect option').filter(function () { return parseInt(this.value) > 0; }).remove();

                $.get(allPlatforms, function (data) {
                    osListPending = false;
                    osListFailed = (data.status === 'Error');
                    var devMode = (settings['uiLevel'] && (parseInt(settings['uiLevel']) == 3));
                    var isAdvanced = (settings['uiLevel'] && (parseInt(settings['uiLevel']) >= 1));
                    var showLegacy = $('#LegacyOS').is(':checked');
                    // Regex to match versions below 9.0 (With N-1 - update this yearly)
                    var legacyVersionRegex = /[-_]v?[0-8]\./i;

                    if (showLegacy) {
                        $('#legacyOSWarning').show();
                    } else {
                        $('#legacyOSWarning').hide();
                    }

                    var options = [];

                    if ("files" in data) {
                        for (const file of data["files"]) {
                            osAssetMap[file["asset_id"]] = {
                                name: file["filename"],
                                url: file["url"],
                                source: file["source"],
                                downloaded: file["downloaded"],
                                tag: file["tag"]
                            };

                            var isLegacyVersion = legacyVersionRegex.test(file['filename']);
                            var isAllPlatforms = $('#allPlatforms').is(':checked');
                            if (isLegacyVersion && (isAllPlatforms || !showLegacy)) {
                                continue;
                            }

                            // Nightly builds are bleeding-edge -- Developer mode only.
                            // Other prereleases (alpha/beta) are fine in Advanced+.
                            // GitHub flags alpha/beta AND nightly as prerelease, so
                            // distinguish nightly by name rather than the flag alone.
                            var isNightlyBuild = /nightly/i.test(file["filename"]);
                            if (isNightlyBuild && !devMode) {
                                continue;
                            }
                            var isPrerelease = file["prerelease"] === true;
                            if (isPrerelease && !isNightlyBuild && !isAdvanced) {
                                continue;
                            }

                            var label = file["filename"];
                            if (!file["downloaded"]) {
                                label += " (download)";
                                // The "(download)" token is cosmetic only -- UpgradeOS/DownloadOS
                                // decide locality via osAssetMap[...].downloaded (isOSImageLocal),
                                // not this label. Append the source origin so the user sees the
                                // image is available from their local Upgrade Source.
                                if (file["source"]) {
                                    label += " from " + file["source"];
                                }
                            }
                            options.push({
                                value: file["asset_id"],
                                text: label
                            });
                        }
                    }

                    //only show alpha and beta images in Advanced ui
                    if (!isAdvanced) {
                        options = options.filter(function (o) {
                            return !/beta/i.test(o.text) && !/alpha/i.test(o.text);
                        });
                    }

                    //insert files already downloaded if we haven't got them from the git api call
                    var osUpdateFiles = <?php echo json_encode($osUpdateFiles); ?>;
                    osUpdateFiles.forEach(element => {
                        var isDuplicate = options.some(function (o) {
                            return o.text.toLowerCase().indexOf(element.toLowerCase()) !== -1;
                        });
                        if (isDuplicate) return;
                        var isLegacyVersion = legacyVersionRegex.test(element);
                        var isAllPlatforms = $('#allPlatforms').is(':checked');
                        if (isLegacyVersion && (isAllPlatforms || !showLegacy)) {
                            return;
                        }
                        if (/nightly/i.test(element) && !devMode) {
                            return;
                        }
                        if (!matchesDeviceOSBuild(element)) {
                            return;
                        }
                        options.push({
                            value: element,
                            text: element
                        });
                    });

                    // Sort options using version-aware sorting
                    options.sort(function (a, b) {
                        return compareOSFilenames(a.text, b.text);
                    });

                    // Append sorted options
                    options.forEach(function (o) {
                        $('#osSelect').append($('<option>', o));
                    });

                    if (!forceOsUpgradeTest) {
                        osUpgradeAvailable = checkForNewerOS();
                    }
                    checkUpgradeRecommendation();
                    updateOSNoImages();
                }).fail(function () {
                    // API failed - still show any locally downloaded OS files
                    osListPending = false;
                    osListFailed = true;
                    if (!forceOsUpgradeTest) {
                        osUpgradeAvailable = checkForNewerOS();
                    }
                    checkUpgradeRecommendation();
                    updateOSNoImages();
                });

            <?php } ?>
        }

        function UpgradeOS() {
            if (AboutBusySide() === 'fpp') {
                $.jGrowl('An FPP update is in progress. Wait for it to finish before upgrading the OS.', { themeState: 'warning' });
                return;
            }
            var os = $('#osSelect').val();
            var osName = os;

            if (os == '') {
                DialogError('No OS Selected', 'Please select an OS version to upgrade to.');
                return;
            }
            if (os in osAssetMap) {
                osName = osAssetMap[os].name;
                // Already-downloaded assets upgrade from the local file (its
                // filename); otherwise fetch from the download URL.
                os = isOSImageLocal(os) ? osAssetMap[os].name : osAssetMap[os].url;
            }
            // Entries not in osAssetMap are locally-inserted files; `os` is already
            // the filename, which upgradeOS.php resolves against the uploads dir.

            var keepOptFPP = '';
            if ($('#keepOptFPP').is(':checked')) {
                keepOptFPP = '&keepOptFPP=1';
            }

            if (confirm('Upgrade the OS using ' + osName +
                '?\nThis can take a long time. It is also strongly recommended to run FPP backup first.')) {

                // Instant feedback, same as UpgradeFPP above.
                if (typeof FPPUpdate_MarkStarted === 'function') {
                    FPPUpdate_MarkStarted('os');
                }
                DisplayProgressDialog('osUpgrade', 'FPP OS Upgrade');
                // Same detach support as the FPP upgrade above.
                if (typeof FPPUpdate_AddHideButton === 'function') {
                    FPPUpdate_AddHideButton('osUpgrade');
                }
                SetProgressDialogStatus('osUpgrade', 'FPP OS Upgrade — Starting…');
                StreamURL('upgradeOS.php?wrapped=1&os=' + os + keepOptFPP, 'osUpgradeText', 'OSUpgradeDone', 'OSUpgradeDone', 'POST', null, null, true, false, 'OSUpgradeProgress'); // trailing arg: generic stage-status hook
            }
        }

        // Like FPPUpgradeProgress (FPP-software upgrade): the OS upgrade is a
        // single long stream with no item count, so instead of an "X of N" bar we
        // surface which stage is running -- most useful during the multi-minute
        // filesystem copy, when the log otherwise goes quiet. Stages are declared
        // by the scripts via logStage() and parsed generically by
        // ParseLastStageMarker(); this callback just binds the latest stage to
        // this dialog's status line. SetProgressDialogStatus replaces the
        // .modal-title, so we keep the "FPP OS Upgrade — " prefix to preserve the
        // dialog's identity.
        function OSUpgradeProgress(response) {
            var stage = ParseLastStageMarker(response);
            if (stage != '')
                SetProgressDialogStatus('osUpgrade', 'FPP OS Upgrade — ' + stage);
            // Closable once rebooting, without the reload: the box is going down.
            if (stage == 'Rebooting' && !osUpgradeRebooting) {
                osUpgradeRebooting = true;
                $('#osUpgradeCloseButton').off('click').on('click', function () {
                    CloseModalDialog('osUpgrade');
                });
                EnableModalDialogCloseButton('osUpgrade');
            }
        }
        var osUpgradeRebooting = false;

        function OSUpgradeDone() {
            EnableModalDialogCloseButton("osUpgrade");
            UpdateVersionInfo(true);
        }

        function DownloadOS() {
            var os = $('#osSelect').val();

            if (os == '')
                return;

            if (isOSImageLocal(os)) {
                alert('This fppos image has already been downloaded.');
                return;
            }

            var url = osAssetMap[os].url;
            DisplayProgressDialog('osDownload', 'FPP Download OS Image');
            if (typeof FPPUpdate_AddHideButton === 'function') {
                FPPUpdate_AddHideButton('osDownload');
            }
            StreamURL('upgradeOS.php?wrapped=1&downloadOnly=1&os=' + url, 'osDownloadText', 'OSDownloadDone', 'OSDownloadDone', 'POST');
        }

        function OSDownloadDone() {
            EnableModalDialogCloseButton("osDownload");
            PopulateOSSelect();
        }

        function ViewOSReleaseNotes() {
            var os = $('#osSelect').val();
            var osVersion = $('#osSelect option:selected').text();

            if (os == '') {
                DialogError('No OS Selected', 'Please select an OS version first to view its release notes.');
                return;
            }

            ShowLoadingModal('osReleaseNotesModal', 'OS Release Notes: ' + osVersion);

            // Nightly builds don't have published GitHub releases
            if (/nightly/i.test(osVersion)) {
                var html = '<div class="fpp-alert fpp-alert--warning" style="display: block;">';
                html += '<div><i class="fas fa-info-circle"></i> <strong>Nightly builds do not have published release notes.</strong></div>';
                html += '<div class="mt-3">Nightly builds track the latest development changes and are rebuilt automatically. To see what\'s changed, browse recent commits or releases on GitHub.</div>';
                html += '<div class="mt-3">';
                html += '<a href="https://github.com/FalconChristmas/fpp/commits/master" target="_blank" class="fpp-btn fpp-btn--outline">';
                html += '<i class="fas fa-external-link-alt"></i> View Recent Commits on GitHub';
                html += '</a>';
                html += '</div>';
                html += '</div>';
                $('#osReleaseNotesModal .modal-body').html(html);
                return;
            }

            // Prefer the authoritative GitHub release tag from the releases API.
            // GitHub tags point releases at major.minor (e.g. tag "9.5" for
            // Pi-9.5.3_*.fppos), so deriving the tag from the filename patch 404s.
            // Fall back to major.minor from the filename for locally-inserted files
            // that have no asset entry.
            var tag = (os in osAssetMap && osAssetMap[os].tag) ? osAssetMap[os].tag : null;
            if (!tag) {
                var versionMatch = osVersion.match(/(\d+)\.(\d+)/);
                if (versionMatch) {
                    tag = versionMatch[1] + '.' + versionMatch[2];
                }
            }
            if (!tag) {
                var html = '<div class="fpp-alert fpp-alert--warning" style="display: block;">';
                html += '<div><i class="fas fa-info-circle"></i> <strong>Could not determine version number from selected OS.</strong></div>';
                html += '<div class="mt-3">';
                html += '<a href="https://github.com/FalconChristmas/fpp/releases" target="_blank" class="fpp-btn fpp-btn--outline">';
                html += '<i class="fas fa-external-link-alt"></i> Browse All Releases on GitHub';
                html += '</a>';
                html += '</div>';
                html += '</div>';
                $('#osReleaseNotesModal .modal-body').html(html);
                return;
            }

            // Fetch release notes through the api/git proxy (same path as the OS list)
            $.ajax({
                url: 'api/git/releases/notes/' + encodeURIComponent(tag),
                dataType: 'json',
                success: function (release) {
                    var html = '<div style=\"max-height: 70vh; overflow-y: auto;\">';

                    html += '<div class=\"fpp-release-notes\">';
                    if (release.name) {
                        html += '<h3 class=\"mt-0\">' + EscapeHtml(release.name) + '</h3>';
                    }

                    if (release.published_at) {
                        var date = new Date(release.published_at);
                        if (!isNaN(date.getTime())) {
                            html += '<p class=\"text-muted\"><i class=\"fas fa-calendar\"></i> Published: ' + date.toLocaleDateString() + '</p>';
                        }
                    }

                    if (release.body) {
                        // Shared whitelisting converter (js/fpp.js)
                        html += MarkdownToSafeHtml(release.body);
                    } else {
                        html += '<p class=\"text-muted\">No release notes available for this version.</p>';
                    }
                    html += '</div>';

                    if (/^https:\/\/github\.com\//.test(release.html_url || '')) {
                        html += '<div class=\"mt-3\">';
                        html += '<a href=\"' + EscapeHtml(release.html_url).replace(/"/g, '&quot;') + '\" target=\"_blank\" rel=\"noopener noreferrer\" class=\"btn btn-outline-primary\">';
                        html += '<i class=\"fas fa-external-link-alt\"></i> View Full Release on GitHub';
                        html += '</a>';
                        html += '</div>';
                    }
                    html += '</div>';

                    $('#osReleaseNotesModal .modal-body').html(html);
                },
                error: function () {
                    var html = '<div class="fpp-alert fpp-alert--warning" style="display: block;">';
                    html += '<div><i class="fas fa-info-circle"></i> <strong>Release notes not found for version ' + tag + '.</strong></div>';
                    html += '<div class="mt-3">This may be because:</div>';
                    html += '<ul style="margin: 0.5rem 0 1rem 1.5rem; padding: 0;">';
                    html += '<li>This is a minor version update. Refer to the major version for release notes.</li>';
                    html += '<li>The release notes are not available on GitHub</li></ul>';
                    html += '<a href="https://github.com/FalconChristmas/fpp/releases" target="_blank" class="fpp-btn fpp-btn--outline">';
                    html += '<i class="fas fa-external-link-alt"></i> Browse All Releases on GitHub';
                    html += '</a>';
                    html += '</div>';
                    $('#osReleaseNotesModal .modal-body').html(html);
                }
            });
        }

        function OSSelectChanged() {
            var os = $('#osSelect').val();
            <?php
            // we want at least a 200MB in order to be able to apply the fppos
            if ($freeSpace < 200000000) {
                echo "os = '';\n";
            } ?>
            if (os == '') {
                $('#osUpgradeButton').attr('disabled', 'disabled');
                $('#osDownloadButton').attr('disabled', 'disabled');
                $('#osReleaseNotesButton').attr('disabled', 'disabled');
            } else {
                var selectedText = $('#osSelect option:selected').text();
                var platformMatches = matchesDeviceOSBuild(selectedText);
                if (platformMatches) {
                    $('#osUpgradeButton').removeAttr('disabled');
                } else {
                    $('#osUpgradeButton').attr('disabled', 'disabled');
                }
                $('#osReleaseNotesButton').removeAttr('disabled');
                if (os in osAssetMap) {
                    $('#osDownloadButton').removeAttr('disabled');
                } else {
                    $('#osDownloadButton').attr('disabled', 'disabled');
                }
            }
            // Selecting an image enables the (rebooting) OS upgrade even when no
            // upgrade was auto-detected, so keep the reboot warning in sync.
            updateOSRebootWarning();

            syncOSCardEngaged();
            // A selection change must not re-enable controls or lift the fade
            // while an FPP update is running.
            renderUpdateActivityState();
        }

        // In the coordinated view the OS card may be faded back (is-disabled) when
        // it isn't the recommended path. Once the user actually picks an image, the
        // card is "engaged": it -- and its Upgrade button -- return to full opacity
        // and read as normal/clickable. Derived purely from the current selection
        // so a repopulated/reset dropdown can't leave the card falsely un-faded.
        function syncOSCardEngaged() {
            var os = $('#osSelect').val();
            $('#osCard').toggleClass('is-engaged', os !== '' && os != null);
        }

        // Show an explanatory note when the dropdown has no selectable image (only
        // the placeholder), so a blank select reads as "nothing available for this
        // platform yet" instead of looking broken.
        function updateOSNoImages() {
            var selectable = $('#osSelect option').filter(function () {
                return this.value !== '';
            }).length;
            $('#osNoImages').toggle(selectable === 0 && !osListFailed);
        }

        function initFaqAccordion() {
            var items = document.querySelectorAll('.fpp-faq__item');

            // Drive max-height from the answer's actual scrollHeight so open/close
            // animates to the real content height (no fixed-height clip).
            function syncFaqHeight(item) {
                var answer = item.querySelector('.fpp-faq__answer');
                if (!answer) return;
                answer.style.maxHeight = item.classList.contains('fpp-faq__item--open')
                    ? answer.scrollHeight + 'px'
                    : '0px';
            }

            items.forEach(function (item) {
                item.querySelector('.fpp-faq__question').addEventListener('click', function () {
                    var isOpen = item.classList.contains('fpp-faq__item--open');
                    items.forEach(function (i) { i.classList.remove('fpp-faq__item--open'); });
                    if (!isOpen) item.classList.add('fpp-faq__item--open');
                    items.forEach(syncFaqHeight);
                });
            });

            // Initialize (the first item is open by default in the markup).
            items.forEach(syncFaqHeight);

            // Re-measure open answers on resize: a narrower viewport reflows the
            // text taller, and a max-height frozen at the old scrollHeight would
            // clip it (overflow is hidden). Debounced to avoid thrashing.
            var faqResizeTimer = null;
            window.addEventListener('resize', function () {
                clearTimeout(faqResizeTimer);
                faqResizeTimer = setTimeout(function () {
                    items.forEach(syncFaqHeight);
                }, 100);
            });
        }

        // Test mode support: append ?test=branch (or commit, both, uptodate, major/eol, osonly)
        var upgradeTestMode = new URLSearchParams(window.location.search).get('test');

        $(document).ready(function () {
            UpdateVersionInfo();
            PopulateOSSelect();
            initFaqAccordion();
            // Catch an update already running when this page loads (the
            // activity subscription only fires on subsequent changes).
            onUpdateActivityForAbout();

            if (upgradeTestMode) {
                console.log('Upgrade test mode: ' + upgradeTestMode);
            }
        });
    </script>
</head>

<body>
    <div id="bodyWrapper">
        <?php
        $activeParentMenuItem = 'help';
        include 'menu.inc';
        ?>
        <div class="mainContainer">
            <h1 class="title">System Upgrade</h1>
            <div class="pageContent">

                <!-- Update Banners (conditionally shown) -->

                <!-- End of Life: slim severity strip so it does not compete with the
                     primary recommendation banner below. -->
                <div id="eolBanner" class="fpp-banner fpp-banner--danger fpp-banner--strip" style="display: none;">
                    <div class="fpp-banner__icon">
                        <i class="fas fa-exclamation-circle"></i>
                    </div>
                    <div class="fpp-banner__content">
                        <p class="fpp-banner__message">
                            <strong>End of Life</strong> &middot; FPP <span id="eolCurrentVersion"></span> no longer
                            receives bug fixes or security updates. Upgrade to FPP <span id="eolLatestVersion"></span>
                            via OS Upgrade to continue receiving support.
                        </p>
                    </div>
                </div>

                <!-- FPP software update available. Amber is the recommendation color in this
                     coordinated layout, matching the recommended card below. -->
                <div id="fppUpdateBanner" class="fpp-banner fpp-banner--warning" style="display: none;">
                    <div class="fpp-banner__icon">
                        <i class="fas fa-arrow-circle-up"></i>
                    </div>
                    <div class="fpp-banner__content">
                        <div class="fpp-banner__title">FPP Software Update Available</div>
                        <p class="fpp-banner__message">A new version of the FPP software is ready to install. Updates
                            typically complete in under 5 minutes and keep all your settings.</p>
                    </div>
                </div>

                <div id="osUpdateBanner" class="fpp-banner fpp-banner--warning" style="display: none;">
                    <div class="fpp-banner__icon">
                        <i class="fas fa-exclamation-triangle"></i>
                    </div>
                    <div class="fpp-banner__content">
                        <div class="fpp-banner__title">Operating System Upgrade Available</div>
                        <p class="fpp-banner__message">A major OS version is available. OS upgrades include security
                            patches, new hardware support, and system improvements. Always backup first!</p>
                    </div>
                </div>

                <!-- Upgrade Path Recommendation Banner (shown when both updates available).
                     Amber flows into the recommended card below. -->
                <div id="upgradeRecommendationBanner" class="fpp-banner fpp-banner--warning" style="display: none;">
                    <div class="fpp-banner__icon">
                        <i class="fas fa-lightbulb"></i>
                    </div>
                    <div class="fpp-banner__content">
                        <div class="fpp-banner__title" id="upgradeRecommendationTitle">Recommended: Upgrade OS First
                        </div>
                        <p class="fpp-banner__message" id="upgradeRecommendationMessage">
                            Both a software update and OS upgrade are available. We recommend the OS upgrade --
                            it ships with a fresh FPP build, so a separate FPP update beforehand is unnecessary.
                            Always backup your configuration first!
                        </p>
                    </div>
                </div>

                <!-- Version Information -->
                <div class="card fpp-card fpp-card--accent fpp-card--accent-neutral">
                    <div class="fpp-card__header-simple">
                        <h3>
                            <i class="fas fa-info-circle"></i>
                            Version Information
                        </h3>
                    </div>
                    <div class="row">
                        <div class="col-md-4 fpp-col-divider">
                            <div class="fpp-row">
                                <span class="fpp-row__label">FPP Version:</span>
                                <span class="fpp-row__value">
                                    <span id="fppVersionValue"><?= $fppVersion ?></span>
                                    <span id="fppVersionStatusBadge" class="fpp-upd-dot">Checking...</span>
                                </span>
                            </div>
                            <div class="fpp-row">
                                <span class="fpp-row__label">OS Version:</span>
                                <span class="fpp-row__value">
                                    <span id="osVersionValue"><span class="fpp-skeleton" aria-hidden="true"></span></span>
                                    <span id="osVersionStatusBadge" class="fpp-upd-dot fpp-upd-dot--ok"
                                        style="display: none;">Up to Date</span>
                                </span>
                            </div>

                        </div>

                        <div class="col-md-4 fpp-col-divider">
                            <div class="fpp-row">
                                <span class="fpp-row__label">OS Build:</span>
                                <span class="fpp-row__value" id="osReleaseValue"><span class="fpp-skeleton" aria-hidden="true"></span></span>
                            </div>
                            <div class="fpp-row">
                                <span class="fpp-row__label">Platform:</span>
                                <span class="fpp-row__value" id="platformValue">
                                    <?php
                                    echo $settings['Platform'];
                                    if (($settings['Variant'] != '') && ($settings['Variant'] != $settings['Platform'])) {
                                        echo " (" . $settings['Variant'] . ")";
                                    }
                                    ?>
                                </span>
                            </div>
                        </div>

                        <div class="col-md-4">
                            <?php if (isset($serialNumber) && $serialNumber != "") { ?>
                                <div class="fpp-row">
                                    <span class="fpp-row__label">Serial Number:</span>
                                    <span class="fpp-row__value"><?= $serialNumber ?></span>
                                </div>
                            <?php } ?>
                            <div class="fpp-row">
                                <span class="fpp-row__label">Kernel:</span>
                                <span class="fpp-row__value" id="kernelValue"><span class="fpp-skeleton" aria-hidden="true"></span></span>
                            </div>
                        </div>
                    </div>
                </div>

                <!-- Upgrade Options -->
                <div class="row">
                    <!-- FPP Software Update -->
                    <div class="col-xl-6 fpp-col-flex">
                        <div id="fppCard" class="card fpp-card fpp-card--accent fpp-card--accent-neutral fpp-card--flex">
                            <div class="fpp-card__header">
                                <div class="fpp-card__icon fpp-card__icon--neutral">
                                    <i class="fas fa-sync-alt"></i>
                                </div>
                                <div>
                                    <h3 class="fpp-card__title">
                                        Update FPP Software
                                        <span id="fppRecommendedBadge" class="fpp-tag fpp-tag--recommended"
                                            style="display: none;">Recommended</span>
                                    </h3>
                                    <p class="fpp-card__subtitle" id="fppCardSubtitle">Get the latest bug fixes and
                                        features. This is safe and quick.</p>
                                </div>
                            </div>

                            <!-- Shown only for major-version upgrades, which cannot be applied here -->
                            <div id="fppMajorCallout" class="fpp-major-callout" style="display: none;">
                                <i class="fas fa-info-circle"></i>
                                <span>Major version upgrades cannot be installed via FPP update. Use the
                                    <strong>OS upgrade</strong> instead.</span>
                            </div>

                            <?php $advancedInfoCollapse = isset($settings['uiLevel']) && $settings['uiLevel'] >= 1; ?>
                            <?php if ($advancedInfoCollapse) { ?><details class="fpp-info-collapsible">
                                <summary class="fpp-info-collapsible__summary">
                                    <span><i class="fas fa-info-circle"></i> When to use &amp; What it does</span>
                                    <i class="fas fa-chevron-down fpp-info-collapsible__chevron"></i>
                                </summary><?php } ?>
                            <div class="fpp-info-grid">
                                <div class="fpp-info-box fpp-info-box--neutral">
                                    <div class="fpp-info-box__title"><i class="fas fa-question-circle"></i> When to use
                                    </div>
                                    <ul>
                                        <li>When "Update Available" badge shows</li>
                                        <li>For latest bug fixes &amp; features</li>
                                        <li>Regular maintenance updates</li>
                                    </ul>
                                </div>
                                <div class="fpp-info-box fpp-info-box--info">
                                    <div class="fpp-info-box__title"><i class="fas fa-info-circle"></i> What it does
                                    </div>
                                    <p>Downloads the latest code changes for your version and rebuilds FPP. Typically
                                        takes 2-5 minutes. Reboots are not usually required.</p>
                                </div>
                            </div>
                            <?php if ($advancedInfoCollapse) { ?></details><?php } ?>

                            <!-- No local version (cleaned or never-built tree). Replaces
                                 both the standard and advanced rows: there is no
                                 current-vs-target comparison to draw. -->
                            <div id="fppVersionRebuild" class="fpp-version-indicator fpp-version-indicator--rebuild"
                                style="display: none;">
                                <i class="fas fa-exclamation-triangle text-danger"></i>
                                <span class="fpp-version-indicator__current">Not built</span>
                                <span class="fpp-upd-dot fpp-upd-dot--required">Rebuild required</span>
                                <span class="fpp-version-indicator__label fpp-version-indicator__label--subtle">FPP
                                    is not built, or its program files are damaged</span>
                            </div>

                            <!-- Standard View Version Indicators (uiLevel 0 - Basic) -->
                            <div id="fppVersionStandard" class="fpp-version-standard-wrapper">
                                <!-- Standard: Branch upgrade available (e.g., v9.4 → v9.5) -->
                                <div id="fppVersionStandardBranchUpgrade"
                                    class="fpp-version-indicator fpp-version-indicator--clickable"
                                    style="display: none;" onclick="HandleFPPUpdate();"
                                    title="Click to see release notes">
                                    <span class="fpp-version-indicator__current"><?= $fppVersionDisplay ?></span>
                                    <i class="fas fa-arrow-right fpp-version-indicator__arrow"></i>
                                    <span class="fpp-version-indicator__to" id="fppTargetVersion">Latest</span>
                                    <span id="fppStandardBranchDot" class="fpp-upd-dot">Update available</span>
                                    <span
                                        class="fpp-version-indicator__label fpp-version-indicator__label--subtle">Click
                                        to see release notes</span>
                                </div>

                                <!-- Standard: Commit updates available (same version, new commits) -->
                                <div id="fppVersionStandardCommitUpdate" class="fpp-version-indicator"
                                    style="display: none;">
                                    <span class="fpp-version-indicator__current"><?= $fppVersionDisplay ?></span>
                                    <span class="fpp-upd-dot">Update available</span>
                                    <span
                                        class="fpp-version-indicator__label fpp-version-indicator__label--subtle"><span
                                            id="commitCountStandard"></span> updates ready to install</span>
                                </div>

                                <!-- Standard: Up to date -->
                                <div id="fppVersionStandardCurrent"
                                    class="fpp-version-indicator fpp-version-indicator--current" style="display: none;">
                                    <i class="fas fa-check-circle"></i>
                                    <span class="fpp-version-indicator__current"><?= $fppVersionDisplay ?></span>
                                    <span class="fpp-version-indicator__label">You're up to date!</span>
                                </div>
                            </div>

                            <!-- Advanced View Version Indicators (uiLevel >= 1 - Advanced) -->
                            <div id="fppVersionAdvanced" class="fpp-version-advanced-wrapper" style="display: none;">
                                <!-- Advanced: Update available (git hashes) -->
                                <div id="fppVersionIndicator"
                                    class="fpp-version-indicator fpp-version-indicator--clickable"
                                    style="display: none;" onclick="GetGitOriginLog();"
                                    title="Click to preview changes">
                                    <span class="fpp-version-indicator__from"
                                        id="localGitShort"><?= $localGitVersion ?></span>
                                    <i class="fas fa-arrow-right fpp-version-indicator__arrow"></i>
                                    <span class="fpp-version-indicator__to" id="remoteGitShort"></span>
                                    <span class="fpp-version-indicator__label"><i class="fas fa-search"></i> <span
                                            id="commitCount">0</span> changes behind</span>
                                </div>

                                <!-- Advanced: Up to date -->
                                <div id="fppVersionCurrent" class="fpp-version-indicator fpp-version-indicator--current"
                                    style="display: none;">
                                    <i class="fas fa-check-circle"></i>
                                    <span class="fpp-version-indicator__current"
                                        id="localGitValue"><?= $localGitVersion ?></span>
                                    <span class="fpp-version-indicator__label">You're up to date!</span>
                                </div>
                            </div>

                            <div class="fpp-card__actions">
                                <!-- Shown while an FPP-side update runs: the action
                                     buttons below are hidden and the other card's
                                     controls are disabled until it completes. -->
                                <div id="fppBusyBar" class="fpp-version-indicator" style="display: none;">
                                    <i class="fas fa-circle-notch fa-spin"></i>
                                    <span id="fppBusyText">FPP update in progress</span>
                                    <button class="fpp-btn fpp-btn--secondary" onclick="if(typeof openUpdateProgress==='function'){openUpdateProgress();}">View
                                        Status</button>
                                </div>
                                <button class="fpp-btn fpp-btn--secondary" id="fppUpdateButton"
                                    onclick="HandleFPPUpdate();">
                                    <i class="fas fa-download"></i> <span id="fppUpdateButtonText">Update FPP Now</span>
                                </button>
                                <!-- Shown only when a newer release is offered and the installed
                                     branch also has new commits: updates in place, no version change. -->
                                <button class="fpp-btn fpp-btn--secondary d-none" id="fppBranchUpdateButton"
                                    onclick="UpgradeFPP();">
                                    <i class="fas fa-sync-alt"></i> <span id="fppBranchUpdateButtonText">Update current version</span>
                                </button>
                                <?php
                                if ($settings['uiLevel'] > 0) {
                                    $upgradeSources = array();
                                    $remotes = getKnownFPPSystems();

                                    if ($settings["Platform"] != "MacOS") {
                                        $IPs = explode("\n", trim(shell_exec("/sbin/ifconfig -a | cut -f1 | cut -f1 -d' ' | grep -v ^$ | grep -v lo | grep -v eth0:0 | grep -v usb | grep -v SoftAp | grep -v 'can.' | sed -e 's/://g' | while read iface ; do /sbin/ifconfig \$iface | grep 'inet ' | awk '{print \$2}'; done")));
                                    } else {
                                        $IPs = explode("\n", trim(shell_exec("/sbin/ifconfig -a | grep 'inet ' | awk '{print \$2}'")));
                                    }
                                    $found = 0;
                                    foreach ($remotes as $desc => $host) {
                                        if ((!in_array($host, $IPs)) && (!preg_match('/^169\.254\./', $host))) {
                                            $upgradeSources[$desc] = $host;
                                            if (isset($settings['UpgradeSource']) && ($settings['UpgradeSource'] == $host)) {
                                                $found = 1;
                                            }
                                        }
                                    }
                                    if (!$found && isset($settings['UpgradeSource']) && ($settings['UpgradeSource'] != 'github.com')) {
                                        $upgradeSources = array($settings['UpgradeSource'] . ' (Unreachable)' => $settings['UpgradeSource'], 'github.com' => 'github.com') + $upgradeSources;
                                    } else {
                                        $upgradeSources = array("github.com" => "github.com") + $upgradeSources;
                                    }
                                    ?>
                                    <div class="fpp-advanced-options">
                                        <span class="fpp-tag fpp-tag--adv">Adv</span>
                                        <span>Source:</span>
                                        <?php PrintSettingSelect("FPP Upgrade Source", "UpgradeSource", 0, 0, "github.com", $upgradeSources); ?>
                                    </div>
                                <?php } ?>
                            </div>
                        </div>
                    </div>

                    <!-- Operating System Upgrade -->
                    <div class="col-xl-6 fpp-col-flex">
                        <div id="osCard" class="card fpp-card fpp-card--accent fpp-card--accent-neutral fpp-card--flex">
                            <div class="fpp-card__header">
                                <div class="fpp-card__icon fpp-card__icon--neutral">
                                    <i class="fas fa-hdd"></i>
                                </div>
                                <div>
                                    <h3 class="fpp-card__title">
                                        Upgrade Operating System
                                        <span id="osRecommendedBadge" class="fpp-tag fpp-tag--recommended"
                                            style="display: none;">Recommended</span>
                                    </h3>
                                    <p class="fpp-card__subtitle" id="osCardSubtitle">Upgrade the entire FPP operating
                                        system with a new version.</p>
                                </div>
                                <div class="fpp-card__header-status">
                                    <span class="fpp-card__header-status-label">Current OS</span>
                                    <span class="fpp-tag" id="osCurrentVersionBadge"><span class="fpp-skeleton" aria-hidden="true"></span></span>
                                </div>
                            </div>

                            <?php if ($advancedInfoCollapse) { ?><details class="fpp-info-collapsible">
                                <summary class="fpp-info-collapsible__summary">
                                    <span><i class="fas fa-info-circle"></i> When to use &amp; What it does</span>
                                    <i class="fas fa-chevron-down fpp-info-collapsible__chevron"></i>
                                </summary><?php } ?>
                            <div class="fpp-info-grid">
                                <div class="fpp-info-box fpp-info-box--neutral">
                                    <div class="fpp-info-box__title"><i class="fas fa-question-circle"></i> When to use
                                    </div>
                                    <ul>
                                        <li>Moving to a new major version (e.g., v9 to v10)</li>
                                        <li>Release notes specifically recommend it</li>
                                        <li>Experiencing OS issues</li>
                                        <li>Applying latest OS security patches</li>
                                    </ul>
                                </div>
                                <div class="fpp-info-box fpp-info-box--info">
                                    <div class="fpp-info-box__title"><i class="fas fa-info-circle"></i> What it does
                                    </div>
                                    <p>Downloads a complete OS image and updates your current OS. Your media files are
                                        preserved, but backing up your configuration is strongly recommended.</p>
                                    <span class="fpp-note"><strong>Important:</strong> This takes
                                        15-30+ minutes and requires a reboot. <a href="backup.php">Backup
                                            first!</a></span>
                                    <span class="fpp-note"><strong>Architecture Note:</strong>
                                        Switching between 32-bit and 64-bit is not supported from this screen. To
                                        change architectures, flash a fresh image.</span>
                                </div>
                            </div>
                            <?php if ($advancedInfoCollapse) { ?></details><?php } ?>

                            <!-- Reboot warning: shown only when an OS upgrade is the relevant action -->
                            <div id="osRebootWarning" class="fpp-inline-warn" style="display: none;">
                                <i class="fas fa-exclamation-triangle"></i>
                                <span><strong>Warning:</strong> OS upgrade will reboot your system. Ensure no shows are
                                    running.</span>
                            </div>

                            <!-- Legacy OS warning (shown when checkbox is checked) -->
                            <div id="legacyOSWarning"
                                class="fpp-alert fpp-alert--warning fpp-alert--compact fpp-alert--mb-md"
                                style="display: none;">
                                <i class="fas fa-history"></i>
                                <span>Installing a legacy OS is generally not recommended unless you're troubleshooting
                                    a specific issue.</span>
                            </div>

                            <div class="fpp-card__actions">
                                <!-- Shown while an OS upgrade runs: the controls
                                     below are hidden and the FPP card's controls
                                     are disabled until it completes. -->
                                <div id="osBusyBar" class="fpp-version-indicator" style="display: none;">
                                    <i class="fas fa-circle-notch fa-spin"></i>
                                    <span id="osBusyText">OS upgrade in progress</span>
                                    <button class="fpp-btn fpp-btn--secondary" onclick="if(typeof openUpdateProgress==='function'){openUpdateProgress();}">View
                                        Status</button>
                                </div>
                                <select id="osSelect" class="form-select fpp-select" onChange="OSSelectChanged();">
                                    <option value="">-- Select OS Image --</option>
                                </select>
                                <button class="fpp-btn fpp-btn--secondary" id="osUpgradeButton" onclick="UpgradeOS();"
                                    disabled>
                                    <i class="fas fa-arrow-up"></i> Upgrade OS
                                </button>
                                <a class="fpp-btn fpp-btn--outline" href="backup.php">
                                    <i class="fas fa-shield-alt"></i> Backup First
                                </a>
                                <button class="fpp-btn fpp-btn--secondary" id="osDownloadButton" onclick="DownloadOS();"
                                    disabled>
                                    <i class="fas fa-cloud-download-alt"></i> Download Only
                                </button>
                                <button class="fpp-btn fpp-btn--outline" id="osReleaseNotesButton"
                                    onclick="ViewOSReleaseNotes();" disabled>
                                    <i class="fas fa-file-alt"></i> Release Notes
                                </button>
                            </div>

                            <!-- Empty state: shown when no OS image matches this platform, so a
                                 blank dropdown reads as an explanation instead of a dead end. -->
                            <div id="osNoImages"
                                class="fpp-alert fpp-alert--info fpp-alert--compact fpp-alert--mb-md"
                                style="display: none;">
                                <i class="fas fa-info-circle"></i>
                                <span>No compatible OS image was found for this platform right now. New
                                    images appear here once a release is available for your board.</span>
                            </div>

                            <?php if (isset($settings['uiLevel']) && $settings['uiLevel'] >= 1) { ?>
                                <div class="fpp-checkbox-options">
                                    <label class="fpp-checkbox-option">
                                        <input type="checkbox" id="allPlatforms" onChange="PopulateOSSelect();">
                                        <span class="fpp-tag fpp-tag--adv">Adv</span>
                                        Show All Platforms
                                        <img title='Show both BBB & Pi downloads' src='images/redesign/help-icon.svg'
                                            class='icon-help'>
                                    </label>
                                    <label class="fpp-checkbox-option">
                                        <input type="checkbox" id="LegacyOS" onChange="PopulateOSSelect();">
                                        <span class="fpp-tag fpp-tag--adv">Adv</span>
                                        Show Legacy OS
                                        <img title='Include historic OS releases in listing'
                                            src='images/redesign/help-icon.svg' class='icon-help'>
                                    </label>
                                    <?php if (isset($settings['uiLevel']) && $settings['uiLevel'] >= 3) { ?>
                                        <label class="fpp-checkbox-option fpp-checkbox-option--dev">
                                            <input type="checkbox" id="keepOptFPP">
                                            <span class="badge text-bg-graceful">Dev</span>
                                            Keep /opt/fpp
                                            <img title='WARNING: This will upgrade the OS but will not upgrade the FPP version running in /opt/fpp. This is useful for developers who are developing the code in /opt/fpp and just want the underlying OS upgraded.'
                                                src='images/redesign/help-icon.svg' class='icon-help'>
                                        </label>
                                    <?php } ?>
                                </div>
                            <?php } ?>
                        </div>
                    </div>
                </div>

                <?php if (isset($settings['uiLevel']) && $settings['uiLevel'] >= 1) { ?>
                    <!-- Revert to Previous Commit Card -->
                    <div class="card fpp-card fpp-card--accent fpp-card--accent-neutral fpp-card--compact fpp-card--inline">
                        <div class="fpp-card__icon fpp-card__icon--neutral">
                            <i class="fas fa-history"></i>
                        </div>
                        <div class="fpp-card__content">
                            <h3 class="fpp-card__title">
                                Revert to Previous Commit
                                <span class="fpp-tag">Advanced</span>
                            </h3>
                            <p class="fpp-card__subtitle">Need to roll back changes? Use the changelog to revert to a
                                previous git commit while keeping your configuration.</p>
                        </div>
                        <button class="fpp-btn fpp-btn--secondary" onclick="window.location.href='changelog.php';">
                            <i class="fas fa-external-link-alt"></i> View Changelog
                        </button>
                    </div>

                <?php } ?>

                <?php if (!isset($settings['cape-info']) || !isset($settings['cape-info']['verifiedKeyId']) || ($settings['cape-info']['verifiedKeyId'] != 'fp')) { ?>
                    <div id="donateBanner" class="fpp-donate-banner">
                        <h3 class="fpp-donate-banner__title">
                            <i class="fas fa-heart"></i> Support FPP Development
                        </h3>
                        <p class="fpp-donate-banner__text">
                            Help support the continued development of the Falcon Player. Your donation
                            helps fund equipment, hosting, and countless hours of development.
                        </p>
                        <form action="https://www.paypal.com/donate" method="post" target="_top">
                            <input type="hidden" name="hosted_button_id" value="ASF9XYZ2V2F5G" />
                            <button type="submit" class="fpp-donate-btn" title="Donate to the Falcon Player">
                                <svg class="paypal-logo" viewBox="0 0 24 24" width="17" height="17" fill="currentColor">
                                    <path
                                        d="M7.076 21.337H2.47a.641.641 0 0 1-.633-.74L4.944 3.72a.77.77 0 0 1 .757-.629h6.578c2.182 0 3.91.558 5.143 1.66 1.233 1.1 1.677 2.65 1.321 4.612-.042.236-.09.473-.152.707a7.092 7.092 0 0 1-.906 2.326c-.402.627-.905 1.16-1.5 1.586-.596.426-1.297.756-2.09.986-.792.23-1.666.345-2.604.345h-1.58a.95.95 0 0 0-.938.803l-.692 4.39-.394 2.5a.641.641 0 0 1-.633.531h-.278zm11.461-14.02c-.014.084-.03.168-.048.254-.593 3.044-2.623 4.095-5.215 4.095h-1.32a.641.641 0 0 0-.633.543l-.676 4.282-.383 2.43a.336.336 0 0 0 .332.39h2.333a.564.564 0 0 0 .557-.476l.023-.12.441-2.8.028-.154a.564.564 0 0 1 .557-.476h.35c2.268 0 4.042-.921 4.561-3.585.217-1.113.105-2.042-.47-2.695a2.238 2.238 0 0 0-.637-.488z" />
                                </svg>
                                Donate with PayPal
                            </button>
                        </form>
                        <p class="fpp-donate-banner__footer">
                            <i class="fas fa-coffee"></i> It takes a lot of time, equipment, and coffee to power your shows!
                        </p>
                    </div>
                <?php } ?>

                <!-- Comparison & FAQ Section - Side by Side -->
                <div class="fpp-info-section">
                    <!-- Comparison Panel -->
                    <div class="fpp-info-panel">
                        <h4 class="fpp-info-panel__title"><i class="fas fa-balance-scale"></i> Quick Comparison</h4>
                        <table class="fpp-comparison-table">
                            <thead>
                                <tr>
                                    <th></th>
                                    <th>Update FPP</th>
                                    <th>Upgrade OS</th>
                                </tr>
                            </thead>
                            <tbody>
                                <tr>
                                    <td>Time</td>
                                    <td class="fpp-text-success">2-5 min</td>
                                    <td class="fpp-text-warning">15-30+ min</td>
                                </tr>
                                <tr>
                                    <td>Reboot</td>
                                    <td class="fpp-text-warning"><i class="fas fa-check"></i> Sometimes</td>
                                    <td class="fpp-text-danger"><i class="fas fa-times"></i> Yes</td>
                                </tr>
                                <tr>
                                    <td>Settings</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Kept</td>
                                    <td class="fpp-text-warning"><i class="fas fa-exclamation"></i> Backup*</td>
                                </tr>
                                <tr>
                                    <td>Media Files</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Kept</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Kept</td>
                                </tr>
                                <tr>
                                    <td>Plugins</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Kept</td>
                                    <td class="fpp-text-warning"><i class="fas fa-exclamation"></i> Reinstall*</td>
                                </tr>
                                <tr>
                                    <td>Risk Level</td>
                                    <td class="fpp-text-success">Low</td>
                                    <td class="fpp-text-warning">Medium</td>
                                </tr>
                                <tr>
                                    <td>OS Security Patches</td>
                                    <td class="fpp-text-warning"><i class="fas fa-times"></i> No</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Yes</td>
                                </tr>
                                <tr>
                                    <td>Major Version Jump</td>
                                    <td class="fpp-text-warning"><i class="fas fa-times"></i> No</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Yes</td>
                                </tr>
                                <tr>
                                    <td>New Hardware Support</td>
                                    <td class="fpp-text-warning"><i class="fas fa-times"></i> No</td>
                                    <td class="fpp-text-success"><i class="fas fa-check"></i> Yes</td>
                                </tr>
                            </tbody>
                        </table>
                        <p class="fpp-comparison-note">* Backup strongly recommended before OS upgrade</p>
                    </div>

                    <!-- FAQ Panel -->
                    <div class="fpp-info-panel">
                        <h4 class="fpp-info-panel__title"><i class="fas fa-question-circle"></i> Frequently Asked
                            Questions</h4>
                        <div class="fpp-faq" id="upgradeFaq">
                            <div class="fpp-faq__item fpp-faq__item--open">
                                <div class="fpp-faq__question">
                                    Which upgrade should I choose?
                                    <i class="fas fa-chevron-down"></i>
                                </div>
                                <div class="fpp-faq__answer">
                                    <div class="fpp-faq__answer-inner">
                                        For most users, <strong>"Update FPP Software"</strong> is all you need in
                                        season. It keeps your system current with bug fixes and new features. We
                                        recommend OS and major upgrades at least once a year.
                                    </div>
                                </div>
                            </div>
                            <div class="fpp-faq__item">
                                <div class="fpp-faq__question">
                                    When should I upgrade the OS?
                                    <i class="fas fa-chevron-down"></i>
                                </div>
                                <div class="fpp-faq__answer">
                                    <div class="fpp-faq__answer-inner">
                                        OS upgrades are typically only needed when moving to a new major FPP version,
                                        when release notes specifically recommend it, or if you're experiencing OS-level
                                        issues. It is recommend, at minimum, to do this once per year.
                                    </div>
                                </div>
                            </div>
                            <div class="fpp-faq__item">
                                <div class="fpp-faq__question">
                                    What's the difference between FPP and OS versions?
                                    <i class="fas fa-chevron-down"></i>
                                </div>
                                <div class="fpp-faq__answer">
                                    <div class="fpp-faq__answer-inner">
                                        <strong>FPP</strong> is the software that runs your display. <strong>OS</strong>
                                        is the underlying operating system (Debian Linux). They can be updated
                                        independently but major FPP versions usually require an OS Upgrade.
                                    </div>
                                </div>
                            </div>
                            <div class="fpp-faq__item">
                                <div class="fpp-faq__question">
                                    Can I roll back an upgrade?
                                    <i class="fas fa-chevron-down"></i>
                                </div>
                                <div class="fpp-faq__answer">
                                    <div class="fpp-faq__answer-inner">
                                        FPP updates can be rolled back via the changelog. OS upgrades are harder to
                                        reverse - always backup your configuration first!
                                    </div>
                                </div>
                            </div>
                            <div class="fpp-faq__item">
                                <div class="fpp-faq__question">
                                    Are my playlists and sequences safe?
                                    <i class="fas fa-chevron-down"></i>
                                </div>
                                <div class="fpp-faq__answer">
                                    <div class="fpp-faq__answer-inner">
                                        Yes! All upgrades preserve your media files. However, backing up before major
                                        upgrades is always a good practice.
                                    </div>
                                </div>
                            </div>
                            <div class="fpp-faq__item">
                                <div class="fpp-faq__question">
                                    Will my settings, playlists, schedules and sequences be preserved?
                                    <i class="fas fa-chevron-down"></i>
                                </div>
                                <div class="fpp-faq__answer">
                                    <div class="fpp-faq__answer-inner">
                                        Yes! Both update methods preserve your configuration files, sequences,
                                        playlists, and media files. Your settings are stored in a directory which is not
                                        affected by updates. However, it's always good practice to backup before major
                                        upgrades, especially OS upgrades, as they involve more significant changes to
                                        the underlying system.
                                    </div>
                                </div>
                            </div>
                        </div>
                    </div>
                </div>

                <!-- Resources -->
                <div class="fpp-info-panel fpp-info-panel--wide">
                    <h4 class="fpp-info-panel__title"><i class="fas fa-link"></i> Resources</h4>
                    <ul class="fpp-resources-list fpp-resources-list--spread">
                        <li><i class="fas fa-code-branch"></i> <a href="https://github.com/FalconChristmas/fpp"
                                target="_blank">GitHub Repository</a></li>
                        <li><i class="fas fa-book"></i> <a href="https://falconchristmas.github.io/FPP_Manual(9.x).pdf"
                                target="_blank">Documentation</a></li>
                        <li><i class="fas fa-microchip"></i> <a href="cape-info.php">Cape Info and EEPROM Signing</a>
                        </li>
                        <li><i class="fas fa-users"></i> <a href="https://www.facebook.com/groups/falconplayer"
                                target="_blank">Facebook Group</a></li>
                        <li><i class="fas fa-comments"></i> <a href="http://www.falconchristmas.com/forum"
                                target="_blank">Forums</a></li>
                        <li><i class="fas fa-bug"></i> <a href="https://github.com/FalconChristmas/fpp/issues"
                                target="_blank">Report Issues</a></li>
                        <li><i class="fas fa-heart"></i> <a href="system-stats.php">System Health</a></li>
                    </ul>
                </div>
            </div>
        </div>
    </div>
    <?php include 'common/footer.inc'; ?>
</body>

</html>
