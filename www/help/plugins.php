<h3>Plugins</h3>
<?php // Repeats the one-time plugin notice (WithPluginNoticeAcknowledged() in plugins.php): keep the two in step. ?>
<p>Plugins add features to FPP. They are written and maintained by their own authors, not the FPP project.
    Listed plugins are scanned for common problems when they join the plugin list and before each major FPP
    release. A scan can't prove a plugin is safe, and updates in between come straight from the author.</p>
<p>A plugin has full access to this player: it can change any setting, disrupt your show, and reach anything on
    the networks this player is connected to. Uninstalling removes the plugin and runs its author's cleanup, but
    changes it made elsewhere may remain.</p>
<p>The first time you install a plugin, FPP shows a short note saying this and asks you to continue. It is
    shown once per player, and once more after each major FPP upgrade.</p>
<p>Install plugins from authors you trust. Plugins marked <b>Official</b> are maintained by the FPP team.
    Each listed plugin shows the month it joined the plugin list; that says nothing about how recently its
    code changed.</p>
<p>At the Developer UI level the search box also loads a plugin that isn't in the list: paste the URL of
    its <code>pluginInfo.json</code>, or the address of its GitHub repository, such as
    <code>github.com/owner/repo</code> (add <code>/tree/</code> and a branch name to use a branch other than
    the repository's default).</p>
<p>FPP keeps a history of the plugins installed, updated and removed on this player, including any system
    packages that changed while FPP installed or removed a plugin's dependencies or while its own script
    ran, and lists settings and packages left behind by removed plugins: see
    <b>Help &rarr; Troubleshooting Commands &rarr; Plugins</b>.</p>

<h4>The six privacy lights</h4>
<p>Each plugin's author fills in a short privacy disclosure, and FPP turns it into six coloured lights. They
    are shown as small dots on the plugin's card, and in full when you click the card or press
    <b>Install</b>.</p>
<ul>
    <li><b>Sends data</b> - Does it send anything off this player, and to whom?</li>
    <li><b>Collects data</b> - Does it keep information about you, your household or your visitors?</li>
    <li><b>Camera &amp; mic</b> - Does it use a camera, microphone or similar sensor, and does it record?</li>
    <li><b>Remote access</b> - Can it be reached from outside this player, or from the internet?</li>
    <li><b>System changes</b> - Does it change the player itself, beyond its own files?</li>
    <li><b>Can it be checked?</b> (the <b>Source</b> chip) - Is all of its code somewhere anyone can look at it?</li>
</ul>
<p><b>Green</b> means the author says there is nothing to report under that heading. <b>Amber</b> and
    <b>red</b> describe something the plugin does that you may want to know about, such as sending data to an
    online service or including code whose source is not published. Hover a light to read what the author
    wrote about it, or tap it to open <b>Full disclosure</b>, which lists every light's details together with
    any other notes from the author.</p>
<p>Remember that the lights come from what the author wrote. For a plugin in the list, an automated scan
    compares the disclosure with the plugin's code when it is listed and again from time to time afterwards. That
    scan catches many omissions, but it is not an audit: a green light is still the author's word, not a test
    result, and it cannot look inside closed-source parts. The lights describe what the author says the plugin
    does; they do not limit what it can do. A plugin loaded from a URL has had no such scan.</p>
<p>If a plugin keeps information about your visitors or passers-by - phone numbers, messages, votes,
    camera images - its <i>Collects data</i> or <i>Camera &amp; mic</i> light is red. Whether a plugin keeps such
    information or only passes it on to a service, what happens to it is your responsibility, not the
    author's or FPP's.</p>

<h4>Plugins with no privacy disclosure</h4>
<p>If the author has not written a disclosure at all, FPP says so in red above the lights, every light reads
    <i>not disclosed</i> in red, and the install button reads <i>Install anyway</i>. Nothing is known about
    what the plugin sends, collects or changes; treat it as unknown rather than safe. If the author left out
    only some headings, those lights are grey.</p>

<h4>Checking a plugin without installing</h4>
<p>Click a card to see its lights and the author's disclosure without installing anything. Use it to see
    what an installed plugin says about itself, or to compare plugins before choosing one. In Developer UI
    mode <i>Full disclosure</i> also shows the disclosure exactly as the author wrote it. For a plugin that
    is not installed, this screen shows everything the install screen would - the disclosure, and the
    disclosure of any other plugin it depends on and would install with it - and its <b>Install</b> button
    installs straight away (after a warning if FPP is playing); what is on the screen is what you are accepting.</p>
<p>The <b>Install</b> button reads <i>Install anyway</i> when the plugin has not been updated for this
    version of FPP, needs more memory or CPU than this player has, or was loaded from a URL. The privacy
    lights do not change it.</p>

<h4>Updates and reinstalls</h4>
<p>When a plugin update changes its disclosure, FPP shows you the new one before updating and asks you
    to accept it. <b>Update All</b> asks the same question for each such plugin before any update runs;
    the others go straight through. Cancel skips that plugin and leaves it at its current version. A change
    only to the author's summary sentence, with the rest of the disclosure the same, is updated without
    asking; a change to anything else, the author's notes included, asks.</p>
<p><b>Reinstall</b> asks the same question, because a reinstall fetches the plugin's current code: accept
    and reinstall, uninstall instead, or cancel and leave the plugin as it is. After an FPP OS upgrade the
    plugin no longer works as it is, so until it has been reinstalled the choice is only accept or uninstall.
    <b>Reinstall All</b> asks about each changed plugin in turn before anything is removed, with those two
    choices. When more than one plugin needs an answer, <b>Reinstall All</b> and <b>Update All</b> first show
    a screen saying which plugins will be asked about, then one screen per plugin.
    A plugin installed before FPP kept a record of accepted disclosures is asked about once. A plugin that
    cannot be checked, for example because the player is offline, is left as it is. If only the installed
    copy's origin has gone (its branch was renamed or the repository moved) but the plugin list still points
    at it, the check says so: <b>Update</b> cannot run for that plugin, and <b>Reinstall</b> clones it afresh.</p>
<p>If FPP is playing when you install, update, reinstall or uninstall a plugin, FPP warns you first, because it
    could disturb the show. You can carry on or cancel.</p>
<p>When a plugin has an update waiting, a puzzle piece (<i class="fa-solid fa-puzzle-piece"></i>) appears in
    the header of every page; hover it to see which plugins, or click it to open the <b>Updates</b> tab. FPP
    rechecks in the background, one plugin at a time at low priority, when someone opens the web interface
    and the answer is a few hours old, so it may take a few hours to notice a new release.
    <b>Check for Updates</b> runs that same check on every plugin now, and <b>Update All</b> runs it before
    updating; while it runs, the <b>Updates</b> tab shows its progress and both buttons wait for it. The tab
    also says how old the answer is.</p>
<p>A plugin FPP could not check - for example its repository needs a token or has moved, or the player is
    offline - is listed on the <b>Updates</b> tab with the reason, never as up to date. If an update had
    already been found for it, it stays marked until a check answers again. Failed checks are retried
    sooner than the usual few hours, less often each time while the player stays offline.</p>

<h4>Other buttons on a card</h4>
<ul>
    <li><b>Open</b> - Opens the plugin's own page, if it has one.</li>
    <li><b>Release notes</b> (<i class="fas fa-file-lines"></i>, next to the privacy lights, and as a link in
        the plugin's details) - Shows what has changed in an installed plugin, in the form its author chose:
        the plugin's latest release on GitHub, the list of changes that <b>Update</b> would bring in followed by
        the changes already installed, or notes the plugin writes itself. Only installed plugins whose author
        has set this up show the icon. The list of changes is only as fresh as the last check for updates.</li>
    <li><b>Reinstall</b> - Removes and reinstalls the plugin. Try this after an FPP upgrade, or when a plugin
        has stopped working.</li>
    <li><b>Uninstall</b> - Removes the plugin. Its privacy disclosure says what it changed outside its own
        files under <b>System changes</b>, and what it stored and where under <b>Collects data</b>; whether
        the uninstall undoes those is up to the plugin, so check the disclosure's notes and the listed
        locations afterwards.</li>
</ul>
