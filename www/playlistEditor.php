<?php
include "playlistEntryTypes.php";

if (!isset($simplifiedPlaylist)) {
    $simplifiedPlaylist = 0;
}

?>

<link rel="stylesheet" type="text/css" href="css/jquery.timepicker.css?ref=<?= filemtime('css/jquery.timepicker.css'); ?>">
<script type="text/javascript" src="js/jquery.timepicker.js?ref=<?= filemtime('js/jquery.timepicker.js'); ?>" defer></script>

<script language="Javascript">
    var simplifiedPlaylist = 0;

    function playlistEditorDocReady() {
        $('.default-value').each(function () {
            var default_value = this.value;
            $(this).on("focus", function () {
                if (this.value == default_value) {
                    this.value = '';
                    $(this).css('color', '#333');
                }
            });
            $(this).on("blur", function () {
                if (this.value == '') {
                    this.value = default_value;
                    $(this).css('color', '#999');
                }
            });
        });

        //make table rows sortable
        var sortableOptions = {
            start: function (event, ui) {
                start_pos = ui.item.index();

                start_parent = $(ui.item).parent().attr('id');
                start_id = start_parent.replace(/tblPlaylist/i, "");
            },
            update: function (event, ui) {
                if (this === ui.item.parent()[0]) {
                    var parent = $(ui.item).parent().attr('id');
                    $('#' + parent + 'PlaceHolder').remove();
					var rowsLeft = $('#' + start_parent + ' .playlistRow').length;
					if (rowsLeft == 0)
						$('#' + start_parent).html("<tr id='" + start_parent + "PlaceHolder' class='unselectable'><td colspan=5>&nbsp;</td></tr>");


                    RenumberPlaylistEditorEntries();
                    UpdatePlaylistDurations();
                    markCurrentPlaylistModified();
                }
            },
            over: function () {
			var rowsLeft = $('#' + start_parent + ' .playlistRow').length;
				if (rowsLeft == 1)
					$('#' + start_parent).append("<tr id='" + start_parent + "PlaceHolder' class='unselectable'><td colspan=5>&nbsp;</td></tr>");
                // console.log(rowsLeft)
            },

            beforeStop: function (event, ui) {
                //undo the firefox fix.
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
            item: '> tr',
            connectWith: '.playlistEntriesBody',
            scroll: true
        }

        if (hasTouch) {
            $.extend(sortableOptions, { handle: '.rowGrip' });
        }
        $('.playlistEntriesBody').sortable(sortableOptions).disableSelection();

        function selectPlaylistEntryRow($row) {
            $('#tblPlaylistDetails tr').removeClass('playlistSelectedEntry');
            $row.addClass('playlistSelectedEntry');
            EnableButtonClass('playlistDetailsEditButton');
        }
        $('.playlistEntriesBody').on('mousedown', 'tr', function (event, ui) {
            selectPlaylistEntryRow($(this));
        });

        $('.playlistEntriesBody').on('dblclick', 'tr', function () {
            EditPlaylistEntry();
        });
        $('.playlistEntriesBody').on('click', '.playlistRowEditButton', function () {
            selectPlaylistEntryRow($(this).closest('tr'));
            if (!EditPlaylistEntry()) return;
            $('#playlistEntryProperties').fppDialog({
                title: 'Edit Entry',
                buttons: {
                    "Save As New": {
                        click: function () {
                            AddPlaylistEntry(3);
                            $('#playlistEntryProperties').fppDialog('close');
                        },
                        class: 'btn-outline-success'
                    },
                    "Save": {
                        click: function () {
                            AddPlaylistEntry(1);
                            $('#playlistEntryProperties').fppDialog('close');
                        },
                        class: 'btn-success'
                    }
                }
            });
        });
        $('.playlistEntriesBody').on('click', '.playlistRowDeleteButton', function () {
            selectPlaylistEntryRow($(this).closest('tr'));
            RemovePlaylistEntry();
        });
        $('#txtNewPlaylistName').on('focus', function () {
            $(this).select();
        });

        $('.time').timepicker({ 'timeFormat': 'H:i:s', 'typeaheadHighlight': false });

        $('#filterUsedSequences').on('change', function () {
            PlaylistTypeChanged();
        });

        PlaylistTypeChanged();
        // No button states here: this runs from an idle callback, which on a
        // busy browser comes after a playlist opened from its card has
        // enabled them.  PopulateLists() disables them at load.
    }

    function OptionValues(select) {
        return $(select + ' option').map(function () { return this.value; }).get();
    }

    function MediaChanged() {
        if ($('#autoSelectMatches').is(':checked') == false)
            return;
        if (playlistEntryAutoMatchPaused)
            return;

        var value = $('.arg_mediaName').val();
        if (value == null) {
            return;
        }

        var seq = SequenceForMedia(value, OptionValues('.arg_sequenceName'));
        if (seq != '')
            $('.arg_sequenceName').val(seq);
    }

    function SequenceChanged() {
        if ($('#autoSelectMatches').is(':checked') == false)
            return;
        if (playlistEntryAutoMatchPaused)
            return;

        var val = $('.arg_sequenceName').val();
        if (val == null) {
            return;
        }

        var match = MediaForSequence(val, null, OptionValues('.arg_mediaName'));
        if (match != '')
            $('.arg_mediaName').val(match);

        var lookup = ++playlistEntryMediaLookup;
        var mediaBefore = $('.arg_mediaName').val();
        $.ajax({
            dataType: "json",
            url: "api/sequence/" + encodeURIComponent(val) + "/meta",
            async: true,
            success: function (data) {
                // Too late: a newer lookup or a loaded entry replaced this one,
                // or the sequence or media was picked again meanwhile.
                if (lookup != playlistEntryMediaLookup ||
                    $('.arg_sequenceName').val() != val ||
                    $('.arg_mediaName').val() != mediaBefore) {
                    return;
                }
                if (typeof data["variableHeaders"] === 'object') {
                    var match = MediaForSequence(val, data["variableHeaders"]["mf"],
                        OptionValues('.arg_mediaName'));
                    if (match != '')
                        $('.arg_mediaName').val(match);
                }
            }
        });
    }

    // An Offset moves back or forward from this entry; an Index is a
    // 1-based position.  The same rule for both branches: the false branch
    // used to have them swapped, so a negative offset there became 1.
    function BranchTypeChanged() {
        ['true', 'false'].forEach(function (branch) {
            var type = $('.arg_' + branch + 'NextBranchType').val();
            var item = $('.arg_' + branch + 'NextItem');
            if (type == 'Offset') {
                item.attr({ "min": -99, "max": 99 });
            } else if (type == 'Index') {
                item.attr({ "min": 1, "max": 99 });
                if (item.val() < 1)
                    item.val(1);
            }
        });
    }

    $(document).ready(function () {
        allowMultisyncCommands = true;

        if ('requestIdleCallback' in window) {
            requestIdleCallback(function () {
                //SetupToolTips();
                playlistEditorDocReady();
                LoadCommandList($('#commandSelect'));
                CommandSelectChanged('commandSelect', 'tblCommandBody');
            });
        } else {
            setTimeout(function () {
                //SetupToolTips();
                playlistEditorDocReady();
                LoadCommandList($('#commandSelect'));
                CommandSelectChanged('commandSelect', 'tblCommandBody');
            }, 100);
        }
    });

    simplifiedPlaylist = <? echo $simplifiedPlaylist; ?>;
</script>
<span style='display: none;' id='playlistDuration'>0</span>
<span style='display: none;' id='playlistDurationLeadIn'>0</span>
<span style='display: none;' id='playlistDurationLeadOut'>0</span>
<div class="playlistEditContainer">
    <div class="playlistEditForm ">

    </div>

    <div id="playlistEntryProperties" class="hidden">
        <table border='0' class='dialogFormTable'>
            <colgroup>
                <col class='colPlaylistEditorLabel'>
                </col>
                <col class='colPlaylistEditorData'>
                </col>
            </colgroup>
            <tbody>
                <tr>
                    <td>Type:</td>
                    <td><select id="pe_type" size="1" onchange="PlaylistTypeChanged();">
                        </select>
                        <script>
                            // The entry types that are not deprecated, from
                            // playlistEntryTypes.json (playlistEntryTypes.php),
                            // in its order, "both" chosen.  Filled here, as the
                            // page is read, so the list is there before anything
                            // on the page asks for its value.
                            (function () {
                                var select = document.getElementById('pe_type');
                                Object.keys(playlistEntryTypes).forEach(function (key) {
                                    var pet = playlistEntryTypes[key];
                                    if (pet.deprecated && pet.deprecated != 0) {
                                        return;
                                    }
                                    var option = document.createElement('option');
                                    option.value = pet.name;
                                    option.textContent = (pet.longDescription != null) ? pet.longDescription : pet.description;
                                    option.defaultSelected = option.selected = (pet.name == 'both');
                                    select.appendChild(option);
                                });
                            })();
                        </script>
                        <span id='autoSelectWrapper' class='playlistOptions'><input type='checkbox'
                                id='autoSelectMatches' checked> Auto-Select Matching Media/Sequence</span>
                        <span id='filterSequencesWrapper' class='playlistOptions'><input type='checkbox'
                                id='filterUsedSequences'> Hide sequences already in playlist</span>
                    </td>
                </tr>
            </tbody>
            <tbody id='playlistEntryOptions'>
            </tbody>
            <tbody id='playlistEntryCommandOptions'>
            </tbody>
            <!-- The entry's own "Entry Properties" rows (note / display mode /
                 time code) are rendered into playlistEntryOptions and then moved
                 here by MoveEntryPropertiesToBottom() so they sit below an FPP
                 Command entry's command args, which render into the tbody above.
                 Kept separate from playlistEntryCommandOptions because
                 CommandArgChanged() empties that one on every command change. -->
            <tbody id='playlistEntryPropertiesOptions'>
            </tbody>
        </table>


    </div>
</div>
<div class="playlistEditEntriesContainer">
    <div class="playlistEditEntriesActions">
        <button class="buttons btn-outline-success btn-lg btn-rounded playlistEntriesAddNewBtn ms-auto">
            <i class="fas fa-plus"></i> Add a Sequence/Entry
        </button>
    </div>


    <?
    include "playlistDetails.php";
    ?>
</div>


<span id='randomizeBuffer' style='display: none;'>
</span>