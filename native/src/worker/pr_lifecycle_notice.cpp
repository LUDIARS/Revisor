// Domain: pr-notification
#include "worker/pr_lifecycle_notice.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/leakage.hpp"
#include "worker/reporter_values.hpp"

#include <vector>

namespace revisor::worker {

using namespace reporter_values;

namespace {

const std::string kZeroWidthSpace = "\xE2\x80\x8B";

std::string plain(const Json* value) {
    const std::string text = js::nullish(value) ? std::string() : js::to_string(value);
    static const js::JsRegex spaces(R"(\s+)", "g");
    static const js::JsRegex mentions("@(everyone|here)", "gi");
    static const js::JsRegex user_mention("<@", "g");
    std::string out = js::replace(spaces, logic::redact_secret_lines(text), [](const js::RegexMatch&) { return std::string(" "); });
    out = js::trim(out);
    out = js::replace(mentions, out, [](const js::RegexMatch& match) { return "@" + kZeroWidthSpace + *match.groups[1]; });
    return js::replace(user_mention, out, [](const js::RegexMatch&) { return "<" + kZeroWidthSpace + "@"; });
}

std::string pull_request_label(const Json* pull_request) {
    return plain(member(pull_request, "repository")) + "#" + plain(member(pull_request, "number"));
}

std::optional<std::string> title_line(const Json* pull_request) {
    const std::string title = plain(member(pull_request, "title"));
    if (title.empty()) return std::nullopt;
    return "「" + js::slice_units(title, 200) + "」";
}

std::string without_local_paths(const std::string& value) {
    // The Node source looks behind for `^|[\s"'(=]`, two lengths that Boost cannot look behind; "not
    // preceded by anything outside the set" is the same condition at a fixed length of one.
    static const js::JsRegex absolute_path(
        R"re((?:(?<![A-Za-z0-9])[A-Za-z]:[\\/]|(?<![^\s"'(=])\/)(?:[^\s"'(),;]*[\\/])+([^\s"'(),;]*))re", "g");
    return js::replace(absolute_path, value, [](const js::RegexMatch& match) {
        return "…/" + match.groups[1].value_or("undefined");
    });
}

std::string reason_text(const Json* value) {
    static const js::JsRegex private_endpoint(
        R"re(\bhttps?:\/\/(?:localhost|127(?:\.\d{1,3}){3}|10(?:\.\d{1,3}){3}|192\.168(?:\.\d{1,3}){2}|172\.(?:1[6-9]|2\d|3[01])(?:\.\d{1,3}){2}|\[::1\]|[^\s/:]+\.local)(?::\d+)?(?=\/|\s|$)(?:\/[^\s]*)?)re",
        "gi");
    const std::string text = js::nullish(value) ? std::string() : js::to_string(value);
    const std::string without_endpoints =
        js::replace(private_endpoint, text, [](const js::RegexMatch&) { return std::string("[redacted: private endpoint]"); });
    const Json stripped = without_local_paths(without_endpoints);
    return plain(&stripped);
}

std::vector<std::string> summarize_reasons(const Json* pull_request) {
    std::vector<std::string> reasons;
    if (js::equals(member(pull_request, "checkStatus"), "failed") && js::truthy(member(pull_request, "error"))) {
        reasons.push_back(reason_text(member(pull_request, "error")));
    } else {
        const Json* list = member(pull_request, "reasons");
        if (!js::nullish(list)) {
            if (!list->is_array()) js::throw_type_error("(pullRequest.reasons ?? []).map is not a function");
            for (const Json& reason : *list) reasons.push_back(reason_text(&reason));
        }
    }
    std::vector<std::string> listed;
    for (std::size_t i = 0; i < reasons.size() && i < 5; ++i) listed.push_back("- " + js::slice_units(reasons[i], 300));
    if (reasons.size() > 5) listed.push_back("- ほか " + std::to_string(reasons.size() - 5) + " 件");
    return listed;
}

} // namespace

std::string pull_request_lifecycle_message(const Json* event, const Json* pull_request) {
    if (js::nullish(pull_request)) js::get_strict(pull_request, "repository", "pullRequest");
    const std::string label = pull_request_label(pull_request);
    const std::optional<std::string> title = title_line(pull_request);
    std::vector<std::string> lines;
    auto push_title = [&] {
        if (title) lines.push_back(*title);
    };
    auto refs = [&] {
        return plain(member(pull_request, "headRef")) + " → " + plain(member(pull_request, "baseRef"));
    };
    if (js::equals(event, "created")) {
        lines.push_back("🆕 Revisor PR 発行: " + label);
        push_title();
        lines.push_back(refs());
        lines.push_back("レビューを受け付けました。");
    } else if (js::equals(event, "review_passed")) {
        lines.push_back("✅ Revisor 審査通過: " + label);
        push_title();
        lines.push_back("Open / Test OK です。");
        lines.push_back("テスト開始OK / マージOKです。");
    } else if (js::equals(event, "review_queued")) {
        lines.push_back("🔁 Revisor 再審査: " + label);
        push_title();
        lines.push_back("レビューを再キューしました。");
    } else if (js::equals(event, "review_failed")) {
        lines.push_back("❌ Revisor 審査失敗: " + label);
        push_title();
        const std::vector<std::string> reasons = summarize_reasons(pull_request);
        if (!reasons.empty()) {
            lines.push_back("理由:");
            lines.insert(lines.end(), reasons.begin(), reasons.end());
        }
    } else if (js::equals(event, "merged")) {
        lines.push_back("🟣 Revisor PR マージ: " + label);
        push_title();
        if (js::truthy(member(pull_request, "mergeCommitSha")))
            lines.push_back("マージコミット: " + js::slice_units(plain(member(pull_request, "mergeCommitSha")), 12));
        if (js::truthy(member(pull_request, "releaseTag")))
            lines.push_back("リリース: " + plain(member(pull_request, "releaseTag")));
        if (js::truthy(member(pull_request, "releaseUrl"))) lines.push_back(plain(member(pull_request, "releaseUrl")));
    } else if (js::equals(event, "closed")) {
        lines.push_back("🗑️ Revisor PR 取り下げ: " + label);
        push_title();
        lines.push_back(refs());
        const std::string reason = reason_text(member(pull_request, "closeReason"));
        lines.push_back(!reason.empty() ? "理由: " + js::slice_units(reason, 300) : std::string("理由の記録はありません。"));
        lines.push_back("マージされていません。ブランチは残っています。");
    } else if (js::equals(event, "bypass_merged")) {
        lines.push_back("⚠️ Revisor バイパスマージ: " + label);
        push_title();
        if (js::truthy(member(pull_request, "mergeCommitSha")))
            lines.push_back("マージコミット: " + js::slice_units(plain(member(pull_request, "mergeCommitSha")), 12));
        const Json* reason = member(member(pull_request, "bypassMerge"), "reason");
        if (js::truthy(reason)) lines.push_back("理由: " + plain(reason));
        lines.push_back("審査を通していません。復旧後に後追いレビューが必要です。");
    } else {
        js::throw_type_error("Unknown PR lifecycle event '" + js::to_string(event) + "'.");
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out += "\n";
        out += lines[i];
    }
    return out;
}

std::string pull_request_lifecycle_tone(const Json* event) {
    if (js::equals(event, "review_passed")) return "ok";
    if (js::equals(event, "review_failed")) return "bad";
    if (js::equals(event, "merged")) return "merged";
    if (js::equals(event, "bypass_merged")) return "warn";
    if (js::equals(event, "review_queued")) return "warn";
    if (js::equals(event, "closed")) return "warn";
    return "idle";
}

} // namespace revisor::worker
