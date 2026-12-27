<!DOCTYPE html>
<html lang="en">
<?php
//ini_set('display_errors', 'On');
error_reporting(E_ALL);
?>

<head>
    <?php
    include 'common/htmlMeta.inc';
    require_once 'config.php';
    require_once 'common.php';

    include 'common/menuHead.inc';
    ?>
    <meta http-equiv="Content-Type" content="text/html; charset=UTF-8" />
    <link rel="stylesheet" type="text/css" href="css/jquery.timepicker.css?ref=<?= filemtime('css/jquery.timepicker.css'); ?>">
    <script type="text/javascript" src="js/jquery.timepicker.js?ref=<?= filemtime('js/jquery.timepicker.js'); ?>"></script>
    <script language="Javascript">
        $(document).ready(function () {
            $('.default-value').each(function () {
                var default_value = this.value;
                $(this).on("focus", function () {
                    if (this.value == default_value) {
                        this.value = '';
                        $(this).css('color', '#333');
                    }
                });
                $(this).blur(function () {
                    if (this.value == '') {
                        $(this).css('color', '#999');
                        this.value = default_value;
                    }
                });
            });

            $('img[src="images/redesign/help-icon.svg"]').tooltip();
        });
    </script>
    <script>
        // Player's local date (fppd's "today"), not the browser's.
        var schedulePlayerToday = '<?= date('Y-m-d') ?>';

        // Populates a schedule row's Command dropdown via the shared
        // FillInCommandTemplate/LoadCommandList path (categorized + UI-level
        // filtered), then removes "Start Playlist" from THIS row only --
        // scheduling it only half-works and provides less functionality than
        // scheduling a playlist directly on this same page.
        function FillInScheduleCommandTemplate(row, data) {
            FillInCommandTemplate(row, data);
            row.find(".cmdTmplCommand option[value='Start Playlist']").remove();
        }

        // Selects a row's saved playlist or sequence.  One that has been deleted or
        // renamed is not in the list, which left nothing selected: a sequence row
        // threw, so no row got its time pickers, and Save wrote null over the name.
        // Keep it as a "(missing)" choice instead, for ValidateScheduleRow to flag.
        function SelectSavedName(sel, name, label) {
            sel.val(name);
            if (name && sel.val() !== name) {
                $('<option>').val(name).text(label + ' (missing)').attr('data-missing', '1').appendTo(sel);
                sel.val(name);
            }
        }

        function AddScheduleEntry(data = {}) {
            var newEntry = 0;
            if (!data.hasOwnProperty('enabled')) {
                newEntry = 1;
                data.enabled = 1;
                data.day = 7;
                data.playlist = '';
                data.startTime = '00:00:00';
                data.endTime = '24:00:00';
                data.repeat = 1;
                data.startDate = '' + formatDate(new Date());
                data.endDate = '' + MAXYEAR + '-12-31';
                data.stopType = 0;
                data.endTimeOffset = 0;
                data.startTimeOffset = 0;
                data.endDateOffset = 0;
                data.startDateOffset = 0;

                if (settings['fppMode'] == 'player')
                    data.type = 'playlist';
                else
                    data.type = 'command';

                data.command = '';
                data.args = [];
            }

            if (!data.hasOwnProperty('type') && (data.playlist != '')) {
                data.type = 'playlist';
            }

            var row = AddTableRowFromTemplate('tblScheduleBody');

            if (data.enabled == 1)
                row.find('.schEnable').prop('checked', true);

            row.find('.schType').val(data.type);

            row.find('.schStartDate').val(data.startDate);
            row.find('.schStartDate').after(HolidaySelect(data.startDate, "holStartDate"));
            row.find('.schEndDate').val(data.endDate);
            row.find('.schEndDate').after(HolidaySelect(data.endDate, "holEndDate"));

            if (data.day > 0x10000) {
                if (data.day & 0x04000)
                    row.find('.maskSunday').prop('checked', true);
                if (data.day & 0x02000)
                    row.find('.maskMonday').prop('checked', true);
                if (data.day & 0x01000)
                    row.find('.maskTuesday').prop('checked', true);
                if (data.day & 0x00800)
                    row.find('.maskWednesday').prop('checked', true);
                if (data.day & 0x00400)
                    row.find('.maskThursday').prop('checked', true);
                if (data.day & 0x00200)
                    row.find('.maskFriday').prop('checked', true);
                if (data.day & 0x00100)
                    row.find('.maskSaturday').prop('checked', true);

                row.find('.schDay').val(65536).trigger('change');
            } else {
                row.find('.schDay').val(data.day).trigger('change');
            }

            if ((data.playlist != '') || (data.type == 'playlist')) {
                // Playlist or .fseq Sequence
                row.find('.schOptionsCommand').hide();

                if (data.hasOwnProperty('sequence') && data.sequence == 1) {
                    row.find('.schOptionsPlaylist').hide();
                    row.find('.schOptionsSequence').show();
                    row.find('.schType').val('sequence');

                    var v = row.find('.schSequence');
                    SelectSavedName(v, data.playlist, (data.playlist || '').replace(/\.fseq$/, ''));
                    v.tooltip();
                    v.attr("data-bs-original-title", (v.val() || '').replace(/\.fseq$/, ''));
                } else {
                    row.find('.schOptionsSequence').hide();
                    row.find('.schOptionsPlaylist').show();
                    row.find('.schType').val('playlist');

                    var v = row.find('.schPlaylist');
                    SelectSavedName(v, data.playlist, data.playlist);
                    v.tooltip();
                    v.attr("data-bs-original-title", v.val() || '');
                }
            } else {
                // FPP Command
                row.find('.schOptionsPlaylist').hide();
                row.find('.schOptionsSequence').hide();
                row.find('.schOptionsCommand').show();
                row.find('.schType').val('command');
                row.find('.schRepeat').find('.immediate').hide();

                // Handle old FPP Command entries where repeat was set to 1
                if (data.repeat == 1)
                    data.repeat = 0;

                if (data.repeat == 0)
                    row.find('.schEndTime').hide();

                FillInScheduleCommandTemplate(row, data);
            }

            if (data.startTime == '25:00:00')
                row.find('.schStartTime').val('SunRise');
            else if (data.startTime == '26:00:00')
                row.find('.schStartTime').val('SunSet');
            else
                row.find('.schStartTime').val(Convert24HToUIFormat(data.startTime));
            row.find('.schStartTime').trigger('change');

            if (data.endTime == '25:00:00')
                row.find('.schEndTime').val('SunRise');
            else if (data.endTime == '26:00:00')
                row.find('.schEndTime').val('SunSet');
            else
                row.find('.schEndTime').val(Convert24HToUIFormat(data.endTime));
            row.find('.schEndTime').trigger('change');

            if (data.endTimeOffset != null) row.find('.schEndTimeOffset').val(data.endTimeOffset);
            if (data.startTimeOffset != null) row.find('.schStartTimeOffset').val(data.startTimeOffset);
            if (data.endDateOffset != null) row.find('.schEndDateOffset').val(data.endDateOffset);
            if (data.startDateOffset != null) row.find('.schStartDateOffset').val(data.startDateOffset);

            row.find('.schRepeat').val(data.repeat);
            row.find('.schStopType').val(data.stopType);

            if (newEntry) {
                SetScheduleInputNames();
            } else {
                if ((settings['fppMode'] != 'player') && (data.enabled) && (data.playlist != '')) {
                    $('#remoteEntryTypeWarning').show();
                    $(row).addClass('inputWarning');
                }
            }

            ValidateScheduleRow(row);
            SetupDatePicker(row);

            if (newEntry)
                ShowAddedTableRow(row);
        }
        function formatDate(date) {
            var d = new Date(date),
                month = '' + (d.getMonth() + 1),
                day = '' + d.getDate(),
                year = d.getFullYear();

            if (month.length < 2)
                month = '0' + month;
            if (day.length < 2)
                day = '0' + day;

            return [year, month, day].join('-');
        }

        // Save stays off until the saved schedule is on the page: before that
        // (still loading, or the load failed) the table is empty, and saving it
        // writes an empty schedule over the real one.
        var scheduleLoaded = false;

        function ScheduleNotLoaded(why, damaged) {
            DialogError('Schedule Not Loaded',
                'The saved schedule could not be read (' + EscapeHtml(why) + '). ' +
                'Save is disabled so it is not written over. ' +
                (damaged ?
                    'Fix or delete schedule.json in the File Manager (Config tab), or restore a backup, then reload this page.' :
                    'Reload the page to try again.'));
        }

        function getSchedule() {
            scheduleLoaded = false;
            $('#btnSaveSchedule').prop('disabled', true);
            $('#tblScheduleBody').empty();

            $.get('api/schedule', function (data) {
                if (!Array.isArray(data)) {
                    ScheduleNotLoaded('schedule.json on the player is damaged', true);
                    return;
                }
                try {
                    GetPlaylistArray(false);

                    var options = "";
                    for (j = 0; j < playListArray.length; j++) {
                        options += "<option value=\"" + EscapeHtmlAttr(playListArray[j].name) + "\">" + EscapeHtml(playListArray[j].name) + "</option>";
                    }
                    $('.fppTableRowTemplate').find('.schPlaylist').html(options);

                    GetSequenceArray();
                    options = "";
                    for (j = 0; j < sequenceArray.length; j++) {
                        options += "<option value=\"" + EscapeHtmlAttr(sequenceArray[j]) + ".fseq\">" + EscapeHtml(sequenceArray[j]) + "</option>";
                    }
                    $('.fppTableRowTemplate').find('.schSequence').html(options);

                    var ScheduleSeconds = 0;
                    var checkTimes = false;
                    if ((!settings.hasOwnProperty('ScheduleSeconds')) ||
                        ((settings['ScheduleSeconds'] != '1') &&
                            (settings['ScheduleSeconds'] != '0'))) {
                        checkTimes = true;
                    }

                    for (var i = 0; i < data.length; i++) {
                        if (checkTimes) {
                            if (((data[i].startTime.indexOf(':') != -1) &&
                                (!data[i].startTime.endsWith(':00'))) ||
                                ((data[i].endTime.indexOf(':') != -1) &&
                                    (!data[i].endTime.endsWith(':00')))) {
                                ScheduleSeconds = 1;
                                settings['ScheduleSeconds'] = 1;
                            }
                        }

                        AddScheduleEntry(data[i]);
                    }

                    if (checkTimes)
                        SetSetting('ScheduleSeconds', ScheduleSeconds, 0, 0, true);

                    SetScheduleInputNames();
                } catch (e) {
                    // Rows up to the one that threw are on the page; saving them would
                    // drop the rest.
                    ScheduleNotLoaded('the page could not show it: ' + e.message, true);
                    return;
                }

                scheduleLoaded = true;
                $('#btnSaveSchedule').prop('disabled', false);
            }).fail(function (xhr, textStatus) {
                // A 200 here is an answer that is not JSON (parsererror).
                ScheduleNotLoaded(!xhr.status ? 'no answer' :
                    (xhr.status == 200 ? textStatus : (xhr.status + ' ' + xhr.statusText).trim()));
            });
        }

        function ReloadSchedule() {
            reloadPage();
        }


        function ScheduleDaysSelectChanged(item) {
            if ($(item).find('option:selected').text() == 'Day Mask')
                $(item).parent().parent().find('.dayMask').show();
            else
                $(item).parent().parent().find('.dayMask').hide();
        }

        // A date has only digits, '-' and '/' in it, else it is a holiday's short
        // name, which can start with a digit: 4thofJuly.  As fppd reads it.
        function IsHolidayName(date) {
            return /[^-\/0-9]/.test(date || '');
        }

        function SetRowDateTimeFieldVisibility(row) {
            if (IsHolidayName(row.find('.schStartDate').val())) {
                row.find('.schStartDate').hide();
                row.find('.holStartDate').show();
                row.find('.startDateOffset').show();
            } else {
                row.find('.startDateOffset').hide();
            }
            if (IsHolidayName(row.find('.schEndDate').val())) {
                row.find('.schEndDate').hide();
                row.find('.holEndDate').show();
                row.find('.endDateOffset').show();
            } else {
                row.find('.endDateOffset').hide();
            }

            var re = new RegExp(/(dawn|sunrise|sunset|dusk)/i);
            var startTime = row.find('.schStartTime').val();
            if (startTime.match(re)) {
                row.find('.startOffset').show();
            } else {
                row.find('.startOffset').hide();
            }
            var endTime = row.find('.schEndTime').val();
            if (endTime.match(re)) {
                row.find('.endOffset').show();
            } else {
                row.find('.endOffset').hide();
            }
        }

        function SetScheduleInputNames() {
            $('#tblScheduleBody > tr').each(function (i) {
                SetRowDateTimeFieldVisibility($(this));
            });

            var seconds = '';
            if ((settings.hasOwnProperty('ScheduleSeconds')) && (settings['ScheduleSeconds'] == 1))
                seconds = ':s';

            var timeFormat = 'H:i' + seconds;
            if (settings.hasOwnProperty('TimeFormat')) {
                var fmt = settings['TimeFormat'];
                if (fmt == '%I:%M %p') {
                    timeFormat = 'h:i' + seconds + ' A';
                } else {
                    timeFormat = 'H:i' + seconds;
                }
            }

            $('.time').timepicker({
                'timeFormat': timeFormat,
                'typeaheadHighlight': false,
                'show2400': true,
                'noneOption': [
                    {
                        'label': 'Dawn',
                        'value': 'Dawn'
                    },
                    {
                        'label': 'SunRise',
                        'value': 'SunRise'
                    },
                    {
                        'label': 'SunSet',
                        'value': 'SunSet'
                    },
                    {
                        'label': 'Dusk',
                        'value': 'Dusk'
                    }
                ]
            });

            SetupDatePicker("#tblScheduleBody > tr > td > input.date");
        }

        function SetupDatePicker(item) {
            if (hasTouch && window.innerWidth < 601) {
                //use native date picker for small touchscreens (datepicker widget is bad experience on mobile)
                //but skip if field contains a holiday name
                $(item).each(function () {
                    var val = $(this).val();
                    if (val && !val.match(/^\d{4}[-\/]\d{2}[-\/]\d{2}$/)) {
                        // value is a holiday, don't convert to native date picker
                        // as it would clear the holiday value
                        return true;
                    }
                    $(this).attr('type', 'date');
                });
            } else {
                $(item).datepicker({
                    'changeMonth': true,
                    'changeYear': true,
                    'dateFormat': 'yy-mm-dd',
                    'minDate': new Date(MINYEAR - 1, 1 - 1, 1),
                    'maxDate': new Date(MAXYEAR, 12 - 1, 31),
                    'showButtonPanel': true,
                    'selectOtherMonths': true,
                    'showOtherMonths': true,
                    'yearRange': "" + MINYEAR + ":" + MAXYEAR,
                    'autoclose': true,
                    'beforeShow': function (input) {
                        setTimeout(function () {
                            var buttonPane = $(input)
                                .datepicker("widget")
                                .find(".ui-datepicker-buttonpane");

                            $("<button>", {
                                text: "Holidays",
                                click: function () {
                                    $('.ui-datepicker').hide();
                                    $(input).hide();
                                    $(input).val('Christmas');
                                    $(input).parent().find('.holidays').val('Christmas');
                                    $(input).parent().find('.holidays').show();
                                    $(input).parent().find('.dateOffset').show();
                                    ValidateScheduleRow($(input).closest('tr'));
                                }
                            }).appendTo(buttonPane).addClass("ui-datepicker-clear ui-state-default ui-priority-primary ui-corner-all");

                            $("<button>", {
                                text: "Today",
                                click: function () {
                                    $(input).datepicker('setDate', new Date());
                                    $('.ui-datepicker').hide();
                                    // setDate fires no change event.
                                    ValidateScheduleRow($(input).closest('tr'));
                                }
                            }).appendTo(buttonPane).addClass("ui-datepicker-clear ui-state-default ui-priority-primary ui-corner-all");
                        }, 1);
                    }
                });
            }

        }

        function ValidateScheduleRow(row) {
            var schType = $(row).find('.schType').val();
            var isValid = true;

            // Remove previous warnings
            var hadWarning = $(row).find('.schPlaylistWarning, .schDateTimeWarning').remove().length > 0;
            $(row).find('.schPlaylist, .schSequence, .cmdTmplCommand, .schEndDate, .schEndTime, .holidays').removeClass('inputWarning');

            if (schType == 'playlist') {
                var playlistVal = $(row).find('.schPlaylist').val();
                if (!playlistVal || playlistVal === '' || playlistVal === 'null') {
                    $(row).find('.schPlaylist').addClass('inputWarning');
                    isValid = false;
                } else if ($(row).find('.schPlaylist option:selected').attr('data-missing')) {
                    $(row).find('.schPlaylist').addClass('inputWarning');
                    WarningIcon([], 'This playlist is not on this player: it may have been deleted or renamed.', 'schPlaylistWarning')
                        .insertAfter($(row).find('.schPlaylist'));
                    isValid = false;
                } else {
                    // A playlist that exists but would not play cleanly is
                    // flagged (from /api/playlists/validate) but still savable.
                    var pl = playListArray.find(function (p) { return p.name == playlistVal; });
                    if (pl && !pl.valid) {
                        $(row).find('.schPlaylist').addClass('inputWarning');
                        var n = pl.messages.length;
                        WarningIcon(pl.messages, 'This playlist has ' + n + ' problem' + (n == 1 ? '' : 's') +
                            ' (see the Playlists page):', 'schPlaylistWarning')
                            .insertAfter($(row).find('.schPlaylist'));
                    }
                }
            } else if (schType == 'sequence') {
                var sequenceVal = $(row).find('.schSequence').val();
                if (!sequenceVal || sequenceVal === '' || sequenceVal === 'null') {
                    $(row).find('.schSequence').addClass('inputWarning');
                    isValid = false;
                } else if ($(row).find('.schSequence option:selected').attr('data-missing')) {
                    $(row).find('.schSequence').addClass('inputWarning');
                    WarningIcon([], 'This sequence is not on this player: it may have been deleted or renamed.', 'schPlaylistWarning')
                        .insertAfter($(row).find('.schSequence'));
                    isValid = false;
                }
            } else if (schType == 'command') {
                var commandVal = $(row).find('.cmdTmplCommand').val();
                if (!commandVal || commandVal === '' || commandVal === 'null') {
                    $(row).find('.cmdTmplCommand').addClass('inputWarning');
                    isValid = false;
                }
            }

            // Warn only, like a playlist with problems: still savable.
            ScheduleRowDateTimeProblems(row).forEach(function (p) {
                var field = $(row).find(p.field);
                field.addClass('inputWarning');
                WarningIcon([], p.text, 'schDateTimeWarning').insertAfter(field);
            });

            if (hadWarning || $(row).find('.schPlaylistWarning, .schDateTimeWarning').length)
                QueueScheduleWarningToolTips();

            return isValid;
        }

        // "YYYY-MM-DD" with a real year, else null.  A holiday/yearless end
        // makes fppd's DateInRange() repeat the range yearly: not checked.
        function ScheduleDatedDay(val) {
            var d = (val || '').replace(/\//g, '-');
            return /^\d{4}-\d{2}-\d{2}$/.test(d) && d.substr(0, 4) != '0000' ? d : null;
        }

        // The ways a row will never run: [{ field: selector, text: tooltip }].
        function ScheduleRowDateTimeProblems(row) {
            var problems = [];
            var start = ScheduleDatedDay($(row).find('.schStartDate').val());
            var end = ScheduleDatedDay($(row).find('.schEndDate').val());

            if (start && end && end < start) {
                problems.push({ field: '.schEndDate', text: 'End Date is before Start Date, so this will never run. Check the year.' });
            } else if (start && end && end < schedulePlayerToday && $(row).find('.schEnable').is(':checked')) {
                // A disabled expired row is usually last season's, kept on purpose.
                problems.push({ field: '.schEndDate', text: 'End Date has passed, so this will not run again.' });
            }

            ['.holStartDate', '.holEndDate'].forEach(function (field) {
                if ($(row).find(field + ' option:selected').attr('data-missing'))
                    problems.push({ field: field, text: 'This holiday is not in the list any more, so this does not run. Choose another date, or add the holiday again.' });
            });

            // Equal Start/End Time = zero-length window, never plays
            // (Scheduler.cpp endTime <= now).  Both fields share one format,
            // so compare text; offsets only matter for sun times.  Commands
            // fire at Start Time, so skip them.
            if ($(row).find('.schType').val() != 'command') {
                var startTime = $(row).find('.schStartTime').val();
                if (startTime && startTime == $(row).find('.schEndTime').val() &&
                    (!/dawn|sunrise|sunset|dusk/i.test(startTime) ||
                        $(row).find('.schStartTimeOffset').val() == $(row).find('.schEndTimeOffset').val())) {
                    problems.push({ field: '.schEndTime', text: 'Start and End Time are the same, so this will never play. For all day, end at ' + Convert24HToUIFormat('24:00:00') + '.' });
                }
            }

            return problems;
        }

        // Loading or saving the schedule validates every row: one sweep of
        // the page for the ⚠ icons of the whole pass, not one per row.
        var scheduleWarningToolTipsQueued = false;
        function QueueScheduleWarningToolTips() {
            if (scheduleWarningToolTipsQueued)
                return;
            scheduleWarningToolTipsQueued = true;
            setTimeout(function () {
                scheduleWarningToolTipsQueued = false;
                SetupToolTips();
            }, 0);
        }

        function ScheduleEntryRepeatChanged(item) {
            var row = $(item).parent().parent();

            if (($(row).find('.schType').val() == 'command') && (parseInt($(item).val()) == 0)) {
                $(row).find('.schEndTime').hide();
            } else {
                $(row).find('.schEndTime').show();
            }
        }

        function ScheduleEntryTypeChanged(item) {
            var row = $(item).parent().parent();

            if ((settings['fppMode'] != 'player') && ($(item).val() != 'command')) {
                $(row).addClass('inputWarning');
            } else {
                $(row).removeClass('inputWarning');
            }

            ValidateScheduleRow(row);

            if ($(item).val() == 'playlist') {
                // Playlist
                row.find('.schOptionsCommand').hide();
                row.find('.schOptionsSequence').hide();
                row.find('.schOptionsPlaylist').show();
                row.find('.schRepeat').find('.immediate').show();
                row.find('.schEndTime').show();
            } else if ($(item).val() == 'sequence') {
                // Sequence
                row.find('.schOptionsCommand').hide();
                row.find('.schOptionsPlaylist').hide();
                row.find('.schOptionsSequence').show();
                row.find('.schRepeat').find('.immediate').show();
                row.find('.schEndTime').show();
            } else {
                // FPP Command
                row.find('.schOptionsPlaylist').hide();
                row.find('.schOptionsSequence').hide();
                row.find('.schOptionsCommand').show();
                row.find('.schRepeat').find('.immediate').hide();
                row.find('.schRepeat').val(0);
                row.find('.schEndTime').hide();
                row.find('.schEndTime').val(row.find('.schStartTime').val());

                if (row.find('.cmdTmplArgs').val() == '')
                    row.find('.cmdTmplArgsTable').hide();

                var json = row.find('.cmdTmplJSON').text();
                if (json == '') {
                    var data = {};
                    data.command = '';
                    data.args = [];
                    data.multisyncCommand = false;
                    data.multisyncHosts = '';
                    FillInScheduleCommandTemplate(row, data);
                }
            }
        }

        function TimeChanged(item) {
            var val = $(item).val();
            var re1 = new RegExp(/(dawn|sunrise|sunset|dusk)/i);
            var re2 = new RegExp(/(12:00 Mid|[0[1-9]|1[0-2]]:[0-5][0-9] [AM|Am|am|PM|Pm|pm])/i);
            if (val.match(re1)) {
                $(item).parent().find('.offset').show();
            } else if (val.match(re2)) {
                $(item).parent().find('.offset').hide();
            } else {
                $(item).val("0:00:00");
            }
            ValidateScheduleRow($(item).closest('tr'));
        }

        function DateChanged(item) {
            var val = $(item).val();
            var re = new RegExp(/^\d{4}[-/]\d{2}[-/]\d{2}$/i);
            if (!val.match(re)) {
                // check if value is a valid holiday name before replacing
                var isHoliday = false;
                if (settings['locale'] && settings['locale']['holidays']) {
                    for (var i in settings['locale']['holidays']) {
                        if (settings['locale']['holidays'][i]['shortName'] == val) {
                            isHoliday = true;
                            break;
                        }
                    }
                }
                if (!isHoliday) {
                    $(item).val(MAXYEAR + "-12-31");
                }
                $(item).parent().find('.dateOffset').toggle(isHoliday);
                if (!isHoliday)
                    $(item).parent().find('.dateOffset input').val(0);
            } else {
                $(item).parent().find('.dateOffset').hide();
                $(item).parent().find('.dateOffset input').val(0);
            }
            ValidateScheduleRow($(item).closest('tr'));
        }

        function CloneSelectedEntry() {
            $('#tblScheduleBody > tr.selectedEntry').each(function () {
                AddScheduleEntry(GetScheduleEntryRowData($(this)));
            });
            SetScheduleInputNames();
        }

        function HolidaySelected(item) {
            if ($(item).val() == 'SpecifyDate') {
                $(item).hide();
                $(item).parent().find('.date').show();
                $(item).parent().find('.date').datepicker('setDate', new Date());
                $(item).parent().find('.dateOffset').hide();
                $(item).parent().find('.dateOffset input').val(0);
            } else {
                $(item).parent().find('.date').val($(item).val());
                $(item).parent().find('.date').hide();
                $(item).parent().find('.dateOffset').show();
            }
            ValidateScheduleRow($(item).closest('tr'));
        }

        var userHolidays = [];

        function LoadUserHolidays(callback) {
            $.get('api/configfile/user-holidays.json', function (data) {
                if (data && Array.isArray(data)) {
                    userHolidays = data;
                } else {
                    userHolidays = [];
                }
                if (callback) callback();
            }).fail(function () {
                userHolidays = [];
                if (callback) callback();
            });
        }

        function GetAllHolidays() {
            var allHolidays = [];

            // Add locale holidays
            if (settings['locale'] && settings['locale']['holidays']) {
                for (var i in settings['locale']['holidays']) {
                    allHolidays.push(settings['locale']['holidays'][i]);
                }
            }

            // Add user-defined holidays
            for (var i = 0; i < userHolidays.length; i++) {
                allHolidays.push(userHolidays[i]);
            }

            return allHolidays;
        }

        function HolidaySelect(userKey, classToAdd) {
            var result = "<select class='holidays " + classToAdd + "' onChange='HolidaySelected(this);' style='display: none;'>";
            result += "<option value='SpecifyDate'>Specify Date</option>";

            var allHolidays = GetAllHolidays();
            var found = false;
            for (var i = 0; i < allHolidays.length; i++) {
                var holiday = allHolidays[i];

                result += "<option value='" + EscapeHtmlAttr(holiday['shortName']) + "'";

                if (holiday['shortName'] == userKey) {
                    result += " selected";
                    found = true;
                }

                result += ">" + EscapeHtml(holiday['name']) + "</option>";
            }

            // Like a missing playlist: kept as a choice, for ValidateScheduleRow to flag.
            if (!found && IsHolidayName(userKey)) {
                result += "<option value='" + EscapeHtmlAttr(userKey) + "' data-missing='1' selected>" +
                    EscapeHtml(userKey) + " (missing)</option>";
            }

            result += "</select>";
            return result;
        }

        function OpenHolidayEditor() {
            LoadUserHolidays(function () {
                $('#tblUserHolidaysBody').empty();

                for (var i = 0; i < userHolidays.length; i++) {
                    var h = userHolidays[i];
                    AddHolidayRow(h.name, h.shortName, h.month, h.day);
                }

                var modal = new bootstrap.Modal(document.getElementById('holidayEditorModal'));
                modal.show();
            });
        }

        function AddHolidayRow(name, shortName, month, day) {
            name = name || '';
            shortName = shortName || '';
            month = month || 1;
            day = day || 1;

            var monthOptions = '';
            var months = ['January', 'February', 'March', 'April', 'May', 'June',
                'July', 'August', 'September', 'October', 'November', 'December'];
            for (var i = 0; i < months.length; i++) {
                var selected = (month == (i + 1)) ? ' selected' : '';
                monthOptions += '<option value="' + (i + 1) + '"' + selected + '>' + months[i] + '</option>';
            }

            var dayOptions = '';
            for (var i = 1; i <= 31; i++) {
                var selected = (day == i) ? ' selected' : '';
                dayOptions += '<option value="' + i + '"' + selected + '>' + i + '</option>';
            }

            var row = '<tr>' +
                '<td><input type="text" class="form-control form-control-sm holName" value="' + EscapeHtmlAttr(name) + '" placeholder="e.g., My Holiday"></td>' +
                '<td><input type="text" class="form-control form-control-sm holShortName" value="' + EscapeHtmlAttr(shortName) + '" placeholder="e.g., MyHoliday"></td>' +
                '<td><select class="form-select form-select-sm holMonth">' + monthOptions + '</select></td>' +
                '<td><select class="form-select form-select-sm holDay">' + dayOptions + '</select></td>' +
                '<td><button type="button" class="btn btn-sm btn-danger" onclick="DeleteHolidayRow(this);"><i class="fas fa-trash"></i></button></td>' +
                '</tr>';

            var $row = $(row);
            $('#tblUserHolidaysBody').append($row);

            // Store original shortName to track changes
            $row.data('originalShortName', shortName);
            // Track if shortName was initially blank
            $row.data('shortNameWasBlank', !shortName);

            // Auto-generate shortName on blur when name loses focus
            $row.find('.holName').on('blur', function () {
                var $shortNameField = $(this).closest('tr').find('.holShortName');
                var wasBlank = $(this).closest('tr').data('shortNameWasBlank');
                // Only auto-generate if shortName was originally blank
                if (wasBlank && !$shortNameField.val().trim()) {
                    var generatedShortName = GenerateShortName($(this).val());
                    $shortNameField.val(generatedShortName);
                }
            });

            // Clear validation styling when user types in name field
            $row.find('.holName').on('input', function () {
                $(this).removeClass('is-invalid');
            });

            // Clear validation styling when user edits shortName
            $row.find('.holShortName').on('input', function () {
                $(this).removeClass('is-invalid');
            });
        }

        function DeleteHolidayRow(btn) {
            $(btn).closest('tr').remove();
        }

        function GenerateShortName(name) {
            // Remove special characters and spaces, keep only alphanumeric
            return name.replace(/[^a-zA-Z0-9]/g, '');
        }

        function ValidateUserHolidays() {
            var isValid = true;

            $('#tblUserHolidaysBody tr').each(function () {
                var $nameField = $(this).find('.holName');
                var $shortNameField = $(this).find('.holShortName');
                var name = $nameField.val().trim();
                var shortName = $shortNameField.val().trim();

                // Remove previous validation classes
                $nameField.removeClass('is-invalid');
                $shortNameField.removeClass('is-invalid');

                // Validate: if name is provided, shortName must also be provided
                if (name && !shortName) {
                    $shortNameField.addClass('is-invalid');
                    isValid = false;
                } else if (!name && shortName) {
                    $nameField.addClass('is-invalid');
                    isValid = false;
                }
            });

            return isValid;
        }

        function SaveUserHolidays() {
            // Validate all fields first
            if (!ValidateUserHolidays()) {
                $.jGrowl('Please correct the highlighted fields. Each holiday must have both a Display name and Config name.', { themeState: 'danger' });
                return;
            }

            var holidays = [];
            var shortNameChanges = {}; // Track old -> new shortName mappings

            $('#tblUserHolidaysBody tr').each(function () {
                var name = $(this).find('.holName').val().trim();
                var shortName = $(this).find('.holShortName').val().trim();
                var originalShortName = $(this).data('originalShortName') || '';
                var month = parseInt($(this).find('.holMonth').val());
                var day = parseInt($(this).find('.holDay').val());

                if (name && shortName) {
                    holidays.push({
                        name: name,
                        shortName: shortName,
                        month: month,
                        day: day
                    });

                    // Track if shortName was changed
                    if (originalShortName && originalShortName !== shortName) {
                        shortNameChanges[originalShortName] = shortName;
                    }
                }
            });

            // Function to update schedule entries with renamed holidays
            function updateScheduleWithRenamedHolidays(callback) {
                if (Object.keys(shortNameChanges).length === 0) {
                    // No changes to process
                    if (callback) callback();
                    return;
                }

                // Load current schedule
                $.get('api/schedule', function (scheduleData) {
                    var scheduleUpdated = false;

                    // Update each schedule entry
                    for (var i = 0; i < scheduleData.length; i++) {
                        var entry = scheduleData[i];

                        // Check startDate
                        if (entry.startDate && shortNameChanges.hasOwnProperty(entry.startDate)) {
                            entry.startDate = shortNameChanges[entry.startDate];
                            scheduleUpdated = true;
                        }

                        // Check endDate
                        if (entry.endDate && shortNameChanges.hasOwnProperty(entry.endDate)) {
                            entry.endDate = shortNameChanges[entry.endDate];
                            scheduleUpdated = true;
                        }
                    }

                    if (scheduleUpdated) {
                        // Save updated schedule
                        $.ajax({
                            url: 'api/schedule',
                            type: 'POST',
                            dataType: 'json',
                            contentType: 'application/json',
                            data: JSON.stringify(scheduleData),
                            success: function () {
                                $.jGrowl('Schedule updated with renamed holidays', { themeState: 'success' });
                                if (callback) callback();
                            },
                            error: function () {
                                renameNotSaved();
                                if (callback) callback();
                            }
                        });
                    } else {
                        if (callback) callback();
                    }
                }).fail(function () {
                    renameNotSaved();
                    if (callback) callback();
                });
            }

            // The page reloads next; the notice is shown once it is back.
            function noticeAfterReload(text) {
                try {
                    var earlier = sessionStorage.getItem('schedulerNotice');
                    sessionStorage.setItem('schedulerNotice', earlier ? earlier + ' ' + text : text);
                } catch (e) { }
            }

            function renameNotSaved() {
                noticeAfterReload('Holidays saved, but could not update schedule entries using a renamed holiday. Re-select their dates.');
            }

            // fppd works out the holidays' dates when it loads the schedule.
            function reloadPlayerSchedule(callback) {
                $.ajax({
                    url: 'api/schedule/reload',
                    type: 'POST',
                    contentType: 'application/json',
                    success: function () {
                        callback();
                    },
                    error: function (xhr) {
                        noticeAfterReload('Schedule not reloaded: the holidays were saved, but fppd did not confirm the reload (' +
                            (xhr.status ? xhr.status + ' ' + xhr.statusText : 'no answer') +
                            '). If fppd is running it may still pick them up; if not, they take effect when fppd starts.');
                        callback();
                    }
                });
            }

            $.ajax({
                url: 'api/configfile/user-holidays.json',
                type: 'POST',
                dataType: 'json',
                contentType: 'application/json',
                data: JSON.stringify(holidays),
                success: function (response) {
                    userHolidays = holidays;

                    // Update schedule entries with renamed holidays
                    updateScheduleWithRenamedHolidays(function () {
                        reloadPlayerSchedule(function () {
                            $.jGrowl('User holidays saved', { themeState: 'success' });

                            var modal = bootstrap.Modal.getInstance(document.getElementById('holidayEditorModal'));
                            if (modal) {
                                modal.hide();
                            }

                            // Refresh schedule display to show new holidays
                            ReloadSchedule();
                        });
                    });
                },
                error: function () {
                    DialogError('Error saving', 'Error saving user holidays');
                }
            });
        }

        function GetScheduleEntryRowData(item) {
            var schType = $(item).find('.schType').val();
            var e = {};
            e.enabled = $(item).find('.schEnable').is(':checked') ? 1 : 0;
            e.sequence = 0;

            if (schType == 'playlist') {
                e.playlist = $(item).find('.schPlaylist').val();
            } else if (schType == 'sequence') {
                e.playlist = $(item).find('.schSequence').val();
                e.sequence = 1;
            }

            e.day = parseInt($(item).find('.schDay').val());
            e.startTime = Convert24HFromUIFormat($(item).find('.schStartTime').val());
            e.startTimeOffset = parseInt($(item).find('.schStartTimeOffset').val());
            e.endTime = Convert24HFromUIFormat($(item).find('.schEndTime').val());
            e.endTimeOffset = parseInt($(item).find('.schEndTimeOffset').val());

            e.repeat = parseInt($(item).find('.schRepeat').val());
            e.startDate = $(item).find('.schStartDate').val();
            e.startDateOffset = parseInt($(item).find('.schStartDateOffset').val()) || 0;
            e.endDate = $(item).find('.schEndDate').val();
            e.endDateOffset = parseInt($(item).find('.schEndDateOffset').val()) || 0;
            e.stopType = parseInt($(item).find('.schStopType').val());

            if (schType == 'command') {
                var json = $(item).find('.cmdTmplJSON').text();

                if (json == '') {
                    var cmd = {};
                    cmd.command = $(item).find('.cmdTmplCommand').val() || '';
                    cmd.args = [];
                    json = JSON.stringify(cmd);
                    $(item).find('.cmdTmplJSON').text(json);
                }

                // Just in case, FPP Commands can't immediately repeat so disable
                if (e.repeat == 1)
                    e.repeat = 0;

                if (e.repeat == 0)
                    e.endTime = e.startTime;

                var jdata = JSON.parse(json);
                e.playlist = '';
                e.command = $(item).find('.cmdTmplCommand').val() || '';
                e.args = jdata.args;

                if (jdata.hasOwnProperty('multisyncCommand')) {
                    e.multisyncCommand = jdata.multisyncCommand;
                    if (e.multisyncCommand)
                        e.multisyncHosts = jdata.multisyncHosts;
                }
            }

            if (e.day & 0x10000) {
                if ($(item).find('.maskSunday').is(':checked'))
                    e.day |= 0x4000;
                if ($(item).find('.maskMonday').is(':checked'))
                    e.day |= 0x2000;
                if ($(item).find('.maskTuesday').is(':checked'))
                    e.day |= 0x1000;
                if ($(item).find('.maskWednesday').is(':checked'))
                    e.day |= 0x0800;
                if ($(item).find('.maskThursday').is(':checked'))
                    e.day |= 0x0400;
                if ($(item).find('.maskFriday').is(':checked'))
                    e.day |= 0x0200;
                if ($(item).find('.maskSaturday').is(':checked'))
                    e.day |= 0x0100;
            }

            return e;
        }

        function SaveSchedule() {
            if (!scheduleLoaded)
                return;

            var data = [];
            var showTypeWarning = false;

            $('#remoteEntryTypeWarning').hide();

            $('#tblScheduleBody > tr').each(function () {
                var entry = GetScheduleEntryRowData($(this));

                // Validate dropdowns for null/invalid values
                ValidateScheduleRow($(this));

                if ((settings['fppMode'] != 'player') && (entry.enabled) && (entry.playlist != '')) {
                    showTypeWarning = true;
                    $(this).addClass('inputWarning');
                } else {
                    $(this).removeClass('inputWarning');
                }

                data.push(entry);
            });

            if (showTypeWarning)
                $('#remoteEntryTypeWarning').show();

            dataStr = JSON.stringify(data, null, 4);

            $.ajax({
                url: 'api/schedule',
                type: 'post',
                dataType: 'json',
                contentType: 'application/json',
                data: dataStr,
                success: function (response) {
                    $.jGrowl('Schedule saved', { themeState: 'success' });
                    $.ajax({
                        url: 'api/schedule/reload',
                        type: 'post',
                        contentType: 'application/json',
                        success: function (response) {
                            $.jGrowl('Schedule reloaded', { themeState: 'success' });
                        },
                        error: function (xhr) {
                            DialogError('Schedule Not Reloaded',
                                'The schedule was saved, but fppd did not confirm the reload (' +
                                EscapeHtml(xhr.status ? xhr.status + ' ' + xhr.statusText : 'no answer') +
                                '). If fppd is running it may still pick it up; if not, the new schedule ' +
                                'takes effect when fppd starts.');
                        }
                    });
                },
                error: function () {
                    DialogError('Error saving', 'Error saving schedule');
                }
            });
        }

        $(function () {
            $('#tblScheduleBody').on('mousedown', 'tr', function (event, ui) {
                HandleTableRowMouseClick(event, $(this));

                if ($('#tblScheduleBody > tr.selectedEntry').length > 0) {
                    EnableButtonClass('deleteSchButton');
                    EnableButtonClass('cloneSchButton');
                } else {
                    DisableButtonClass('deleteSchButton');
                    DisableButtonClass('cloneSchButton');
                }
            });
        });

    </script>
    <script>
        $(document).ready(function () {
            try {
                var notice = sessionStorage.getItem('schedulerNotice');
                if (notice) {
                    sessionStorage.removeItem('schedulerNotice');
                    $.jGrowl(EscapeHtml(notice), { themeState: 'danger', sticky: true });
                }
            } catch (e) { }
            var sortableOptions = {
                start: function (event, ui) {
                    start_pos = ui.item.index();
                },
                update: function (event, ui) {
                    SetScheduleInputNames();
                },
                beforeStop: function (event, ui) {
                    //undo the firefox fix.
                    // Not sure what this is, but copied from playlists.php to here
                    if (navigator.userAgent.toLowerCase().match(/firefox/) && ui.offset !== undefined) {
                        $(window).off('scroll.sortableplaylist');
                        ui.helper.css('margin-top', 0);
                    }
                },
                helper: function (e, ui) {
                    ui.children().each(function () {
                        $(this).width($(this).width());
                    });
                    return ui;
                },
                scroll: true
            };
            if (hasTouch) {
                $.extend(sortableOptions, { handle: '.rowGrip' });
            }
            $('#tblScheduleBody').sortable(sortableOptions).disableSelection();
        });
    </script>
    <title><? echo $pageTitle; ?></title>
    <style>
        .clear {
            clear: both;
        }

        .items {
            width: 40%;
            background: var(--fpp-bg-card);
            float: right;
            margin: 0 auto;
        }

        .pl_title {
            font-size: larger;
        }

        h4,
        h3 {
            padding: 0;
            margin: 0;
        }

        .dayMaskTable {
            padding: 2px 0px 0px 0px;
        }

        tr.rowScheduleDetails td.dayMaskTD {
            padding: 2px 2px;
        }

        tr.rowScheduleDetails input.dayMaskCheckbox {
            margin: 0px 0px 0px 0px;
        }

        tr.rowScheduleDetails select.selPlaylist {
            width: 250px;
        }

        tr.rowScheduleDetails select.selPlaylist option {
            overflow: hidden;
            white-space: no-wrap;
            text-overflow: ellipsis;
        }

        .center {
            text-align: center;
        }

        button.ui-datepicker-current {
            display: none;
        }
    </style>
</head>

<body onload="PopulateCommandListCache(); LoadUserHolidays(function() { getSchedule(); });">
    <div id="bodyWrapper">
        <?php
        $activeParentMenuItem = 'content';
        include 'menu.inc'; ?>
        <div class="mainContainer">
            <h1 class="title">Scheduler</h1>
            <div class="pageContent">
                <div>
                    <div class="row tablePageHeader">
                        <div class="col">
                            <div class="form-actions form-actions-secondary">

                                <div class='smallonly'>
                                    <div class="dropdown">
                                        <button class="btn btn-outline-primary" type="button"
                                            id="schedulerMobileActions" data-bs-toggle="dropdown" aria-haspopup="true"
                                            aria-expanded="false">
                                            <i class="fas fa-ellipsis-h"></i>
                                        </button>
                                        <div class="dropdown-menu" aria-labelledby="schedulerMobileActions">
                                            <h6 class="dropdown-header">Preview</h6>
                                            <button type='button' class='buttons' onClick='PreviewSchedule();'
                                                value='Nested Table View'><i class="fas fa-fw fa-list"></i>Nested Table
                                                View</button>
                                            <button type='button' class='buttons' onClick='ScheduleCalendar();'
                                                value='Calendar View'><i
                                                    class="fas fa-fw fa-calendar-days"></i>Calendar View</button>
                                            <div class="dropdown-divider"></div>
                                            <button type='button' class='buttons' onClick='OpenHolidayEditor();'
                                                value='Edit Holidays'><i class="fas fa-fw fa-gift"></i>Edit
                                                Holidays</button>
                                            <button class='buttons' type="button" value="Reload"
                                                onClick="ReloadSchedule();"><i class="fas fa-redo"></i> Reload</button>
                                            <button class='buttons' type="button" value="Clear Selection"
                                                onClick="$('#tblScheduleBody tr').removeClass('selectedEntry'); DisableButtonClass('deleteSchButton'); DisableButtonClass('cloneSchButton');">Clear
                                                Selection</button>
                                            <button class="deleteSchButton disableButtons" type="button" value="Delete"
                                                onClick="DeleteSelectedEntries('tblScheduleBody'); DisableButtonClass('deleteSchButton');">Delete</button>
                                            <button class="cloneSchButton disableButtons" type="button" value="Clone"
                                                onClick="CloneSelectedEntry();">Clone</button>
                                        </div>
                                    </div>
                                </div>

                                <div class='largeonly'>
                                    <div class="dropdown">
                                        <button class="buttons wideButton dropdown-toggle" type="button"
                                            id="schedulerPreviewActions" data-bs-toggle="dropdown" aria-haspopup="true"
                                            aria-expanded="false"><i class="fas fa-fw fa-calendar-alt"></i>Preview</button>
                                        <div class="dropdown-menu" aria-labelledby="schedulerPreviewActions">
                                            <button type='button' class='dropdown-item' onClick='PreviewSchedule();'
                                                value='Nested Table View'><i class="fas fa-fw fa-list"></i> Nested Table
                                                View</button>
                                            <button type='button' class='dropdown-item' onClick='ScheduleCalendar();'
                                                value='Calendar View'><i class="fas fa-fw fa-calendar-days"></i> Calendar
                                                View</button>
                                        </div>
                                    </div>
                                </div>
                                <div class='largeonly'><button type='button' class='buttons wideButton'
                                        onClick='OpenHolidayEditor();' value='Edit Holidays'><i
                                            class="fas fa-fw fa-gift"></i>Edit Holidays</button></div>
                                <div class='largeonly'><button class="buttons" type="button" value="Reload"
                                        onClick="ReloadSchedule();"><i class="fas fa-redo"></i> Reload</button></div>
                                <div class='largeonly'><input class="buttons" type="button" value="Clear Selection"
                                        onClick="$('#tblScheduleBody tr').removeClass('selectedEntry'); DisableButtonClass('deleteSchButton'); DisableButtonClass('cloneSchButton');" />
                                </div>
                            </div>

                        </div>
                        <div class="col-auto ms-auto">
                            <div class="form-actions form-actions-primary">

                                <div class='largeonly'><input class="disableButtons deleteSchButton"
                                        data-btn-enabled-class="btn-outline-danger" type="button" value="Delete"
                                        onClick="DeleteSelectedEntries('tblScheduleBody'); DisableButtonClass('deleteSchButton');" />
                                </div>
                                <div class='largeonly'><input class="disableButtons cloneSchButton" type="button"
                                        value="Clone" onClick="CloneSelectedEntry();" /></div>
                                <div><button class="buttons btn-outline-success form-actions-button-primary ms-1"
                                        type="button" onClick="AddScheduleEntry();"><i class="fas fa-plus"></i>
                                        Add</button></div>
                                <div><input id="btnSaveSchedule" class="buttons btn-success form-actions-button-primary"
                                        type='button' value="Save" onClick='SaveSchedule();' disabled /></div>
                            </div>
                        </div>
                    </div>
                    <div class='fppTableWrapper'>
                        <div class='fppTableContents fppFThScrollContainer' role="region" aria-labelledby="tblSchedule"
                            tabindex="0">
                            <div id='remoteEntryTypeWarning' style='display: none;' class='inputWarning'>
                                <b>WARNING: Non-Command schedule entries found. Scheduled Playlist/Sequence entries are
                                    ignored on FPP systems running in Remote mode.</b>
                            </div>

                            <table class='fppTableRowTemplate template-tblScheduleBody'>
                                <tr class='rowScheduleDetails'>
                                    <td class='center' valign="middle">
                                        <div class="rowGrip">
                                            <i class="rowGripIcon fpp-icon-grip"></i>
                                        </div>
                                    </td>
                                    <td class='center'><input class='schEnable' type='checkbox'
                                            onChange='ValidateScheduleRow($(this).closest("tr"));' /></td>
                                    <td><input class='date schStartDate' type='text' size='9'
                                            onChange='DateChanged(this);' />
                                        <span class='offset dateOffset startDateOffset'><br><input
                                                class='schStartDateOffset' type='number' size='4' value='0'
                                                min='-366' max='366'>days</span>
                                    </td>
                                    <td><input class='date schEndDate' type='text' size='9'
                                            onChange='DateChanged(this);' />
                                        <span class='offset dateOffset endDateOffset'><br><input
                                                class='schEndDateOffset' type='number' size='4' value='0'
                                                min='-366' max='366'>days</span>
                                    </td>
                                    <td><select class='schDay' onChange='ScheduleDaysSelectChanged(this);'>
                                            <option value='7'>Everyday</option>
                                            <option value='0'>Sunday</option>
                                            <option value='1'>Monday</option>
                                            <option value='2'>Tuesday</option>
                                            <option value='3'>Wednesday</option>
                                            <option value='4'>Thursday</option>
                                            <option value='5'>Friday</option>
                                            <option value='6'>Saturday</option>
                                            <option value='8'>Mon-Fri</option>
                                            <option value='9'>Sat/Sun</option>
                                            <option value='10'>Mon/Wed/Fri</option>
                                            <option value='11'>Tues/Thurs</option>
                                            <option value='12'>Sun-Thurs</option>
                                            <option value='13'>Fri/Sat</option>
                                            <option value='14'>Odd</option>
                                            <option value='15'>Even</option>
                                            <option value='65536'>Day Mask</option>
                                        </select>
                                        <br>
                                        <span class='dayMask'>
                                            <table class='dayMaskTable' border=0 cellpadding=0 cellspacing=0>
                                                <tr>
                                                    <th>S</th>
                                                    <th>M</th>
                                                    <th>T</th>
                                                    <th>W</th>
                                                    <th>T</th>
                                                    <th>F</th>
                                                    <th>S</th>
                                                </tr>
                                                <tr>
                                                    <td><input class='maskSunday' type='checkbox' /></td>
                                                    <td><input class='maskMonday' type='checkbox' /></td>
                                                    <td><input class='maskTuesday' type='checkbox' /></td>
                                                    <td><input class='maskWednesday' type='checkbox' /></td>
                                                    <td><input class='maskThursday' type='checkbox' /></td>
                                                    <td><input class='maskFriday' type='checkbox' /></td>
                                                    <td><input class='maskSaturday' type='checkbox' /></td>
                                                </tr>
                                            </table>
                                        </span>
                                    </td>
                                    <td><input class='time schStartTime' type='text' size='6'
                                            onChange='TimeChanged(this);' />
                                        <span class='offset startOffset'><br><input class='schStartTimeOffset' onChange='ValidateScheduleRow($(this).closest("tr"));'
                                                type='number' size='4' value='0' min='-120' max='120'>min</span>
                                    </td>
                                    <td><select class='schType' onChange='ScheduleEntryTypeChanged(this);'>
                                            <option value='playlist'>Playlist</option>
                                            <option value='sequence'>Sequence</option>
                                            <option value='command'>Command</option>
                                        </select>
                                    </td>
                                    <td class='schOptionsPlaylist'>
                                        <select class='schPlaylist' title=''
                                            onChange='ValidateScheduleRow($(this).parent().parent());'>
                                        </select>
                                    </td>
                                    <td class='schOptionsSequence'>
                                        <select class='schSequence' title=''
                                            onChange='ValidateScheduleRow($(this).parent().parent());'>
                                        </select>
                                    </td>
                                    <td class='schOptionsPlaylist schOptionsSequence' class=''>
                                        <select class='schStopType'>
                                            <option value='0'>Graceful</option>
                                            <option value='2'>Graceful Loop</option>
                                            <option value='1'>Hard Stop</option>
                                        </select>
                                    </td>
                                    <td class='schOptionsCommand' colspan='2'>
                                        <select class='cmdTmplCommand'
                                            onChange='EditCommandTemplate($(this).parent().parent()); ValidateScheduleRow($(this).parent().parent());'></select>
                                        <img class='cmdTmplTooltipIcon' title='' data-bs-html='true'
                                            data-bs-toggle='tooltip' src='images/redesign/help-icon.svg' width=22
                                            height=22>
                                        <input type='button' class='buttons reallySmallButton' value='Edit'
                                            onClick='EditCommandTemplate($(this).parent().parent());'>
                                        <input type='button' class='buttons smallButton' value='Run Now'
                                            onClick='RunCommandJSON($(this).parent().find(".cmdTmplJSON").text());'>
                                        <table class='cmdTmplArgsTable'>
                                            <tr>
                                                <th class='left'>Args:</th>
                                                <td><span class='cmdTmplArgs'></span></td>
                                            </tr>
                                        </table>
                                        <span class='cmdTmplJSON' style='display: none;'></span>
                                    </td>
                                    <td>
                                        <input class='time schEndTime' type='text' size='6'
                                            onChange='TimeChanged(this);' />
                                        <span class='offset endOffset'><br>+<input class='schEndTimeOffset' onChange='ValidateScheduleRow($(this).closest("tr"));'
                                                type='number' size='4' value='0' min='-120' max='120'>min</span>
                                    </td>
                                    <td class=''>
                                        <select class='schRepeat' onChange='ScheduleEntryRepeatChanged(this);'>
                                            <option value='0'>None</option>
                                            <option value='1' class='immediate'>Immediate</option>
                                            <option value='500'>5 Min.</option>
                                            <option value='1000'>10 Min.</option>
                                            <option value='1500'>15 Min.</option>
                                            <option value='2000'>20 Min.</option>
                                            <option value='3000'>30 Min.</option>
                                            <option value='6000'>60 Min.</option>
                                        </select>
                                    </td>
                                </tr>
                            </table>
                            <table id='tblSchedule' class="fppSelectableRowTable fppStickyTheadTable">

                                <thead id='tblScheduleHead'>
                                    <tr>
                                        <th class="tblScheduleHeadGrip"></th>
                                        <th class="tblScheduleHeadActive">Active</th>
                                        <th class="tblScheduleHeadStartDate">Start Date</th>
                                        <th class="tblScheduleHeadEndDate">End Date</th>
                                        <th class="tblScheduleHeadDays">Day(s)</th>
                                        <th class="tblScheduleHeadStartTime">Start<br>Time</th>
                                        <th class="tblScheduleHeadSchType">Schedule<br>Type</th>
                                        <th class="tblScheduleHeadPlaylist">Playlist /<br> Command Args</th>
                                        <th class="tblScheduleHeadStopType">Stop Type</th>
                                        <th class="tblScheduleHeadEndTime">End Time</th>
                                        <th class="tblScheduleHeadRepeat">Repeat</th>
                                    </tr>
                                </thead>
                                <tbody id='tblScheduleBody'>
                                </tbody>
                            </table>
                        </div>
                    </div>
                    <div>
                        <div style="margin-bottom:10px;"><?php PrintSetting('DisableScheduler'); ?></div>


                        <div class="backdrop">
                            <b>Notes</b>:
                            <ul style="margin-top:0px;">
                                <li>If playlist times overlap, items higher in the list have priority.</li>
                                <li>Drag/Drop to change order</li>
                                <li>CTRL+Click to select multiple items</li>
                                <li>Odd/Even for Days is used to alternate playlist over 2 days <img
                                        style="vertical-align:middle" width=22 height=22
                                        src="images/redesign/help-icon.svg"
                                        title="This is not based on the day of the week or month or year. It is odd/even starting at July 15, 2013, the day of the first commit to the FPP code repository. This was done so that it did not have two odd days in a row on the 7th and first days of the week or on months that have 31 days going into the next month, etc.">
                                </li>
                            </ul>
                        </div>





                    </div>

                </div>

            </div>
            <?php include 'common/footer.inc'; ?>
        </div>

        <!-- Holiday Editor Modal -->
        <div id="holidayEditorModal" class="modal fade" tabindex="-1" role="dialog">
            <div class="modal-dialog modal-lg" role="document">
                <div class="modal-content">
                    <div class="modal-header">
                        <h5 class="modal-title">Edit User-Defined Holidays</h5>
                        <button type="button" class="btn-close" data-bs-dismiss="modal" aria-label="Close"></button>
                    </div>
                    <div class="modal-body">
                        <div class="backdrop">
                            <p><strong>Note:</strong> These custom holidays will be available in addition to your
                                locale's standard holidays when scheduling.</p>
                        </div>
                        <div class="mb-3">
                            <button type="button" class="btn btn-sm btn-success" onclick="AddHolidayRow();"><i
                                    class="fas fa-plus"></i> Add Holiday</button>
                        </div>
                        <div class="table-responsive">
                            <table id="tblUserHolidays" class="table table-sm table-bordered">
                                <thead>
                                    <tr>
                                        <th>Display Name</th>
                                        <th>Config Name</th>
                                        <th>Month</th>
                                        <th>Day</th>
                                        <th>Actions</th>
                                    </tr>
                                </thead>
                                <tbody id="tblUserHolidaysBody">
                                </tbody>
                            </table>
                        </div>
                    </div>
                    <div class="modal-footer">
                        <button type="button" class="btn btn-secondary" data-bs-dismiss="modal">Cancel</button>
                        <button type="button" class="btn btn-success" onclick="SaveUserHolidays();">Save</button>
                    </div>
                </div>
            </div>
        </div>
</body>

</html>