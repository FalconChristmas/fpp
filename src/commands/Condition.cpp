/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include "fpp-pch.h"

#include "fpp-json.h"

#include "Condition.h"
#include "../SunRise.h"
#include "../Variables.h"
#include "../common.h"
#include "../gpio.h"
#include "../log.h"
#include "../settings.h"
#include "../util/ExpressionProcessor.h"
#include "../util/GPIOUtils.h"

#include <cmath>
#include <cstring>
#include <ctime>
#include <map>
#include <strings.h>

class GroupNode : public ConditionNode {
public:
    bool isAnd = true;
    bool negate = false;
    std::vector<std::unique_ptr<ConditionNode>> children;

    bool evaluate() const override {
        bool result = isAnd; // AND starts true (short-circuits on first false)
        int evaluatedCount = 0;
        for (auto& c : children) {
            bool v = c->evaluate();
            evaluatedCount++;
            if (isAnd) {
                result = result && v;
                if (!result) {
                    break;
                }
            } else {
                result = result || v;
                if (result) {
                    break;
                }
            }
        }
        bool finalResult = negate ? !result : result;
        // evaluatedCount vs children.size() shows short-circuiting in
        // action - e.g. an AND group logging 2 of 5 tells you child #3 was
        // the one that failed and the rest were never even evaluated.
        LogDebug(VB_COMMAND, "If: Group(%s%s) evaluated %d/%zu children, raw=%s -> %s\n",
                 isAnd ? "AND" : "OR", negate ? " NOT" : "", evaluatedCount, children.size(),
                 result ? "true" : "false", finalResult ? "true" : "false");
        return finalResult;
    }
};

static std::string EvaluateConditionExpression(const std::string& expr, bool* compiled = nullptr) {
    ExpressionProcessor proc;
    std::map<std::string, ExpressionProcessor::ExpressionVariable> boundVars;
    // getAllVariableNames() (User + read-only fpp-/mqtt- vars), matching what
    // GET /api/variables?validateExpression binds (Variables.cpp) - otherwise
    // an expression referencing an fpp-/mqtt- variable validates as green in
    // the editor but silently evaluates as unbound at runtime.
    for (auto const& varName : Variables::INSTANCE.getAllVariableNames()) {
        auto inserted = boundVars.try_emplace(varName, varName);
        inserted.first->second.setValue(Variables::INSTANCE.getVariable(varName));
        proc.bindVariable(&inserted.first->second);
    }
    bool ok = proc.compile(expr);
    if (compiled) {
        *compiled = ok;
    }
    if (!ok) {
        // Debug, not Warn - a broken Expression source is re-evaluated on
        // every check of an If wired to a frame/GPIO trigger, so a Warn
        // here would spam the log continuously instead of once.
        LogDebug(VB_COMMAND, "If: Expression source \"%s\" failed to compile\n", TruncateForLog(expr).c_str());
    }
    return proc.evaluate("string");
}

// Once per formula, so a Check re-run on every frame doesn't fill the log.
static void WarnFormulaOnce(const std::string& text) {
    static std::mutex m;
    static std::set<std::string> warned;
    std::lock_guard<std::mutex> l(m);
    if (warned.size() > 100 || !warned.insert(text).second) {
        return;
    }
    if (warned.size() > 100) {
        LogWarn(VB_COMMAND, "If: more formulas do not compile; no more are logged\n");
        return;
    }
    LogWarn(VB_COMMAND, "If: formula \"%s\" does not compile; the Check reads it as not found\n",
            TruncateForLog(text).c_str());
}

