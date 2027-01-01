# Invalid Schedule Entry
A schedule entry is malformed or incomplete, so it cannot run as expected. The message names the problem:

- **Missing or invalid startTime / endTime** — the entry has no usable start or end time.
- **Invalid Schedule Entry (… elements)** — the saved entry is missing fields (often a leftover from an older format).
- **Schedule entry N is invalid and was skipped** — a field in the saved entry has the wrong type (for example a number saved as text), so FPP skipped that entry instead of loading it.
- **Unknown holiday** — the entry starts or ends on a holiday that is not in the list any more: it was deleted in **Edit Holidays**, or the **Holiday List** chosen in Settings → Localization does not have it. FPP leaves the entry out of the schedule. Choose another date for it, add the holiday again, or change the Holiday List back.
- **Unknown holiday calculation / lunar calendar type** — a holiday in the list has a calendar type FPP does not recognize, so its date cannot be calculated. An entry on it is left out too: **holiday … has no date**.

1. Open the [Scheduler](../../scheduler.php) and review the listed schedule entry.
2. Re-set the start and end times (and the date/holiday options if used), then save the schedule.
3. If an entry looks corrupt, delete it and re-create it.
4. Check `fppd.log` for the specific entry that triggered the error.
