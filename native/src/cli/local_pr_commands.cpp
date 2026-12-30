// Domain: local-pr-lifecycle
#include "cli/local_pr_commands.hpp"

#include "cli/api_client.hpp"
#include "cli/git.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/url.hpp"
#include "logic/local_contracts.hpp"

#include <cmath>
#include <set>

namespace revisor::cli {
namespace {

const std::set<std::string> kLocalCommands = {
    "pr:submit",       "pr:list",       "pr:show",          "pr:retry",       "pr:fast-lane", "pr:close",
    "pr:merge",        "pr:bypassed",   "pr:unsynced",      "pr:bypass-reviewed", "repo:register", "repo:list",
    "repo:divergence", "repo:set-workflow", "queue:status", "sweep",          "publish-pending",
};

std::string text_of(const Json* value) { return js::to_string(value); }
/** An Array#join item: null and undefined write nothing. */
std::string join_item(const Json* value) { return js::nullish(value) ? "" : js::to_string(value); }

const Json* member(const Json* object, std::string_view key) { return js::get_strict(object, key, ""); }

/** `const { key: x } = value`. */
const Json* destructure(const Json& value, std::string_view key) {
    if (value.is_null()) {
        js::throw_type_error("Cannot destructure property '" + std::string(key) + "' of '(intermediate value)' as it is null.");
    }
    return js::get(&value, key);
}

std::string summarize(const Json* pull_request) {
    return "#" + text_of(member(pull_request, "number")) + "  " + join_item(js::get(pull_request, "repository")) + "  "
           + text_of(js::get(pull_request, "status")) + "/" + text_of(js::get(pull_request, "checkStatus")) + "  "
           + join_item(js::get(pull_request, "title"));
}

std::string pad(std::string text, std::size_t width, bool end) {
    const std::size_t length = js::utf16_length(text);
    if (length >= width) return text;
    const std::string fill(width - length, ' ');
    return end ? text + fill : fill + text;
}

/** A JS value that may be undefined, held by value. */
struct Held {
    bool defined = false;
    Json value;
    [[nodiscard]] const Json* get() const { return defined ? &value : nullptr; }
};

Held held(const Json* value) { return value == nullptr ? Held{} : Held{true, *value}; }

bool non_empty(const std::optional<std::string>& value) { return value && !value->empty(); }

/** `value.<method>(...)` on what must be an array. */
const Json& require_array(const Json* value, std::string_view expression, std::string_view method) {
    if (value != nullptr && value->is_array()) return *value;
    if (js::nullish(value)) {
        js::throw_type_error("Cannot read properties of " + std::string(value == nullptr ? "undefined" : "null")
                             + " (reading '" + std::string(method) + "')");
    }
    js::throw_type_error(std::string(expression) + "." + std::string(method) + " is not a function");
}

class Command {
public:
    Command(const Args& args, const Env& env, const Io& io) : args_(args), env_(env), io_(io), api_(env), json_(has(args, "--json")) {}

    int run(const std::string& scope, const std::optional<std::string>& action, const std::optional<std::string>& named_action);

private:
    void write_json(const Json* value) const {
        io_.out << (value == nullptr ? std::string("undefined") : lapilli::json::stringify(*value, 2)) << "\n";
    }
    void write_text(const std::string& text) const { io_.out << text << "\n"; }

    std::optional<Json> read_json_body() const {
        if (auto path = option(args_, "--json-file"); non_empty(path)) return parse_js_json(read_text_file(*path));
        if (has(args_, "--json-stdin")) return parse_js_json(io_.read_stdin());
        return std::nullopt;
    }

