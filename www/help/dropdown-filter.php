<script>
    helpPage = "help/dropdown-filter.php";
</script>
<h3>Filtering Long Dropdowns</h3>
<p>A dropdown with 15 or more entries opens a small panel with a text box instead of the browser's own list, so you can type to narrow the list down to the entries you want and then pick one. It works the same everywhere in FPP, for example <b>Model Name</b> on the Display Testing page, and the <b>Sequence</b>, <b>Media</b> and <b>Video Out</b> lists when you edit a playlist entry.</p>

<h4>Opening and closing it</h4>
<ul>
    <li><b>Click the dropdown</b> — The panel opens under it (or above it when there is little room below), with the cursor in the text box and the current choice highlighted.</li>
    <li><b>From the keyboard</b> — Move to the dropdown with <kbd>Tab</kbd> and press <kbd>Space</kbd>, <kbd>F4</kbd> or <kbd>Alt</kbd>+<kbd>&darr;</kbd>.</li>
    <li><b>Close it</b> — Press <kbd>Esc</kbd> or click anywhere else. Nothing changes unless you pick an entry.</li>
    <li><b>The browser's own list</b> — Dropdowns with fewer than 15 entries, lists where you can pick several entries, and touch screens (phones and tablets) keep the browser's own list. To get it on a long dropdown, hold <kbd>Shift</kbd> while you click.</li>
</ul>

<h4>Narrowing the list</h4>
<ul>
    <li><b>Type</b> — Every word you type has to appear somewhere in an entry's name, in any case and in any order, so <code>model 12</code> finds <b>Synthetic Model 120</b>. The line above the list shows how many entries are left, such as <b>3 of 457</b>, and the first one is highlighted. <b>No matches</b> means nothing contains all the words.</li>
    <li><b>Groups</b> — When the dropdown has headings, each heading is shown only above the entries that match.</li>
    <li><b>Greyed-out entries</b> — Entries that cannot be chosen are shown, but clicking one does nothing and the arrow keys skip over it.</li>
</ul>

<h4>Choosing an entry</h4>
<ul>
    <li><b>Click</b> an entry to choose it.</li>
    <li><kbd>&uarr;</kbd> and <kbd>&darr;</kbd> — Move the highlight one entry. <kbd>PageUp</kbd> and <kbd>PageDown</kbd> move it a page, <kbd>Home</kbd> and <kbd>End</kbd> to the first and last entry shown.</li>
    <li><kbd>Enter</kbd> — Chooses the highlighted entry. With nothing highlighted, Enter does nothing.</li>
    <li><kbd>Tab</kbd> — Closes the panel without changing the dropdown and moves on to the next field.</li>
</ul>
<p>Choosing an entry changes the dropdown exactly as the browser's own list would, so anything on the page that reacts to the dropdown works as usual. The dropdown always keeps its full list; the filter only narrows what the panel shows.</p>

<h4>For plugin authors</h4>
<p>The filter applies to every single-choice <code>&lt;select&gt;</code> with 15 or more options on pages that include FPP's page header. To keep the browser's own list for one of yours, add <code>data-fpp-filter="off"</code> to the <code>&lt;select&gt;</code>.</p>