// Does `text` contain a math/comparison operator character that ISN'T
// wholly explained by being part of a real variable name? Removes every
// real variable name found as a substring (longest-first, same rationale as
// ExpressionProcessor's own aliasExpr()) before checking what's left - so
// "mqtt-homeassistant/sensor/outside_temperature/state" alone (the whole variable
// name, hyphen/slashes and all) doesn't look like a formula, but
// "fpp_next_playlist_start+1" does (the "+1" left over after removing the
// real name is the actual signal).
// Plain text with '-' or '/' and no variable name in it ("on-air",
// "5-star-review") looks like a formula here too; ReadsAsWords() below
// takes it back as text when it doesn't compile.
static std::string WithoutVariableNames(const std::string& text) {
    std::vector<std::string> names = Variables::INSTANCE.getAllVariableNames();
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    std::string remaining = text;
    for (auto& n : names) {
        if (n.empty()) {
            continue;
        }
        size_t pos;
        while ((pos = remaining.find(n)) != std::string::npos) {
            remaining.erase(pos, n.size());
        }
    }
    return remaining;
}

// A date the way fpp_current_date has it, YYYY-MM-DD, at text[pos], and not
// part of a longer number.
static constexpr size_t DATE_LENGTH = 10;
static bool IsDateAt(const std::string& text, size_t pos) {
    auto digit = [&text](size_t i) { return i < text.size() && text[i] >= '0' && text[i] <= '9'; };
    if (pos + DATE_LENGTH > text.size() || (pos > 0 && digit(pos - 1)) || digit(pos + DATE_LENGTH)) {
        return false;
    }
    for (size_t i = 0; i < DATE_LENGTH; i++) {
        bool dash = (i == 4 || i == 7);
        if (dash ? (text[pos + i] != '-') : !digit(pos + i)) {
            return false;
        }
    }
    // 3600-60-10 is math.
    int month = atoi(text.substr(pos + 5, 2).c_str());
    int day = atoi(text.substr(pos + 8, 2).c_str());
    return month >= 1 && month <= 12 && day >= 1 && day <= 31;
}

static bool LooksLikeFormula(const std::string& text) {
    // The dashes of a date are not math: 2026-12-24 is not 1990.
    std::string remaining = text;
    for (size_t i = 0; i < remaining.size(); i++) {
        if (IsDateAt(remaining, i)) {
            remaining.erase(i, DATE_LENGTH);
        }
    }
    return WithoutVariableNames(remaining).find_first_of("+-*/()<>=!^") != std::string::npos;
}

// A formula-looking text that fails to compile is literal text when it reads
// as words: no variable name in it, no operator but '-' and '/', and each of
// those followed by a letter ("on-air", "Front/Back", "5-star-review"; not
// "count-1" or "count+").
static bool ReadsAsWords(const std::string& text) {
    if (WithoutVariableNames(text) != text || text.find_first_of("+*()<>=!^") != std::string::npos) {
        return false;
    }
    for (size_t i = 0; i < text.size(); i++) {
        if ((text[i] == '-' || text[i] == '/') && (i + 1 == text.size() || !isalpha((unsigned char)text[i + 1]))) {
            return false;
        }
    }
    return true;
}

