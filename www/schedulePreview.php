<?
require_once 'config.php';

$endTimes = array();
$depth = 0;

// These go into style attributes unescaped: only a bare hex color is used.
function SchedulePreviewColor($setting, $default)
{
    $v = (string) GetSettingValue($setting, $default);
    return preg_match('/^[0-9A-Fa-f]{6}$/', $v) ? $v : $default;
}
$colors = array(
    array(
        SchedulePreviewColor('tableColorPair1A', '00FFFF'),
        SchedulePreviewColor('tableColorPair1B', 'ADD8E6')
    ),
    array(
        SchedulePreviewColor('tableColorPair2A', '008000'),
        SchedulePreviewColor('tableColorPair2B', '808000')
    ),
    array(
        SchedulePreviewColor('tableColorPair3A', '808080'),
        SchedulePreviewColor('tableColorPair3B', 'C0C0C0')
    ),
    array(
        SchedulePreviewColor('tableColorPair4A', 'A52A2A'),
        SchedulePreviewColor('tableColorPair4B', 'FFFF00')
    ),
);
$colorIndexes = array(0, 0, 0, 0);
$depthsInUse = array();
$priorities = array();
$maxDepth = 0;

// What fppd has scheduled.  Straight from fppd's port, past Apache's proxy
// limits, so it needs a limit of its own: without one an fppd that accepts and
// never answers held this request (and the scheduler page, which asks for it
// synchronously) for PHP's default_socket_timeout, 900 s.  fppd answers in
// milliseconds.
$scheduleCtx = stream_context_create(array('http' => array('timeout' => 5)));
$json = @file_get_contents('http://localhost:32322/fppd/schedule', false, $scheduleCtx);
$data = ($json === false) ? null : json_decode($json, true);
if (!isset($data['schedule']['items']) || !is_array($data['schedule']['items'])) {
    echo "<center><font color='red'><b>The schedule preview needs fppd, which is not running or not answering.</b></font></center>\n";
    exit;
}

// Load user-defined holidays and merge with locale holidays
$userHolidaysFile = $settings['configDirectory'] . '/user-holidays.json';
if (file_exists($userHolidaysFile)) {
    $userHolidaysJson = file_get_contents($userHolidaysFile);
    $userHolidays = json_decode($userHolidaysJson, true);
    if (is_array($userHolidays)) {
        // Ensure settings has locale array
        if (!isset($settings['locale'])) {
            $settings['locale'] = array();
        }
        if (!isset($settings['locale']['holidays'])) {
            $settings['locale']['holidays'] = array();
        }
        // Merge user holidays with locale holidays
        $settings['locale']['holidays'] = array_merge($settings['locale']['holidays'], $userHolidays);
    }
}

// Holiday name for the occurrence's start or end date (with its " +7 days"
// / " -1 day" offset when the entry has one), or '' when this occurrence
// isn't anchored on a holiday.  $field limits the check to 'startDate' or
// 'endDate'; by default the end date wins when both match, as the calendar
// labels only want one name.
// Schedule entries are user data (and arrive from the schedule JSON), so every
// value is escaped as it goes into this page's markup.
function sp_h($v)
{
    return htmlspecialchars((string) $v, ENT_QUOTES, 'UTF-8');
}

// A date has only digits, '-' and '/' in it, else it is a holiday's short
// name, which can start with a digit: 4thofJuly.  As fppd reads it.
function isHolidayName($date)
{
    return preg_match('/[^-\/0-9]/', (string) $date) === 1;
}

