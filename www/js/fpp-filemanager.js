// Global storage for file data to calculate total sizes
var fileData = {};

// Sequencing for listing refreshes. Each upload completion fires GetAllFiles,
// so parallel uploads produce overlapping refresh rounds whose responses can
// arrive out of order; without sequencing, an older response arriving last
// would overwrite the newer listing (uploaded files missing again). Every
// refresh round mints one id, each dir remembers the newest id it applied,
// and stale responses are ignored before touching the table.
var fileListSeq = 0;
var fileListApplied = {};

// Cache of sequence filename => fps, populated lazily by LoadSequenceFPS() so
// the file manager list renders immediately and the FPS column fills in after.
var sequenceFpsCache = {};

// Logs tab ordering: FPP's own logs first, third-party plugin logs after.
//
// This is deliberately a VIEW concern, solved in the view. The alternative --
// relocating plugin logs to a subdirectory, or moving FPP's logs to a new one --
// would touch ~19 files that hardcode media/logs, both logrotate configs,
// rsyncd.conf, apache2.site, the SD image builders, and invalidate the 22
// warning-helper pages that tell users to look at fppd.log. All to change the
// order of one table.
//
// Ours is an allowlist rather than a pattern because plugin log names have no
// pattern to match: they are chosen by third-party authors and look like
// pulsemesh-connector.log, remote-falcon-listener.log, fpp-sms-control-too.log.
// Worse, fpp-plugin-AdvancedStats.log and fpp_system_upgrades.log differ only by a
// hyphen vs an underscore. FPP's own set, by contrast, is finite and known -- so
// we name ours and let everything else sort below. That fails safe: a log we
// forget to list just appears at the bottom.
//
// Only the logs FPP still WRITES are listed. The superseded ones (git_pull.log,
// fppd_stop.log, plugin.log, install_plugin.log, ...) linger on a box that
// upgraded into this version but are dead the moment it does, so letting them
// sink to the bottom is right -- what belongs at the top is what is still being
// written. This list is short only because the logs were consolidated into it.
//
// ORDER MATTERS: this array IS the display order for the group (see
// SortLogFiles), which is why apache lives here too rather than in a tier of its
// own -- it wants to sort above FPP's logs, and one ordered list expresses that
// without a second tier or a prefix match. All three apache names are ones FPP
// itself configures (etc/apache2.site, SD/FPP_Install.sh), so they are known and
// finite, not a pattern to guess at.
var FPP_OWN_LOGS = [
	'apache2-access.log', // webserver
	'apache2-base-error.log',
	'apache2-error.log',
	'fppd.log', // the timeline: fppd, init/boot, lifecycle, breadcrumbs
	'fpp_system_upgrades.log', // FPP + fppos upgrades
	'fpp_plugin_manager.log', // plugin install/upgrade/uninstall
	'fpp_backup_filecopy.log' // LogBaseName files each backup's progress feed (fpp_backup_filecopy_<id>.log) under this name
];

// logrotate leaves fppd.log.1 and fppd.log.2.gz next to fppd.log; those are the
// same log and belong in the same group, so compare on the base name.
function LogBaseName (name) {
	return name.replace(/\.gz$/, '').replace(/\.\d+$/, '')
		.replace(/^fpp_backup_filecopy_[A-Za-z0-9]+\.log$/, 'fpp_backup_filecopy.log');
}

// How far back a rotation is: the live log (no numeric suffix) is -1 so it sorts
// above its own history, then .1, .2.gz, ... in age order. Without this every
// variant shares one FPP_OWN_LOGS index, the comparator returns 0, and they fall
// back to the API's arbitrary order -- which put fppd.log BELOW fppd.log.1 and
// fppd.log.2.gz, i.e. the live log buried under its own rotated copies.
function LogRotationAge (name) {
	var m = name.replace(/\.gz$/, '').match(/\.(\d+)$/);
	return m ? parseInt(m[1], 10) : -1;
}

// Three tiers, in the order you want to read them:
//   0 = FPP_OWN_LOGS -- apache then FPP's own, in that array's order
//   1 = syslog       -- /var/log/syslog|messages, which the API appends as an
//                       absolute path. Still useful, so above the third-party
//                       noise, but below everything FPP owns.
//   2 = third-party  -- plugin runtime logs and anything unrecognised. The
//                       fallback, so an unknown name sinks rather than
//                       displacing FPP's logs at the top.
var LOG_TIER_FPP = 0;
var LOG_TIER_SYSLOG = 1;
var LOG_TIER_PLUGIN = 2;

function LogTier (name) {
	var base = LogBaseName(name);
	if (FPP_OWN_LOGS.indexOf(base) !== -1) {
		return LOG_TIER_FPP;
	}
	if (base.charAt(0) === '/') {
		return LOG_TIER_SYSLOG;
	}
	return LOG_TIER_PLUGIN;
}

function IsFppOwnLog (name) {
	return LogTier(name) === LOG_TIER_FPP;
}

// Within FPP's own tier, order by FPP_OWN_LOGS rather than alphabetically, so
// fppd.log -- the timeline, and the one people actually open -- is first instead
// of being sorted under fpp_plugin_manager.log. Other tiers are alphabetical.
// Clicking a column header still re-sorts normally; this only sets the default.
function SortLogFiles (files) {
	return files.sort(function (a, b) {
		var at = LogTier(a.name);
		var bt = LogTier(b.name);
		if (at !== bt) {
			return at - bt;
		}
		var ab = LogBaseName(a.name);
		var bb = LogBaseName(b.name);
		if (ab !== bb) {
			// Different logs: FPP's by list order, everything else alphabetical.
			return at === LOG_TIER_FPP
				? FPP_OWN_LOGS.indexOf(ab) - FPP_OWN_LOGS.indexOf(bb)
				: ab.localeCompare(bb);
		}
		// Same log: live copy first, then its rotations oldest-last.
		return LogRotationAge(a.name) - LogRotationAge(b.name);
	});
}

// The page asks for its first listings from its <head>, so they overlap the
// rest of the page loading -- which means one can answer before the parser
// has reached its table, and rows written then go nowhere (the tab stays
// empty, not even "No files found"). Hold a listing's handlers until the
// tables exist; once the page has loaded they run at once, as before.
function AfterTablesParsed (fn) {
	return function () {
		var self = this;
		var args = arguments;
		if (document.readyState === 'loading') {
			$(function () {
				fn.apply(self, args);
			});
		} else {
			fn.apply(self, args);
		}
	};
}