    Held find_by_number(const std::optional<std::string>& value) {
        const Json raw = value ? Json(*value) : Json();
        const double number = js::to_number(value ? &raw : nullptr);
        if (!std::isfinite(number) || std::floor(number) != number) {
            throw CliError("'" + (value ? *value : std::string("undefined")) + "' is not a local PR number.");
        }
        const std::string text = js::number_to_string(number);
        try {
            const Json body = api_.get("/v1/local-prs/number/" + text);
            return held(js::get_strict(&body, "pullRequest", ""));
        } catch (const ApiError& error) {
            if (error.status() == 404) throw CliError("Local PR #" + text + " was not found.");
            throw;
        }
    }

    /** `(await api.get(path)).<key> ?? []`. */
    Held list_of(const std::string& path, std::string_view key, const ApiCallOptions& options = {}) {
        const Json body = api_.get(path, options);
        const Json* list = js::get_strict(&body, key, "");
        if (js::nullish(list)) return Held{true, Json::array()};
        return held(list);
    }
    Held list_pull_requests() {
        return list_of("/v1/local-prs", "pullRequests", ApiCallOptions{kDefaultApiTimeout, {{"view", "full"}}, false});
    }
    Held list_repositories() { return list_of("/v1/repositories", "repositories"); }

    static std::string pr_path(const Json* pull_request, const std::string& action) {
        return "/v1/local-prs/" + lapilli::url::encode_uri_component(text_of(member(pull_request, "id"))) + "/" + action;
    }