function checkIfHoliday($item, $wrap = false, $field = '')
{
    global $data;
    global $settings;

    $schEntry = $data['schedule']['entries'][$item['id']];
    $holiday = '';
    $matched = '';
    if (
        ($field != 'endDate') &&
        (($schEntry['startDateInt'] < 10000 && $schEntry['startDateInt'] == ($item['startDateInt'] % 10000)) ||
            ($schEntry['startDateInt'] == $item['startDateInt'])) &&
        isHolidayName($schEntry['startDate'])
    ) {
        $holiday = $schEntry['startDate'];
        $matched = 'startDate';
    }

    if (
        ($field != 'startDate') &&
        (($schEntry['endDateInt'] < 10000 && $schEntry['endDateInt'] == ($item['endDateInt'] % 10000)) ||
            ($schEntry['endDateInt'] == $item['endDateInt'])) &&
        isHolidayName($schEntry['endDate'])
    ) {
        $holiday = $schEntry['endDate'];
        $matched = 'endDate';
    }

    if ($holiday == '') {
        return '';
    }

    if (isset($settings['locale']['holidays'])) {
        for ($h = 0; $h < count($settings['locale']['holidays']); $h++) {
            if ($holiday == $settings['locale']['holidays'][$h]['shortName']) {
                $holiday = $settings['locale']['holidays'][$h]['name'];
                break;
            }
        }
    }

    $key = $matched . 'Offset';
    if (isset($schEntry[$key]) && $schEntry[$key] != 0) {
        $holiday .= (($schEntry[$key] > 0) ? ' +' : ' ') . $schEntry[$key] . ' ' . ((abs($schEntry[$key]) > 1) ? 'days' : 'day');
    }

    $holiday = sp_h($holiday);
    return $wrap ? ' (' . $holiday . ')' : $holiday;
}

function getItemInfo($item)
{
    global $data;

    if (!isset($data['schedule']['entries'][$item['id']])) {
        return "ERROR: Unable to find schedule entry with id: " . sp_h($item['id']);
    }

    $sch = $data['schedule']['entries'][$item['id']];

    $info = "";

    $info .= '<b>Start Date:</b> ';
    if (!isHolidayName($sch['startDate'])) {
        $info .= sp_h($sch['startDate']);
    } else {
        $info .= checkIfHoliday($item, false, 'startDate');
    }
    $info .= '<br>';

    $info .= '<b>End Date:</b> ';
    if (!isHolidayName($sch['endDate'])) {
        $info .= sp_h($sch['endDate']);
    } else {
        $info .= checkIfHoliday($item, false, 'endDate');
    }
    $info .= '<br>';

    $info .= '<b>Start Time:</b> ' . sp_h($sch['startTimeStr']);
    if ($sch['startTimeOffset'] != 0) {
        $info .= (($sch['startTimeOffset'] > 0) ? ' +' : ' ') . $sch['startTimeOffset'] . ' ' . (($sch['startTimeOffset'] > 1) ? 'minutes' : 'minute');
    }

    $info .= '<br>';

    $info .= '<b>End Time:</b> ' . sp_h($sch['endTimeStr']);
    if ($sch['endTimeOffset'] != 0) {
        $info .= (($sch['endTimeOffset'] > 0) ? ' +' : ' ') . $sch['endTimeOffset'] . ' ' . (($sch['endTimeOffset'] > 1) ? 'minutes' : 'minute');
    }

    $info .= '<br>';

    $info .= '<b>Days:</b> ' . sp_h($sch['dayStr']) . '<br>';
    $info .= '<b>Stop:</b> ' . sp_h($sch['stopTypeStr']) . '<br>';

    $info .= '<b>Repeat:</b> ';
    if ($sch['repeat']) {
        $info .= 'Immediate';
    } else if ($sch['repeatInterval']) {
        $mins = $sch['repeatInterval'] / 60;
        $info .= "Every $mins minutes";
    } else {
        $info .= 'None';
    }
    $info .= '<br>';
    $info .= '<b>Priority:</b> ' . sp_h($item['priority']) . '<br>';
    return $info;
}