function GetFiles (dir, extraParams, seq) {
	if (seq === undefined) {
		// A standalone refresh (rename/copy/save follow-ups, initial Config
		// load): its own round, so it is never treated as stale.
		seq = ++fileListSeq;
	}
	$.ajax({
		dataType: 'json',
		url: 'api/files/' + dir + (extraParams ? '?' + extraParams : ''),
		success: AfterTablesParsed(function (data) {
			let i = 0;

			// Ignore responses from a superseded round: a newer listing for
			// this dir is already applied, and this must not touch the table
			// (including the destroy below) or the cache.
			if ((fileListApplied[dir] || 0) > seq) {
				return;
			}
			fileListApplied[dir] = seq;

			// Tear down Bootstrap Table BEFORE rebuilding the tbody.
			// destroy() restores the HTML snapshot captured at init time,
			// so any tbody rewrite made while the table is managed is
			// discarded by the destroy in SetupTableSorter() below --
			// leaving deleted files as ghosts and new uploads invisible
			// until a full page reload. Destroying first means the rebuild
			// below lands on the plain table and is picked up fresh at init.
			// fpp-filemanager.js is only loaded alongside
			// fpp-bootstrap-table.js (see filemanager.php), so these helpers
			// always exist here.
			DestroyBootstrapTable('tbl' + dir);

			// Store file data globally
			fileData[dir] = data.files;

			// FPP's own logs first, third-party plugin logs after. See
			// SortLogFiles above for why this lives here and not on disk.
			if (dir == 'Logs') {
				SortLogFiles(data.files);
			}

			if (data.files.length > 0) {
				$('#tbl' + dir)
					.find('tbody')
					.html('');
			} else {
				$('#tbl' + dir)
					.find('tbody')
					.html(
						"<tr class='unselectableRow'><td colspan=8 align='center'>No files found.</td></tr>"
					);
			}
			data.files.forEach(function (f) {
				var detail = f.sizeHuman;
				if ('playtimeSeconds' in f) {
					// null: the server had no cached duration for this file.
					// Show a placeholder and let LoadMediaDurations() fill it
					// in, rather than making the whole listing wait on an
					// ffprobe per file (minutes after a bulk upload).
					detail =
						f.playtimeSeconds === null ?
							"<span class='durationPending text-muted'>…</span>"
						:	f.playtimeSeconds;
				}

				var thumbSize = 0;
				if (
					settings.hasOwnProperty('fileManagerThumbnailSize') &&
					settings['fileManagerThumbnailSize'] > 0
				) {
					thumbSize = settings['fileManagerThumbnailSize'];
				}

				var tableRow = '';
				// Directories are flagged by the API; a zero-byte file is
				// still a file (and must keep its single-file actions).
				var isDir = f.isDirectory === true;

				if (dir == 'Images' && thumbSize > 0) {
					if (!isDir) {
						// No thumbnail for an empty file: the request would
						// only fetch nothing and render a broken image.
						var thumb = '';
						if (parseInt(f.sizeBytes) > 0) {
							// The name is uploaded by whoever named the file
							// (quotes are legal), so it goes into the URL encoded
							// and reaches ViewImage() through an escaped data-
							// attribute, never spliced into markup or script.
							thumb =
								"<img style='display: block; max-width: " +
								thumbSize +
								'px; max-height: ' +
								thumbSize +
								"px; width: auto; height: auto;' src='api/file/" +
								dir +
								'/' +
								FileURLPath(f.name) +
								"' data-name='" +
								EscapeHtmlAttr(f.name) +
								"' onClick='ViewImage(this.dataset.name);' />";
						}
						tableRow =
							"<tr class='fileDetails' id='fileDetail_" +
							i +
							"'><td class ='filenameColumn fileName'>" +
							f.name.replace(/&/g, '&amp;').replace(/</g, '&lt;') +
							"</td><td class='fileExtraInfo'>" +
							detail +
							'</td><td>' +
							thumb +
							"</td><td class ='fileTime'>" +
							f.mtime +
							'</td></tr>';
					} else {
						tableRow =
							"<tr class='fileDetails fileIsDirectory' id='fileDetail_" +
							i +
							"'><td class ='filenameColumn fileName'>" +
							f.name.replace(/&/g, '&amp;').replace(/</g, '&lt;') +
							"</td><td class='fileExtraInfo'>" +
							detail +
							"</td><td>Subdir</td><td class ='fileTime'>" +
							f.mtime +
							'</td></tr>';
					}
				} else {
					var extraClass = 'fileDetails';
					if (isDir) {
						extraClass += ' fileIsDirectory';
					}

					// Sequences get an extra FPS column. Directories show no
					// value; files show the cached fps if we have it, otherwise
					// a placeholder that LoadSequenceFPS() fills in afterwards.
					var fpsCell = '';
					if (dir == 'Sequences') {
						var fpsVal = '';
						if (!isDir) {
							fpsVal =
								sequenceFpsCache[f.name] !== undefined
									? sequenceFpsCache[f.name]
									: "<span class='fpsPending text-muted'>…</span>";
						}
						fpsCell =
							"<td class='fileFPS' align='right'>" + fpsVal + '</td>';
					}
					// Images reach this branch when thumbnails are disabled;
					// the table still has a Thumbnail column, so emit an empty
					// cell or the date shifts under the wrong header.
					if (dir == 'Images') {
						fpsCell = '<td></td>';
					}

					tableRow =
						"<tr class='" +
						extraClass +
						"' id='fileDetail_" +
						i +
						"'><td class ='filenameColumn fileName'>" +
						f.name.replace(/&/g, '&amp;').replace(/</g, '&lt;') +
						"</td><td class='fileExtraInfo'>" +
						detail +
						'</td>' +
						fpsCell +
						"<td class ='fileTime'>" +
						f.mtime +
						'</td></tr>';
				}

				$('#tbl' + dir)
					.find('tbody')
					.append(tableRow);
				++i;
			});
		}),
		error: AfterTablesParsed(function (x, t, e) {
			// A superseded round failing after a newer one already refreshed
			// this dir is not worth an error dialog: the listing is current.
			if ((fileListApplied[dir] || 0) > seq) {
				return;
			}
			DialogError(
				'Load Files',
				'Error loading list of files in ' +
					dir +
					' directory' +
					show_details([x, t, e])
			);
		}),
		complete: AfterTablesParsed(function () {
			// A superseded round must not touch the table at all: reaching
			// SetupTableSorter() would destroy/rebuild for nothing, dropping
			// the newer listing's view state.
			if ((fileListApplied[dir] || 0) > seq) {
				return;
			}
			SetupTableSorter('tbl' + dir);
			UpdateFileCount(dir);
			UpdateTabVisibility(dir);
			// Lazy per-file enrichment belongs to the newest listing only;
			// a superseded round must not re-probe files (Music/Videos) or
			// repaint the FPS column from an older view of the world.
			if (dir == 'Sequences') {
				// Lazily fetch the per-sequence fps (server-cached) and fill in
				// the FPS column afterwards, without blocking the initial list.
				LoadSequenceFPS();
			} else if (dir == 'Music' || dir == 'Videos') {
				LoadMediaDurations(dir);
			}
		})
	});
}

// Same layout as human_playtime() in common.php so lazily filled cells match
// the cached ones already in the column.
function HumanPlaytime (seconds) {
	var pad = function (n) {
		return (n < 10 ? '0' : '') + n;
	};
	var h = Math.floor(seconds / 3600);
	return (
		(h > 0 ? pad(h) + 'h:' : '') +
		pad(Math.floor(seconds / 60) % 60) +
		'm:' +
		pad(Math.floor(seconds) % 60) +
		's'
	);
}

// Fetches the duration for every Music/Videos file the listing came back
// without one (playtimeSeconds === null, i.e. not in the server cache yet).
// Each request probes one file and writes it into the server cache, so the
// next listing arrives complete. Requests run one at a time, matching the
// serial ffprobe the listing itself used to do, so a bulk upload never has a
// Pi running several probes at once. Follows LoadSequenceFPS() for how the
// table is updated: through the Bootstrap Table data model once it is
// initialized, or the raw cells while its tab is still hidden.
function LoadMediaDurations (dir) {
	var pending = (fileData[dir] || []).filter(function (f) {
		return f.playtimeSeconds === null;
	});
	if (pending.length == 0) {
		return;
	}

	var decoder = document.createElement('textarea');
	var decode = function (s) {
		decoder.innerHTML = s;
		return decoder.value.trim();
	};

	var setDuration = function (name, text) {
		var $table = $('#tbl' + dir);
		var initialized = !!(
			$table.closest('.bootstrap-table').length ||
			$table.data('bootstrap.table')
		);
		if (initialized) {
			var rows = $table.bootstrapTable('getData');
			for (var r = 0; r < rows.length; r++) {
				if (
					rows[r].filename !== undefined &&
					decode(rows[r].filename) == name
				) {
					// reinit:false patches just this <td>; updateRow would
					// re-render the whole body for every file that comes
					// back, which yanks the page scroll to the top each time.
					$table.bootstrapTable('updateCell', {
						index: r,
						field: 'duration',
						value: text,
						reinit: false
					});
					break;
				}
			}
		} else {
			$table.find('tbody tr').each(function () {
				var $row = $(this);
				if (decode($row.find('td.fileName').html()) == name) {
					$row.find('td.fileExtraInfo').text(text);
					return false;
				}
			});
		}
	};

	var next = function () {
		var f = pending.shift();
		if (!f) {
			return;
		}
		$.ajax({
			dataType: 'json',
			url: 'api/media/' + encodeURIComponent(f.name) + '/duration',
			success: function (resp) {
				var d = resp && resp[f.name] ? resp[f.name].duration : null;
				if (typeof d == 'number' && d >= 0) {
					f.playtimeSeconds = HumanPlaytime(d);
				} else {
					f.playtimeSeconds = 'Unknown';
				}
				setDuration(f.name, f.playtimeSeconds);
			},
			error: function () {
				f.playtimeSeconds = 'Unknown';
				setDuration(f.name, f.playtimeSeconds);
			},
			complete: next
		});
	};
	next();
}

function GetAllFiles () {
	// One round id for the whole sweep so overlapping sweeps (parallel
	// uploads completing near-simultaneously) can be ordered per dir.
	var round = ++fileListSeq;
	GetFiles('Sequences', undefined, round);
	GetFiles('Music', undefined, round);
	GetFiles('Videos', undefined, round);
	GetFiles('Images', undefined, round);
	GetFiles('Effects', undefined, round);
	GetFiles('Scripts', undefined, round);
	GetFiles('Logs', undefined, round);
	GetFiles('Uploads', undefined, round);
	GetFiles('Crashes', undefined, round);
	GetFiles('Backups', undefined, round);

	pluginFileExtensions.forEach(ext => {
		GetFiles(ext, undefined, round);
	});
}

// Coalesces rapid upload completions into a single sweep: each completion
// reschedules the sweep ~350ms out, so N files finishing together cost one
// round of listing requests instead of N overlapping rounds.
var getAllFilesTimer = null;
function QueueGetAllFiles () {
	if (getAllFilesTimer) {
		clearTimeout(getAllFilesTimer);
	}
	getAllFilesTimer = setTimeout(function () {
		getAllFilesTimer = null;
		GetAllFiles();
	}, 350);
}

