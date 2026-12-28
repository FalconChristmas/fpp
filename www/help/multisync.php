<h3>MultiSync — Multi-System Synchronization</h3>
<p>MultiSync keeps multiple FPPs playing as one show. One system runs as <b>Player</b> and drives the timeline; other systems run as <b>Remote</b> and follow the Player’s sequence and media sync packets. This page lists every FPP seen on the local network, its role, health, versions and storage, and lets you copy files between them and group them by color.</p>

<h4>View controls (top of the table)</h4>
<ul>
    <li><b>Select Columns to Display</b> (columns icon) — Popover with checkboxes that hide/show table columns. Choices persist and are shared with filtering; the column count is the visual density you prefer.</li>
    <li><b>Sort Systems by Color</b> (palette icon) — Reorders the systems table by the dot color assigned to each row (green/yellow/red), grouping similar health together.</li>
    <li><b>Drag and drop systems to reorder them</b> (grip icon, tooltip: “Drag and drop systems to reorder them”) — Grab a row’s grip and drag; order is visual only until saved.</li>
    <li><b>Save the current display order</b> (save icon) — Persists the dragged order so the same arrangement is restored on next visit.</li>
    <li><b>Re-apply the saved display order</b> (restore icon) — Re-enables and re-applies the saved order after you have moved rows.</li>
    <li><b>Clear the saved display order</b> (clear icon) — Forgets the saved order and returns to the default (discovery) order.</li>
</ul>

<h4>Systems table — what each column means</h4>
<ul>
    <li><b>Host</b> — System hostname and, when collapsed, its color dot. The dot is also the color-picker control: click the dot to open the color palette and assign that host a color used for grouping and filtering.</li>
    <li><b>Last Rcvd</b> — Seconds since the last MultiSync heartbeat was received from that host.</li>
    <li><b>Sequence Sync</b> (4 sub-columns: Open / Start / Stop / Sync) — Counts of sequence sync packets seen; growing numbers indicate healthy sync, stuck zeros indicate the remote is not following sequence sync.</li>
    <li><b>Media Sync</b> (4 sub-columns: Open / Start / Stop / Sync) — Same for media (audio/video) sync.</li>
    <li><b>Blank Data / Ping / Plugin / FPP Cmd / Errors</b> — Remaining sync/utility/error counters per host.</li>
    <li><b>Channel Outputs / Channel Inputs</b> — Badge or icon indicating whether that host has E1.31/DDP outputs or inputs configured (hover tooltip “Channel Outputs/Inputs”).</li>
    <li><b>Versions</b> — FPP version and branch for that host; a yellow badge appears when an update is available.</li>
    <li><b>Uptime / Disk</b> — <code>UP: &lt;duration&gt; since {date}</code> and a hover tooltip with disk usage by partition (<code>diskHtml + Since:</code>). Disk warnings are surfaced here as well.</li>
    <li><b>WiFi signal</b> — <span class="wifi-icon">icon</span> with a tooltip showing quality % and RSSI dBm (e.g. “72% −42dBm”), plus the same Uptime row underneath.</li>
</ul>

<h4>File and OS copy panels (below the table)</h4>
<ul>
    <li><b>Copy OS Upgrade Files</b> — Shows pending <code>.fppos</code> upgrade files staged in the upload directory and their sources. Select a file and a destination host to push it to remotes before upgrading them.</li>
    <li><b>Upgrade OS</b> — Lists remote OS versions and which have an OS upgrade available (respecting UI level: Advanced shows beta/alpha, Developer shows nightlies per <code>populateOSUpgrade</code> logic). Use checkboxes to choose which remotes to upgrade together.</li>
    <li><b>Bulk file copy</b> — Select a local file group (Sequences, Media, Effects, etc.) and target remotes; each system’s progress streams into its log, four systems at a time. The UI respects the donor’s “Uploaded files” staging and the receiver’s disk space.</li>
    <li>Upgrades, OS upgrades, file copies and branch changes all share one connection to this FPP however many systems are selected, so other pages on this FPP stay usable while they run. At most ten systems are worked on at once (the rest show “Queued” until a slot frees); the hidden <code>MultiSyncMaxParallelJobs</code> setting changes that, with 0 meaning no limit. Once started they run to completion even if you leave the page. When an action on a system fails (for example it never answers), its log shows <b>Retry</b>, which runs that system again by itself, and <b>Close Log</b>.</li>
</ul>

<h4>Tips</h4>
<ul>
    <li>Use the color dots to group Players vs Remotes or by yard/zone — then <b>Sort by Color</b> to bring each group together for bulk actions.</li>
    <li>If a Remote’s sync counters stop advancing while the Player’s do, check network reachability (Ping/Errors) and that the Remote is actually in Remote mode (mode badge in the Host column).</li>
    <li>If a Remote plays on after its Player has stopped or was switched off, send that Remote the command <b>Stop Now</b>: it ends the sequence and media the Remote is playing, and the Remote follows the Player again from the next song. <b>All Lights Off</b> doesn’t: it turns the lights off once, and whatever is still playing lights them again.</li>
    <li>With <b>Auto refresh Multisync Screen</b> on, status updates every couple of seconds and the system list is re-read every 15 seconds, so a system that joins the network appears without reloading the page; <b>Refresh</b> re-reads it immediately. A new system waits to be added while rows are checked, a filter is set, an update log is open or an action is running, because adding it rebuilds the table.</li>
    <li><b>Send MultiSync to ALL KNOWN remotes via Unicast</b> sends to every FPP in Remote mode this Player has discovered, including ones found by mDNS on other networks. To keep it to your show network, set <b>Limit ALL KNOWN Unicast to these subnets</b> (Advanced, in the view options drawer) to a list such as <code>192.168.2.0/24</code>; remotes outside every listed subnet are skipped. Remotes picked individually or listed in the Unicast Discovery IPs are always sent to.</li>
    <li>View options (columns shown, order) are per-browser; saving the order makes the arrangement stick across reloads and other browsers on the same account.</li>
</ul>