// The merged "Variable"/"Expression" behavior: a naive "does this contain
// math-operator characters" heuristic doesn't work as the PRIMARY signal
// here, because real variable names on this system already contain '-' and
// '/' - both of which are also math operators (subtract, divide).
// "fpp_next_playlist_start" and "mqtt-homeassistant/sensor/outside_temperature/state"
// are both completely ordinary variable names. The reliable primary signal
// is exact match against the live variable list; LooksLikeFormula() above is
// only a secondary check, applied after a whole-string exact match has
// already been ruled out:
//
//   1. Trimmed text exactly matches a real, currently-known variable name ->
//      plain literal lookup (Variables::getVariable), exactly the old
//      "Variable" Source behavior. Keeps arbitrary content (blobs, JSON,
//      anything) reaching the comparator completely unmangled - never
//      routed through the expression engine when the whole field is just
//      naming one real variable.
//   2. Text already starts with '=', or already contains a "%%...%%"/
//      "==...=="  marker -> hand to EvaluateConditionExpression() unchanged
//      (old "Expression" Source behavior, advanced/manual syntax keeps
//      working exactly as before).
//   3. LooksLikeFormula(text) -> prepend '=' and hand to
//      EvaluateConditionExpression(). Routes through the pure-math branch,
//      whose ExpressionProcessor::compile() already aliases any embedded
//      real variable name (see aliasExpr() there) via plain substring
//      find/replace BEFORE tinyexpr ever tokenizes the string - so
//      "fpp_next_playlist_start+1" typed bare (no %%/=) correctly computes
//      "that variable's value, plus one" instead of comparing against the
//      literal text, with no new aliasing code needed here.
//   4. Otherwise -> hand to EvaluateConditionExpression() unchanged, which
//      is template mode: safe literal passthrough for ordinary non-formula
//      text like "ON" that doesn't match any real variable and doesn't look
//      like a formula. Without this step, forcing '=' on every non-matching
//      string would break any plain literal Value that isn't purely
//      numeric/formula-shaped (compile failure -> empty result, not a
//      crash, but silently wrong).
//
// An "=" formula, template or bare formula that doesn't compile sets compiled
// false: its value is no value, so callers treat it as not found. A bare one
// that ReadsAsWords() is the literal text after all ("on-air").
static std::string EvaluateNameOrExpression(const std::string& text, bool& compiled) {
    compiled = true;
    size_t start = text.find_first_not_of(" \t");
    if (start != std::string::npos) {
        size_t end = text.find_last_not_of(" \t");
        std::string trimmed = text.substr(start, end - start + 1);
        for (auto const& varName : Variables::INSTANCE.getAllVariableNames()) {
            if (varName == trimmed) {
                return Variables::INSTANCE.getVariable(trimmed, "");
            }
        }
    }
    if ((!text.empty() && text[0] == '=') || text.find("%%") != std::string::npos ||
        text.find("==") != std::string::npos) {
        return EvaluateConditionExpression(text, &compiled);
    }
    if (LooksLikeFormula(text)) {
        std::string v = EvaluateConditionExpression("=" + text, &compiled);
        if (!compiled && ReadsAsWords(text)) {
            compiled = true;
            return text;
        }
        return v;
    }
    return EvaluateConditionExpression(text);
}

static std::string TrimSpaces(const std::string& s); // below

// The two limits in a Check's Value, if it is a "between" that has two. They
// are evaluated one by one: as one text, "-10,5" is a formula, and the
// calculator only gives its last number, 5. A single variable that holds both
// limits is still looked up as a whole.
static bool SplitLimits(const std::string& comparatorStr, const std::string& text, std::string& low, std::string& high) {
    if (comparatorStr != "between") {
        return false;
    }
    int depth = 0;       // the comma in "min(2,3),5" that is not in brackets
    bool inName = false; // nor in a wrapped name, %%mqtt-yard,temp%%
    for (size_t i = 0; i < text.size(); i++) {
        if (text.compare(i, 2, "%%") == 0) {
            inName = !inName;
            i++;
        } else if (text[i] == '(') {
            depth++;
        } else if (text[i] == ')') {
            depth--;
        } else if (text[i] == ',' && depth <= 0 && !inName) {
            low = TrimSpaces(text.substr(0, i));
            high = TrimSpaces(text.substr(i + 1));
            return WithoutVariableNames(text).find(',') != std::string::npos;
        }
    }
    return false;
}

// A Check's Value: a "between" has two, see SplitLimits().
static std::string EvaluateValue(const std::string& comparatorStr, const std::string& text, bool& compiled) {
    std::string low, high;
    if (!SplitLimits(comparatorStr, text, low, high)) {
        return EvaluateNameOrExpression(text, compiled);
    }
    low = EvaluateNameOrExpression(low, compiled);
    if (!compiled) {
        return "";
    }
    return low + "," + EvaluateNameOrExpression(high, compiled);
}