// Fetches the fps (frame rate) for every sequence from the server-cached
// endpoint. This is deliberately decoupled from the main file listing so the
// file manager renders immediately; the FPS column shows a placeholder until
// this resolves, then the values are pushed into the table.
function LoadSequenceFPS () {
	$.getJSON('api/files/Sequences/fps').done(function (data) {
		if (!data || typeof data !== 'object') {
			return;
		}
		$.extend(sequenceFpsCache, data);

		var $table = $('#tblSequences');
		var initialized = !!(
			$table.closest('.bootstrap-table').length ||
			$table.data('bootstrap.table')
		);

		// Decoder to turn an escaped filename cell value back into the raw name
		// used as the cache/endpoint key (handles &amp;, &lt;, &#39;, etc.).
		var decoder = document.createElement('textarea');
		var decode = function (s) {
			decoder.innerHTML = s;
			return decoder.value.trim();
		};

		if (initialized) {
			// Update the Bootstrap Table data model in place and reload so the
			// FPS column repaints (rewriting the raw <tbody> is discarded by
			// Bootstrap Table's destroy/restore cycle).
			var rows = $table.bootstrapTable('getData');
			var changed = false;
			rows.forEach(function (row) {
				if (row.filename === undefined) {
					return;
				}
				var name = decode(row.filename);
				if (
					sequenceFpsCache[name] !== undefined &&
					row.fps != sequenceFpsCache[name]
				) {
					row.fps = sequenceFpsCache[name];
					changed = true;
				}
			});
			if (changed) {
				$table.bootstrapTable('load', rows);
			}
		} else {
			// Table not built yet (its tab is hidden); patch the raw cells so
			// the values are present when it initializes from the DOM.
			$table.find('tbody tr').each(function () {
				var $row = $(this);
				var name = decode($row.find('td.fileName').html());
				if (sequenceFpsCache[name] !== undefined) {
					$row.find('td.fileFPS').text(sequenceFpsCache[name]);
				}
			});
		}
	});
}

// Where FPP would find a sequence's media: the same lookup as
// sanitizeMediaName() in src/playlist/Playlist.cpp (music then videos, the
// name as given then with the characters uploads strip removed).
// Returns the match, false when there is none, or null when it can't tell.
function FindSequenceMedia (name) {
	// fppd's regex spelled out in ASCII: JS \w and \s also match Unicode
	// spaces, which fppd's (and the upload's) strip
	var clean = name.replace(/[^A-Za-z0-9_ \t\n\v\f\r\-~,;\[\]().]/g, '');
	var lname = name.toLowerCase();
	var lclean = clean.toLowerCase();
	var caseOnly = false;
	var dirs = [['Music', 'music'], ['Videos', 'videos']];
	for (var i = 0; i < dirs.length; i++) {
		var list = fileData[dirs[i][0]];
		if (!list) {
			return null; // listings not loaded yet, can't tell
		}
		for (var j = 0; j < list.length; j++) {
			if (list[j].name == name || list[j].name == clean) {
				return { dir: dirs[i][1], name: list[j].name };
			}
			var ln = String(list[j].name).toLowerCase();
			if (ln == lname || ln == lclean) {
				caseOnly = true;
			}
		}
	}
	// a case-only match plays on a case-insensitive (exFAT) media partition
	return caseOnly ? null : false;
}

// Plain-English summary of api/sequence/:name/meta for the Sequence Info dialog.
function SequenceInfoSummary (data) {
	var rows = [];
	function table () {
		return '<table class="table table-sm mb-3">' + rows.join('') + '</table>';
	}
	function add (label, value, tip) {
		if (tip) {
			label += ' <img src="images/redesign/help-icon.svg" class="icon-help" alt="help icon" tabindex="0"' +
				' data-bs-toggle="tooltip" data-bs-placement="auto" data-bs-container="#SequenceViewer"' +
				' title="' + EscapeHtmlAttr(tip) + '">';
		}
		rows.push('<tr><th class="text-nowrap pe-3">' + label + '</th><td>' + value + '</td></tr>');
	}
	function n (v) {
		var num = Number(v);
		return isFinite(num) ? num.toLocaleString() : '?';
	}
	function plural (count, word) {
		return n(count) + ' ' + word + (Number(count) == 1 ? '' : 's');
	}
	// fsequtils shows headers it can't print as text as "<binary data of length N>"
	function binLen (v) {
		var m = /^<binary data of length (\d+)>$/.exec(v);
		return m ? parseInt(m[1], 10) : null;
	}
	function text (v) {
		var len = binLen(v);
		return len === null ? EscapeHtml(v) : '(not readable as text, ' + plural(len, 'byte') + ')';
	}

	if (!data || typeof data != 'object' || data.Version == '?.?') {
		// '?.?' is the API's fallback when fsequtils couldn't read the file;
		// null means its output wasn't valid JSON
		if (data && data.Name) {
			add('File', EscapeHtml(data.Name));
		}
		add('Format', 'Could not read the file header (not a valid FSEQ, or damaged)');
		return table();
	}
	var headers = data.variableHeaders || {};
	var eseq = /\.eseq$/i.test(data.Name || '');

	add('File', EscapeHtml(data.Name));
	var format = 'FSEQ v' + EscapeHtml(data.Version);
	if (data.CompressionType == 0 || !data.CompressionTypeString) {
		format += ', uncompressed';
	} else {
		format += ', ' + EscapeHtml(data.CompressionTypeString) + ' compressed';
	}
	add('Format', format);
	if (headers.sp !== undefined) {
		add('Created by', text(headers.sp));
	}
	// xLights (and FPP, for a file it creates) set the ID to the time of the
	// render in microseconds; converted and uploaded copies keep it
	var id = Number(data.ID);
	var rendered = new Date(id / 1000);
	if (id > 0 && rendered.getFullYear() >= 2010 && rendered.getTime() < Date.now() + 86400000 * 366) {
		add('Rendered', EscapeHtml(rendered.toLocaleString()),
			"From the file's ID, which xLights sets to the time it rendered the sequence. " +
			'Copies that are uploaded or converted keep it; it changes when the sequence is re-rendered.');
	}
	if (eseq) {
		add('Type', 'Effect (.eseq)',
			"Drawn on top of whatever is playing, at its model's channels or the start channel it's started with.");
	} else if (headers.eS !== undefined) {
		add('Type', 'Effect sequence (xLights <code>eS</code>)',
			"Exported from xLights as an Effect sequence: it only holds its own models' channels.");
	} else {
		add('Type', 'Sequence');
	}
	// fppd ignores an empty 'mf'
	if (headers.mf !== undefined && headers.mf !== '') {
		var media = text(headers.mf);
		if (binLen(headers.mf) === null) {
			var found = FindSequenceMedia(String(headers.mf).split(/[\\/]/).pop());
			if (found) {
				media += '<br><span class="text-success">Found in FPP: ' + found.dir + '/' + EscapeHtml(found.name) + '</span>';
			} else if (found === false) {
				media += '<br><span class="text-danger">Not found in FPP: music or videos</span>';
			}
		}
		add('Media', media,
			'The audio or video file xLights linked when it rendered. When the sequence is played on its own, ' +
			'FPP looks for a file with this name (or the name with the characters uploads strip removed) ' +
			"in its music or videos folder; the path itself isn't used.");
	}

	var step = Number(data.StepTime);
	var frames = Number(data.NumFrames);
	if (step > 0 && isFinite(frames)) {
		// round to tenths first so 59.96 s shows as 1:00.0, not 0:60.0
		var tenths = Math.round((frames * step) / 100);
		var h = Math.floor(tenths / 36000);
		var m = Math.floor((tenths % 36000) / 600);
		var sec = ('0' + ((tenths % 600) / 10).toFixed(1)).slice(-4);
		var length = (h > 0 ? h + ':' + ('0' + m).slice(-2) : m) + ':' + sec;
		add('Length', length + ' (' + plural(frames, 'frame') + ' at ' + step + ' ms, ' +
			Math.round((1000 / step) * 100) / 100 + ' fps)');
	} else if (isFinite(frames) && frames > 0) {
		add('Length', plural(frames, 'frame'));
	}

	var ranges = data.Ranges || [];
	// xLights writes a (0,N) range into every fseq, only call it sparse if it really is
	var sparse = !eseq && (ranges.length > 1 || (ranges.length == 1 && ranges[0].Start != 0));
	var sparseTip = 'A sparse file only stores some channels. Outputs outside these ranges get no data ' +
		'from this sequence while it plays.';
	var chan = n(data.ChannelCount) + ' per frame';
	if (eseq) {
		// effects.cpp only moves the first range when a start channel is given
		if (ranges.length) {
			chan += ', at channels ' + n(ranges[0].Start + 1) + '-' + n(ranges[0].Start + ranges[0].Length) +
				' unless started with a start channel';
		}
	} else if (sparse) {
		chan += ' in ' + plural(ranges.length, 'sparse range') + ', highest channel ' + n(data.MaxChannel);
	} else {
		chan += ', channels 1-' + n(data.MaxChannel);
	}
	add('Channels', chan, sparse ? sparseTip : null);
	if (sparse) {
		var list = ranges.slice(0, 20).map(function (r) {
			return n(r.Start + 1) + '-' + n(r.Start + r.Length) + ' (' + n(r.Length) + ')';
		}).join('<br>');
		if (ranges.length > 20) {
			list += '<br>… and ' + (ranges.length - 20) + ' more';
		}
		add('Ranges', list, sparseTip);
	}

	var known = {
		XS: 'xLights sequence (.xsq)',
		XN: 'xLights networks (xlights_networks.xml)',
		XR: 'xLights layout (xlights_rgbeffects.xml)',
		FC: "FPP command triggers (xLights' FPP Commands track)",
		FE: "FPP effect triggers (xLights' FPP Effects track)",
		ED: 'Extended data'
	};
	var embedded = [];
	var other = [];
	Object.keys(headers).forEach(function (code) {
		if (code == 'sp' || code == 'mf' || code == 'eS') {
			return;
		}
		var len = binLen(headers[code]);
		var size = len !== null ? ' (' + formatBytes(len) + ' compressed)' : '';
		if (known[code]) {
			embedded.push(known[code] + size);
		} else {
			other.push('<code>' + EscapeHtml(code) + '</code>' +
				(len !== null ? ' (' + plural(len, 'byte') + ')' : ': ' + EscapeHtml(headers[code])));
		}
	});
	if (embedded.length) {
		add('Embedded', embedded.join('<br>'));
	}
	if (other.length) {
		add('Other headers', other.join('<br>'));
	}

	return table();
}

