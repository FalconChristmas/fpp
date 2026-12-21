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

	// The open panel, or null: its dropdown, its elements, the position in the
	// dropdown of the highlighted option (-1 for none) and that option's row.
	let current = null;

	// The kind of pointer that pressed last. Touch keeps the browser's own list.
	let lastPointerType = "mouse";

	function qualifies(select) {
		return (
			select.dataset.fppFilter !== "off" && select.options.length >= MIN_OPTIONS
		);
	}

	// One row per option, in order: { index, label, disabled, group }.
	function rowsOf(select) {
		return Array.from(select.options, (option, index) => ({
			index,
			label: option.label,
			disabled: option.disabled,
			group:
				option.parentElement.tagName === "OPTGROUP" ?
					option.parentElement.label
				:	null,
		}));
	}

	function wordsOf(text) {
		return text.toLowerCase().split(/\s+/).filter(Boolean);
	}

	// Every word has to appear in the label, as plain text.
	function matches(label, words) {
		const text = label.toLowerCase();
		return words.every((word) => text.includes(word));
	}

	function render() {
		const rows = rowsOf(current.select);
		const words = wordsOf(current.input.value);
		const shown = rows.filter((row) => matches(row.label, words));
		const fragment = document.createDocumentFragment();
		current.active = null;
		for (const row of shown) {
			const item = document.createElement("button");
			item.type = "button";
			item.className = "dropdown-item fpp-select-filter-option";
			item.dataset.index = row.index;
			// A blank label still gets a full-height row.
			item.textContent = row.label === "" ? "\u00a0" : row.label;
			if (row.index === current.highlight) {
				item.classList.add("active");
				current.active = item;
			}
			fragment.append(item);
		}
		current.list.replaceChildren(fragment);
		current.count.textContent = shown.length + " of " + rows.length;
		return shown;
	}

	// Make the option at this index (a position in the select, -1 for none) the
	// highlighted row, and bring it into view.
	function setHighlight(index) {
		current.highlight = index;
		current.active?.classList.remove("active");
		current.active = current.list.querySelector(`[data-index="${index}"]`);
		current.active?.classList.add("active");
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

	// to: the position of an option in the select, or "next", "prev", "pageDown",
	// "pageUp", "first" or "last" among the rows shown.
	function moveHighlight(to) {
		const items = Array.from(current.list.children);
		if (!items.length) return;
		const at = items.indexOf(current.active);
		const page = Math.max(
			1,
			Math.floor(current.list.clientHeight / items[0].offsetHeight) - 1,
		);
		let target = -1;
		if (typeof to === "number")
			target = items.findIndex((item) => Number(item.dataset.index) === to);
		else if (to === "first") target = 0;
		else if (to === "last") target = items.length - 1;
		else if (to === "next") target = Math.min(at + 1, items.length - 1);
		else if (to === "prev")
			target = at < 0 ? items.length - 1 : Math.max(at - 1, 0);
		else if (to === "pageDown")
			target = Math.min(Math.max(at, 0) + page, items.length - 1);
		else if (to === "pageUp") target = Math.max(Math.max(at, 0) - page, 0);
		if (target >= 0) setHighlight(Number(items[target].dataset.index));
	}

	// Typing narrows the list and puts the highlight on the first match; with
	// the box empty again it goes back to the current choice.
	function onInput() {
		const shown = render();
		const typed = wordsOf(current.input.value).length > 0;
		setHighlight(
			typed ?
				shown.length ?
					shown[0].index
				:	-1
			:	current.select.selectedIndex,
		);
	}

	// Below the dropdown, above it when there is no room below.
	function place() {
		const { select, root } = current;
		const box = select.getBoundingClientRect();
		root.style.minWidth = Math.max(box.width, MIN_PANEL_WIDTH) + "px";
		root.style.left = box.left + "px";
		const height = root.offsetHeight;
		const below = window.innerHeight - box.bottom;
		root.style.top =
			(below >= height || below >= box.top ? box.bottom : box.top - height) +
			"px";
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
		const root = document.createElement("div");
		root.className = "dropdown-menu show p-2 shadow fpp-select-filter";
		const input = document.createElement("input");
		input.type = "text";
		input.className = "form-control form-control-sm fpp-select-filter-input";
		input.autocomplete = "off";
		input.spellcheck = false;
		const count = document.createElement("div");
		count.className = "small text-body-secondary my-1 fpp-select-filter-count";
		const list = document.createElement("div");
		list.className = "fpp-select-filter-list";
		root.append(input, count, list);

		// Recorded before anything can throw, so closePanel can always remove it.
		current = {
			select,
			root,
			input,
			count,
			list,
			highlight: select.selectedIndex,
			active: null,
		};
		input.addEventListener("input", onInput);
		input.addEventListener("keydown", onKeyDown);
		list.addEventListener("click", onListClick);
		document.body.append(root);
		render();
		place();
		scrollToHighlight();
		input.focus({ preventScroll: true });
	}

	function closePanel(returnFocus) {
		if (!current) return;
		const { select, root } = current;
		current = null;
		root.remove();
		if (returnFocus) select.focus({ preventScroll: true });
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
		if (!item) return;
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

	// In the filter box. Keys that move the highlight or choose are kept from
	// moving the caret or submitting a form; Tab is left to move focus on.
	function onKeyDown(event) {
		switch (event.key) {
			case "Escape":
				event.preventDefault();
				closePanel(true);
				break;
			case "ArrowDown":
				event.preventDefault();
				moveHighlight("next");
				break;
			case "ArrowUp":
				event.preventDefault();
				moveHighlight("prev");
				break;
			case "PageDown":
				event.preventDefault();
				moveHighlight("pageDown");
				break;
			case "PageUp":
				event.preventDefault();
				moveHighlight("pageUp");
				break;
			case "Home":
				event.preventDefault();
				moveHighlight("first");
				break;
			case "End":
				event.preventDefault();
				moveHighlight("last");
				break;
			case "Enter":
				event.preventDefault();
				chooseHighlighted();
				break;
			case "Tab":
				closePanel(true);
				break;
		}
	}

	// The click that ends a press which only closed the panel must not also
	// press whatever was underneath. If the press is dragged away there is no
	// click, so stop waiting once it is released.
	function swallowNextClick() {
		const swallow = (event) => {
			event.stopPropagation();
			event.preventDefault();
		};
		document.addEventListener("click", swallow, true);
		document.addEventListener(
			"mouseup",
			() =>
				setTimeout(
					() => document.removeEventListener("click", swallow, true),
					0,
				),
			{ capture: true, once: true },
		);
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

	// Open the panel for the dropdown the event is on, if the event is one that
	// opens it for a dropdown that qualifies. Only the default action is
	// cancelled (the browser's own list): the page's own handlers on the
	// dropdown still see the press. Anything wrong leaves no half-built panel
	// and the browser's own list.
	function openFrom(event, select) {
		try {
			if (!select) return;
			openPanel(select);
			event.preventDefault();
		} catch (error) {
			closePanel(false);
			console.error("fpp-select-filter:", error);
		}
	}

	function onMouseDown(event) {
		if (current) {
			if (current.root.contains(event.target)) return;
			const onOwner = event.target === current.select;
			closePanel(false);
			if (onOwner) {
				// A second press on the dropdown closes its panel; the
				// browser's own list must not open instead.
				event.preventDefault();
				return;
			}
			if (!(event.target instanceof HTMLSelectElement)) {
				swallowNextClick();
				return;
			}
		}
		openFrom(event, pressedSelect(event));
	}

	function onDocumentKeyDown(event) {
		if (current || !opensList(event)) return;
		const select =
			event.target instanceof HTMLSelectElement ? event.target : null;
		openFrom(
			event,
			select && !select.disabled && qualifies(select) ? select : null,
		);
	}

	// The panel's own scrolling is its business; anything else moving
	// would leave it where the dropdown no longer is.
	function onScroll(event) {
		if (current && !current.root.contains(event.target)) closePanel(false);
	}

	document.addEventListener(
		"pointerdown",
		(event) => {
			lastPointerType = event.pointerType;
		},
		true,
	);
	document.addEventListener("mousedown", onMouseDown, true);
	document.addEventListener("keydown", onDocumentKeyDown, true);
	document.addEventListener("scroll", onScroll, true);
	window.addEventListener("resize", () => closePanel(false));
})();