// Same branch order as EvaluateNameOrExpression() above (kept as a separate
// function rather than refactored into one, so a classify-only caller like
// GET /api/variables?validateExpression doesn't need a live Variables value
// snapshot round-tripped through it) - compileOk only means something for
// Formula (a real ExpressionProcessor::compile() happened); it's always true
// for Variable/Literal since neither one runs the compiler at all.
ConditionNode::ExpressionKind ConditionNode::ClassifyNameOrExpression(const std::string& text, bool& compileOk) {
    compileOk = true;
    size_t start = text.find_first_not_of(" \t");
    if (start != std::string::npos) {
        size_t end = text.find_last_not_of(" \t");
        std::string trimmed = text.substr(start, end - start + 1);
        for (auto const& varName : Variables::INSTANCE.getAllVariableNames()) {
            if (varName == trimmed) {
                return ExpressionKind::Variable;
            }
        }
    }
    bool explicitExpr = (!text.empty() && text[0] == '=') || text.find("%%") != std::string::npos || text.find("==") != std::string::npos;
    if (explicitExpr || LooksLikeFormula(text)) {
        ExpressionProcessor proc;
        std::map<std::string, ExpressionProcessor::ExpressionVariable> boundVars;
        for (auto const& varName : Variables::INSTANCE.getAllVariableNames()) {
            auto inserted = boundVars.try_emplace(varName, varName);
            inserted.first->second.setValue(Variables::INSTANCE.getVariable(varName));
            proc.bindVariable(&inserted.first->second);
        }
        compileOk = proc.compile(explicitExpr ? text : ("=" + text));
        if (!compileOk && !explicitExpr && ReadsAsWords(text)) {
            compileOk = true;
            return ExpressionKind::Literal; // as EvaluateNameOrExpression() reads it
        }
        return ExpressionKind::Formula;
    }
    return ExpressionKind::Literal;
}

static std::string CurrentTimeHHMM() {
    std::time_t t = std::time(nullptr);
    struct tm local;
    localtime_r(&t, &local);
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", local.tm_hour, local.tm_min);
    return buf;
}

// Same Latitude/Longitude settings + fallback coordinates + SunRise usage as
// ScheduleEntry::GetTimeFromSun (ScheduleEntry.cpp:705-741).
static std::string SunTimeHHMM(const std::string& which) {
    std::string latStr = getSetting("Latitude");
    std::string lonStr = getSetting("Longitude");
    double lat = 38.938524, lon = -104.600945;
    if (!latStr.empty() && !lonStr.empty()) {
        try {
            lat = std::stod(latStr);
            lon = std::stod(lonStr);
        } catch (...) {
        }
    }
    SunRise sr;
    time_t now = std::time(nullptr);
    sr.calculate(lat, lon, now);
    time_t t = (which == "Sunrise") ? sr.riseTime : sr.setTime;
    struct tm local;
    localtime_r(&t, &local);
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", local.tm_hour, local.tm_min);
    return buf;
}