function showPlaylistEnds($currTime = 0)
{
    global $endTimes;
    global $depth;
    global $colors;
    global $colorIndexes;
    global $maxDepth;
    global $data;
    global $depthsInUse;
    global $priorities;

    $deleteEnds = array();

    foreach ($endTimes as $eTime => $endItems) {
        if (($currTime == 0) || ($eTime <= $currTime)) {
            foreach ($endItems as $endItem) {
                printf("<tr style='background-color: #%s;'>", $colors[$endItem["previewDepth"]][$endItem["colorIndex"]]);
                for ($i = 0; $i < $endItem["previewDepth"]; $i++) {
                    if (isset($depthsInUse[$i])) {
                        printf("<td width='20px' class='borderLeft' style='background-color: #%s;'>&nbsp;</td>", $colors[$i][$colorIndexes[$i]]);
                    } else {
                        printf("<td width='20px' style='background-color: #000000;'>&nbsp;</td>");
                    }
                }

                printf("<td width='20px' class='borderLeft'>&nbsp;</td>");

                for ($j = $endItem["previewDepth"]; $j < $maxDepth; $j++) {
                    if (isset($depthsInUse[$j + 1])) {
                        printf(
                            "<td width='20px' style='color: #%s; font-weight: bold; text-align: center;'>|</td>",
                            $colors[$j + 1][$colorIndexes[$j + 1]]
                        );
                    } else {
                        printf("<td width='20px'>&nbsp;</td>");
                    }

                }
                $style = "";
                if ($depthsInUse[$endItem["previewDepth"]] == 2) {
                    $style = " style='color: red;'";
                }
                printf(
                    "<td>%s%s</td><td>&nbsp;-&nbsp;</td><td%s>End Playing</td><td>&nbsp;-&nbsp;</td><td%s>%s (%s Stop)</td><td></td></tr>\n<tr>",
                    sp_h($endItem["endTimeStr"]),
                    checkIfHoliday($endItem, true),
                    $style,
                    $style,
                    sp_h($endItem["args"][0]),
                    sp_h($data["schedule"]["entries"][$endItem["id"]]["stopTypeStr"])
                );

                unset($depthsInUse[$endItem["previewDepth"]]);
                unset($priorities[$endItem["previewDepth"]]);
            }

            array_push($deleteEnds, $eTime);
        }
    }

    // Delete any handled ends
    foreach ($deleteEnds as $eTime) {
        unset($endTimes[$eTime]);
    }
}

/////////////////////////////////////////////////////////////////////////////

// determine max depth
foreach ($data["schedule"]["items"] as $item) {
    $deleteEnds = array();

    foreach ($endTimes as $eTime => $endItems) {
        if ($eTime <= $item["startTime"]) { // ends are exclusive, as in showPlaylistEnds()
            $depth -= count($endItems); // every playlist ending then, not one per end time
            array_push($deleteEnds, $eTime);
        }
    }
    foreach ($deleteEnds as $eTime) {
        unset($endTimes[$eTime]);
    }

    if ($item["command"] == "Start Playlist") {
        if (isset($endTimes[$item["endTime"]])) {
            array_push($endTimes[$item["endTime"]], $item);
        } else {
            $items = array();
            array_push($items, $item);
            $endTimes[$item["endTime"]] = $items;
        }

        ksort($endTimes);

        if ($depth > $maxDepth) {
            $maxDepth = $depth;
        }

        $depth++;
    } else {
        if ($depth > $maxDepth) {
            $maxDepth = $depth;
        }

    }
}

// Reset
$depth = 0;
$endTimes = array();

if ($data["schedule"]["enabled"] == 0) {
    echo "<center><font color='red'><b>Scheduler is currently disabled.</b></font></center>\n";
}

// Check if schedules extend beyond the configured distance
if (
    isset($data["schedule"]["schedulesExtendBeyondDistance"]) &&
    $data["schedule"]["schedulesExtendBeyondDistance"] === true
) {
    $scheduleDistance = isset($data["schedule"]["scheduleDistance"]) ? $data["schedule"]["scheduleDistance"] : 28;
    $distanceText = $scheduleDistance . " day" . ($scheduleDistance != 1 ? "s" : "");
    echo "<center><div class='alert alert-warning' style='max-width: 95%; margin: 10px auto; color: #000; background-color: #fff3cd; border-color: #ffc107;'>";
    echo "<i class='fas fa-exclamation-triangle'></i> <b>Note:</b> Some schedule entries have end dates that extend beyond the current ";
    echo "<b>Scheduler max timeframe to schedule out</b> setting (<b>" . $distanceText . "</b>). ";
    echo "These future dates will not show in the preview below but will be automatically scheduled as time progresses. ";
    echo "You can increase the timeframe setting in <a href='settings.php' style='color: #000; text-decoration: underline;'>Settings</a> if you want to preview further into the future.";
    echo "</div></center>\n";
}

if (count($data["schedule"]["items"]) == 0) {
    echo "<center><font color='red'><b>Nothing Scheduled.</b></font></center>\n";
    exit;
}