function GetSequenceInfo (file) {
	$('#fileText').html('Getting Sequence Info.');

	$.get('api/sequence/' + encodeURIComponent(file) + '/meta', function (data) {
		DoModalDialog({
			id: 'SequenceViewer',
			title: 'Sequence Info',
			class: 'modal-lg modal-dialog-scrollable',
			body: SequenceInfoSummary(data) +
				'<details><summary>Raw data</summary><pre>' +
				syntaxHighlight(JSON.stringify(data, null, 2)) + '</pre></details>',
			keyboard: true,
			backdrop: true,
			open: function () {
				// the body is replaced on each open, drop the old icons' tooltips
				ReleaseDetachedToolTips();
				$('#SequenceViewer [data-bs-toggle="tooltip"]').each(function () {
					InitToolTip(this);
				});
			},
			buttons: {
				Close: function () {
					CloseModalDialog('SequenceViewer');
				}
			}
		});
	}).fail(function () {
		DialogError(
			'Sequence Info',
			'Could not read the sequence info for ' + EscapeHtml(file) + '.'
		);
	});
}

function formatBytes (bytes) {
	if (bytes === 0) return '0 B';
	const k = 1024;
	const sizes = ['B', 'KB', 'MB', 'GB', 'TB'];
	const i = Math.floor(Math.log(bytes) / Math.log(k));
	return parseFloat((bytes / Math.pow(k, i)).toFixed(2)) + ' ' + sizes[i];
}

function UpdateFileCount ($dir) {
	var fileCountEl = $('#fileCount_' + $dir)[0];
	if (!fileCountEl) {
		return; // Element doesn't exist, skip update
	}

	var $table = $('#tbl' + $dir);
	var visibleRows;
	var totalRows;

	// Use different logic for Bootstrap Table vs Tablesorter
	if ($table.closest('.bootstrap-table').length) {
		// Bootstrap Table renders only the rows that pass the filter, so the
		// total has to come from its data rather than the DOM
		visibleRows = $table
			.find('tbody tr:visible')
			.not('.unselectableRow')
			.not('.no-records-found');
		totalRows = $table.bootstrapTable('getData', { unfiltered: true }).length;
	} else {
		// For Tablesorter: count rows without .filtered class
		visibleRows = $table
			.find('tbody tr')
			.not('.unselectableRow')
			.not('.filtered');
	}

	$('#fileCount_' + $dir)[0].innerText = visibleRows.length;

	// Calculate total file size
	let totalSize = 0;
	if (fileData[$dir]) {
		// Get visible file names from the table
		const visibleFileNames = new Set();
		visibleRows.each(function () {
			const fileName = $(this).find('.fileName').text();
			visibleFileNames.add(fileName);
		});

		// Sum up sizes for visible files only
		fileData[$dir].forEach(function (f) {
			if (visibleFileNames.has(f.name)) {
				totalSize += parseInt(f.sizeBytes) || 0;
			}
		});
	}

	// Update the file size badge
	if ($('#fileSize_' + $dir).length > 0) {
		$('#fileSize_' + $dir)[0].innerText = formatBytes(totalSize);
	}

	// Check if filtered by comparing total rows to visible rows
	if (totalRows === undefined) {
		totalRows = $table.find('tbody tr').not('.unselectableRow').length;
	}
	if (visibleRows.length < totalRows) {
		// is filtered
		var headingEl = $('#div' + $dir + ' .fileCountlabelHeading')[0];
		if (headingEl) {
			headingEl.innerHTML = '<span class="filtered">Filtered items:<span>';
		}
		$('#fileCount_' + $dir)
			.removeClass('text-bg-secondary')
			.addClass('text-bg-success');
		$('#fileSize_' + $dir)
			.removeClass('text-bg-secondary')
			.addClass('text-bg-success');
	} else {
		//not filtered
		var headingEl = $('#div' + $dir + ' .fileCountlabelHeading')[0];
		if (headingEl) {
			headingEl.innerHTML = '<span class="">Items:<span>';
		}
		$('#fileCount_' + $dir)
			.removeClass('text-bg-success')
			.addClass('text-bg-secondary');
		$('#fileSize_' + $dir)
			.removeClass('text-bg-success')
			.addClass('text-bg-secondary');
	}
}

// Hide a tab whose directory has nothing in it when the
// fileManagerHideEmptyTabs setting is on. The active tab is left alone so
// its pane never ends up orphaned; if the last file on it is deleted the
// tab goes away on the next page load. Uploads re-list every directory, so
// a hidden tab comes back as soon as it has a file.
function UpdateTabVisibility (dir) {
	var $pane = $('#tbl' + dir).closest('.tab-pane');
	if (!$pane.length) {
		return;
	}
	var $tab = $('#fileManagerTabs a[href="#' + $pane.attr('id') + '"]').parent();
	var hide =
		settings.fileManagerHideEmptyTabs == '1' &&
		(fileData[dir] || []).length == 0 &&
		!$pane.hasClass('active');
	$tab.toggleClass('d-none', hide);
}

function FileManagerHideEmptyTabsToggled () {
	Object.keys(fileData).forEach(function (dir) {
		UpdateTabVisibility(dir);
	});
}

// Removes one row from a file manager listing without a server round trip,
// keeping the fileData cache in sync. When Bootstrap Table manages the table
// the row is removed through its data model ('remove'), which preserves the
// user's sort order, filter text, and already-filled Duration/FPS cells.
// Destroying/rebuilding here would reset all of that (sort back to ascending,
// filter cleared, durations back to "…" with nothing refilling them, since
// LoadMediaDurations only probes files whose duration is still null).
//
// $(row).remove() alone is not enough once Bootstrap Table manages the table:
// the deleted row stays in the table's data model (so sorting/filtering
// brings it back). 'remove' drops it from the model and re-renders in place,
// so no destroy is needed and the tab-switch handler must not destroy either
// (see the activate handler: resetView when already initialized).
// Returns true when a row was removed.
function RemoveFileManagerRow (dir, file) {
	var tableName = 'tbl' + dir;
	var $table = $('#' + tableName);
	if (!$table.length) {
		return false;
	}
	var managed = !!(
		$table.closest('.bootstrap-table').length ||
		$table.data('bootstrap.table')
	);
	var removed = false;
	if (managed) {
		// The data model stores the cell's inner HTML (see trToData in
		// bootstrap-table.js: row[field] is the escaped cell HTML, with
		// apostrophes as &#39;), so match on the exact stored value: decode
		// each candidate and compare to the raw filename. This handles names
		// containing &, <, quotes, etc. without guessing the escaping.
		var decoder = document.createElement('textarea');
		var decode = function (s) {
			decoder.innerHTML = s;
			return decoder.value;
		};
		var values = [];
		var rows = $table.bootstrapTable('getData', { unfiltered: true });
		rows.forEach(function (r) {
			if (
				r.filename !== undefined &&
				decode(r.filename) === file
			) {
				values.push(r.filename);
			}
		});
		if (values.length) {
			$table.bootstrapTable('remove', {
				field: 'filename',
				values: values
			});
			removed = true;
		}
		// Fallback for a model shape we did not expect (e.g. a future BT
		// version storing raw text): remove by the escaped cell form, which
		// is how GetFiles writes the tbody (& and < escaped).
		if (!removed) {
			var escaped =
				file.replace(/&/g, '&amp;').replace(/</g, '&lt;');
			var countBefore = $table.bootstrapTable('getData', {
				unfiltered: true
			}).length;
			$table.bootstrapTable('remove', {
				field: 'filename',
				values: [escaped]
			});
			var countAfter = $table.bootstrapTable('getData', {
				unfiltered: true
			}).length;
			removed = countAfter < countBefore;
		}
	} else {
		$table.find('tbody tr').each(function () {
			var $r = $(this);
			if ($r.hasClass('unselectableRow')) {
				return;
			}
			// Compare decoded text: cells hold escaped HTML (&amp;, &lt;).
			if ($r.find('td:first').text() === file) {
				$r.remove();
				removed = true;
				return false;
			}
		});
	}
	if (fileData[dir]) {
		var cacheBefore = fileData[dir].length;
		fileData[dir] = fileData[dir].filter(function (f) {
			return f.name !== file;
		});
		if (fileData[dir].length < cacheBefore) {
			removed = true;
		}
		if (
			!managed &&
			fileData[dir].length == 0 &&
			$table.find('tbody tr').length == 0
		) {
			// Plain (unmanaged) table only: a managed table renders its own
			// empty state, and touching its tbody directly would be discarded
			// by the next destroy/restore cycle.
			$table
				.find('tbody')
				.html(
					"<tr class='unselectableRow'><td colspan=8 align='center'>No files found.</td></tr>"
				);
		}
	}
	return removed;
}