    const Args& args_;
    const Env& env_;
    const Io& io_;
    ApiClient api_;
    bool json_;
};

int Command::run(const std::string& scope, const std::optional<std::string>& action, const std::optional<std::string>& named_action) {
    const std::vector<std::string> rest(args_.size() > 2 ? args_.begin() + 2 : args_.end(), args_.end());
    const std::optional<std::string> rest0 = rest.empty() ? std::nullopt : std::optional<std::string>(rest[0]);
    const auto is = [&](std::string_view s, std::string_view a) { return scope == s && action && *action == a; };
    static const Json kZero(0);

    if (is("pr", "submit")) {
        std::optional<Json> json_body = read_json_body();
        Json body;
        if (json_body && js::truthy(&*json_body)) {
            body = std::move(*json_body);
        } else {
            const auto nullable = [](const std::optional<std::string>& value) { return value ? Json(*value) : Json(); };
            const auto body_file = option(args_, "--body-file");
            body = Json::object();
            body["repository"] = nullable(option(args_, "--repository"));
            body["title"] = nullable(option(args_, "--title"));
            body["body"] = non_empty(body_file) ? read_text_file(*body_file) : std::string();
            body["author"] = option(args_, "--author").value_or("local");
            body["head_ref"] = nullable(option(args_, "--head-ref"));
            if (auto base_ref = option(args_, "--base-ref"); non_empty(base_ref)) body["base_ref"] = *base_ref;
            if (auto session_id = option(args_, "--session-id"); non_empty(session_id)) body["session_id"] = *session_id;
            if (has(args_, "--fast-lane")) body["fast_lane"] = true;
        }
        logic::validate_pull_request_submission(&body);
        const Held pull_request = held(destructure(api_.post("/v1/local-prs", body), "pullRequest"));
        if (json_) write_json(pull_request.get());
        else write_text("Submitted " + summarize(pull_request.get()));
        return 0;
    }
    if (is("pr", "list")) {
        const auto repository = option(args_, "--repository");
        const Held all = list_pull_requests();
        Json pull_requests = Json::array();
        for (const Json& candidate : require_array(all.get(), "(intermediate value)", "filter")) {
            if (!non_empty(repository) || js::equals(member(&candidate, "repository"), *repository)) {
                pull_requests.push_back(candidate);
            }
        }
        if (json_) {
            write_json(&pull_requests);
        } else {
            std::string text;
            for (std::size_t i = 0; i < pull_requests.size(); ++i) text += (i ? "\n" : "") + summarize(&pull_requests[i]);
            write_text(text.empty() ? "(no local PRs)" : text);
        }
        return 0;
    }
    if (is("pr", "show")) {
        const Held pull_request = find_by_number(rest0);
        if (json_) write_json(pull_request.get());
        else write_text(summarize(pull_request.get()));
        return 0;
    }
    if (is("pr", "retry")) {
        const Held pull_request = find_by_number(rest0);
        Json body = Json::object();
        if (has(args_, "--fast-lane")) body["fast_lane"] = true;
        const Held queued = held(destructure(
            api_.post(pr_path(pull_request.get(), has(args_, "--force") ? "force-retry" : "retry"), body), "pullRequest"));
        if (json_) write_json(queued.get());
        else write_text("Re-queued " + summarize(queued.get()));
        return 0;
    }
    if (is("pr", "fast-lane")) {
        const Held pull_request = find_by_number(rest0);
        const auto session_id = option(args_, "--session-id");
        Json check = Json::object();
        check["session_id"] = session_id ? Json(*session_id) : Json();
        logic::validate_fast_lane_promotion(&check);
        Json body = Json::object();
        if (non_empty(session_id)) body["session_id"] = *session_id;
        const Held promoted = held(destructure(api_.post(pr_path(pull_request.get(), "fast-lane"), body), "pullRequest"));
        if (json_) write_json(promoted.get());
        else write_text("Moved " + summarize(promoted.get()) + " to the fast lane");
        return 0;
    }
    if (is("pr", "close")) {
        const auto reason = option(args_, "--reason");
        if (js::trim(reason.value_or("")).empty()) {
            throw CliError("pr close requires --reason (it is what makes the withdrawal reviewable).");
        }
        const Held pull_request = find_by_number(rest0);
        Json body = Json::object();
        body["reason"] = *reason;
        const Held closed = held(destructure(api_.post(pr_path(pull_request.get(), "close"), body), "pullRequest"));
        if (json_) write_json(closed.get());
        else write_text("Closed " + summarize(closed.get()));
        return 0;
    }
    if (is("pr", "merge")) {
        const bool bypass = has(args_, "--bypass");
        const auto reason = option(args_, "--reason");
        if (bypass && js::trim(reason.value_or("")).empty()) {
            throw CliError("--bypass requires --reason (it is what makes the follow-up review possible).");
        }
        const Held pull_request = find_by_number(rest0);
        const bool defer_push = has(args_, "--defer-push");
        Json body = Json::object();
        if (bypass) body["reason"] = *reason;
        if (defer_push) body["defer_push"] = true;
        const Held merged = held(destructure(api_.post(pr_path(pull_request.get(), bypass ? "bypass-merge" : "merge"), body,
                                                       ApiCallOptions{kLongApiTimeout, {}, false}),
                                             "pullRequest"));
        if (json_) {
            write_json(merged.get());
        } else {
            std::string text = std::string(bypass ? "Bypass-merged" : "Merged") + " " + summarize(merged.get()) + " ("
                               + text_of(js::get(merged.get(), "mergeCommitSha")) + ")";
            if (js::equals(js::get(merged.get(), "publication"), "deferred")) {
                text += " — GitHub publish は保留しました ('revisor publish-pending' で後送)";
            }
            write_text(text);
        }
        return 0;
    }
    if (is("pr", "unsynced")) {
        const auto repository = option(args_, "--repository");
        const Held all = list_pull_requests();
        Json first = Json::array();
        for (const Json& candidate : require_array(all.get(), "(intermediate value)", "filter")) {
            const Json* sync = member(&candidate, "checkoutSync");
            if (js::truthy(sync) && !js::equals(js::get(sync, "state"), "in_sync")) first.push_back(candidate);
        }
        Json unsynced = Json::array();
        for (const Json& candidate : first) {
            if (!non_empty(repository) || js::equals(js::get(&candidate, "repository"), *repository)) unsynced.push_back(candidate);
        }
        if (json_) {
            write_json(&unsynced);
        } else {
            std::string text;
            for (std::size_t i = 0; i < unsynced.size(); ++i) {
                const Json* sync = js::get(&unsynced[i], "checkoutSync");
                text += (i ? "\n" : "") + summarize(&unsynced[i]) + "  " + text_of(js::get(sync, "state")) + ": "
                        + text_of(js::get(sync, "detail"));
            }
            write_text(text.empty() ? "(no merged PRs missing from their checkout)" : text);
        }
        return 0;
    }
    if (is("pr", "bypassed")) {
        const bool all_flag = has(args_, "--all");
        const Held all = list_pull_requests();
        Json pending = Json::array();
        for (const Json& candidate : require_array(all.get(), "(intermediate value)", "filter")) {
            const Json* bypass = member(&candidate, "bypassMerge");
            if (js::truthy(bypass) && (all_flag || !js::truthy(js::get(bypass, "reviewedAfterRecovery")))) {
                pending.push_back(candidate);
            }
        }
        if (json_) {
            write_json(&pending);
        } else {
            std::string text;
            for (std::size_t i = 0; i < pending.size(); ++i) {
                const Json* bypass = js::get(&pending[i], "bypassMerge");
                text += (i ? "\n" : "") + summarize(&pending[i]) + "  bypass=" + text_of(js::get(bypass, "at")) + " 理由="
                        + text_of(js::get(bypass, "reason"));
            }
            write_text(text.empty() ? "(no bypass merges awaiting review)" : text);
        }
        return 0;
    }
    if (is("pr", "bypass-reviewed")) {
        const Held pull_request = find_by_number(rest0);
        if (!js::truthy(member(pull_request.get(), "bypassMerge"))) {
            throw CliError("Local PR #" + text_of(js::get(pull_request.get(), "number")) + " was not bypass-merged.");
        }
        const auto note = option(args_, "--note");
        Json body = Json::object();
        if (non_empty(note)) body["note"] = *note;
        const Held updated = held(destructure(api_.post(pr_path(pull_request.get(), "bypass-reviewed"), body), "pullRequest"));
        if (json_) write_json(updated.get());
        else write_text("Marked " + summarize(updated.get()) + " as reviewed after the bypass merge");
        return 0;
    }
    if (is("repo", "register")) {
        std::optional<Json> body = read_json_body();
        if (!body || !js::truthy(&*body)) throw CliError("repo register requires --json-file or --json-stdin.");
        if (auto notify = option(args_, "--notify"); non_empty(notify)) {
            Json parsed = parse_js_json(*notify);
            if (body->is_object()) {
                (*body)["notify"] = std::move(parsed);
            } else if (!body->is_array()) {
                const std::string type = body->is_string() ? "string" : body->is_boolean() ? "boolean" : "number";
                js::throw_type_error("Cannot create property 'notify' on " + type + " '" + text_of(&*body) + "'");
            }
        }
        logic::validate_repository_registration(&*body);
        const Held repository =
            held(destructure(api_.post("/v1/repositories", *body, ApiCallOptions{kLongApiTimeout, {}, false}), "repository"));
        if (json_) {
            write_json(repository.get());
        } else {
            write_text("Registered " + text_of(member(repository.get(), "repository")) + " ("
                       + text_of(js::get(repository.get(), "rootPath")) + ")");
        }
        return 0;
    }
    if (is("repo", "list")) {
        const Held repositories = list_repositories();
        if (json_) {
            write_json(repositories.get());
        } else {
            std::string text;
            const Json& list = require_array(repositories.get(), "repositories", "map");
            for (std::size_t i = 0; i < list.size(); ++i) {
                const Json* entry = &list[i];
                const std::string name = text_of(member(entry, "repository"));
                text += (i ? "\n" : "") + name + "  " + resolve_repository_workflow(entry, env_) + "  "
                        + text_of(js::get(entry, "rootPath"));
            }
            write_text(text);
        }
        return 0;
    }
    if (is("repo", "divergence")) {
        const auto repository = option(args_, "--repository");
        const Held all = list_repositories();
        Json targets = Json::array();
        for (const Json& entry : require_array(all.get(), "(intermediate value)", "filter")) {
            if (!non_empty(repository) || js::equals(member(&entry, "repository"), *repository)) targets.push_back(entry);
        }
        Json rows = Json::array();
        for (const Json& entry : targets) {
            static const Json kMain("main");
            const Json* root_path = member(&entry, "rootPath");
            const Json* base_ref = js::coalesce(js::get(&entry, "baseRef"), &kMain);
            const Json result = inspect_base_divergence(root_path, base_ref);
            Json row = Json::object();
            if (const Json* name = js::get(&entry, "repository")) row["repository"] = *name;
            row["baseRef"] = *base_ref;
            for (const auto& [key, value] : result.items()) row[key] = value;
            rows.push_back(std::move(row));
        }
        Json shown = Json::array();
        for (const Json& row : rows) {
            const std::string& state = row.at("state").get_ref<const std::string&>();
            if (has(args_, "--all") || state == "behind" || state == "diverged" || state == "unknown") shown.push_back(row);
        }
        if (json_) {
            write_json(&shown);
        } else {
            std::string text;
            for (std::size_t i = 0; i < shown.size(); ++i) {
                const Json& row = shown[i];
                const Json* name = member(&row, "repository");
                if (!js::is_string(name)) js::throw_type_error("row.repository.padEnd is not a function");
                const Json& changed = row.at("changedFiles");
                text += (i ? "\n" : "") + pad(name->get<std::string>(), 28, true) + " "
                        + pad(row.at("state").get<std::string>(), 14, true) + " 先行 " + pad(text_of(&row.at("ahead")), 3, false)
                        + " / 遅れ " + pad(text_of(&row.at("behind")), 3, false)
                        + (changed.is_null() ? std::string() : " / 内容差 " + text_of(&changed)) + "  "
                        + row.at("detail").get<std::string>();
            }
            write_text(text.empty() ? "(no repository needs its base advanced)" : text);
        }
        return 0;
    }
    if (is("repo", "set-workflow")) {
        if (!non_empty(rest0)) throw CliError("repo set-workflow requires <owner/name> <revisor|github>.");
        const std::string& name = *rest0;
        const Json raw_workflow = rest.size() > 1 ? Json(rest[1]) : Json();
        const std::string workflow = logic::assert_repository_workflow(rest.size() > 1 ? &raw_workflow : nullptr, "workflow");
        Json body = Json::object();
        body["workflow"] = workflow;
        Held updated;
        try {
            updated = held(destructure(
                api_.patch("/v1/repositories/" + lapilli::url::encode_uri_component(name) + "/workflow", body), "repository"));
        } catch (const ApiError& error) {
            if (error.status() == 404) throw CliError("Repository '" + name + "' is not registered.");
            throw;
        }
        if (json_) write_json(updated.get());
        else write_text(text_of(member(updated.get(), "repository")) + " now publishes with the " + workflow + " workflow");
        return 0;
    }
    if (is("queue", "status")) {
        const Held state = held(destructure(api_.get("/v1/review-work"), "reviewQueue"));
        if (json_) {
            write_json(state.get());
        } else {
            const Json* s = state.get();
            std::string text = "queued=" + text_of(member(s, "queued")) + " running=" + text_of(js::get(s, "running"));
            const Json* lanes = js::get(s, "lanes");
            text += " standard=" + text_of(js::coalesce(js::get(lanes, "standard"), &kZero));
            text += " fast=" + text_of(js::coalesce(js::get(lanes, "fast"), &kZero));
            Json storage;
            const Json* jobs = js::get(s, "jobs");
            js::get_strict(jobs, "length", "");
            text += " jobs=" + text_of(js::length_of(jobs, storage));
            write_text(text);
        }
        return 0;
    }
    if (scope == "publish-pending" && !named_action) {
        const auto repository = option(args_, "--repository");
        Json body = Json::object();
        if (non_empty(repository)) body["repository"] = *repository;
        const Held summary =
            held(destructure(api_.post("/v1/publish-pending", body, ApiCallOptions{kLongApiTimeout, {}, false}), "summary"));
        if (json_) {
            write_json(summary.get());
        } else {
            const Json* s = summary.get();
            std::string text = "pending=" + text_of(member(s, "pending")) + " published=" + text_of(js::get(s, "published"))
                               + " skipped=" + text_of(js::get(s, "skipped")) + " failed=" + text_of(js::get(s, "failed"));
            for (const Json& entry : require_array(js::get(s, "entries"), "summary.entries", "map")) {
                const std::string status = text_of(member(&entry, "status"));
                const Json* number = js::get(&entry, "number");
                const Json* reason = js::get(&entry, "reason");
                text += "\n" + status + "  " + text_of(js::get(&entry, "repository")) + "  "
                        + (number != nullptr && number->is_null() ? std::string("(no record)") : "#" + text_of(number)) + "  "
                        + text_of(js::get(&entry, "mergeCommitSha")) + (js::truthy(reason) ? "  " + text_of(reason) : std::string());
            }
            write_text(text);
        }
        return 0;
    }
    if (scope == "sweep" && !named_action) {
        const Held summary =
            held(destructure(api_.post("/v1/sweep", Json::object(), ApiCallOptions{kLongApiTimeout, {}, false}), "summary"));
        if (json_) {
            write_json(summary.get());
        } else {
            write_text("attempted=" + text_of(member(summary.get(), "attempted")) + " merged="
                       + text_of(js::get(summary.get(), "merged")) + " failed=" + text_of(js::get(summary.get(), "failed")));
        }
        return 0;
    }
    return -1;
}

std::vector<std::string> split_org_entries(const std::string& value) {
    std::vector<std::string> entries;
    std::string current;
    for (const char32_t cp : js::code_points(value)) {
        if (cp == U',' || cp == U';' || js::is_js_space(cp)) {
            if (!current.empty()) entries.push_back(current);
            current.clear();
            continue;
        }
        std::string encoded;
        if (cp < 0x80) encoded.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            encoded.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            encoded.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            encoded.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            encoded.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            encoded.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            encoded.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            encoded.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            encoded.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            encoded.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        current += encoded;
    }
    if (!current.empty()) entries.push_back(current);
    return entries;
}

} // namespace

std::string resolve_repository_workflow(const Json* repository, const Env& env) {
    const Json* explicit_workflow = js::get(repository, "workflow");
    if (!js::nullish(explicit_workflow)) {
        static const Json kRepository("repository");
        return logic::assert_repository_workflow(
            explicit_workflow, js::to_string(js::coalesce(js::get(repository, "repository"), &kRepository)) + " workflow");
    }
    const Json* name = js::get(repository, "repository");
    const std::string owner = js::nullish(name) ? "" : js::to_string(name).substr(0, js::to_string(name).find('/'));
    if (owner.empty()) return "revisor";
    static const js::JsRegex org_pattern("^[A-Za-z0-9_.-]+$");
    std::optional<std::string> found;
    for (const std::string& entry : split_org_entries(env.get("REVISOR_ORG_WORKFLOWS").value_or(""))) {
        const auto separator = entry.find('=');
        if (separator == std::string::npos) {
            throw CliError("REVISOR_ORG_WORKFLOWS entry '" + entry + "' must be written as <org>=<workflow>.");
        }
        const std::string org = js::trim(entry.substr(0, separator));
        const Json workflow(js::trim(entry.substr(separator + 1)));
        if (!org_pattern.test(org)) {
            throw CliError("REVISOR_ORG_WORKFLOWS entry '" + entry + "' has an invalid organization.");
        }
        logic::assert_repository_workflow(&workflow, "REVISOR_ORG_WORKFLOWS entry '" + entry + "'");
        if (js::to_lower_case(org) == js::to_lower_case(owner)) found = workflow.get<std::string>();
    }
    return found.value_or("revisor");
}

Json inspect_base_divergence(const Json* root_path, const Json* base_ref) {
    const auto result = [](const std::string& state, double ahead = 0, double behind = 0, const Json& changed = Json()) {
        static const std::map<std::string, std::string> kText = {
            {"in_sync", "一致"},
            {"ahead", "ローカルが先行 (publish 待ち — Revisor の通常形)"},
            {"behind", "リモートが先行 (fast-forward で追いつける)"},
            {"diverged", "双方向に乖離 (fast-forward 不可 — 取り込み方の判断が要る)"},
            {"no_remote_ref", "追跡 ref が無い"},
            {"unknown", "判定できなかった"},
        };
        Json out = Json::object();
        out["state"] = state;
        out["ahead"] = js::number(ahead);
        out["behind"] = js::number(behind);
        out["changedFiles"] = changed;
        out["detail"] = kText.at(state);
        return out;
    };
    try {
        const std::string base = js::to_string(base_ref);
        const std::string root = js::to_string(root_path);
        const std::string local_ref = "refs/heads/" + base;
        const std::string remote_ref = "refs/remotes/origin/" + base;
        assert_safe_ref(base, "base_ref");
        {
            const GitRun run = run_git(root, {"show-ref", "--verify", "--quiet", remote_ref});
            if (!run.ok) {
                if (run.exit_code == 1) return result("no_remote_ref");
                return result("unknown");
            }
        }
        const Json local(git(root, {"rev-parse", "--verify", local_ref}));
        const Json remote(git(root, {"rev-parse", "--verify", remote_ref}));
        assert_safe_sha(&local, "local base sha");
        assert_safe_sha(&remote, "remote base sha");
        if (js::to_lower_case(local.get<std::string>()) == js::to_lower_case(remote.get<std::string>())) return result("in_sync");
        const auto count = [](const std::string& output) {
            const Json text(js::trim(output));
            const double value = js::to_number(&text);
            if (!std::isfinite(value) || std::floor(value) != value || std::fabs(value) > 9007199254740991.0 || value < 0) {
                throw CliError("git rev-list returned an invalid commit count");
            }
            return value;
        };
        const double ahead = count(git(root, {"rev-list", "--count", remote_ref + ".." + local_ref}));
        const double behind = count(git(root, {"rev-list", "--count", local_ref + ".." + remote_ref}));
        if (ahead == 0 && behind == 0) throw CliError("different refs produced no divergent commits");
        const std::string state = ahead > 0 && behind > 0 ? "diverged" : ahead > 0 ? "ahead" : "behind";
        Json changed;
        try {
            const std::string names = git(root, {"diff", "--name-only", "-z", remote_ref + ".." + local_ref});
            double files = 0;
            std::size_t start = 0;
            while (start <= names.size()) {
                const auto end = names.find('\0', start);
                const std::size_t stop = end == std::string::npos ? names.size() : end;
                if (stop > start) ++files;
                if (end == std::string::npos) break;
                start = end + 1;
            }
            changed = js::number(files);
        } catch (const std::exception&) {
            changed = Json();
        }
        return result(state, ahead, behind, changed);
    } catch (const std::exception&) {
        return result("unknown");
    }
}

std::optional<int> run_local_pr_command(const Args& args, const Env& env, const Io& io) {
    if (args.empty()) return std::nullopt;
    const std::string scope = args[0];
    const std::optional<std::string> action = args.size() > 1 ? std::optional<std::string>(args[1]) : std::nullopt;
    std::optional<std::string> named_action;
    if (action && action->rfind("--", 0) != 0) named_action = action;
    const std::string command = named_action ? scope + ":" + *named_action : scope;
    if (!kLocalCommands.count(command)) return std::nullopt;
    Command runner(args, env, io);
    const int code = runner.run(scope, action, named_action);
    if (code < 0) return std::nullopt;
    return code;
}

} // namespace revisor::cli
