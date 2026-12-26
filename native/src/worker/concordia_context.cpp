// Domain: review-plan
#include "worker/concordia_context.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "worker/loopback_http.hpp"
#include "worker/support.hpp"

namespace revisor::worker {

using namespace detail;

namespace {

std::string normalize_repository(const Json* value) {
    std::string text = js::trim(js::nullish(value) ? "" : js::to_string(value));
    for (char& c : text)
        if (c == '\\') c = '/';
    if (text.size() >= 4 && text.compare(text.size() - 4, 4, ".git") == 0) text.resize(text.size() - 4);
    static const js::JsRegex https(R"(^https:\/\/github\.com\/)", "i");
    static const js::JsRegex ssh(R"(^(?:ssh:\/\/)?git@github\.com[:/])", "i");
    auto drop = [](const js::RegexMatch&) { return std::string(); };
    text = js::replace(https, text, drop, false);
    text = js::replace(ssh, text, drop, false);
    return lower(text);
}

std::string strip_trailing_slash(const std::string& url) {
    return !url.empty() && url.back() == '/' ? url.substr(0, url.size() - 1) : url;
}

} // namespace

std::string slice_tail_units(const std::string& utf8, std::size_t units) {
    const std::wstring all = js::to_units(utf8);
    if (all.size() <= units) return utf8;
    return js::from_units(std::wstring_view(all).substr(all.size() - units));
}

std::optional<std::string> optional_concordia_url(const std::string& cwd, const Json* enabled) {
    if (!js::truthy(enabled)) return std::nullopt;
    try {
        return resolve_service_loopback_url(cwd, "concordia");
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

Json load_concordia_context(const std::optional<std::string>& base_url, const Json* repository, const Json* head_ref,
                            const HttpTransport& transport) {
    if (!base_url || base_url->empty()) return nullptr;
    try {
        const auto response = transport(
            "GET", strip_trailing_slash(*base_url) + "/v1/work/conversations?max_sessions=100&limit_per_session=80", "",
            std::chrono::milliseconds(3'000), nullptr);
        if (!response || response->status < 200 || response->status > 299) return nullptr;
        const Json body = js::parse_json(js::decode_utf8_lossy(response->body));
        const Json* sessions_value = member(&body, "sessions");
        if (body.is_null()) return nullptr; // body.sessions on null throws
        if (!js::nullish(sessions_value) && !sessions_value->is_array()) return nullptr; // .filter is not a function
        const std::string wanted = normalize_repository(repository);
        std::vector<const Json*> matching;
        if (sessions_value != nullptr && sessions_value->is_array()) {
            for (const Json& item : *sessions_value) {
                if (item.is_null()) return nullptr; // item.session on null throws
                if (normalize_repository(member(member(&item, "session"), "repo_origin")) == wanted)
                    matching.push_back(&item);
            }
        }
        const Json* selected = nullptr;
        for (const Json* item : matching) {
            if (js::strict_equals(member(member(item, "session"), "branch"), head_ref)) {
                selected = item;
                break;
            }
        }
        if (selected == nullptr && !matching.empty()) selected = matching.front();
        if (selected == nullptr) return nullptr;
        const Json* session = member(selected, "session");
        if (js::nullish(session)) return nullptr; // selected.session.id on undefined throws
        const Json* conversation = member(selected, "conversation");
        std::string text;
        bool first = true;
        if (!js::nullish(conversation)) {
            if (!conversation->is_array()) return nullptr;
            for (const Json& entry : *conversation) {
                if (entry.is_null()) return nullptr;
                if (!first) text += "\n";
                first = false;
                const Json* payload = member(&entry, "payload");
                if (payload != nullptr) text += lapilli::json::stringify(*payload);
            }
        }
        Json out = Json::object();
        put(out, "sessionId", member(session, "id"));
        put(out, "provider", member(session, "provider"));
        out["text"] = slice_tail_units(text, 16'000);
        out["source"] = "concordia-http";
        return out;
    } catch (const std::exception&) {
        return nullptr;
    }
}

std::string target_domain_question(const Json* repository, const Json* number) {
    const std::string id = js::to_string(repository) + "#" + js::to_string(number);
    Json ask = Json::object();
    ask["question"] = id + " の対象ドメインをどう定義しますか？";
    ask["multiSelect"] = false;
    auto option = [](const char* label, const char* description) {
        Json value = Json::object();
        value["label"] = label;
        value["description"] = description;
        return value;
    };
    ask["options"] = Json::array({option("既存ドメイン", "既存ドメイン名と、この差分が担う責務を自由文で回答する"),
                                  option("新規ドメイン", "新しいドメイン名・責務・境界を自由文で回答する"),
                                  option("対象外", "ドメイン情報を持たない変更として扱う理由を回答する")});
    return "PRレビュー: " + id + " の差分から対象ドメインを自動生成できませんでした。\n"
           "対象ドメインと、追加すべき spec の責務・境界を指定してください。\n"
           "```ask\n"
           + lapilli::json::stringify(ask) + "\n```";
}

} // namespace revisor::worker
