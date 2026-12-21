// Filter box for long dropdowns.
//
// A single-choice <select> with 15 or more options (Model Name on Display
// Testing, Video Out, the Sequence and Media lists, the time zones...) opens a
// small panel with a text box in place of the browser's own list. Typing
// narrows the list to the options that contain every word typed, in any case
// and any order; clicking a row picks it.
//
// The <select> itself is never changed: its options stay complete, and it gets
// the new choice by index with the same input and change events a click in the
// browser's own list fires, so everything that reads it (onChange handlers,
// code that searches its options) works as before. A dropdown with
// data-fpp-filter="off" keeps the browser's own list, and so does anything
// that goes wrong while the panel is being built.
//
// Options are shown as they are in the dropdown: under the headings of their
// groups, with the ones that are disabled shown but not pickable. The panel is
// named like the dropdown and works with a screen reader as a combobox over a
// list of options.
//
// Typed text and option labels are only ever compared and shown as plain
// text, never as a pattern or as markup.

(function () {
	"use strict";

	// A page that includes the head twice must not get two sets of listeners.
	if (window.fppSelectFilterLoaded) return;
	window.fppSelectFilterLoaded = true;

	// Dropdowns with fewer options keep the browser's own list.
	const MIN_OPTIONS = 15;

	// Bootstrap's own dropdown minimum (10rem): a narrow dropdown still gets a
	// panel wide enough to type in.
	const MIN_PANEL_WIDTH = 160;

	// The panel keeps this far from the edges of the window.
	const MARGIN = 8;

	// Room below its dropdown, in pixels, that is enough for the panel to open
	// there (about five rows) even when there is more above.
	const MIN_ROOM_BELOW = 200;

	// The open panel, or null: its dropdown, its elements, the position in the
	// dropdown of the highlighted option (-1 for none) and that option's row.
	let current = null;

	// The kind of pointer that pressed last. Touch keeps the browser's own list.
	let lastPointerType = "mouse";

	// Counts the panels opened, so that the ids made for one are never reused.
	let panels = 0;

	// A single-choice drop-down with enough options that has not opted out: a
	// "multiple" select or one with a size above 1 is drawn as a list box, which
	// has no list to open.
	function qualifies(select) {
		return (
			select.dataset.fppFilter !== "off" &&
			!select.multiple &&
			select.size <= 1 &&
			select.options.length >= MIN_OPTIONS
		);
	}

	// One row per option, in order: { index, label, disabled, selected, group },
	// where group is the <optgroup> the option is in, or null. An option is
	// disabled by its own attribute or by its group's.
	function rowsOf(select) {
		return Array.from(select.options, (option, index) => {
			const group =
				option.parentElement.tagName === "OPTGROUP" ?
					option.parentElement
				:	null;
			return {
				index,
				label: option.label,
				disabled: option.disabled || (group !== null && group.disabled),
				selected: option.selected,
				group,
			};
		});
	}

	function wordsOf(text) {
		return text.toLowerCase().split(/\s+/).filter(Boolean);
	}

	// Every word has to appear in the label, as plain text.
	function matches(label, words) {
		const text = label.toLowerCase();
		return words.every((word) => text.includes(word));
	}

	// The name a screen reader gives the filter box: the dropdown's own, from the
	// sources a browser reads and in the order it reads them. A label around the
	// dropdown holds every option's text too, so the dropdown is left out of it.
	function nameOf(select) {
		const text = (node) => {
			if (!node) return "";
			let source = node;
			if (node.contains(select)) {
				source = node.cloneNode(true);
				source.querySelectorAll("select").forEach((inner) => inner.remove());
			}
			return source.textContent.replace(/\s+/g, " ").trim();
		};
		const labelledBy = (select.getAttribute("aria-labelledby") || "")
			.split(/\s+/)
			.map((id) => text(document.getElementById(id)))
			.filter(Boolean)
			.join(" ");
		const labels = Array.from(select.labels || [], text)
			.filter(Boolean)
			.join(" ");
		return (
			labelledBy ||
			(select.getAttribute("aria-label") || "").trim() ||
			labels ||
			select.title.trim() ||
			"Filter"
		);
	}

	// A wrapper for the rows of one <optgroup>, led by its heading. index is the
	// position of its first option shown, which makes the heading's id unique.
	function groupSection(group, index) {
		const heading = document.createElement("div");
		heading.id = `${current.id}-group-${index}`;
		heading.className = "dropdown-header text-wrap fpp-select-filter-group";
		heading.textContent = group.label === "" ? "\u00a0" : group.label;
		const section = document.createElement("div");
		section.setAttribute("role", "group");
		section.setAttribute("aria-labelledby", heading.id);
		section.append(heading);
		return section;
	}

	function render() {
		const rows = rowsOf(current.select);
		const words = wordsOf(current.input.value);
		const shown = rows.filter((row) => matches(row.label, words));
		const fragment = document.createDocumentFragment();
		// The group whose rows are being added, and the wrapper they go into: a
		// heading appears only above a group that has a match.
		let group = null;
		let section = null;
		current.active = null;
		for (const row of shown) {
			if (row.group !== group) {
				group = row.group;
				section = group && groupSection(group, row.index);
				if (section) fragment.append(section);
			}
			const item = document.createElement("button");
			item.type = "button";
			item.id = `${current.id}-option-${row.index}`;
			item.tabIndex = -1;
			item.className = "dropdown-item fpp-select-filter-option";
			item.dataset.index = row.index;
			item.setAttribute("role", "option");
			item.setAttribute("aria-selected", String(row.selected));
			if (row.disabled) item.setAttribute("aria-disabled", "true");
			// A blank label still gets a full-height row.
			item.textContent = row.label === "" ? "\u00a0" : row.label;
			(section || fragment).append(item);
		}
		current.list.replaceChildren(fragment);
		current.list.hidden = shown.length === 0;
		current.empty.hidden = shown.length > 0;
		current.count.textContent = shown.length + " of " + rows.length;
		return shown;
	}

	// Make the option at this index (a position in the select) the highlighted
	// row, and bring it into view. Only a row that is shown and can be picked
	// takes the highlight; with any other index there is none (-1).
	function setHighlight(index) {
		current.active?.classList.remove("active");
		current.active = current.list.querySelector(
			`[data-index="${index}"]:not([aria-disabled="true"])`,
		);
		current.highlight = current.active ? index : -1;
		if (current.active) {
			current.active.classList.add("active");
			current.input.setAttribute("aria-activedescendant", current.active.id);
		} else current.input.removeAttribute("aria-activedescendant");
		reveal(current.active);
	}

	// Scroll the list just far enough to show the row, without moving the page.
	function reveal(row) {
		if (!row) return;
		const list = current.list.getBoundingClientRect();
		const box = row.getBoundingClientRect();
		if (box.top < list.top) current.list.scrollTop -= list.top - box.top;
		else if (box.bottom > list.bottom)
			current.list.scrollTop += box.bottom - list.bottom;
	}

	// to: "next", "prev", "pageDown", "pageUp", "first" or "last", among the rows
	// shown that can be picked.
	function moveHighlight(to) {
		const items = Array.from(
			current.list.querySelectorAll(
				'.fpp-select-filter-option:not([aria-disabled="true"])',
			),
		);
		if (!items.length) return;
		const at = items.indexOf(current.active);
		const page = Math.max(
			1,
			Math.floor(current.list.clientHeight / items[0].offsetHeight) - 1,
		);
		let target = -1;
		if (to === "first") target = 0;
		else if (to === "last") target = items.length - 1;
		else if (to === "next") target = Math.min(at + 1, items.length - 1);
		else if (to === "prev")
			target = at < 0 ? items.length - 1 : Math.max(at - 1, 0);
		else if (to === "pageDown")
			target = Math.min(Math.max(at, 0) + page, items.length - 1);
		else if (to === "pageUp") target = Math.max(Math.max(at, 0) - page, 0);
		if (target >= 0) setHighlight(Number(items[target].dataset.index));
	}

	// Show the dropdown's options as they are now, narrowed to what is typed, and
	// put the highlight on the first match that can be picked; with the box empty
	// it goes to the current choice, if that can be picked. Typing calls this,
	// and so does a change to the options while the panel is open.
	function refresh() {
		const shown = render();
		const typed = wordsOf(current.input.value).length > 0;
		setHighlight(
			typed ?
				(shown.find((row) => !row.disabled)?.index ?? -1)
			:	current.select.selectedIndex,
		);
	}

	// Below the dropdown, or above it when there is little room below and more
	// above. The panel stays inside the window: it slides left when the dropdown
	// is near the right edge, wraps a long label, and shortens its list to the
	// room there is.
	function place() {
		const { select, root, list } = current;
		const box = select.getBoundingClientRect();
		const room = document.documentElement.clientWidth - 2 * MARGIN;
		// Its natural width first, at the left edge where there is the most room.
		root.style.left = MARGIN + "px";
		root.style.maxWidth = room + "px";
		root.style.minWidth =
			Math.min(Math.max(box.width, MIN_PANEL_WIDTH), room) + "px";
		const width = root.offsetWidth;
		root.style.width = width + "px";
		root.style.left =
			Math.min(Math.max(box.left, MARGIN), MARGIN + room - width) + "px";

		const viewHeight = document.documentElement.clientHeight;
		const below = viewHeight - box.bottom - MARGIN;
		const above = box.top - MARGIN;
		const underneath =
			below >= root.offsetHeight || below >= MIN_ROOM_BELOW || below >= above;
		const space = underneath ? below : above;
		if (root.offsetHeight > space) {
			const chrome = root.offsetHeight - list.offsetHeight;
			list.style.maxHeight = Math.max(space - chrome, 0) + "px";
		}
		// Fixed to the edge nearest the dropdown, so that a shorter list stays
		// against it.
		root.style.top = underneath ? box.bottom + "px" : "auto";
		root.style.bottom = underneath ? "auto" : viewHeight - box.top + "px";
	}

	// Centre the highlighted row in the list, without moving the page.
	function scrollToHighlight() {
		const row = current.list.querySelector(".active");
		if (!row) return;
		const offset =
			row.getBoundingClientRect().top -
			current.list.getBoundingClientRect().top;
		current.list.scrollTop +=
			offset - (current.list.clientHeight - row.offsetHeight) / 2;
	}

	function openPanel(select) {
		closePanel(false);
		const id = "fpp-select-filter-" + ++panels;
		const name = nameOf(select);
		const root = document.createElement("div");
		root.className = "dropdown-menu show p-2 shadow fpp-select-filter";
		const input = document.createElement("input");
		input.type = "text";
		input.className = "form-control form-control-sm fpp-select-filter-input";
		input.autocomplete = "off";
		input.spellcheck = false;
		input.setAttribute("role", "combobox");
		input.setAttribute("aria-label", name);
		input.setAttribute("aria-expanded", "true");
		input.setAttribute("aria-autocomplete", "list");
		input.setAttribute("aria-controls", id + "-list");
		const count = document.createElement("div");
		count.className = "small text-body-secondary my-1 fpp-select-filter-count";
		// Read out as it changes: how many options the typing left.
		count.setAttribute("role", "status");
		const list = document.createElement("div");
		list.id = id + "-list";
		list.className = "fpp-select-filter-list";
		list.setAttribute("role", "listbox");
		list.setAttribute("aria-label", name);
		const empty = document.createElement("div");
		empty.className =
			"dropdown-item-text text-body-secondary fpp-select-filter-empty";
		empty.textContent = "No matches";
		root.append(input, count, list, empty);

		// Recorded before anything can throw, so closePanel can always remove it.
		current = {
			id,
			select,
			root,
			input,
			count,
			list,
			empty,
			highlight: -1,
			active: null,
			observer: null,
		};
		input.addEventListener("input", refresh);
		list.addEventListener("click", onListClick);
		// In a dialog the panel belongs inside it: the dialog keeps focus to
		// itself, and would take it from a box outside.
		(select.closest(".modal") || document.body).append(root);
		refresh();
		place();
		scrollToHighlight();
		// Watching the page costs something, so only while the panel is open.
		current.observer = new MutationObserver(onMutations);
		current.observer.observe(document.documentElement, {
			childList: true,
			subtree: true,
			characterData: true,
		});
		input.focus({ preventScroll: true });
	}

	function closePanel(returnFocus) {
		if (!current) return;
		const { select, root, observer } = current;
		current = null;
		observer?.disconnect();
		root.remove();
		if (returnFocus) select.focus({ preventScroll: true });
	}

	// A dropdown that left the page takes its panel with it; one whose options
	// changed (FPP refills lists, and the command editor's own filter bar
	// rewrites the model list) is shown again.
	function onMutations(records) {
		if (!current) return;
		if (!current.select.isConnected) {
			closePanel(false);
			return;
		}
		if (records.some((record) => current.select.contains(record.target)))
			refresh();
	}

	// The browser's own list sets the choice by position, because two options
	// can share a value; it fires input and then change, and only on a change.
	function pick(select, index) {
		if (select.selectedIndex === index) return;
		select.selectedIndex = index;
		select.dispatchEvent(new Event("input", { bubbles: true }));
		select.dispatchEvent(new Event("change", { bubbles: true }));
	}

	function onListClick(event) {
		const item = event.target.closest(".fpp-select-filter-option");
		if (!item || item.getAttribute("aria-disabled") === "true") return;
		const { select } = current;
		closePanel(true);
		pick(select, Number(item.dataset.index));
	}

	// Enter picks the highlighted row; with none highlighted it does nothing.
	function chooseHighlighted() {
		const { select, highlight } = current;
		if (highlight < 0) return;
		closePanel(true);
		pick(select, highlight);
	}

	// The keys that move the highlight, and where each one moves it.
	const MOVES = new Map([
		["ArrowDown", "next"],
		["ArrowUp", "prev"],
		["PageDown", "pageDown"],
		["PageUp", "pageUp"],
		["Home", "first"],
		["End", "last"],
	]);

	// A key pressed in the filter box. The keys that move the highlight or choose
	// are kept from moving the caret or submitting a form, and from everything
	// else on the page: Esc must close only the panel, and not the dialog it is
	// in or a Bootstrap dropdown (its handler takes Esc in any .dropdown-menu
	// for its own). Tab is left to move focus on.
	function onPanelKey(event) {
		// Text an input method is composing, and editing shortcuts such as
		// Shift+Home, stay with the text box.
		if (event.isComposing || event.keyCode === 229) return;
		const move = MOVES.get(event.key);
		if (move) {
			if (event.shiftKey || event.ctrlKey || event.metaKey || event.altKey)
				return;
			moveHighlight(move);
		} else if (event.key === "Escape") closePanel(true);
		else if (event.key === "Enter") chooseHighlighted();
		else if (event.key === "Tab") {
			closePanel(true);
			return;
		} else return;
		event.preventDefault();
		event.stopPropagation();
	}

	// The click that ends a press which only closed the panel must not also
	// press whatever was underneath. If the press is dragged away there is no
	// click, so stop waiting once it is released. A press that is never released
	// (a context menu or a scrollbar can take the release) has no click to wait
	// for either: the next press or key ends the wait.
	let stopSwallowing = null;

	function swallowNextClick() {
		const swallow = (event) => {
			event.stopPropagation();
			event.preventDefault();
		};
		const released = () => setTimeout(stop, 0);
		function stop() {
			document.removeEventListener("click", swallow, true);
			document.removeEventListener("mouseup", released, true);
			stopSwallowing = null;
		}
		document.addEventListener("click", swallow, true);
		document.addEventListener("mouseup", released, true);
		stopSwallowing = stop;
	}

	// The dropdown a press should open a panel for, or null: the primary
	// button alone, not touch, on a dropdown that qualifies.
	function pressedSelect(event) {
		if (
			event.button !== 0 ||
			event.ctrlKey ||
			event.metaKey ||
			event.shiftKey ||
			event.altKey
		)
			return null;
		if (lastPointerType === "touch") return null;
		const select =
			event.target instanceof HTMLSelectElement ? event.target : null;
		return select && !select.disabled && qualifies(select) ? select : null;
	}

	// The keys that open the browser's own list on a focused dropdown.
	function opensList(event) {
		if (event.ctrlKey || event.metaKey || event.shiftKey) return false;
		if (event.key === " " || event.key === "F4") return !event.altKey;
		return event.key === "ArrowDown" && event.altKey;
	}

	// The focused dropdown a key should open a panel for, or null.
	function keyedSelect(event) {
		if (!opensList(event)) return null;
		const select =
			event.target instanceof HTMLSelectElement ? event.target : null;
		return select && !select.disabled && qualifies(select) ? select : null;
	}

	// Open the panel for the dropdown that find(event) returns, if it returns
	// one. Only the default action is cancelled (the browser's own list): the
	// page's own handlers on the dropdown still see the event. Anything wrong,
	// even in judging whether the dropdown qualifies, leaves no half-built panel
	// and the browser's own list.
	function openFrom(event, find) {
		try {
			const select = find(event);
			if (!select) return;
			openPanel(select);
			event.preventDefault();
		} catch (error) {
			closePanel(false);
			console.error("fpp-select-filter:", error);
		}
	}

	function onMouseDown(event) {
		stopSwallowing?.();
		if (current) {
			if (current.root.contains(event.target)) {
				// A press on a row, the count or the padding must not take the
				// focus from the filter box: the keys, Esc above all, would stop
				// reaching it.
				if (event.target !== current.input) event.preventDefault();
				return;
			}
			const onOwner = event.target === current.select;
			// A press elsewhere takes the focus there; one on the dropdown leaves
			// it on the dropdown.
			closePanel(onOwner);
			if (onOwner) {
				// A second press on the dropdown closes its panel; the
				// browser's own list must not open instead.
				event.preventDefault();
				return;
			}
			if (!(event.target instanceof HTMLSelectElement)) {
				// Only a press of the primary button is followed by a click.
				if (event.button === 0) swallowNextClick();
				return;
			}
		}
		openFrom(event, pressedSelect);
	}

	// All keys come through here, on the window in the capture phase so that
	// this is the first listener to see them: those in the open panel's filter
	// box, and the ones that open the panel on a focused dropdown.
	function onKeyDown(event) {
		stopSwallowing?.();
		if (current) {
			if (current.root.contains(event.target)) onPanelKey(event);
			return;
		}
		openFrom(event, keyedSelect);
	}

	// The page, or a scroller around the dropdown, moving would leave the panel
	// where the dropdown no longer is. Anything else that scrolls (the panel's
	// own list, a log that follows its output) is no concern of the panel's.
	function onScroll(event) {
		const { target } = event;
		if (current && target instanceof Node && target.contains(current.select))
			closePanel(true);
	}

	document.addEventListener(
		"pointerdown",
		(event) => {
			lastPointerType = event.pointerType;
		},
		true,
	);
	document.addEventListener("mousedown", onMouseDown, true);
	window.addEventListener("keydown", onKeyDown, true);
	document.addEventListener("scroll", onScroll, true);
	window.addEventListener("resize", () => closePanel(true));
})();