// Shared by LeafNode::readSource() (evaluate() path) and
// ConditionNode::PreviewSourceValue() (the If editor's "Show Current Value"
// preview button) - a single source of truth for what each Check source
// actually reads.
static std::string ReadConditionSourceValue(const std::string& source, const std::string& name, bool& found) {
    if (source == "Expression") {
        // The old, separate "Variable" Source was fully removed (per
        // explicit direction, not kept as a backward-compatible alias) - its
        // behavior lives here now, handled by EvaluateNameOrExpression()'s
        // own exact-match check: a plain literal lookup for anything that's
        // an exact match to a real variable name (old "Variable" behavior,
        // including what a dedicated "MQTT" source used to do -
        // Variables::getVariable() already reads a cached mqtt-<topic>
        // message transparently), falling through to expression evaluation
        // otherwise (old "Expression" behavior, now also reachable without
        // typing '=' or "%%...%%" by hand - see EvaluateNameOrExpression's
        // own comment). Any existing saved condition still using
        // "source":"Variable" now reads as not-found until re-edited.
        bool compiled;
        std::string v = EvaluateNameOrExpression(name, compiled);
        found = compiled;
        return v;
    } else if (source == "Time") {
        return CurrentTimeHHMM();
    } else if (source == "GPIO Pin") {
        // fppCommandLastValue only tracks pins explicitly set via the "GPIO"
        // command/API (an output) - it knows nothing about a configured
        // GPIO Input's actual live state. Check that too so this source
        // works for testing a real input, not just a previously-commanded
        // output.
        bool commanded = false;
        if (GPIOManager::GetCommandLastValue(name, commanded)) {
            return commanded ? "1" : "0";
        }
        int inputValue = 0;
        if (GPIOManager::INSTANCE.GetInputPinValue(name, inputValue)) {
            return inputValue ? "1" : "0";
        }
        found = false;
        return "";
    } else if (source == "Sun") {
        return SunTimeHHMM(name); // name: "Sunrise" or "Sunset"
    } else if (source == "Day") {
        return Variables::INSTANCE.getVariable("fpp_day_of_week");
    } else if (source == "Month") {
        return Variables::INSTANCE.getVariable("fpp_current_month");
    } else if (source == "Player Status") {
        return Variables::INSTANCE.getVariable("fpp_status_name");
    } else if (source == "Is Playing") {
        return Variables::INSTANCE.getVariable("fpp_is_playing");
    } else if (source == "Current Playlist") {
        return Variables::INSTANCE.getVariable("fpp_current_playlist");
    } else if (source == "Current Song") {
        return Variables::INSTANCE.getVariable("fpp_current_song");
    }
    found = false;
    return "";
}

std::string ConditionNode::PreviewSourceValue(const std::string& source, const std::string& name, bool& found) {
    found = true;
    return ReadConditionSourceValue(source, name, found);
}

// std::stod() alone isn't a valid "is this string a number" check - it
// happily parses a leading numeric prefix and silently ignores the rest
// (e.g. std::stod("18:15") == 18.0, no exception), which previously made
// LeafNode::compare()'s numeric comparators do the wrong thing for anything
// that merely starts with digits, most notably HH:MM values (Time/Sun) being
// compared by hour only. Require the ENTIRE string to have been consumed.
static bool ParseFullyNumeric(const std::string& s, double& out) {
    if (s.empty()) {
        return false;
    }
    size_t pos = 0;
    try {
        out = std::stod(s, &pos);
    } catch (...) {
        return false;
    }
    return pos == s.size();
}

static std::string TrimSpaces(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        return "";
    }
    return s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
}

// Time of day, day of week and month are cyclic: their order wraps (23:59 ->
// 00:00, Saturday -> Sunday, December -> January).  Compared as text they
// sort in the wrong order ("Sunday" > "Saturday", "9:00" > "18:00"), std::stod
// can't read them, so between used to be false for every one of them.  Map
// each to its position in its cycle so the comparators can use real order.
enum class CyclicKind { None,
                        TimeOfDay,
                        Weekday,
                        Month };

static int NamePosition(const std::string& s, const char* const* names, int count) {
    // Full English name (what the Day/Month sources return) or its first
    // three letters, any case.
    if (s.size() < 3) {
        return -1;
    }
    for (int i = 0; i < count; i++) {
        size_t len = strlen(names[i]);
        if ((s.size() == len || s.size() == 3) && strncasecmp(s.c_str(), names[i], s.size()) == 0) {
            return i;
        }
    }
    return -1;
}

