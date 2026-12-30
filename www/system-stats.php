<?php
if (isset($_GET['cpu'])) {
    $skipJSsettings = true;
    require_once 'config.php';
    require_once 'common.php';
    header('Content-Type: application/json');
    // The load average rides along so the Busyness bars follow it live.
    echo json_encode(['cpu' => get_cpu_stats_raw(), 'load' => sys_getloadavg()]);
    exit;
}
?>
<!DOCTYPE html>
<html>

<head>
    <?php
    include 'common/htmlMeta.inc';
    require_once 'config.php';
    require_once 'common.php';

    include 'common/menuHead.inc';
    ?>
    <title><?php echo $pageTitle; ?></title>
    <link rel="stylesheet" href="css/fpp-system-design.css?ref=<?= filemtime('css/fpp-system-design.css'); ?>">
    <script>
        var uptimeInterval;
        var uptimeSeconds = 0;

        var healthCheckSource = null;

        // Track which checks have received results
        var receivedChecks = {};

        // Track the latest status ('pass'/'warn'/'fail') per check id, so
        // recovery actions can be surfaced for degraded media checks.
        var checkStatuses = {};

        function HealthCheckDone() {
            $('#btnStartHealthCheck').prop('disabled', false);
            $('#btnStartHealthCheck i').removeClass('fa-spin');
            if (healthCheckSource) {
                healthCheckSource.close();
                healthCheckSource = null;
            }

            // Re-evaluate recovery actions once all results are in
            updateRecoveryActions();

            // Mark any static checks that didn't receive results as "Skipped"
            var allChecks = healthChecks.left.concat(healthChecks.right);
            allChecks.forEach(function (check) {
                if (check.static && !receivedChecks[check.id]) {
                    var statusEl = $('#hc-' + check.id);
                    if (statusEl.length) {
                        statusEl.html(
                            '<i class="fas fa-minus-circle fpp-health-check__status-icon fpp-status--loading"></i>' +
                            '<span class="fpp-health-check__status-text" title="Skipped">Skipped</span>'
                        );
                    }
                }
            });
        }

        // Show a contextual recovery action when a media check is degraded.
        // PipeWire trouble -> restart the audio services (which also restarts
        // fppd). GStreamer trouble alone -> a plain fppd restart rebuilds the
        // in-process media pipeline, so reuse the existing fppd restart.
        function updateRecoveryActions() {
            var pw = checkStatuses['pipewire'];
            var gst = checkStatuses['gstreamer'];
            var el = $('#healthRecoveryActions');
            var html = '';

            if (pw === 'warn' || pw === 'fail') {
                html =
                    '<div class="fpp-alert fpp-alert--warning fpp-health-recovery__inner" role="alert">' +
                    '<i class="fas fa-wrench"></i>' +
                    '<span>The PipeWire audio stack needs attention. Restarting the audio services will bounce PipeWire and reconnect the media pipeline.</span>' +
                    '<button class="btn btn-warning" id="btnRestartAudio" onclick="RestartAudioServices();">' +
                    '<i class="fas fa-volume-high"></i> Restart Audio Services</button>' +
                    '</div>';
            } else if (gst === 'warn' || gst === 'fail') {
                html =
                    '<div class="fpp-alert fpp-alert--warning fpp-health-recovery__inner" role="alert">' +
                    '<i class="fas fa-wrench"></i>' +
                    '<span>GStreamer reported a problem. Restarting FPPD rebuilds the media pipeline from scratch.</span>' +
                    '<button class="btn btn-warning" id="btnRestartFPPDMedia" onclick="RestartFPPDForMedia();">' +
                    '<i class="fas fa-sync-alt"></i> Restart FPPD</button>' +
                    '</div>';
            }

            if (html) {
                el.html(html).removeClass('d-none');
            } else {
                el.addClass('d-none').empty();
            }
        }

        function RestartAudioServices() {
            if (!confirm('This will restart the PipeWire audio services and then restart FPPD to reconnect the media pipeline.\n\nAny currently playing sequence or audio will be interrupted.\n\nContinue?')) {
                return;
            }
            var btn = $('#btnRestartAudio');
            btn.prop('disabled', true).html('<i class="fas fa-spinner fa-spin"></i> Restarting...');
            $.ajax({ url: 'api/pipewire/audio/services/restart', method: 'POST' })
                .done(function (data) {
                    if (data && data.status === 'OK') {
                        $.jGrowl('Audio services restarted; FPPD is restarting', { themeState: 'success' });
                    } else {
                        $.jGrowl((data && data.message) ? data.message : 'Restart reported errors', { themeState: 'danger' });
                    }
                })
                .fail(function () {
                    $.jGrowl('Failed to restart audio services', { themeState: 'danger' });
                })
                .always(function () {
                    // Give fppd a few seconds to re-exec before re-checking
                    setTimeout(StartHealthCheck, 5000);
                });
        }

        function RestartFPPDForMedia() {
            if (!confirm('Restart FPPD to rebuild the media / GStreamer pipeline?\n\nAny currently playing sequence or audio will be interrupted.\n\nContinue?')) {
                return;
            }
            var btn = $('#btnRestartFPPDMedia');
            btn.prop('disabled', true).html('<i class="fas fa-spinner fa-spin"></i> Restarting...');
            $.post('api/system/fppd/restart')
                .done(function () {
                    $.jGrowl('FPPD restart requested', { themeState: 'success' });
                })
                .fail(function () {
                    $.jGrowl('FPPD restart failed', { themeState: 'danger' });
                })
                .always(function () {
                    setTimeout(StartHealthCheck, 5000);
                });
        }

        function getStatusIcon(status) {
            switch (status) {
                case 'pass': return 'fa-check-circle fpp-status--pass';
                case 'caution': return 'fa-check-circle fpp-status--caution';
                case 'warn': return 'fa-exclamation-circle fpp-status--warn';
                case 'fail': return 'fa-times-circle fpp-status--fail';
                default: return 'fa-spinner fa-spin fpp-status--loading';
            }
        }

        function updateHealthCheckItem(check) {
            var itemEl = $('[data-check="' + check.id + '"]');
            var statusEl = $('#hc-' + check.id);

            // Track that we received this check
            receivedChecks[check.id] = true;
            checkStatuses[check.id] = check.status;

            // Surface recovery actions as soon as a media check result arrives
            if (check.id === 'pipewire' || check.id === 'gstreamer') {
                updateRecoveryActions();
            }

            if (statusEl.length) {
                // check.message carries host-influenced data (hostname,
                // gateway IPs, disk usage); escape it for both the title
                // attribute and the HTML text content. Fall back to empty
                // string so a missing message renders blank, never the
                // literal text "undefined". Note: .text().html() serialises
                // a text node, which escapes & < > but NOT quotes, so the
                // double quote is escaped separately for the title="…"
                // attribute (single quotes need no escaping there).
                var escapedMsg = $('<span>').text(check.message || '').html().replace(/"/g, '&quot;');
                var statusHtml =
                    '<i class="fas ' + getStatusIcon(check.status) + ' fpp-health-check__status-icon"></i>' +
                    '<span class="fpp-health-check__status-text" title="' + escapedMsg + '">' + escapedMsg + '</span>';

                // Add expand icon if warning details are present
                if (check.details && check.details.length > 0) {
                    statusHtml += '<i class="fas fa-chevron-down fpp-health-check__expand-icon"></i>';
                }

                statusEl.html(statusHtml);

                // Expandable details (warnings)
                if (check.details && check.details.length > 0) {
                    itemEl.addClass('fpp-health-check__item--expandable');
                    itemEl.off('click').on('click', function () {
                        $(this).toggleClass('fpp-health-check__item--expanded');
                        $('#details-' + check.id).toggleClass('fpp-health-check__details--visible');
                    });

                    $('#details-' + check.id).remove();
                    var detailsHtml = '<div class="fpp-health-check__details" id="details-' + check.id + '"><ul>';
                    check.details.forEach(function (detail) {
                        var escaped = $('<span>').text(detail).html();
                        detailsHtml += '<li><i class="fas fa-circle"></i> ' + escaped + '</li>';
                    });
                    detailsHtml += '</ul></div>';
                    itemEl.after(detailsHtml);
                }

                // Show the item if it was hidden (conditional check)
                if (itemEl.length && conditionalChecks.includes(check.id)) {
                    itemEl.removeClass('d-none');
                }
            }
        }

        function updateHealthSummary(summary) {
            $('#hcPassCount').text(summary.pass).removeClass().addClass('fpp-health-summary__count fpp-status--pass');
            $('#hcWarnCount').text(summary.warn).removeClass().addClass('fpp-health-summary__count fpp-status--warn');
            $('#hcFailCount').text(summary.fail).removeClass().addClass('fpp-health-summary__count fpp-status--fail');
        }

        // Static checks are always shown and stay in their declared column/order.
        // Conditional checks (static: false) may never be emitted at all -- they're
        // listed at the tail of their column (after every static check) so a hidden
        // one never splices into the middle of the always-shown block.
        var healthChecks = {
            left: [
                { id: 'fppd', label: 'FPPD Daemon', icon: 'fa-play-circle', static: true },
                { id: 'warnings', label: 'FPPD Warnings', icon: 'fa-exclamation-triangle', static: true },
                { id: 'hostname', label: 'Unique Hostname', icon: 'fa-server', static: true },
                { id: 'rootdisk', label: 'Root Filesystem', icon: 'fa-hdd', static: true },
                { id: 'ntp', label: 'Time Sync (NTP)', icon: 'fa-clock', static: true },
                { id: 'pipewire', label: 'PipeWire Audio', icon: 'fa-volume-high', static: false },
                { id: 'scheduler', label: 'Scheduler', icon: 'fa-calendar-alt', static: false },
                { id: 'pluginunknown', label: 'Unknown Plugins', icon: 'fa-puzzle-piece', static: false }
            ],
            right: [
                { id: 'gateway', label: 'Default Gateway', icon: 'fa-network-wired', static: true },
                { id: 'gateway_ping', label: 'Gateway Reachable', icon: 'fa-exchange-alt', static: true },
                { id: 'internet', label: 'Internet Access', icon: 'fa-globe', static: true },
                { id: 'dns', label: 'DNS Resolution', icon: 'fa-search', static: true },
                { id: 'datetime', label: 'Browser Time Sync', icon: 'fa-clock', static: true },
                { id: 'gstreamer', label: 'GStreamer', icon: 'fa-film', static: false },
                { id: 'mediadisk', label: 'Media Partition', icon: 'fa-folder', static: false }
            ]
        };

        // Checks that may not be emitted at all (hidden until a result arrives)
        var conditionalChecks = ['scheduler', 'mediadisk', 'pipewire', 'gstreamer', 'pluginunknown'];

        function renderPlaceholder(check) {
            var hiddenClass = check.static ? '' : ' d-none';
            var statusHtml = check.static
                ? '<i class="fas fa-spinner fa-spin fpp-health-check__status-icon fpp-status--loading"></i>' +
                '<span class="fpp-health-check__status-text">Checking...</span>'
                : '';
            return '<li class="fpp-health-check__item' + hiddenClass + '" data-check="' + check.id + '">' +
                '<span class="fpp-health-check__label">' +
                '<i class="fas me-1 ' + check.icon + '"></i> ' + check.label +
                '</span>' +
                '<span class="fpp-health-check__status" id="hc-' + check.id + '">' +
                statusHtml +
                '</span>' +
                '</li>';
        }

        function StartHealthCheck() {
            $('#btnStartHealthCheck').prop('disabled', true);
            $('#btnStartHealthCheck i').addClass('fa-spin');

            // Reset tracking for new health check run
            receivedChecks = {};
            checkStatuses = {};
            $('#healthRecoveryActions').addClass('d-none').empty();

            // Build layout with pre-rendered placeholders
            var leftHtml = healthChecks.left.map(renderPlaceholder).join('');
            var rightHtml = healthChecks.right.map(renderPlaceholder).join('');

            $('#healthCheckOutput').html(
                '<div class="fpp-health-summary">' +
                '<div class="fpp-health-summary__item">' +
                '<span class="fpp-health-summary__count fpp-status--pass" id="hcPassCount">-</span>' +
                '<span class="fpp-health-summary__label">Passed</span>' +
                '</div>' +
                '<div class="fpp-health-summary__item">' +
                '<span class="fpp-health-summary__count fpp-status--warn" id="hcWarnCount">-</span>' +
                '<span class="fpp-health-summary__label">Warnings</span>' +
                '</div>' +
                '<div class="fpp-health-summary__item">' +
                '<span class="fpp-health-summary__count fpp-status--fail" id="hcFailCount">-</span>' +
                '<span class="fpp-health-summary__label">Issues</span>' +
                '</div>' +
                '</div>' +
                '<div class="row">' +
                '<div class="col-lg-6"><ul class="fpp-health-check" id="healthCheckLeft">' + leftHtml + '</ul></div>' +
                '<div class="col-lg-6"><ul class="fpp-health-check" id="healthCheckRight">' + rightHtml + '</ul></div>' +
                '</div>'
            );

            var timestamp = Math.floor(Date.now() / 1000);

            fetch('healthCheckSSE.php?timestamp=' + timestamp, { credentials: 'same-origin' })
                .then(function (response) {
                    if (!response.ok) throw new Error('HTTP ' + response.status);
                    var reader = response.body.getReader();
                    var decoder = new TextDecoder();
                    var buffer = '';

                    function processStream() {
                        reader.read().then(function (result) {
                            if (result.done) {
                                HealthCheckDone();
                                return;
                            }

                            buffer += decoder.decode(result.value, { stream: true });
                            var lines = buffer.split('\n');
                            buffer = lines.pop();

                            lines.forEach(function (line) {
                                if (line.startsWith('data: ')) {
                                    try {
                                        var check = JSON.parse(line.substring(6));
                                        if (check.id === 'done') {
                                            updateHealthSummary(check.summary);
                                        } else {
                                            updateHealthCheckItem(check);
                                        }
                                    } catch (e) { }
                                }
                            });

                            processStream();
                        }).catch(function () {
                            HealthCheckDone();
                        });
                    }

                    processStream();
                })
                .catch(function () {
                    HealthCheckDone();
                    $('#healthCheckOutput').html('<div class="alert alert-danger">Failed to run health check</div>');
                });
        }

        // Updates gauge with thresholds: { yellow: 60, red: 80, max: 100, unit: '%' }
        function updateGauge(gaugeId, value, thresholds) {
            var fillElement = document.getElementById(gaugeId + 'Fill');
            var valueElement = document.getElementById(gaugeId.replace('Gauge', 'Value'));
            if (!fillElement) return;

            var normalizedValue = thresholds.max
                ? Math.min((value / thresholds.max) * 100, 100)
                : value;

            // Calculate stroke-dasharray (circumference = 2 * π * 45 ≈ 282.7)
            var dashArray = (normalizedValue * 2.827).toFixed(1) + ' 282.7';
            fillElement.setAttribute('stroke-dasharray', dashArray);

            // Update color class based on thresholds
            fillElement.classList.remove('fpp-gauge__fill--success', 'fpp-gauge__fill--warning', 'fpp-gauge__fill--danger');
            if (value > thresholds.red) {
                fillElement.classList.add('fpp-gauge__fill--danger');
            } else if (value > thresholds.yellow) {
                fillElement.classList.add('fpp-gauge__fill--warning');
            } else {
                fillElement.classList.add('fpp-gauge__fill--success');
            }

            if (valueElement) {
                valueElement.textContent = value.toFixed(0) + thresholds.unit;
            }
        }

        function updateUptimeDisplay() {
            var days = Math.floor(uptimeSeconds / 86400);
            var hours = Math.floor((uptimeSeconds % 86400) / 3600);
            var minutes = Math.floor((uptimeSeconds % 3600) / 60);
            var seconds = uptimeSeconds % 60;

            $('#uptime-days').text(days.toString().padStart(2, '0'));
            $('#uptime-hours').text(hours.toString().padStart(2, '0'));
            $('#uptime-minutes').text(minutes.toString().padStart(2, '0'));
            $('#uptime-seconds').text(seconds.toString().padStart(2, '0'));
        }

        function formatBytes(bytes, decimals = 1) {
            if (bytes === 0) return '0 B';
            const k = 1024;
            const sizes = ['B', 'KB', 'MB', 'GB', 'TB'];
            const i = Math.floor(Math.log(bytes) / Math.log(k));
            return parseFloat((bytes / Math.pow(k, i)).toFixed(decimals)) + ' ' + sizes[i];
        }

        // CPU: EMA smoothing - reduce jitter
        var cpuPrev = null;
        var cpuEma = null;
        var cpuAlpha = 0.4;
        // 2 polls (~10 sec) to reach ~64% of a sustained change
        // 4 polls (~20 sec) to reach ~87%
        // 5 polls (~25 sec) to reach ~92%
        // The cores the load average is measured against (its 100%).
        <?php
        $loadCores = 4; // default
        if (file_exists('/proc/cpuinfo')) {
            preg_match_all('/^processor/m', file_get_contents('/proc/cpuinfo'), $matches);
            $loadCores = count($matches[0]) ?: 4;
        }
        ?>
        var loadCores = <?= $loadCores ?>;

        // The kernel's load average: runnable threads plus threads stuck in
        // uninterruptible sleep, so a process wedged in a driver keeps it up
        // with the CPU idle.  Refreshed with the CPU gauge, every 5 s.
        function updateLoadBars(loads) {
            if (!loads || loads.length < 3) {
                return;
            }
            ['1min', '5min', '15min'].forEach(function (name, i) {
                var load = parseFloat(loads[i]);
                var pct = Math.min((load / loadCores) * 100, 100);
                $('#load-' + name + '-value').text(load.toFixed(2));
                $('#load-' + name + '-bar').css('width', pct + '%').attr('aria-valuenow', pct);
                updateLoadColor($('#load-' + name + '-bar'), pct);
                if (i == 0) {
                    updateBusynessStatus(pct);
                }
            });
        }

        // When the last CPU reading came in.  After a longer gap than this (the
        // tab was hidden, or requests failed) the average starts again, or it
        // would cover the whole gap.  Without a failed request, two readings are
        // about 20 s apart at most: 5 s between polls plus the 15 s request timeout.
        var CPU_MAX_GAP_MS = 22000;
        var cpuReadAt = null;
        // A reading was only used as a baseline, after a long gap or a reboot, and
        // no reading has come on time since.
        var cpuSkipped = false;

        function fetchCpu() {
            return $.ajax({ url: 'system-stats.php?cpu=1', dataType: 'json', timeout: 15000 });
        }

        function updateCpuGauge(data) {
            if (!data) {
                return;
            }
            updateLoadBars(data.load);
            if (!data.cpu) {
                return;
            }
            var now = performance.now();
            var restart = cpuReadAt !== null && now - cpuReadAt > CPU_MAX_GAP_MS;
            cpuReadAt = now;
            if (restart) {
                cpuEma = null;
            } else {
                cpuSkipped = false;
            }
            var raw;
            if (data.cpu.mac !== undefined) {
                raw = data.cpu.mac;
            } else {
                var cur = data.cpu.map(Number);
                // The counters normally only go down when the player rebooted, and
                // then the difference means nothing.  All but iowait (4): the
                // kernel can lower that one at any time.
                var rebooted = cpuPrev !== null && cur.some(function (n, i) {
                    return i !== 4 && n < cpuPrev[i];
                });
                if (rebooted) {
                    cpuEma = null;
                }
                if (rebooted || (restart && !cpuSkipped)) {
                    // Only a baseline; the gauge moves with the next reading.  If
                    // that is late too, it shows the average over the gap: skipping
                    // every late reading would freeze the gauge on an overloaded box.
                    cpuSkipped = true;
                    cpuPrev = cur;
                    return;
                }
                var idle, total = 0;
                if (cpuPrev) {
                    idle = cur[3] - cpuPrev[3];
                    // iowait can go down; count that as no change.
                    for (var i = 0; i < cur.length; i++) total += Math.max(cur[i] - cpuPrev[i], 0);
                } else {
                    idle = cur[3];
                    for (var i = 0; i < cur.length; i++) total += cur[i];
                }
                raw = (total > 0) ? 100 - (idle * 100 / total) : 0;
                cpuPrev = cur;
            }
            cpuEma = (cpuEma === null) ? raw : cpuAlpha * raw + (1 - cpuAlpha) * cpuEma;
            updateGauge('cpuGauge', cpuEma, { yellow: 60, red: 80, unit: '%' });
        }

        // Temperature, fans and uptime come from the status fpp.js already
        // keeps current (WebSocket, or its own poll), so this page does not
        // fetch it again.
        var uptimeSeed = null;
        function updateFromStatus() {
            var data = lastStatusJSON;
            if (!data) {
                return;
            }
            // Temperature
            // Hidden on boards with no temperature sensor (e.g. BeagleBone)
            var tempSensor = data.sensors && data.sensors.find(function (s) { return s.valueType === 'Temperature'; });
            $('#temp-gauge-col').toggleClass('d-none', !tempSensor);
            if (tempSensor) {
                var temp = parseFloat(tempSensor.value);
                <?php if (isset($settings['temperatureInF']) && $settings['temperatureInF'] == 1) { ?>
                    temp = (temp * 9 / 5) + 32;
                    // Fahrenheit thresholds: 140°F (60°C), 176°F (80°C), max 212°F (100°C)
                    updateGauge('tempGauge', temp, { yellow: 140, red: 176, max: 212, unit: '°F' });
                <?php } else { ?>
                    // Celsius thresholds: 60°C, 80°C, max 100°C
                    updateGauge('tempGauge', temp, { yellow: 60, red: 80, max: 100, unit: '°C' });
                <?php } ?>
            }
            if (data.sensors) {
                updateFanData(data.sensors);
            }

            // Uptime
            // Only a new reading counts: this also runs when the status is merely
            // re-announced.  A late push reads too low, never too high, so the
            // clock is set forward from 2 s, but back only from 5 s (a reboot).
            if (data.systemUptimeTotalSeconds && data.systemUptimeTotalSeconds !== uptimeSeed) {
                uptimeSeed = data.systemUptimeTotalSeconds;
                var reading = parseInt(uptimeSeed);
                if (!uptimeInterval || reading - uptimeSeconds >= 2 || uptimeSeconds - reading >= 5) {
                    uptimeSeconds = reading;
                    updateUptimeDisplay();
                }
                if (!uptimeInterval) {
                    uptimeInterval = setInterval(function () { uptimeSeconds++; updateUptimeDisplay(); }, 1000);
                }
            }
        }

        // Run request (which returns a jQuery promise) immediately, then every ms
        // milliseconds, while the tab is visible; if the tab opens hidden, the
        // first run waits until it is shown.  The next run is only scheduled once
        // the last has finished, so a slow box never has them stack up.  show, if
        // given, gets the result; it is attached after the rescheduling, so an
        // exception in it cannot stop the polling.
        function pollWhileVisible(request, ms, show) {
            var timer = null;
            var busy = false;
            var last = -ms;
            function schedule() {
                clearTimeout(timer);
                if (busy || isHidden()) {
                    return;
                }
                timer = setTimeout(run, Math.max(0, last + ms - performance.now()));
            }
            function run() {
                busy = true;
                request().always(function () {
                    busy = false;
                    last = performance.now();
                    schedule();
                }).done(show);
            }
            document.addEventListener('visibilitychange', schedule);
            schedule();
        }

        function updateDiskStorage() {
            <?php
            // Get root disk info
            $rootTotal = disk_total_space("/");
            $rootFree = disk_free_space("/");
            $rootUsed = $rootTotal - $rootFree;
            $rootPct = ($rootUsed / $rootTotal) * 100;

            // Get root device name
            $rootDevice = 'unknown';
            if (file_exists("/bin/findmnt")) {
                exec('findmnt -n -o SOURCE / | colrm 1 5', $output, $return_val);
                if ($return_val == 0 && !empty($output[0])) {
                    $rootDevice = trim($output[0]);
                }
            }

            // Check if media is on different device
            $mediaDirectory = $settings['mediaDirectory'] ?? '/home/fpp/media';
            $mediaTotal = disk_total_space($mediaDirectory);
            $mediaFree = disk_free_space($mediaDirectory);
            $mediaSeparate = false;

            if ($mediaDirectory !== '' && file_exists("/bin/findmnt")) {
                exec('findmnt -n -o SOURCE ' . escapeshellarg($mediaDirectory) . ' | colrm 1 5', $output2, $return_val2);
                if ($return_val2 == 0 && !empty($output2[0])) {
                    $mediaDevice = trim($output2[0]);
                    $mediaSeparate = ($mediaDevice !== $rootDevice);
                }
            }
            ?>

            // Root partition
            var rootUsed = <?= $rootUsed ?>;
            var rootTotal = <?= $rootTotal ?>;
            var rootFree = <?= $rootFree ?>;
            var rootPct = <?= $rootPct ?>;

            $('#root-device').text('<?= addslashes($rootDevice) ?>');
            $('#root-info').text(formatBytes(rootUsed) + ' / ' + formatBytes(rootTotal) + ' (' + formatBytes(rootFree) + ' free)');
            $('#root-bar').css('width', rootPct + '%').attr('aria-valuenow', rootPct);
            updateDiskColor($('#root-bar'), rootPct);

            <?php if ($mediaSeparate) {
                $mediaUsed = $mediaTotal - $mediaFree;
                $mediaPct = ($mediaUsed / $mediaTotal) * 100;
                ?>
                // Media partition
                var mediaUsed = <?= $mediaUsed ?>;
                var mediaTotal = <?= $mediaTotal ?>;
                var mediaFree = <?= $mediaFree ?>;
                var mediaPct = <?= $mediaPct ?>;

                $('#media-row').removeClass('d-none');
                $('#media-device').text('<?= addslashes($mediaDevice) ?>');
                $('#media-info').text(formatBytes(mediaUsed) + ' / ' + formatBytes(mediaTotal) + ' (' + formatBytes(mediaFree) + ' free)');
                $('#media-bar').css('width', mediaPct + '%').attr('aria-valuenow', mediaPct);
                updateDiskColor($('#media-bar'), mediaPct);

                // Show disk warning if media or root partition is over 85%
                if (mediaPct > 85 || rootPct > 85) {
                    $('#disk-warning').removeClass('d-none');
                } else {
                    $('#disk-warning').addClass('d-none');
                }
            <?php } else { ?>
                $('#media-row').addClass('d-none');

                // Show disk warning if root partition is over 85%
                if (rootPct > 85) {
                    $('#disk-warning').removeClass('d-none');
                } else {
                    $('#disk-warning').addClass('d-none');
                }
            <?php } ?>
        }

        function updateDiskColor(element, percent) {
            element.removeClass('bg-success bg-warning bg-danger');
            if (percent > 85) {
                element.addClass('bg-danger');
            } else if (percent > 70) {
                element.addClass('bg-warning');
            } else {
                element.addClass('bg-success');
            }
        }

        function updateLoadColor(element, percent) {
            element.removeClass('bg-success bg-warning bg-danger');
            if (percent > 80) {
                element.addClass('bg-danger');
            } else if (percent > 60) {
                element.addClass('bg-warning');
            } else {
                element.addClass('bg-success');
            }
        }

        function updateBusynessStatus(pct) {
            var statusEl = document.getElementById('busyness-status');
            if (!statusEl) return;
            var text, icon, cls;
            if (pct > 90) {
                text = 'Overloaded';
                icon = 'fa-exclamation-triangle';
                cls = 'fpp-status--fail';
            } else if (pct > 70) {
                text = 'Busy';
                icon = 'fa-exclamation-circle';
                cls = 'fpp-status--warn';
            } else {
                text = 'Running smoothly';
                icon = 'fa-check-circle';
                cls = 'fpp-status--pass';
            }
            statusEl.innerHTML = '<i class="fas ' + icon + ' ' + cls + '"></i> ' + text;
            statusEl.className = 'busyness-status ' + cls;
        }

        function updateFanData(sensors) {
            var fans = sensors.filter(function (s) { return s.valueType === 'FanSpeed'; });
            if (fans.length === 0) {
                $('#fan-monitoring-row').addClass('d-none');
                return;
            }
            $('#fan-monitoring-row').removeClass('d-none');
            var html = '';
            fans.forEach(function (fan) {
                html += '<div class="fan-entry">' +
                    '<span class="fan-label">' + fan.label + '</span>' +
                    '<span class="fan-value">' + fan.value + ' RPM</span>' +
                    '</div>';
            });
            $('#fan-data').html(html);
        }

        // Show the length of the list at url in #stat-<name>.  The promise always
        // resolves, once the request is over: $.when gives up at the first
        // failure, with the other requests still running.  A failed request leaves
        // its count as it was.
        function updateCount(name, url) {
            var finished = $.Deferred();
            // The timeout is only for a connection that is lost.  It is long
            // because it does not stop the find on the player: giving up on a slow
            // one would start a second beside it.
            $.ajax({ url: url, timeout: 300000 }).always(function () {
                finished.resolve();
            }).done(function (data) {
                $('#stat-' + name).text(Array.isArray(data) ? data.length : 0);
            });
            return finished.promise();
        }

        function updatePlayerStats() {
            return $.when(
                updateCount('playlists', 'api/playlists'),
                updateCount('schedules', 'api/schedule'),
                updateCount('sequences', 'api/files/sequences?nameOnly=1'),
                updateCount('audio', 'api/files/music?nameOnly=1'),
                updateCount('videos', 'api/files/videos?nameOnly=1'),
                updateCount('effects', 'api/files/effects?nameOnly=1'),
                updateCount('scripts', 'api/files/scripts?nameOnly=1')
            );
        }

        $(document).ready(function () {
            StartHealthCheck();
            $('#cpu-cores').text(loadCores);
            // Rendered into the page by PHP, so once is enough
            updateDiskStorage();
            OnSystemStatusChange(updateFromStatus);
            updateFromStatus();
            pollWhileVisible(fetchCpu, 5000, updateCpuGauge);
            // Each file count is a recursive find on the player, and they rarely change
            pollWhileVisible(updatePlayerStats, 60000);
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
            <h1 class="title">Health and Status</h1>
            <div class="pageContent">

                <?php
                if (isset($settings["UnpartitionedSpace"]) && $settings["UnpartitionedSpace"] > 0) {
                    ?>
                    <div id='upgradeFlag' class="fpp-alert fpp-alert--danger" role="alert">
                        SD card has unused space. Go to
                        <a href="settings.php#settings-storage">Storage Settings</a> to expand the
                        file system or create a new storage partition.
                    </div>
                    <?php
                }
                ?>

                <!-- Disk Space Warning Banner -->
                <div id="disk-warning" class="fpp-alert fpp-alert--danger d-none" role="alert">
                    <i class="fas fa-exclamation-triangle"></i>
                    <span>
                        <strong>High Disk Usage Detected!</strong>
                        Your disk is running low on space. Consider cleaning up old files in the
                        <a href="filemanager.php">File Manager</a>.
                    </span>
                </div>

                <!-- Health Check Section -->
                <div class="card compact-card health-check-card">
                    <button class="fpp-health-rerun-btn" id="btnStartHealthCheck" onclick="StartHealthCheck();">
                        <i class="fas fa-sync-alt"></i> Re-run
                    </button>
                    <div class="card-header">
                        <h3><i class="fa-solid fa-stethoscope"></i> System Health</h3>
                    </div>
                    <div class="card-body">
                        <div id='healthCheckOutput'></div>
                        <div id="healthRecoveryActions" class="fpp-health-recovery d-none"></div>
                    </div>
                </div>

                <!-- System Monitoring Gauges -->
                <div class="row">
                    <div class="col-md">
                        <div class="card compact-card fpp-gauge">
                            <div class="card-header">
                                <h5><i class="fa-solid fa-microchip"></i> CPU Usage</h5>
                            </div>
                            <div class="card-body">
                                <div class="fpp-gauge__container">
                                    <div class="fpp-gauge__circle">
                                        <svg viewBox="0 0 100 100">
                                            <circle class="fpp-gauge__bg" cx="50" cy="50" r="45"></circle>
                                            <circle class="fpp-gauge__fill fpp-gauge__fill--success" id="cpuGaugeFill"
                                                cx="50" cy="50" r="45" stroke-dasharray="0 282.7"></circle>
                                        </svg>
                                        <div class="fpp-gauge__value" id="cpuValue">--%</div>
                                    </div>
                                </div>
                                <div class="fpp-gauge__label">Current CPU</div>
                            </div>
                        </div>
                    </div>
                    <div class="col-md">
                        <?php
                        $memInfo = get_server_memory_info();
                        $memTotal = $memInfo['total'];
                        $memFree = $memInfo['free'];
                        $memUsed = $memInfo['used'];
                        $memBufferCache = $memInfo['buffer_cache'];
                        $memUsage = $memInfo['usage_percent'];
                        $memBufferUsage = $memInfo['buffer_percent'];
                        $memFreeUsage = $memInfo['free_percent'];
                        $memTotalUsage = $memInfo['total_used_percent'];
                        $memClass = "fpp-gauge__fill--success";
                        if ($memUsage > 60)
                            $memClass = "fpp-gauge__fill--warning";
                        if ($memUsage > 80)
                            $memClass = "fpp-gauge__fill--danger";

                        function formatMemBytes($bytes, $decimals = 1)
                        {
                            if ($bytes == 0)
                                return '0 B';
                            $k = 1024;
                            $sizes = ['B', 'KB', 'MB', 'GB', 'TB'];
                            $i = floor(log($bytes) / log($k));
                            return round($bytes / pow($k, $i), $decimals) . ' ' . $sizes[$i];
                        }
                        ?>
                        <div class="card compact-card fpp-gauge">
                            <div class="card-header">
                                <h5>
                                    <span><i class="fa-solid fa-memory"></i> Memory Usage</span>
                                    <i class="fas fa-question-circle fpp-help-popover ms-auto"
                                        data-help-content="memoryHelpContent" data-help-title="Memory Types"
                                        style="font-size: 0.8em; cursor: help;"></i>
                                </h5>
                            </div>
                            <div id="memoryHelpContent" class="d-none">
                                <div class="fpp-help-content">
                                    <p><span class="fpp-help-swatch fpp-help-swatch--success"></span><strong>Used
                                            Memory</strong><br>
                                        Memory actively used by applications and the OS.</p>
                                    <p><span
                                            class="fpp-help-swatch fpp-help-swatch--info"></span><strong>Buffer/Cache</strong><br>
                                        Memory used for disk caching. Can be reclaimed if needed.</p>
                                    <p><span class="fpp-help-swatch fpp-help-swatch--muted"></span><strong>Free
                                            Memory</strong><br>
                                        Completely unused memory.</p>
                                    <hr>
                                    <p class="mb-0"><em>High buffer/cache is normal — it means your system
                                            is efficiently using available RAM.</em></p>
                                </div>
                            </div>
                            <div class="card-body">
                                <div class="fpp-gauge__container">
                                    <div class="fpp-gauge__circle">
                                        <svg viewBox="0 0 100 100">
                                            <circle class="fpp-gauge__bg" cx="50" cy="50" r="45"></circle>
                                            <circle class="fpp-gauge__fill <?php echo $memClass; ?>" id="memGaugeFill"
                                                cx="50" cy="50" r="45"
                                                stroke-dasharray="<?php printf('%.1f', $memUsage * 2.827); ?> 282.7">
                                                <title>Used: <?php echo formatMemBytes($memUsed); ?>
                                                    (<?php printf('%.1f', $memUsage); ?>%)</title>
                                            </circle>
                                            <circle class="fpp-gauge__fill fpp-gauge__fill--buffer" cx="50" cy="50"
                                                r="45"
                                                stroke-dasharray="<?php printf('%.1f', $memBufferUsage * 2.827); ?> 282.7"
                                                style="transform: rotate(<?php printf('%.1f', $memUsage * 3.6); ?>deg); transform-origin: 50% 50%;">
                                                <title>Buffer/Cache: <?php echo formatMemBytes($memBufferCache); ?>
                                                    (<?php printf('%.1f', $memBufferUsage); ?>%)</title>
                                            </circle>
                                            <circle class="fpp-gauge__fill fpp-gauge__fill--free" cx="50" cy="50" r="45"
                                                stroke-dasharray="<?php printf('%.1f', $memFreeUsage * 2.827); ?> 282.7"
                                                style="transform: rotate(<?php printf('%.1f', $memTotalUsage * 3.6); ?>deg); transform-origin: 50% 50%;">
                                                <title>Free: <?php echo formatMemBytes($memFree); ?>
                                                    (<?php printf('%.1f', $memFreeUsage); ?>%)</title>
                                            </circle>
                                        </svg>
                                        <div class="fpp-gauge__value" id="memValue">
                                            <?php printf('%.0f', $memUsage); ?>%
                                            <span
                                                class="fpp-gauge__total"><?php echo formatMemBytes($memTotal); ?></span>
                                        </div>
                                    </div>
                                </div>
                                <div class="fpp-gauge__label">
                                    <?php echo formatMemBytes($memUsed); ?> used
                                    <span
                                        class="opacity-75 ms-1">(+<?php echo formatMemBytes($memBufferCache); ?>
                                        cache)</span>
                                    <br>
                                    <span class="opacity-75"><?php echo formatMemBytes($memFree); ?> free</span>
                                </div>
                            </div>
                        </div>
                    </div>
                    <div class="col-md d-none" id="temp-gauge-col">
                        <div class="card compact-card fpp-gauge">
                            <div class="card-header">
                                <h5><i class="fa-solid fa-temperature-half"></i> Temperature</h5>
                            </div>
                            <div class="card-body">
                                <div class="fpp-gauge__container">
                                    <div class="fpp-gauge__circle">
                                        <svg viewBox="0 0 100 100">
                                            <circle class="fpp-gauge__bg" cx="50" cy="50" r="45"></circle>
                                            <circle class="fpp-gauge__fill fpp-gauge__fill--success" id="tempGaugeFill"
                                                cx="50" cy="50" r="45" stroke-dasharray="0 282.7"></circle>
                                        </svg>
                                        <div class="fpp-gauge__value" id="tempValue">--°</div>
                                    </div>
                                </div>
                                <div class="fpp-gauge__label" id="tempLabel">CPU Temperature
                                    (<?php echo (isset($settings['temperatureInF']) && $settings['temperatureInF'] == 1) ? '°F' : '°C'; ?>)
                                </div>
                            </div>
                        </div>
                    </div>
                </div>

                <!-- Fan Monitoring -->
                <div class="row d-none" id="fan-monitoring-row">
                    <div class="col-12">
                        <div class="card compact-card">
                            <div class="card-header">
                                <h3><i class="fa-solid fa-fan"></i> Fan Monitoring</h3>
                            </div>
                            <div class="card-body">
                                <div id="fan-data" class="fan-data-container"></div>
                            </div>
                        </div>
                    </div>
                </div>

                <!-- Disk Utilization -->
                <div class="card compact-card">
                    <div class="card-header">
                        <h3><i class="fas fa-hdd"></i> Disk Utilization</h3>
                    </div>
                    <div class="card-body">
                        <div class="disk-row">
                            <div class="disk-label">
                                <span class="disk-device">Root Partition (<span id="root-device">--</span>)</span>
                                <span class="disk-info" id="root-info">-- / --</span>
                            </div>
                            <div class="progress">
                                <div id="root-bar" class="progress-bar bg-success" role="progressbar" style="width: 0%"
                                    aria-valuenow="0" aria-valuemin="0" aria-valuemax="100"></div>
                            </div>
                        </div>
                        <div class="disk-row d-none" id="media-row">
                            <div class="disk-label">
                                <span class="disk-device">Media Partition (<span id="media-device">--</span>)</span>
                                <span class="disk-info" id="media-info">-- / --</span>
                            </div>
                            <div class="progress">
                                <div id="media-bar" class="progress-bar bg-success" role="progressbar" style="width: 0%"
                                    aria-valuenow="0" aria-valuemin="0" aria-valuemax="100"></div>
                            </div>
                        </div>
                    </div>
                </div>

                <!-- Second Row: Uptime, Load Average, Player Stats -->
                <div class="row">
                    <!-- FPP Uptime -->
                    <div class="col-md-4">
                        <div class="card compact-card">
                            <div class="card-header">
                                <h3><i class="fas fa-clock"></i> System Uptime</h3>
                            </div>
                            <div class="card-body uptime-display">
                                <div class="uptime-counters">
                                    <div class="uptime-segment">
                                        <div class="uptime-number" id="uptime-days">00</div>
                                        <div class="uptime-label">Days</div>
                                    </div>
                                    <div class="uptime-separator">:</div>
                                    <div class="uptime-segment">
                                        <div class="uptime-number" id="uptime-hours">00</div>
                                        <div class="uptime-label">Hours</div>
                                    </div>
                                    <div class="uptime-separator">:</div>
                                    <div class="uptime-segment">
                                        <div class="uptime-number" id="uptime-minutes">00</div>
                                        <div class="uptime-label">Minutes</div>
                                    </div>
                                    <div class="uptime-separator">:</div>
                                    <div class="uptime-segment">
                                        <div class="uptime-number" id="uptime-seconds">00</div>
                                        <div class="uptime-label">Seconds</div>
                                    </div>
                                </div>
                                <?php
                                $lastBoot = "";
                                if ($settings["Platform"] != "MacOS") {
                                    $lastBoot = exec("uptime -s", $output, $return_val);
                                    if ($return_val != 0) {
                                        $lastBoot = "";
                                    }
                                    unset($output);
                                }
                                if ($lastBoot != "") {
                                    ?>
                                    <div class="uptime-started"><i class="fas fa-power-off"></i> System started:
                                        <?php echo $lastBoot; ?>
                                    </div>
                                <?php } ?>
                            </div>
                        </div>
                    </div>

                    <!-- Load Average -->
                    <div class="col-md-4">
                        <?php
                        $_la = sys_getloadavg();
                        $_nc = 4;
                        if (file_exists('/proc/cpuinfo')) {
                            preg_match_all('/^processor/m', file_get_contents('/proc/cpuinfo'), $_m);
                            $_nc = count($_m[0]) ?: 4;
                        }
                        $_lp = min(($_la[0] / $_nc) * 100, 100);
                        $_traffic = $_lp > 90 ? 'heavy' : ($_lp > 70 ? 'moderate' : 'light');
                        ?>
                        <div class="card compact-card">
                            <div class="card-header">
                                <h3 class="d-flex align-items-center">
                                    <span><i class="fas fa-tachometer-alt"></i> System Busyness</span>
                                    <i class="fas fa-question-circle fpp-help-popover ms-auto"
                                        data-help-content="busynessHelpContent" data-help-title="System Busyness"
                                        style="font-size: 0.8em; cursor: help;"></i>
                                </h3>
                            </div>
                            <?php
                            $coresNum = (int) $_nc;
                            $threshGreen = number_format($coresNum * 0.70, 2);
                            $threshYellow = number_format($coresNum * 0.90, 2);
                            ?>
                            <div id="busynessHelpContent" class="d-none">
                                <div class="fpp-help-content">
                                    <p><span class="fpp-help-swatch fpp-help-swatch--success"></span><strong>Running
                                            smoothly</strong> (below <?= $threshGreen ?>)<br>
                                        Traffic is light — your system has plenty of capacity.</p>
                                    <p><span
                                            class="fpp-help-swatch fpp-help-swatch--warning"></span><strong>Busy</strong>
                                        (<?= $threshGreen ?> – <?= $threshYellow ?>)<br>
                                        Traffic is moderate — things are getting congested.</p>
                                    <p><span
                                            class="fpp-help-swatch fpp-help-swatch--danger"></span><strong>Overloaded</strong>
                                        (above <?= $threshYellow ?>)<br>
                                        Traffic is heavy — your system is in gridlock.</p>
                                    <hr>
                                    <p class="mb-0"><em>Your system is like a highway with <?= $coresNum ?>
                                            lanes (CPU cores). The numbers show average load over 1, 5, and 15 minutes.
                                            Right now, traffic is <?= $_traffic ?>.</em></p>
                                </div>
                            </div>
                            <div class="card-body">
                                <div class="load-bar-container">
                                    <div class="load-label">
                                        <span>1 minute</span>
                                        <span id="load-1min-value">--</span>
                                    </div>
                                    <div class="progress">
                                        <div id="load-1min-bar" class="progress-bar bg-success" role="progressbar"
                                            style="width: 0%" aria-valuenow="0" aria-valuemin="0" aria-valuemax="100">
                                        </div>
                                    </div>
                                </div>
                                <div class="load-bar-container">
                                    <div class="load-label">
                                        <span>5 minutes</span>
                                        <span id="load-5min-value">--</span>
                                    </div>
                                    <div class="progress">
                                        <div id="load-5min-bar" class="progress-bar bg-success" role="progressbar"
                                            style="width: 0%" aria-valuenow="0" aria-valuemin="0" aria-valuemax="100">
                                        </div>
                                    </div>
                                </div>
                                <div class="load-bar-container">
                                    <div class="load-label">
                                        <span>15 minutes</span>
                                        <span id="load-15min-value">--</span>
                                    </div>
                                    <div class="progress">
                                        <div id="load-15min-bar" class="progress-bar bg-success" role="progressbar"
                                            style="width: 0%" aria-valuenow="0" aria-valuemin="0" aria-valuemax="100">
                                        </div>
                                    </div>
                                </div>
                                <div id="busyness-status" class="busyness-status"></div>
                                <div class="load-avg-info">
                                    <i class="fas fa-microchip"></i> <span id="cpu-cores">--</span> CPU cores available
                                </div>
                            </div>
                        </div>
                    </div>

                    <!-- Player Statistics -->
                    <div class="col-md-4">
                        <div class="card compact-card">
                            <div class="card-header">
                                <h3><i class="fas fa-chart-bar"></i> Player Statistics</h3>
                            </div>
                            <div class="card-body">
                                <a href="scheduler.php" class="stat-link">
                                    <span class="stat-name">Schedules</span>
                                    <span class="stat-count" id="stat-schedules">0</span>
                                </a>
                                <a href="playlists.php" class="stat-link">
                                    <span class="stat-name">Playlists</span>
                                    <span class="stat-count" id="stat-playlists">0</span>
                                </a>
                                <a href="filemanager.php" class="stat-link">
                                    <span class="stat-name">Sequences</span>
                                    <span class="stat-count" id="stat-sequences">0</span>
                                </a>
                                <a href="filemanager.php#tab-audio" class="stat-link">
                                    <span class="stat-name">Audio Files</span>
                                    <span class="stat-count" id="stat-audio">0</span>
                                </a>
                                <a href="filemanager.php#tab-video" class="stat-link">
                                    <span class="stat-name">Videos</span>
                                    <span class="stat-count" id="stat-videos">0</span>
                                </a>
                                <a href="filemanager.php#tab-effects" class="stat-link">
                                    <span class="stat-name">Effects</span>
                                    <span class="stat-count" id="stat-effects">0</span>
                                </a>
                                <a href="filemanager.php#tab-scripts" class="stat-link">
                                    <span class="stat-name">Scripts</span>
                                    <span class="stat-count" id="stat-scripts">0</span>
                                </a>
                            </div>
                        </div>
                    </div>
                </div>

            </div>
        </div>
    </div>
    <?php include 'common/footer.inc'; ?>
    <script>
        // Initialize popovers
        var popoverTriggerList = [].slice.call(document.querySelectorAll('[data-bs-toggle="popover"]'));
        var popoverList = popoverTriggerList.map(function (popoverTriggerEl) {
            return new bootstrap.Popover(popoverTriggerEl);
        });

        document.querySelectorAll('.fpp-help-popover').forEach(function (icon) {
            var contentEl = document.getElementById(icon.dataset.helpContent);
            if (contentEl) {
                new bootstrap.Popover(icon, {
                    title: icon.dataset.helpTitle || '',
                    content: contentEl.innerHTML,
                    html: true,
                    trigger: 'hover focus',
                    placement: 'bottom',
                    sanitize: false
                });
            }
        });
    </script>
</body>

</html>