echo "<div class='schedulePreviewScroll' style='max-height: 60vh; overflow-y: auto; position: relative;'>\n";
echo "<table class='fppSelectableRowTable schedulePreviewTable fppStickyModalTheadTable' border=0 cellpadding=0 cellspacing=0 style='color: #000000;'>\n";
echo "<thead><tr>";
for ($j = -1; $j < $maxDepth; $j++) {
    echo "<td>&nbsp;</td>";
}
echo "<th>Time</th><th></th><th>Action</th><th></th><th>Args</th><th>Sch Info</th></tr>";
echo "</thead><tbody>";

foreach ($data["schedule"]["items"] as $item) {

    showPlaylistEnds($item["startTime"]);
    $depth = 0;
    while (isset($depthsInUse[$depth])) {
        $depth++;
    }


    $colorIndex = $colorIndexes[$depth];
    $colorIndex++;
    if ($colorIndex > 1) {
        $colorIndex = 0;
    }

    $colorIndexes[$depth] = $colorIndex;

    printf("<tr style='background-color: #%s;'>", $colors[$depth][$colorIndex]);

    for ($i = 0; $i < $depth; $i++) {
        printf("<td width='20px' class='borderLeft' style='background-color: #%s;'>&nbsp;</td>", $colors[$i][$colorIndexes[$i]]);
    }

    if ($item["command"] == "Start Playlist") {
        $item["colorIndex"] = $colorIndex;
        $item["previewDepth"] = $depth;

        if (isset($endTimes[$item["endTime"]])) {
            array_unshift($endTimes[$item["endTime"]], $item);
        } else {
            $items = array($item);
            $endTimes[$item["endTime"]] = $items;
        }

        ksort($endTimes);
        $priorities[$depth] = $item['priority'];
        $style = "";
        if ($depth == 0 || $item['priority'] < $priorities[$depth - 1]) {
            $depthsInUse[$depth] = 1;
        } else {
            $depthsInUse[$depth] = 2;
            $style = " style='color: red;'";
        }
        printf("<td width='20px' class='borderLeft'>&nbsp;</td>");
        for ($j = $depth; $j < $maxDepth; $j++) {
            printf("<td width='20px'>&nbsp;</td>");
        }
        if ($depth == 0 || $item['priority'] < $priorities[$depth - 1]) {
            printf(
                "<td>%s%s</td><td>&nbsp;-&nbsp;</td><td>Start Playing</td><td>&nbsp;-&nbsp;</td><td>%s (%s w/ %s Stop)</td>",
                sp_h($item["startTimeStr"]),
                checkIfHoliday($item, true),
                sp_h($item["args"][0]),
                $data["schedule"]["entries"][$item["id"]]["repeat"] == 1 ? "Repeating" : "Non-Repeating",
                sp_h($data["schedule"]["entries"][$item["id"]]["stopTypeStr"])
            );
        } else {
            printf(
                "<td>%s%s</td><td>&nbsp;-&nbsp;</td><td style='color: red;'>Skip Start Playing</td><td>&nbsp;-&nbsp;</td><td style='color: red;'>%s - Lower Priority</td>",
                sp_h($item["startTimeStr"]),
                checkIfHoliday($item, true),
                sp_h($item["args"][0])
            );
        }
    } else {
        printf("<td width='20px' class='borderLeft'>&nbsp;</td>");

        for ($j = $depth; $j < $maxDepth; $j++) {
            //            printf("<td width='20px'>&nbsp;</td>");
            if (isset($depthsInUse[$j + 1])) {
                printf(
                    "<td width='20px' style='color: #%s; font-weight: bold; text-align: center;'>|</td>",
                    $colors[$j + 1][$colorIndexes[$j + 1]]
                );
            } else {
                printf("<td width='20px'>&nbsp;</td>");
            }

        }

        printf(
            "<td>%s%s</td><td>&nbsp;-&nbsp;</th><td>%s</td><td>&nbsp;-&nbsp;</th><td>%s</td>",
            sp_h($item["startTimeStr"]),
            checkIfHoliday($item, true),
            sp_h($item["command"]),
            sp_h(join(' | ', $item["args"]))
        );
    }

    echo "<td><span data-bs-toggle='tooltip' data-bs-html='true' data-bs-placement='auto' data-bs-title=\"" . sp_h(getItemInfo($item)) . "\"><img src='images/redesign/help-icon.svg' class='icon-help'></span></td>";

    echo "</tr>\n";
}
showPlaylistEnds();
?>
</tbody>
</table>
</div>
<script>
    SetupToolTips();

</script>