function FileManagerFilterToggled () {
	var value = settings.fileManagerTableFilter == '1';
	var $t = $('#fileManager').find('table');

	if ($t.length) {
		var loopSize = $t.length;
		for (let i = 0; i < loopSize; i += 1) {
			var tableName = $t[i].id;
			if (!tableName) continue;
			var $bt = $('#' + tableName);
			if ($bt.closest('.bootstrap-table').length) {
				var currentVisible =
					$bt.bootstrapTable('getOptions').filterControlVisible;
				if (currentVisible !== value) {
					if (!value) {
						// a filter left applied with its boxes hidden can't be cleared
						$bt.bootstrapTable('clearFilterControl');
					}
					// Rebuilt rather than toggleFilterControl, which leaves the
					// copy of the filter row in the fixed header on screen
					$bt.bootstrapTable('refreshOptions', { filterControlVisible: value });
				}
			}
		}
	}
}

function GetVideoInfo (file) {
	$('#fileText').html('Getting Video Info.');

	$.get('api/media/' + encodeURIComponent(file) + '/meta', function (data) {
		DoModalDialog({
			id: 'VideoViewer',
			title: 'Video Info',
			class: 'modal-lg modal-dialog-scrollable',
			body: '<pre>' + syntaxHighlight(JSON.stringify(data, null, 2)) + '</pre>',
			keyboard: true,
			backdrop: true,
			buttons: {
				Close: function () {
					CloseModalDialog('VideoViewer');
				}
			}
		});
	}).fail(function () {
		DialogError(
			'Video Info',
			'Could not read the video info for ' + EscapeHtml(file) + '.'
		);
	});
}
function ButtonHandler (table, button) {
	var selectedCount = $('#tbl' + table + ' tr.selectedEntry').length;
	var filename = '';
	var filenames = [];
	if (selectedCount == 1) {
		filename = $('#tbl' + table + ' tr.selectedEntry')
			.find('td:first')
			.text();
	}

	if (button == 'play' || button == 'playHere') {
		if (selectedCount == 1) {
			PlayPlaylist(filename, button == 'play' ? 1 : 0);
		} else {
			DialogError(
				'Error',
				'Error, unable to play multiple sequences at the same time.'
			);
		}
	} else if (button == 'download') {
		var files = [];
		$('#tbl' + table + ' tr.selectedEntry').each(function () {
			files.push($(this).find('td:first').text());
		});
		DownloadFiles(table, files);
	} else if (button == 'rename') {
		if (selectedCount == 1) {
			RenameFile(table, filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to rename multiple files at the same time.'
			);
		}
	} else if (button == 'copyFile') {
		if (selectedCount == 1) {
			CopyFile(table, filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to copy multiple files at the same time.'
			);
		}
	} else if (button == 'delete') {
		var rows = $('#tbl' + table + ' tr.selectedEntry');
		if (rows.length == 0) {
			return;
		}
		var files = [];
		rows.each(function () {
			files.push($(this).find('td:first').text());
		});
		var plural = files.length > 1 ? 's' : '';
		// Capped scroll container (not modal-dialog-scrollable: that class
		// forces .modal-dialog to full viewport height via fpp.css, making
		// the dialog huge even for a few files). max-height only caps, so a
		// short list keeps the dialog small and a long one scrolls in place.
		var listHtml =
			'<div class="overflow-auto" style="max-height: 30vh;"><ul class="mb-0">' +
			files
				.map(function (f) {
					return (
						'<li class="text-break">' +
						f.replace(/&/g, '&amp;').replace(/</g, '&lt;') +
						'</li>'
					);
				})
				.join('') +
			'</ul></div>';
		DisplayConfirmationDialog(
			'confirmDeleteFile',
			'Delete File' + plural,
			'Are you sure you want to delete the following file' +
				plural +
				'? This cannot be undone.' +
				listHtml,
			function () {
				rows.each(function () {
					DeleteFile(table, $(this), $(this).find('td:first').text());
				});
			},
			'btn-danger'
		);
	} else if (button == 'uploadAndDelete') {
		var crashRows = $('#tbl' + table + ' tr.selectedEntry');
		if (crashRows.length == 0) {
			return;
		}
		var files = crashRows
			.map(function () {
				return $(this).find('td:first').text();
			})
			.get();
		UploadAndDeleteCrashReports(files, {
			onDeleted: function (file) {
				RemoveFileManagerRow(table, file);
				UpdateFileCount(table);
				UpdateTabVisibility(table);
			}
		});
	} else if (button == 'deleteConfig') {
		// Developer-mode Config tab: confirm before deleting since these are
		// FPP's internal configuration files.
		var rows = $('#tbl' + table + ' tr.selectedEntry');
		if (rows.length == 0) {
			return;
		}
		var files = [];
		rows.each(function () {
			files.push($(this).find('td:first').text());
		});
		var plural = files.length > 1 ? 's' : '';
		var listHtml =
			'<div class="overflow-auto" style="max-height: 30vh;"><ul class="mb-0">' +
			files
				.map(function (f) {
					return (
						'<li class="text-break">' +
						f.replace(/&/g, '&amp;').replace(/</g, '&lt;') +
						'</li>'
					);
				})
				.join('') +
			'</ul></div>';
		DisplayConfirmationDialog(
			'confirmDeleteConfig',
			'Delete Configuration File' + plural,
			'Are you sure you want to delete the following configuration file' +
				plural +
				'? This cannot be undone and may break your system.' +
				listHtml,
			function () {
				rows.each(function () {
					DeleteFile(table, $(this), $(this).find('td:first').text());
				});
			},
			'btn-danger'
		);
	} else if (button == 'editScript') {
		if (selectedCount == 1) {
			EditScript(filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to edit multiple files at the same time.'
			);
		}
	} else if (button == 'editConfig') {
		if (selectedCount == 1) {
			EditConfigFile(filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to edit multiple files at the same time.'
			);
		}
	} else if (button == 'playInBrowser') {
		if (selectedCount == 1) {
			PlayFileInBrowser(table, filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to play multiple files at the same time.'
			);
		}
	} else if (button == 'runScript') {
		if (selectedCount == 1) {
			RunScript(filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to run multiple files at the same time.'
			);
		}
	} else if (button == 'videoInfo') {
		if (selectedCount == 1) {
			GetVideoInfo(filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to get info for multiple files at the same time.'
			);
		}
	} else if (button == 'viewFile') {
		if (selectedCount == 1) {
			ViewFile(table, filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to view multiple files at the same time.'
			);
		}
	} else if (button == 'tailFile') {
		if (selectedCount == 1) {
			TailFile(table, filename, 250);
		} else {
			DialogError(
				'Error',
				'Error, unable to view multiple files at the same time.'
			);
		}
	} else if (button == 'tailFollow') {
		if (selectedCount == 1) {
			TailFollowFile(table, filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to tail follow multiple files at the same time.'
			);
		}
	} else if (button == 'viewImage') {
		if (selectedCount == 1) {
			ViewImage(filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to view multiple files at the same time.'
			);
		}
	} else if (button == 'normalize') {
		var files = [];
		$('#tbl' + table + ' tr.selectedEntry').each(function () {
			files.push($(this).find('td:first').text());
		});
		NormalizeAudioDialog(files, table);
	} else if (button == 'addToPlaylist') {
		var files = [];
		$('#tbl' + table + ' tr.selectedEntry').each(function () {
			files.push($(this).find('td:first').text());
		});

		AddFilesToPlaylist(table, files);
	} else if (button == 'sequenceInfo') {
		if (selectedCount == 1) {
			GetSequenceInfo(filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to get info for multiple files at the same time.'
			);
		}
	} else if (button == 'fileInfo') {
		if (selectedCount == 1) {
			CallFileManagerHandler('FileInfo' + table, filename);
		} else {
			DialogError(
				'Error',
				'Error, unable to get info for multiple files at the same time.'
			);
		}
	} else {
		CallFileManagerHandler(table + button + 'Pressed', filename);
	}
}

