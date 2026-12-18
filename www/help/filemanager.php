<h3>File Manager</h3>
<p>File Manager is where you see, upload, preview and organize everything FPP plays or stores. Files are grouped into tabs across the top. Click a tab to show that kind of file. Tables can be sorted by clicking column headers and filtered when the <i>Enable Filter</i> option is on in <code>Settings → UI</code>. Tabs with no files can be hidden with <i>Hide Empty Tabs</i> (also in <code>Settings → UI</code>); both switches are repeated at the bottom of this page. Counts and total size for the current tab appear at the top right of each section.</p>

<h4>Uploading</h4>
<ul>
    <li><b>Drag and drop</b> — Drop files anywhere on the File Manager page or onto the dedicated Uploads area. FilePond handles the transfer and shows progress.</li>
    <li><b>Browse</b> — Click the upload area to pick files from your computer.</li>
    <li><b>Where files go</b> — Sequences, audio, video, images, effects and scripts are placed in their matching tab based on extension. Unknown types land in <b>Uploads</b> for you to move.</li>
    <li><b>Storage full warning</b> — A red banner appears at the top of the page if the media device is over 95% full. Free space or remove old files before adding more.</li>
</ul>

<h4>Selecting files</h4>
<ul>
    <li><b>Click</b> a row to select one file.</li>
    <li><b>Ctrl+Click</b> (Cmd on Mac) selects multiple files.</li>
    <li><b>Shift+Click</b> selects a continuous range between two rows.</li>
    <li><b>Clear</b> deselects everything. Most action buttons are disabled until a selection exists; single-item actions like Play/View enable only when one file is selected.</li>
</ul>

<h4>Deleting files</h4>
<p>Delete buttons turn red when you hover over them. Clicking <b>Delete</b> opens a confirmation dialog that lists the selected file(s) — check the names before confirming, as deleting cannot be undone.</p>

<h4>Tabs and their controls</h4>

<h5>Sequences — .fseq files</h5>
<p>Lighting data exported from xLights or Vixen. Columns: File, Size, FPS, Date Modified.</p>
<ul>
    <li><b>Play</b> (Player mode, single file) — Starts the sequence immediately on this Player (and synced Remotes).</li>
    <li><b>Play Here</b> (Player mode, single file) — Plays the sequence locally for testing without broadcasting MultiSync to Remotes.</li>
    <li><b>Sequence Info</b> (single) — A plain-English summary of the file: format, what created it and when it was rendered, its media and whether that media is on this FPP, length and frame rate, which channels it holds (including sparse ranges), whether it's an xLights effect sequence, and any xLights files embedded in it. <b>Raw data</b> shows the full header as JSON.</li>
    <li><b>Add To Playlist</b> — Opens a Bulk Add dialog that adds the selected sequence(s) to a playlist and section you pick. A sequence is paired with the audio or video file its header names if that file is on this device (or the same name with another extension), otherwise with one named like the sequence; a paired sequence becomes a Sequence+Media entry. The dialog has a <b>Don't automatch media files</b> checkbox under Section (Advanced UI level and above; off by default; the choice is remembered) that makes the playlist FSEQ-only; changing it refreshes the list.</li>
    <li><b>Download</b> — Saves copies to your computer. Works on multiple selections.</li>
    <li><b>Rename</b> (single) — Changes the filename on the device.</li>
    <li><b>Delete</b> — Permanently removes the selected files after a confirmation dialog lists what will be deleted.</li>
</ul>

<h5>Audio — .mp3 / .ogg / .m4a / .flac / .aac / .wav / .m4p</h5>
<p>Columns: File, Duration, Date Modified.</p>
<ul>
    <li><b>Listen</b> (single) — Plays the audio in a player on this page for a quick preview, with a working seek bar. Closing the player stops it.</li>
    <li><b>Normalize</b> (single or multiple) — Makes the selected songs play equally loud. Each song's loudness and true peak are measured (LUFS, ITU-R BS.1770) and a volume change for it is stored in <code>config/media_gain.json</code>; fppd applies it whenever that song plays. The files themselves are never changed, so quality, timing and sync are untouched, and any format FPP plays works. <i>Show speakers / FM</i> matching also allows for deep bass that outdoor speakers barely reproduce. A song is never turned up past the point where its peaks would exceed -1.5 dBTP, nor by more than +20 dB. <b>Remove Normalization</b> in the same dialog makes a song play as recorded again. Renaming, copying or deleting a song here carries its setting along. If a song is replaced by a new upload, its old setting is ignored until it is measured again. When several songs are normalized together, the summary says the loudest level all of them can reach without clipping; use one level for every song and video.</li>
    <li><b>Add To Playlist</b> — Adds the selected audio file(s) as Media entries. A file that has a sequence with the same name (<i>song.mp3</i> and <i>song.fseq</i>) becomes a Sequence+Media entry. The Bulk Add dialog has a <b>Don't automatch sequence files</b> checkbox under Section (Advanced UI level and above; off by default; the choice is remembered) that makes the playlist audio-only.</li>
    <li><b>Download, Rename, Delete</b> — As above, with the same single/multi rules.</li>
</ul>

