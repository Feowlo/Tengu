// SPDX-License-Identifier: GPL-3.0-or-later
// The rules that are decided from what a game reports about itself (play reports). For achievements.cpp alone.
#pragma once
#include "engine_files.h"

#include <set>

namespace Eden::Achievements {
namespace {
using namespace TrophyNx;

// {"type": "report", "event": "<the report's name>", "field": "<a path into it>", "cmp": "==", "value": 0,
//  "target": <how many such reports>}. Without "field" every report of that name counts. More of it:
//   "where": [{"field", "cmp", "value"}, ...]   all of these have to hold too
//   "distinct": "<field>"        the target counts its different values, not the reports
//   "add": ["<field>", ...]      the target is a sum of these over the reports
//   "cheats_help": false         a save made with cheats does not make it easier (otherwise it is taken to)
// A field that is a list holds with "==" when one of its entries does. A report without a field that is asked for does
// not count.
struct Condition {
    std::string field, cmp = "==", text;
    bool is_text = false;
    double value = 0;
};
struct ReportRule {
    std::string event, distinct;
    std::vector<Condition> where;
    std::vector<std::string> add;
    bool cheats_help = true;
};

bool ParseReportField(const cJSON* rule, Condition& out) {
    out.field = Text(rule, "field");
    if (Get(rule, "cmp")) out.cmp = Text(rule, "cmp");
    static constexpr const char* known[] = {"==", "!=", "<", "<=", ">", ">="};
    if (std::none_of(std::begin(known), std::end(known), [&](const char* c) { return out.cmp == c; })) return false;
    const cJSON* value = Get(rule, "value");
    if (cJSON_IsString(value)) {
        out.is_text = true;
        out.text = value->valuestring;
        if (out.cmp != "==" && out.cmp != "!=") return false;
    } else if (cJSON_IsNumber(value)) {
        out.value = value->valuedouble;
    } else if (cJSON_IsBool(value)) {
        out.value = cJSON_IsTrue(value) ? 1 : 0;
    } else {
        return false;
    }
    return !out.field.empty();
}

bool ParseReport(const cJSON* rule, ReportRule& out) {
    out.event = Text(rule, "event");
    out.distinct = Text(rule, "distinct");
    out.cheats_help = !cJSON_IsFalse(Get(rule, "cheats_help"));
    const cJSON* node = nullptr;
    if (Get(rule, "field") && !ParseReportField(rule, out.where.emplace_back())) return false;
    cJSON_ArrayForEach(node, Get(rule, "where")) if (!ParseReportField(node, out.where.emplace_back())) return false;
    cJSON_ArrayForEach(node, Get(rule, "add")) {
        if (!cJSON_IsString(node) || !*node->valuestring) return false;
        out.add.push_back(node->valuestring);
    }
    return !out.event.empty() && (out.distinct.empty() || out.add.empty());
}

bool Compare(const std::string& cmp, double a, double b) {
    return cmp == "==" ? a == b : cmp == "!=" ? a != b : cmp == "<" ? a < b : cmp == "<=" ? a <= b : cmp == ">" ? a > b : a >= b;
}

const cJSON* Field(const cJSON* report, const std::string& path) {
    const cJSON* at = report;
    for (std::size_t from = 0; at && from <= path.size();) {
        const std::size_t end = std::min(path.find('/', from), path.size());
        at = cJSON_IsObject(at) ? Get(at, path.substr(from, end - from).c_str()) : nullptr;
        from = end + 1;
    }
    return at;
}

bool Matches(const Condition& rule, const cJSON* at) {
    if (!at) return false;
    if (cJSON_IsArray(at)) {
        const cJSON* node = nullptr;
        cJSON_ArrayForEach(node, at) if (rule.cmp == "==" && !cJSON_IsArray(node) && Matches(rule, node)) return true;
        return false;
    }
    if (rule.is_text) return cJSON_IsString(at) && (rule.text == at->valuestring) == (rule.cmp == "==");
    if (cJSON_IsBool(at)) return Compare(rule.cmp, cJSON_IsTrue(at) ? 1 : 0, rule.value);
    return cJSON_IsNumber(at) && Compare(rule.cmp, at->valuedouble, rule.value);
}

// What a report adds to `value`; `seen`: the different values so far.
double Counts(const ReportRule& rule, const cJSON* report, std::set<std::string>& seen) {
    if (std::any_of(rule.where.begin(), rule.where.end(), [&](const Condition& c) { return !Matches(c, Field(report, c.field)); })) return 0;
    if (!rule.distinct.empty()) {
        const cJSON* const at = Field(report, rule.distinct);
        std::string text;
        if (cJSON_IsString(at)) text = at->valuestring;
        else if (cJSON_IsNumber(at)) text = Print(at);
        return !text.empty() && text.size() <= 256 && seen.size() < 512 && seen.insert(text).second ? 1 : 0;
    }
    if (rule.add.empty()) return 1;
    double sum = 0;
    for (const std::string& field : rule.add) {
        const cJSON* const at = Field(report, field);
        if (!cJSON_IsNumber(at) || !(at->valuedouble >= 0 && at->valuedouble < 1e12)) return 0;
        sum += at->valuedouble;
    }
    return sum;
}

} // namespace
} // namespace Eden::Achievements