// Dispatches plugin/extensibility actions (FileInfo<table>, <table><button>Pressed)
// that have no hardcoded branch above. Looks the handler up as a global by name
// and calls it with the raw filename -- no code is ever assembled from strings,
// so filenames containing quotes, backslashes, or newlines cannot break out
// into script execution the way eval('...("...")') allowed. Handlers must be
// global functions, which is also all the old eval could resolve (it ran in
// ButtonHandler's scope, where no such locals exist). Unknown names show the
// same style of dialog as the other branches instead of throwing.
function CallFileManagerHandler (fnName, filename) {
	var fn = window[fnName];
	if (typeof fn === 'function') {
		fn(filename);
	} else {
		DialogError(
			'Error',
			'Error, unknown file action.'
		);
	}
}

function ClearSelections (table) {
	$('#tbl' + table + ' tr').removeClass('selectedEntry');
	DisableButtonClass('single' + table + 'Button');
	DisableButtonClass('multi' + table + 'Button');
}

function HandleMouseClick (event, row, table) {
	HandleTableRowMouseClick(event, row);
	UpdateSelectionButtons(table);
}

// Enables the buttons that apply to what is selected in a table, and disables
// the rest.
function UpdateSelectionButtons (table) {
	var selectedCount = $('#tbl' + table + ' tr.selectedEntry').length;
	var dirCount = $('#tbl' + table + ' tr.selectedEntry.fileIsDirectory').length;

	DisableButtonClass('single' + table + 'Button');
	DisableButtonClass('multi' + table + 'Button');

	if (selectedCount > 1) {
		EnableButtonClass('multi' + table + 'Button');
	} else if (selectedCount > 0) {
		EnableButtonClass('single' + table + 'Button');
	}

	if (dirCount > 0) {
		DisableButtonClass('noDirButton');
	}
}

function pageSpecific_PageLoad_PostDOMLoad_ActionsSetup () {
	//setup the pageLoad actions unique for the file manager page

	// The selection is a class on the rendered rows, and Bootstrap Table
	// renders a table's body again whenever it resets its view -- a dialog
	// opening and closing is enough -- which dropped the selection while the
	// buttons stayed enabled for it. Carry the selection across the redraw,
	// and put the buttons back in step with what is still selected (a filter
	// can leave a selected row out). Bound on the document, since destroying
	// a table drops the handlers bound to it.
	var redrawSelection = {};
	$(document)
		.on('pre-body.bs.table', '#fileManager table', function () {
			redrawSelection[this.id] = $(this)
				.find('tbody tr.selectedEntry')
				.map(function () {
					return $(this).find('td:first').text();
				})
				.get();
		})
		.on('post-body.bs.table', '#fileManager table', function () {
			var selected = redrawSelection[this.id] || [];
			delete redrawSelection[this.id];
			if (selected.length) {
				$(this)
					.find('tbody tr')
					.each(function () {
						if (selected.indexOf($(this).find('td:first').text()) != -1) {
							$(this).addClass('selectedEntry');
						}
					});
			}
			UpdateSelectionButtons(this.id.substring(3));
		});

	// The buttons that need a selection start out with only the disableButtons
	// class (the look, not the state). Nothing else turns them off until a
	// table redraws or a row is clicked, so with nothing selected a button such
	// as Rename was greyed out but still worked, whenever the first render of
	// its table came before the handler above was bound. Put them in step with
	// the (empty) selection now.
	['Sequences', 'Music', 'Videos', 'Images', 'Effects', 'Scripts', 'Logs', 'Uploads', 'Crashes', 'Backups', 'Config'].forEach(UpdateSelectionButtons);

	$('#tblSequences').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Sequences');
	});

	$('#tblMusic').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Music');
	});

	$('#tblVideos').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Videos');
	});

	$('#tblImages').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Images');
	});

	$('#tblEffects').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Effects');
	});

	$('#tblScripts').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Scripts');
	});

	$('#tblLogs').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Logs');
	});

	$('#tblUploads').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Uploads');
	});

	$('#tblCrashes').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Crashes');
	});

	$('#tblBackups').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Backups');
	});

	// Developer-mode only Config tab (only present when uiLevel >= 3)
	$('#tblConfig').on('mousedown', 'tbody tr', function (event, ui) {
		HandleMouseClick(event, $(this), 'Config');
	});

	const pond = FilePond.create(document.querySelector('#filepondInput'), {
		labelIdle: `<b class="fs-5">Drag & Drop or Select Files to upload</b><br><br><span class="btn btn-primary filepond--label-action text-decoration-none">Select Files</span><br>`,
		server: 'api/file/upload',
		credits: false,
		chunkUploads: true,
		chunkSize: 1024 * 1024 * 64,
		chunkForce: true,
		maxParallelUploads: 3,
		labelTapToUndo: 'Tap to Close'
	});

	// The upload's byte transfer can hit 100% well before the server finishes
	// writing/assembling the chunk and responds, which is what FilePond is
	// actually still waiting on to consider the item done. Swap the label so
	// that wait doesn't look like a stuck/frozen upload.
	//
	// Only relabel an item that is still processing. FilePond renders its view
	// updates before it flushes the public event queue, so the final progress
	// event (the one at 100%) is delivered *after* "Upload complete" has already
	// been painted. Without the status check this handler overwrites that final
	// label and nothing ever writes to the element again, leaving a finished
	// upload reading "Saving to disk" forever.
	pond.on('processfileprogress', (file, progress) => {
		if (progress < 1 || file.status !== FilePond.FileStatus.PROCESSING) {
			return;
		}
		var itemEl = document.getElementById('filepond--item-' + file.id);
		var mainEl = itemEl && itemEl.querySelector('.filepond--file-status-main');
		var subEl = itemEl && itemEl.querySelector('.filepond--file-status-sub');
		if (mainEl) mainEl.textContent = 'Saving to disk';
		if (subEl) subEl.textContent = '';
	});

	pond.on('processfile', (error, file) => {
		if (error) {
			// FilePond has already retried the chunk; the item shows "Error during upload"
			console.error('Upload failed: ' + file.filename, error);
			$.jGrowl('Upload of ' + file.filename + ' failed: ' + (error.code ? error.code + ' ' : '') + (error.body || ''), {
				themeState: 'danger'
			});
			return;
		}
		console.log('Process file: ' + file.filename);
		moveFile(file.filename, function () {
			// Each upload completion used to fire its own full sweep, so N
			// parallel uploads sent ~10xN listing requests with overlapping
			// rounds. Coalesce completions arriving together into one sweep.
			QueueGetAllFiles();
		});
	});

	$('#fileManager').tabs({
		// The tab the page opens on (filemanager.php#tab-audio) is shown by
		// the widget's creation, which fires no activate. A listing applied
		// while that tab was still hidden, before the tabs were built, left
		// its table for activate to set up, so without this it never was:
		// no sorting, no filter row, and clicking the already open tab
		// fires nothing either. Only a table whose listing is already in:
		// one still to come sets itself up when it arrives (the tab is
		// visible by then), and setting it up empty first leaves it unable
		// to keep its selection across a redraw.
		create: function (event, ui) {
			var $t = ui.panel.find('table');
			if ($t.length && $t[0].id && fileListApplied[$t[0].id.substring(3)]) {
				SetUpShownFileManagerTable(ui.panel);
			}
		},
		activate: function (event, ui) {
			SetUpShownFileManagerTable(ui.newPanel);
		}
	});
}

// Set up the table of a tab that has just been shown.
function SetUpShownFileManagerTable ($panel) {
	var $t = $panel.find('table');
	if (!$t.length || !$t[0].id) return;
	var $tableName = $t[0].id;

	if ($t.find('tbody').length) {
		// Never destroy here: destroy() restores the init-time HTML
		// snapshot, which still holds rows deleted via 'remove' and
		// would resurrect them as ghosts on every tab switch. The
		// table body is already current (GetFiles rebuilds it, delete
		// patches it in place), so re-initialize only a tab that was
		// never set up (hidden tabs cannot measure columns), and
		// just re-fit the header when it already is.
		var initialized = !!(
			$t.closest('.bootstrap-table').length ||
			$t.data('bootstrap.table')
		);
		if (initialized) {
			$t.bootstrapTable('resetView');
		} else {
			InitializeBootstrapTable($tableName);
		}
	}
}