<h5>Video — .mp4 / .mkv / .avi / .mpg / .mov</h5>
<p>Columns: File, Duration, Date Modified.</p>
<ul>
    <li><b>View</b> (single) — Plays the video in a player on this page. Formats the browser can't decode (some MKV/AVI) still play on FPP; the player offers a download instead.</li>
    <li><b>Video Info</b> (single) — Shows codec, resolution and duration.</li>
    <li><b>Normalize</b> (single or multiple) — Measures the sound of the selected videos and stores a volume change fppd applies when they play, the same way as for audio files, so a video's sound matches your normalized songs. The video files are never changed. Videos without sound are skipped. <b>Remove Normalization</b> in the same dialog undoes it.</li>
    <li><b>Add To Playlist</b> — Adds the selected video(s) as Media entries, paired with a same-named sequence the same way as Audio. The Bulk Add dialog has a <b>Don't automatch sequence files</b> checkbox under Section (Advanced UI level and above; off by default; the choice is remembered) that makes the playlist video-only.</li>
    <li><b>Download, Rename, Delete</b> — As above.</li>
</ul>

<h5>Images</h5>
<p>Columns: File, Size, Date Modified, <b>Thumbnail</b> (size set in <code>Settings → UI → File Manager Thumbnail Size</code>, 0=Disabled, up to 200 px).</p>
<ul>
    <li><b>View</b> (single) — Opens the image in the browser.</li>
    <li><b>Download, Rename, Delete</b> — As above.</li>
</ul>

<h5>Effects — .eseq</h5>
<p>Columns: File, Duration, Date Modified.</p>
<ul>
    <li><b>Sequence Info</b> (single) — A summary of the effect file: format, length, frame rate, and the channels it draws on unless it's started with a start channel. <b>Raw data</b> shows the full header as JSON.</li>
    <li><b>Download, Rename, Delete</b> — As above.</li>
</ul>

<h5>Scripts — .sh / .pl / .pm / .php / .py</h5>
<p>Columns: File, Size, Date Modified. Scripts extend FPP with custom commands, listeners or setup tasks.</p>
<ul>
    <li><b>View</b> (single) — Displays the script text in a viewer.</li>
    <li><b>Run</b> (single) — Executes the script immediately. Use with care.</li>
    <li><b>Edit</b> (single) — Opens the script in the editor. Changes are saved on the device.</li>
    <li><b>Add To Playlist</b> — Inserts a <i>Run Script</i> entry for the selected scripts.</li>
    <li><b>Download, Copy</b> (single, creates “filename copy”), <b>Rename, Delete</b> — Standard file actions.</li>
</ul>

<h5>Logs</h5>
<p>Columns: File, Size, Date Modified.</p>
<ul>
    <li><b>Diagnostic Report</b> — Opens the Diagnostic Report wizard, which builds a report of settings, configuration, the main logs and system diagnostics on this FPP, which you can download or send. To keep a copy of a log, select it and use <b>Download</b>.</li>
    <li><b>View</b> (single) — Opens the log text.</li>
    <li><b>Tail</b> (single) — Shows the end of the log file.</li>
    <li><b>Tail Follow</b> (single) — Live-updating tail, like watching the log while FPP runs.</li>
    <li><b>Download, Delete</b> — As above.</li>
</ul>

<h5>Uploads</h5>
<p>Holding area for files whose type was not recognized or that were uploaded before sorting. Columns: File, Size, Date Modified.</p>
<ul>
    <li><b>Download, Copy</b> (single), <b>Rename, Delete</b> — Move or clean up. Copy places a duplicate in the same folder; rename is how you correct a file that landed here by mistake.</li>
</ul>

<h5>Crash Reports</h5>
<p>Generated when <code>fppd</code> crashes, if crash reporting is enabled in <code>Settings → Privacy</code>, or built as a Diagnostic Report (the name ends in <code>-manual</code>).</p>
<ul>
    <li><b>Download</b> — Save reports to your computer for sharing.</li>
    <li><b>Upload and Delete</b> — Sends the selected reports, then removes them from this player. The confirmation shows who receives them and what they contain. Use this when you want to help diagnose a crash.</li>
    <li><b>Delete</b> — Discards reports without sending.</li>
</ul>

<h5>Backups</h5>
<p>JSON backups created from <code>Backup &amp; Restore</code> (also stored in <code>/config</code> on the media device). Columns: File, Size, Date Modified.</p>
<ul>
    <li><b>Download, Delete</b> — Save copies to your computer or remove old backups. Restore is done from <code>Status/Control → FPP Backup</code>, not here.</li>
</ul>

<h5>Config (Developer visibility only)</h5>
<p>Shown only when <code>Settings → UI → UI Level</code> is Developer. Raw config files with <b>maxdepth=1</b> listing. Use with caution — editing directly can break FPP. Files holding credentials are not listed: the saved network interfaces (<code>interface.*</code>, which hold the WiFi keys; edit them under Network) and dotfiles such as <code>.htpasswd</code> (the UI password; set it under Settings → UI).</p>

<h5>Plugin tabs</h5>
<p>Some plugins add their own tabs (declared via <code>pluginInfo.json → fileExtensions → tab</code>). Each plugin-added tab appears between Scripts and Logs and provides its own table and controls defined by that plugin. The folder for each is created automatically if it does not already exist in the media directory.</p>

<h4>Tips</h4>
<ul>
    <li>If a file you just uploaded does not appear where you expect, look in <b>Uploads</b> and check its extension.</li>
    <li>Keep file names short and without special characters so playlists and sequences can find them after a rename.</li>
    <li>Select a file and use <b>Sequence Info</b> / <b>Video Info</b> to verify timing and channel counts match what your playlist expects.</li>
</ul>
