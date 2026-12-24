// Domain: ui-http-boundary
#include "server/contracts.hpp"

#include "cli/context.hpp"
#include "cli/simple_commands.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/local_contracts.hpp"

#include <cctype>
#include <cmath>
#include <string>

namespace revisor::server {

namespace {

constexpr std::size_t kMaxText = 4096;

[[noreturn]] void fail(const std::string& message) { throw js::ThrownError("Error", message); }

bool plain_object(const Json* value) { return value != nullptr && value->is_object(); }

const Json* object(const Json* value, const std::string& label) {
    // `!value || typeof value !== "object" || Array.isArray(value)`: JSON objects only.
    if (!plain_object(value)) fail(label + " must be an object.");
    return value;
}

const Json& text(const Json* value, const std::string& label, std::size_t max = kMaxText) {
    if (!js::is_string(value) || js::trim(value->get_ref<const std::string&>()).empty()
        || js::utf16_length(value->get_ref<const std::string&>()) > max) {
        fail(label + " must be a non-empty string of at most " + std::to_string(max) + " characters.");
    }
    return *value;
}

Json optional_text(const Json* value, const std::string& label) {
    if (js::nullish(value)) return nullptr;
    return text(value, label);
}

const Json& timestamp(const Json* value, const std::string& label) {
    text(value, label, 64);
    const std::string& raw = value->get_ref<const std::string&>();
    const bool shaped = raw.size() >= 11 && std::isdigit(static_cast<unsigned char>(raw[0]))
        && std::isdigit(static_cast<unsigned char>(raw[1])) && std::isdigit(static_cast<unsigned char>(raw[2]))
        && std::isdigit(static_cast<unsigned char>(raw[3])) && raw[4] == '-' && std::isdigit(static_cast<unsigned char>(raw[5]))
        && std::isdigit(static_cast<unsigned char>(raw[6])) && raw[7] == '-' && std::isdigit(static_cast<unsigned char>(raw[8]))
        && std::isdigit(static_cast<unsigned char>(raw[9])) && raw[10] == 'T';
    if (!shaped || !logic::iso_timestamp_parses(raw)) fail(label + " must be an ISO timestamp.");
    return *value;
}

bool optional_flag(const Json* value, const std::string& label) {
    if (js::nullish(value)) return false;
    if (!value->is_boolean()) fail(label + " must be a boolean.");
    return value->get<bool>();
}

bool one_of(const Json* value, std::initializer_list<const char*> options) {
    if (!js::is_string(value)) return false;
    for (const char* option : options)
        if (value->get_ref<const std::string&>() == option) return true;
    return false;
}

bool is_handoff_status(const Json* value) {
    return one_of(value, {"awaiting_approval", "approved", "attempting", "published", "unknown", "rejected"});
}

} // namespace

Json validate_merge_options(const Json* body) {
    Json out = Json::object();
    if (js::nullish(body)) {
        out["deferPush"] = false;
        return out;
    }
    object(body, "Request body");
    out["deferPush"] = optional_flag(js::get(body, "defer_push"), "defer_push");
    return out;
}

Json validate_bypass_merge(const Json* body) {
    object(body, "Request body");
    Json out = Json::object();
    out["reason"] = text(js::get(body, "reason"), "reason");
    out["deferPush"] = optional_flag(js::get(body, "defer_push"), "defer_push");
    return out;
}

Json validate_force_retry(const Json* body) {
    Json out = Json::object();
    if (js::nullish(body)) {
        out["fastLane"] = false;
        return out;
    }
    object(body, "Request body");
    out["fastLane"] = optional_flag(js::get(body, "fast_lane"), "fast_lane");
    return out;
}

Json validate_bypass_reviewed(const Json* body) {
    Json out = Json::object();
    if (js::nullish(body)) {
        out["note"] = nullptr;
        return out;
    }
    object(body, "Request body");
    out["note"] = optional_text(js::get(body, "note"), "note");
    return out;
}

Json validate_workflow_change(const Json* body) {
    object(body, "Request body");
    Json out = Json::object();
    out["workflow"] = logic::assert_repository_workflow(js::get(body, "workflow"), "workflow");
    return out;
}

Json validate_publish_pending(const Json* body) {
    Json out = Json::object();
    if (js::nullish(body)) {
        out["repository"] = nullptr;
        return out;
    }
    object(body, "Request body");
    out["repository"] = optional_text(js::get(body, "repository"), "repository");
    return out;
}

Json validate_push_guard_record(const Json* body) {
    object(body, "Request body");
    const Json* guard = object(js::get(body, "pushGuard"), "pushGuard");
    const Json* status = js::get(guard, "status");
    if (!one_of(status, {"safe", "amend_required", "branch_push_blocked", "revisor_publication_required"})) {
        fail("pushGuard.status is unsupported.");
    }
    const Json* lines = js::get(guard, "scannedAddedLines");
    const bool integral = lines != nullptr && lines->is_number() && std::isfinite(lines->get<double>())
        && std::floor(lines->get<double>()) == lines->get<double>();
    if (!integral || lines->get<double>() < 0) fail("pushGuard.scannedAddedLines must be a non-negative integer.");
    const Json* findings = js::get(guard, "findings");
    bool findings_ok = js::is_array(findings);
    if (findings_ok) {
        for (const Json& finding : *findings) findings_ok = findings_ok && finding.is_object();
    }
    if (!findings_ok) fail("pushGuard.findings must be an array of objects.");
    Json out = Json::object();
    out["status"] = *status;
    out["checkedAt"] = timestamp(js::get(guard, "checkedAt"), "pushGuard.checkedAt");
    out["scannedAddedLines"] = *lines;
    out["findings"] = *findings;
    if (const Json* refs = js::get(guard, "blockedRefs")) {
        bool ok = refs->is_array();
        if (ok) {
            for (const Json& ref : *refs) {
                ok = ok && ref.is_string() && js::utf16_length(ref.get_ref<const std::string&>()) <= kMaxText;
            }
        }
        if (!ok) fail("pushGuard.blockedRefs must be an array of strings.");
        out["blockedRefs"] = *refs;
    }
    return out;
}

Json validate_handoff_creation(const Json* body) {
    object(body, "Request body");
    const Json* handoff = object(js::get(body, "handoff"), "handoff");
    text(js::get(handoff, "id"), "handoff.id", 200);
    Json out = Json::object();
    out["handoff"] = *handoff;
    out["sessionId"] = text(js::get(body, "sessionId"), "sessionId", 200);
    out["digest"] = text(js::get(body, "digest"), "digest", 200);
    out["now"] = timestamp(js::get(body, "now"), "now");
    return out;
}

Json validate_handoff_transition(const Json* body) {
    object(body, "Request body");
    if (!is_handoff_status(js::get(body, "from")) || !is_handoff_status(js::get(body, "to"))) {
        fail("from and to must be push handoff statuses.");
    }
    Json out = Json::object();
    out["from"] = *js::get(body, "from");
    out["to"] = *js::get(body, "to");
    out["detail"] = *object(js::get(body, "detail"), "detail");
    out["now"] = timestamp(js::get(body, "now"), "now");
    return out;
}

namespace {

const Json* release_body(const Json* value) {
    if (!plain_object(value)) fail("Request body must be an object.");
    return value;
}

void confirmed(const Json* body) {
    const Json* confirm = js::get(body, "confirm");
    const Json* confirmed_flag = js::get(body, "confirmed");
    const auto is_true = [](const Json* v) { return v != nullptr && v->is_boolean() && v->get<bool>(); };
    if (!is_true(confirm) && !is_true(confirmed_flag)) fail("The immediate repository operation must be explicitly confirmed.");
}

std::string release_text(const Json* value, const std::string& label, std::size_t maximum) {
    if (!js::is_string(value) || js::trim(value->get_ref<const std::string&>()).empty()
        || js::utf16_length(value->get_ref<const std::string&>()) > maximum) {
        fail(label + " is invalid.");
    }
    return js::trim(value->get_ref<const std::string&>());
}

std::string local_version(const Json* value) {
    const std::string text_value = js::nullish(value) ? std::string() : js::to_string(value);
    try {
        return cli::normalize_local_version(text_value, false);
    } catch (const cli::CliError& error) {
        throw js::ThrownError("RevisorError", error.what());
    }
}

} // namespace

Json validate_version_initialization(const Json* value) {
    const Json* body = release_body(value);
    confirmed(body);
    Json out = Json::object();
    out["version"] = local_version(js::get(body, "version"));
    return out;
}

Json validate_manual_release(const Json* value) {
    const Json* body = release_body(value);
    confirmed(body);
    if (!one_of(js::get(body, "kind"), {"major", "minor"})) fail("kind must be 'major' or 'minor'.");
    const Json* github = js::get(body, "githubRelease");
    if (github != nullptr && !github->is_boolean()) fail("githubRelease must be a boolean.");
    Json out = Json::object();
    out["kind"] = *js::get(body, "kind");
    out["expectedVersion"] = local_version(js::get(body, "expectedVersion"));
    out["title"] = release_text(js::get(body, "title"), "title", 256);
    out["notes"] = release_text(js::get(body, "notes"), "notes", 60000);
    if (github != nullptr) out["githubRelease"] = *github;
    return out;
}

} // namespace revisor::server