function AddFilesToPlaylist (type, files) {
	GetPlaylistArray();

	var plOptions = '';
	for (var i = 0; i < playListArray.length; i++) {
		plOptions +=
			"<option value='" +
			EscapeHtmlAttr(playListArray[i].name) +
			"'>" +
			EscapeHtml(playListArray[i].name) +
			'</option>';
	}

	// Each lookup below is a request, so keep the answers across a re-render.
	var infoCache = {};
	var CachedGet = function (url) {
		if (!infoCache.hasOwnProperty(url)) {
			infoCache[url] = Get(url, false);
		}
		return infoCache[url];
	};
	var inputFiles = files.slice();
	var settingInfo = {
		Sequences: {
			label: "Don't automatch media files:",
			tip: 'Select this to create a FSEQ only playlist.'
		},
		Music: {
			label: "Don't automatch sequence files:",
			tip: 'Select this to create an audio only playlist.'
		},
		Videos: {
			label: "Don't automatch sequence files:",
			tip: 'Select this to create a video only playlist.'
		}
	};

	// Builds the dialog's rows.  The pairing rewrites file names, so start from
	// the names that were selected each time.
	var BuildRows = function (noAutomatch) {
		var files = inputFiles.slice();
		var sequenceFiles = {};
		var mediaFiles = {};

		if (noAutomatch) {
			// Leave both lists empty so every file stays a single-type entry.
		} else if (type == 'Sequences') {
			$('#tblMusic tr').each(function () {
				mediaFiles[$(this).find('td:first').text()] = 1;
			});
			$('#tblVideos tr').each(function () {
				mediaFiles[$(this).find('td:first').text()] = 1;
			});
		} else if (type == 'Music' || type == 'Videos') {
			$('#tblSequences tr').each(function () {
				sequenceFiles[$(this).find('td:first').text()] = 1;
			});
		}

		var etype = '';
		var tbody = '';
		var duration = 0.0;
		var mediaFile = '';

		for (var i = 0; i < files.length; i++) {
			duration = 0.0;
			mediaFile = '';

			if (type == 'Sequences') {
				etype = 'sequence';

				var seqInfo = CachedGet(
					'api/sequence/' + encodeURIComponent(files[i]) + '/meta'
				);
				if (seqInfo.hasOwnProperty('NumFrames')) {
					duration += (1.0 * seqInfo.NumFrames * seqInfo.StepTime) / 1000;
				}

				if (
					seqInfo.hasOwnProperty('variableHeaders') &&
					seqInfo.variableHeaders.hasOwnProperty('mf')
				) {
					var mf = seqInfo.variableHeaders.mf.split(/[\\/]/).pop();
					if (mediaFiles.hasOwnProperty(mf)) {
						mediaFile = mf;
					} else {
						mf = mf.replace(/\.[^/.]+$/, '');
						if (mediaFiles.hasOwnProperty(mf + '.mp3')) {
							mediaFile = mf + '.mp3';
						} else if (mediaFiles.hasOwnProperty(mf + '.MP3')) {
							mediaFile = mf + '.MP3';
						} else if (mediaFiles.hasOwnProperty(mf + '.mp4')) {
							mediaFile = mf + '.mp4';
						} else if (mediaFiles.hasOwnProperty(mf + '.MP4')) {
							mediaFile = mf + '.MP4';
						}
					}

					if (mediaFile != '') etype = 'both';
				}
			} else if (type == 'Music' || type == 'Videos') {
				etype = 'media';

				var mediaInfo = CachedGet(
					'api/media/' + encodeURIComponent(files[i]) + '/duration'
				);
				if (mediaInfo.hasOwnProperty(files[i])) {
					duration = mediaInfo[files[i]].duration;
				}

				var sf = files[i].replace(/\.[^/.]+$/, '.fseq');
				if (sequenceFiles.hasOwnProperty(sf)) {
					etype = 'both';
					mediaFile = files[i];
					files[i] = sf;
				}
			} else if (type == 'Scripts') {
				etype = 'command';
			}

			var fileStr = files[i];
			if (mediaFile != '') fileStr += ' (' + mediaFile + ')';

			let trElem = document.createElement('tr');
			trElem.className = 'fppTableRow';

			let tdFile = document.createElement('td');
			tdFile.className = 'file';
			tdFile.setAttribute('file', files[i]);
			tdFile.setAttribute('media', mediaFile);
			tdFile.setAttribute('duration', duration);
			tdFile.textContent = fileStr;

			let tdType = document.createElement('td');
			tdType.className = 'type';
			tdType.setAttribute('etype', etype);
			tdType.textContent =
				PlaylistEntryTypeToString(etype) +
				(etype == 'command' ? ' (Run Script)' : '');

			let tdDuration = document.createElement('td');
			tdDuration.textContent = SecondsToHuman(duration, true);

			trElem.appendChild(tdFile);
			trElem.appendChild(tdType);
			trElem.appendChild(tdDuration);

			tbody += trElem.outerHTML;
		}

		return tbody;
	};

	// The checkbox is an Advanced (level 1) setting.  Below that level it is
	// hidden, so a value saved earlier must not change the pairing either.
	var showNoAutomatch = settings['uiLevel'] >= 1;
	var settingName = 'fileManagerNoAutomatch' + type;
	var noAutomatch = showNoAutomatch && settings[settingName] == '1';
	var tbody = BuildRows(noAutomatch);

	var options = {
		id: 'bulkAdd',
		title: 'Bulk Add',
		body: $('#bulkAddTemplate').html().replaceAll('Template', ''),
		class: 'modal-dialog-scrollable',
		keyboard: true,
		backdrop: true,
		buttons: {
			Add: {
				id: 'bulkAddAddButton',
				click: function () {
					BulkAddPlaylist();
					CloseModalDialog('bulkAdd');
				}
			},
			Cancel: {
				id: 'bulkAddCancelButton',
				click: function () {
					CloseModalDialog('bulkAdd');
				}
			}
		}
	};

	DoModalDialog(options);

	$('#bulkAddPlaylist').html(plOptions);
	$('#bulkAddPlaylistSection').val('mainPlaylist');
	$('#bulkAddType').html(type);
	$('#bulkAddList').html(tbody);

	// Scripts have nothing to pair, so the checkbox only applies to the file tabs.
	// Basic level hides it as well.
	if (!showNoAutomatch || !settingInfo.hasOwnProperty(type)) {
		$('#bulkAddNoAutomatchRow').remove();
	} else {
		$('#bulkAddNoAutomatchLabel').text(settingInfo[type].label);
		$('#bulkAddNoAutomatchTip').attr('data-bs-title', settingInfo[type].tip);
		new bootstrap.Tooltip($('#bulkAddNoAutomatchTip')[0]);
		$('#bulkAddNoAutomatch')
			.prop('checked', noAutomatch)
			.on('change', function () {
				var checked = $(this).is(':checked');
				$('#bulkAddList').html(BuildRows(checked));
				// The setting is "don't automatch", so say what the user got: the
				// stock toast would name the raw key.
				SetSetting(
					settingName,
					checked ? '1' : '0',
					0,
					0,
					true,
					checked,
					function () {
						if (checked) {
							$.jGrowl('Automatch Disabled', { themeState: 'detract' });
						} else {
							$.jGrowl('Automatch Enabled', { themeState: 'success' });
						}
					}
				);
			});
	}
}

function BulkAddPlaylist () {
	var playlistName = $('#bulkAddPlaylist').val();
	var pl = Get('api/playlist/' + encodeURIComponent(playlistName), false);
	if (!pl.hasOwnProperty('name')) {
		// Get() has already reported the failure
		return;
	}
	var files = 'Playlist: ' + playlistName + '\n';
	$('#bulkAddList')
		.find('tr')
		.each(function () {
			var file = $(this).find('td.file').attr('file');
			var duration = parseFloat($(this).find('td.file').attr('duration'));

			var e = {};
			e.type = $(this).find('td.type').attr('etype');
			e.enabled = 1;
			e.playOnce = 0;
			e.duration = duration;

			if (e.type == 'both') {
				e.sequenceName = file;
				e.mediaName = $(this).find('td.file').attr('media');
			} else if (e.type == 'sequence') {
				e.sequenceName = file;
			} else if (e.type == 'media') {
				e.mediaName = file;
			} else if (e.type == 'command') {
				e.command = 'Run Script';
				e.args = [file, '', ''];
			}

			pl[$('#bulkAddPlaylistSection').val()].push(e);

			pl.playlistInfo.total_duration += duration;
			pl.playlistInfo.total_items += 1;
		});

	// Mark playlist as non-empty since we're adding items to it
	pl.empty = false;

	var result = Post(
		'api/playlist/' + encodeURIComponent(playlistName),
		false,
		JSON.stringify(pl)
	);
	if (result.hasOwnProperty('Status') && result.Status == 'Error') {
		$.jGrowl('Error Saving Playlist: ' + result.Message, {
			themeState: 'danger'
		});
	} else {
		$.jGrowl('Playlist updated', { themeState: 'success' });
	}
	CloseModalDialog('bulkAdd');
}

function RunScriptDone () {
	EnableModalDialogCloseButton('runScriptDialog');
}