static CyclicKind ParseCyclic(const std::string& raw, int& pos) {
    static const char* const kDays[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char* const kMonths[12] = { "January", "February", "March", "April", "May", "June",
                                             "July", "August", "September", "October", "November", "December" };
    std::string s = TrimSpaces(raw);

    // H:MM, HH:MM, H:MM:SS or HH:MM:SS, 24 hour
    std::vector<std::string> parts = split(s, ':');
    if (parts.size() == 2 || parts.size() == 3) {
        int fields[3] = { 0, 0, 0 };
        static const int kMax[3] = { 24, 60, 60 };
        for (size_t i = 0; i < parts.size(); i++) {
            const std::string& p = parts[i];
            if (p.empty() || p.size() > 2 || (i > 0 && p.size() != 2) ||
                p.find_first_not_of("0123456789") != std::string::npos) {
                return CyclicKind::None;
            }
            fields[i] = std::stoi(p);
            if (fields[i] >= kMax[i]) {
                return CyclicKind::None;
            }
        }
        pos = fields[0] * 3600 + fields[1] * 60 + fields[2];
        return CyclicKind::TimeOfDay;
    }
    if ((pos = NamePosition(s, kDays, 7)) >= 0) {
        return CyclicKind::Weekday;
    }
    if ((pos = NamePosition(s, kMonths, 12)) >= 0) {
        return CyclicKind::Month;
    }
    return CyclicKind::None;
}

// Hoisted out of LeafNode (was a private member function there) so both
// LeafNode::evaluate() and ConditionNode::PreviewLeafResult() (the Check
// editor's consolidated eye-preview modal) share exactly one implementation
// instead of a second copy risking drift.
static bool CompareValues(const std::string& comparatorStr, const std::string& lhs, const std::string& rhs) {
    // Both sides a time of day, both a day of week or both a month: compare
    // positions in the cycle.  between is inclusive at both ends like the
    // numeric one below, but a range whose first value is later than its
    // second wraps round the end of the cycle instead of being swapped:
    // "22:00,02:00" is overnight, "Friday,Sunday" the weekend and
    // "November,February" winter.  Swapping those would give exactly the
    // opposite range.
    int lpos = 0;
    CyclicKind lkind = ParseCyclic(lhs, lpos);
    if (lkind != CyclicKind::None) {
        if (comparatorStr == "between") {
            auto commaPos = rhs.find(',');
            int lo = 0, hi = 0;
            if (commaPos != std::string::npos &&
                ParseCyclic(rhs.substr(0, commaPos), lo) == lkind &&
                ParseCyclic(rhs.substr(commaPos + 1), hi) == lkind) {
                if (lo <= hi) {
                    return lpos >= lo && lpos <= hi;
                }
                return lpos >= lo || lpos <= hi;
            }
        } else {
            int rpos = 0;
            if (ParseCyclic(rhs, rpos) == lkind) {
                if (comparatorStr == "equal to") {
                    return lpos == rpos;
                }
                if (comparatorStr == "not equal to") {
                    return lpos != rpos;
                }
                if (comparatorStr == "greater than") {
                    return lpos > rpos;
                }
                if (comparatorStr == "greater or equal") {
                    return lpos >= rpos;
                }
                if (comparatorStr == "less than") {
                    return lpos < rpos;
                }
                if (comparatorStr == "less or equal") {
                    return lpos <= rpos;
                }
            }
        }
    }

    if (comparatorStr == "equal to") {
        return lhs == rhs;
    }
    if (comparatorStr == "not equal to") {
        return lhs != rhs;
    }
    if (comparatorStr == "contains") {
        return lhs.find(rhs) != std::string::npos;
    }
    if (comparatorStr == "between") {
        auto commaPos = rhs.find(',');
        if (commaPos == std::string::npos) {
            return false;
        }
        // Dates written YYYY-MM-DD sort as text.
        std::string day = TrimSpaces(lhs);
        std::string first = TrimSpaces(rhs.substr(0, commaPos));
        std::string last = TrimSpaces(rhs.substr(commaPos + 1));
        auto isDate = [](const std::string& s) { return s.size() == DATE_LENGTH && IsDateAt(s, 0); };
        if (isDate(day) && isDate(first) && isDate(last)) {
            if (last < first) {
                std::swap(first, last);
            }
            return day >= first && day <= last;
        }
        double mn, mx, v;
        if (!ParseFullyNumeric(rhs.substr(0, commaPos), mn) ||
            !ParseFullyNumeric(rhs.substr(commaPos + 1), mx) ||
            !ParseFullyNumeric(lhs, v)) {
            return false;
        }
        // Plain numbers have no wrap-around, so a reversed range is taken
        // as the same range written backwards.
        if (mx < mn) {
            std::swap(mn, mx);
        }
        return v >= mn && v <= mx;
    }
    // Numeric comparators. ParseFullyNumeric (not a bare std::stod) keeps
    // anything that merely starts with digits out of here: std::stod alone
    // does NOT throw on "18:15", it parses just the "18" and stops at the
    // colon, which compared times by hour only.  Times of day normally never
    // get this far (the cyclic branch at the top takes them); one only does
    // when the other side isn't a time, and then plain text comparison is
    // the fallback.
    double a, b;
    if (ParseFullyNumeric(lhs, a) && ParseFullyNumeric(rhs, b)) {
        if (comparatorStr == "greater than") {
            return a > b;
        }
        if (comparatorStr == "greater or equal") {
            return a >= b;
        }
        if (comparatorStr == "less than") {
            return a < b;
        }
        if (comparatorStr == "less or equal") {
            return a <= b;
        }
    } else {
        if (comparatorStr == "greater than") {
            return lhs > rhs;
        }
        if (comparatorStr == "greater or equal") {
            return lhs >= rhs;
        }
        if (comparatorStr == "less than") {
            return lhs < rhs;
        }
        if (comparatorStr == "less or equal") {
            return lhs <= rhs;
        }
    }
    return false;
}

// Text that "between" can't use as a limit, such as a mistyped variable name.
static bool IsNoLimit(const std::string& text) {
    double number;
    int pos;
    return !ParseFullyNumeric(text, number) && ParseCyclic(text, pos) == CyclicKind::None &&
           !(text.size() == DATE_LENGTH && IsDateAt(text, 0));
}

// As EvaluateValue() reads it.
ConditionNode::ExpressionKind ConditionNode::ClassifyValue(const std::string& comparatorStr, const std::string& text, bool& compileOk) {
    std::string low, high;
    if (!SplitLimits(comparatorStr, text, low, high)) {
        return ClassifyNameOrExpression(text, compileOk);
    }
    bool highOk = true;
    ExpressionKind lowKind = ClassifyNameOrExpression(low, compileOk);
    ExpressionKind highKind = ClassifyNameOrExpression(high, highOk);
    compileOk = compileOk && highOk;
    // One word for both.  Text that is no limit makes the Check false, so it
    // goes first; then a limit that is calculated, then one that is looked up.
    if (compileOk && ((lowKind == ExpressionKind::Literal && IsNoLimit(low)) ||
                      (highKind == ExpressionKind::Literal && IsNoLimit(high)))) {
        return ExpressionKind::Literal;
    }
    for (ExpressionKind kind : { ExpressionKind::Formula, ExpressionKind::Variable }) {
        if (lowKind == kind || highKind == kind) {
            return kind;
        }
    }
    return ExpressionKind::Literal;
}

class LeafNode : public ConditionNode {
public:
    std::string source;
    std::string name;
    std::string comparatorStr;
    std::string value;
    bool negate = false;

    bool evaluate() const override {
        bool found = true;
        std::string lhs = ReadConditionSourceValue(source, name, found);
        if (!found) {
            if (source == "Expression") {
                WarnFormulaOnce(name);
            }
            bool result = negate; // "not found" reads as false, unless negated
            LogDebug(VB_COMMAND, "If: Leaf[%s:%s] not found -> %s\n", source.c_str(), name.c_str(),
                     result ? "true" : "false");
            return result;
        }
        // Same auto-detecting path as the merged Variable/Expression Source
        // (EvaluateNameOrExpression, above): an exact match to a real
        // variable name is a plain lookup, a bare formula like
        // "fpp_next_playlist_start+1" is computed automatically, and
        // anything else (e.g. a fixed literal like "1" or "ON") passes
        // through unchanged - so Value can reference variables/math (e.g.
        // comparing one computed value against another) without needing any
        // manual "=" or "%%...%%" syntax.
        bool rhsCompiled;
        std::string rhs = EvaluateValue(comparatorStr, value, rhsCompiled);
        if (!rhsCompiled) {
            WarnFormulaOnce(value);
            bool result = negate; // not found, as above
            LogDebug(VB_COMMAND, "If: Leaf[%s:%s] value \"%s\" failed to compile -> %s\n", source.c_str(),
                     name.c_str(), TruncateForLog(value).c_str(), result ? "true" : "false");
            return result;
        }
        bool cmp = CompareValues(comparatorStr, lhs, rhs);
        bool result = negate ? !cmp : cmp;
        // lhs/rhs are unbounded (e.g. a Variable can hold an entire fetched
        // web page) - truncate before logging, see TruncateForLog() (log.h).
        LogDebug(VB_COMMAND, "If: Leaf[%s:%s] = \"%s\" %s%s \"%s\" -> %s\n", source.c_str(), name.c_str(),
                 TruncateForLog(lhs).c_str(), negate ? "NOT " : "", comparatorStr.c_str(),
                 TruncateForLog(rhs).c_str(), result ? "true" : "false");
        return result;
    }
};

// Full ad-hoc-leaf evaluation for the Check editor's consolidated eye-preview
// modal (see Part 3 of the source-merge plan): given the same
// Source/Name/Comparator/Value/Not a saved leaf would have, returns the LHS
// and RHS values it currently resolves to and the comparator's result -
// reuses ReadConditionSourceValue/EvaluateNameOrExpression/CompareValues, the
// exact same functions LeafNode::evaluate() itself calls, so this can never
// drift from what an actual saved condition would do.
void ConditionNode::PreviewLeafResult(const std::string& source, const std::string& name,
                                       const std::string& comparatorStr, const std::string& value, bool negate,
                                       bool& lhsFound, std::string& lhsValue, std::string& rhsValue, bool& result) {
    lhsFound = true;
    lhsValue = ReadConditionSourceValue(source, name, lhsFound);
    bool rhsCompiled;
    rhsValue = EvaluateValue(comparatorStr, value, rhsCompiled);
    if (!lhsFound || !rhsCompiled) {
        result = negate;
        return;
    }
    bool cmp = CompareValues(comparatorStr, lhsValue, rhsValue);
    result = negate ? !cmp : cmp;
}

std::unique_ptr<ConditionNode> ConditionNode::FromJSON(const Json::Value& j) {
    if (!j.isObject()) {
        return nullptr;
    }
    if (j.isMember("op")) {
        auto group = std::make_unique<GroupNode>();
        group->isAnd = j["op"].asString() != "OR";
        group->negate = j.get("not", false).asBool();
        if (j.isMember("conditions") && j["conditions"].isArray()) {
            for (auto& c : j["conditions"]) {
                auto child = FromJSON(c);
                if (child) {
                    group->children.push_back(std::move(child));
                } else {
                    // Silently dropping a malformed child would otherwise look
                    // identical to the user's tree just having fewer
                    // conditions than they configured - log it so a bad edit
                    // (e.g. a hand-edited preset) is diagnosable.
                    LogWarn(VB_COMMAND, "If: dropping malformed condition entry under %s group: %s\n",
                            group->isAnd ? "AND" : "OR", TruncateForLog(SaveJsonToString(c)).c_str());
                }
            }
        }
        return group;
    }
    if (j.isMember("source")) {
        auto leaf = std::make_unique<LeafNode>();
        leaf->source = j["source"].asString();
        leaf->name = j.get("name", "").asString();
        leaf->comparatorStr = j.get("comparator", "").asString();
        leaf->value = j.get("value", "").asString();
        leaf->negate = j.get("not", false).asBool();
        return leaf;
    }
    LogWarn(VB_COMMAND, "If: could not parse condition JSON (no \"op\" or \"source\" key): %s\n",
            TruncateForLog(SaveJsonToString(j)).c_str());
    return nullptr;
}