function RunScript (scriptName) {
	var options = {
		id: 'runScriptDialog',
		title: 'Run Script',
		class: 'modal-dialog-scrollable',
		body: "<textarea class='w-100' style='height: 55vh; min-height: 200px;' disabled id='runScriptText'></textarea>",
		noClose: true,
		keyboard: false,
		backdrop: 'static',
		footer: '',
		buttons: {
			Close: {
				text: 'Please Wait',
				id: 'runScriptDialogCloseButton',
				click: function () {
					CloseModalDialog('runScriptDialog');
				},
				disabled: true,
				class: 'btn-success'
			}
		}
	};

	$('#runScriptDialogCloseButton').prop('disabled', true).text('Please Wait');
	DoModalDialog(options);

	StreamURL(
		'runEventScript.php?scriptName=' + encodeURIComponent(scriptName) + '&nohtml=1',
		'runScriptText',
		'RunScriptDone',
		'',
		'POST'
	);
}

function EditScript (scriptName) {
	var options = {
		id: 'scriptEditorDialog',
		title: 'Script Editor : ' + scriptName,
		body: "<div id='fileEditText' class='fileText'>Loading...</div>",
		footer: '',
		class: 'modal-dialog-scrollable',
		keyboard: true,
		backdrop: true,
		buttons: {
			Save: {
				id: 'fileViewerCloseButton',
				class: 'btn-success',
				click: function () {
					SaveScript($('#scriptText').data('scriptName'));
				}
			},
			Cancel: {
				click: function () {
					AbortScriptChange();
				}
			}
		}
	};
	DoModalDialog(options);
	$.get('api/Scripts/' + encodeURIComponent(scriptName), function (text) {
		var ext = scriptName.split('.').pop();
		if (ext != 'html') {
			// The text goes in with .val(), never as markup: a script holding
			// "&amp;" or "</textarea>" must come back exactly as it is.
			$('#fileEditText').html(
				"<textarea style='width: 100%' rows='25' id='scriptText'></textarea>"
			);
			$('#scriptText').val(text).data('scriptName', scriptName);
		}
	}).fail(function () {
		$('#fileEditText').text('Could not load ' + scriptName + '.');
	});
}

function SaveScript (scriptName) {
	var contents = $('#scriptText').val();
	var url = 'api/scripts/' + encodeURIComponent(scriptName);
	var postData = JSON.stringify(contents);

	$.post(url, postData)
		.done(function (data) {
			if (data.status == 'OK') {
				CloseModalDialog('scriptEditorDialog');
				$.jGrowl('Script saved.', { themeState: 'success' });
			} else {
				DialogError('Save Failed', 'Save Failed: ' + data.status);
			}
		})
		.fail(function () {
			DialogError('Save Failed', 'Save Failed!');
		});
}

function AbortScriptChange () {
	CloseModalDialog('scriptEditorDialog');
}

// Developer-mode only: edit a file in the config directory. Uses the generic
// file API (api/file/Config/...) for both reading and saving so no script-only
// endpoints are involved.
function EditConfigFile (fileName) {
	var options = {
		id: 'configEditorDialog',
		title: 'Config Editor : ' + fileName,
		body: "<div id='fileEditText' class='fileText'>Loading...</div>",
		footer: '',
		class: 'modal-dialog-scrollable',
		keyboard: true,
		backdrop: true,
		buttons: {
			Save: {
				id: 'configEditorSaveButton',
				class: 'btn-success',
				click: function () {
					SaveConfigFile($('#configText').data('fileName'));
				}
			},
			Cancel: {
				click: function () {
					CloseModalDialog('configEditorDialog');
				}
			}
		}
	};
	DoModalDialog(options);

	var url =
		'api/file/Config/' + encodeURIComponent(fileName).replaceAll('%2F', '/');
	$.ajax({
		url: url,
		dataType: 'text',
		success: function (text) {
			$('#fileEditText').html(
				"<textarea style='width: 100%' rows='25' id='configText'></textarea>"
			);
			$('#configText').val(text).data('fileName', fileName);
		},
		error: function () {
			$('#fileEditText').html('Error loading file.');
		}
	});
}

function SaveConfigFile (fileName) {
	var contents = $('#configText').val();
	var url =
		'api/file/Config/' + encodeURIComponent(fileName).replaceAll('%2F', '/');

	$.ajax({
		url: url,
		type: 'POST',
		data: contents,
		contentType: 'text/plain',
		processData: false
	})
		.done(function (data) {
			if (data && data.status == 'OK') {
				CloseModalDialog('configEditorDialog');
				$.jGrowl('Config file saved.', { themeState: 'success' });
				GetFiles('Config', 'maxdepth=1');
			} else {
				DialogError(
					'Save Failed',
					'Save Failed: ' + (data && data.status ? data.status : 'unknown error')
				);
			}
		})
		.fail(function () {
			DialogError('Save Failed', 'Save Failed!');
		});
}

function SetupTableSorter (tableName) {
	if ($('#' + tableName).find('tbody').length > 0) {
		// Only initialize if the table's tab is currently visible.
		// Bootstrap Table cannot calculate column widths on hidden elements.
		// The tab activate handler will initialize when the tab becomes visible.
		if ($('#' + tableName).is(':visible')) {
			DestroyBootstrapTable(tableName);
			InitializeBootstrapTable(tableName);
		}
	}
}


// Normalize: make the selected songs play equally loud (replaces MP3Gain).
// run_normalize.php measures each song and stores a gain that fppd applies at
// playback -- the files themselves are never changed. The options are
// remembered per browser; progress streams into the usual progress dialog.
function NormalizeAudioDialog (files, dir) {
	dir = dir == 'Videos' ? 'Videos' : 'Music';
	var opts = { target: '-18', match: 'speakers' };
	try {
		var saved = JSON.parse(localStorage.getItem('fppNormalizeOptions') || '{}');
		if (saved.target) opts.target = String(saved.target);
		if (saved.match) opts.match = saved.match;
	} catch (e) {}
	var targets = [
		['-14', '-14 LUFS (loud; quiet songs may not reach it)'],
		['-16', '-16 LUFS'],
		['-18', '-18 LUFS (recommended)'],
		['-20', '-20 LUFS'],
		['-23', '-23 LUFS (broadcast)']
	];
	var targetOptions = targets
		.map(function (t) {
			return '<option value="' + t[0] + '"' + (t[0] == opts.target ? ' selected' : '') + '>' + t[1] + '</option>';
		})
		.join('');
	var body =
		'<p>Makes the ' +
		files.length +
		(dir == 'Videos' ? ' selected video(s) play as loud as your normalized songs. The sound of each video' : ' selected song(s) play equally loud. Each song') +
		' is measured (LUFS) and its volume change is applied when it plays; ' +
		'the files themselves are not changed, so quality, timing and sync are untouched. ' +
		'A song is never turned up so far that its peaks would clip, so pick a level every song can reach: ' +
		'commercial songs usually peak near full scale, and -18 LUFS lets almost all of them match. Make up the overall level with the amplifier, FM transmitter or FPP volume.</p>' +
		'<div class="mb-2"><label for="normalizeTarget"><b>Loudness</b></label> ' +
		'<select id="normalizeTarget" class="form-select form-select-sm d-inline-block w-auto">' +
		targetOptions +
		'</select></div>' +
		'<div class="mb-2"><b>Match songs by</b><br>' +
		'<label><input type="radio" name="normalizeMatch" value="speakers"' +
		(opts.match !== 'lufs' ? ' checked' : '') +
		'> How they sound on show speakers / FM (recommended)</label><br>' +
		'<label><input type="radio" name="normalizeMatch" value="lufs"' +
		(opts.match === 'lufs' ? ' checked' : '') +
		'> Standard loudness (LUFS)</label></div>' +
		'<p class="text-muted small mb-0">Measuring decodes each song once, one song at a time at low priority. ' +
		'On a single-core board such as a BeagleBone Black that can take about as long as the song plays; multi-core Pis are faster.</p>';

	var start = function (action) {
		opts = {
			target: $('#normalizeTarget').val(),
			match: $('input[name=normalizeMatch]:checked').val()
		};
		try {
			localStorage.setItem('fppNormalizeOptions', JSON.stringify(opts));
		} catch (e) {}
		CloseModalDialog('normalizeOptions');
		var postData = JSON.stringify({
			action: action,
			dir: dir,
			files: files,
			target: parseFloat(opts.target),
			peak: -1.5,
			match: opts.match
		});
		DisplayProgressDialog('normalizeProgress', action == 'remove' ? 'Remove Normalization' : 'Normalize');
		StreamURL(
			'run_normalize.php',
			'normalizeProgressText',
			'ProgressDialogDone',
			'ProgressDialogDone',
			'POST',
			postData,
			'application/json'
		);
	};

	DoModalDialog({
		id: 'normalizeOptions',
		title: 'Normalize',
		class: 'modal-m',
		backdrop: true,
		keyboard: true,
		body: body,
		buttons: {
			Normalize: {
				class: 'btn-success',
				click: function () {
					start('normalize');
				}
			},
			'Remove Normalization': function () {
				start('remove');
			},
			Cancel: function () {
				CloseModalDialog('normalizeOptions');
			}
		}
	});
}
