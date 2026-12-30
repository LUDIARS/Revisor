// Domain: service-link
#include "wire/reads.hpp"

#include "common/js_ops.hpp"
#include "server/request_handler.hpp"
#include "wire/params.hpp"

#include <portus/cbor.hpp>
#include <portus/crypto.hpp>

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

namespace revisor::wire {
namespace {

using Record = lapilli::Json;
using portus::Json;

constexpr std::size_t kReadsAtOnce = 64;
constexpr std::int64_t kDefaultLimit = 100;
constexpr std::int64_t kMaxLimit = 200;
constexpr std::size_t kMaxCursor = 256;
/** A page ends before it passes this, so that one answer stays far below the frame's limit. */
constexpr std::size_t kMaxPageBytes = std::size_t{256} * 1024;

/** What a record holds beside its state: the analysis (megabytes) and the texts of the review. */
constexpr std::array<std::string_view, 3> kBodies = {"anatomia", "reviewReport", "reviewerOutput"};

/** The record without its bodies. */
Record without_bodies(const Record& pull_request) {
    Record out = Record::object();
    for (const auto& [key, value] : pull_request.items()) {
        if (std::ranges::find(kBodies, std::string_view(key)) == kBodies.end()) out[key] = value;
    }
    const Record* version = js::get(js::get(&pull_request, "reviewReport"), "version");
    if (version != nullptr) out["reviewReportVersion"] = *version;
    return out;
}

/**
 * What the review was made under beside what is in force now. The two differ when the review is of other rules or other
 * tests than today's, which its verdict alone does not tell.
 */
void add_basis(Json& out, const Record& pull_request, const BasisOf& in_force) {
    const Record* made = js::get(&pull_request, "reviewBasis");
    out.set("reviewBasis", js::nullish(made) ? Json(nullptr) : to_wire(*made));
    if (in_force) out.set("basisInForce", to_wire(in_force(text_of(pull_request, "repository"))));
}

/** Which review the record tells about and how its steps ended, without their texts. */
Json review_outline(const Record* report) {
    if (report == nullptr || !report->is_object()) return nullptr;
    Json out = Json::object();
    for (const char* key : {"attemptId", "headSha"}) {
        if (const Record* member = js::get(report, key)) out.set(key, to_wire(*member));
    }
    Json entries = Json::array();
    if (const Record* listed = js::get(report, "entries"); listed != nullptr && listed->is_array()) {
        for (const Record& entry : *listed) {
            Json step = Json::object();
            for (const char* key : {"id", "kind", "label", "status", "at"}) {
                if (const Record* member = js::get(&entry, key)) step.set(key, to_wire(*member));
            }
            entries.push_back(std::move(step));
        }
    }
    out.set("entries", std::move(entries));
    return out;
}

// --- local-pr.list ---------------------------------------------------------------------------------

/** Where a record stands in the list: newest first, the id between equal times. */
using Place = std::pair<std::string, std::string>;

struct ListQuery {
    bool summary = false;
    std::string state = "all";
    std::optional<std::string> updated_after;
    std::size_t limit = static_cast<std::size_t>(kDefaultLimit);
    std::optional<Place> after;
};

/** UTC as `YYYY-MM-DDThh:mm:ss.sssZ`, the form every time of a record has: its order is the order of the texts. */
bool is_time(const std::string& text) {
    constexpr std::string_view kShape = "0000-00-00T00:00:00.000Z";
    return text.size() == kShape.size() && std::ranges::equal(text, kShape, [](char c, char shape) {
        return shape == '0' ? c >= '0' && c <= '9' : c == shape;
    });
}

ListQuery read_list_query(const Json& params) {
    known_members(params, {"view", "state", "updatedAfter", "limit", "cursor"});
    ListQuery out;
    if (const auto view = optional_text(params, "view", 16)) {
        if (*view != "summary" && *view != "full") refuse_params("view must be summary or full");
        out.summary = *view == "summary";
    }
    if (const auto state = optional_text(params, "state", 16)) {
        if (*state != "open" && *state != "merged" && *state != "closed" && *state != "all") refuse_params("state must be open, merged, closed or all");
        out.state = *state;
    }
    out.updated_after = optional_text(params, "updatedAfter", 32);
    if (out.updated_after && !is_time(*out.updated_after)) refuse_params("updatedAfter must be a time in UTC");
    out.limit = static_cast<std::size_t>(optional_integer(params, "limit", 1, kMaxLimit).value_or(kDefaultLimit));
    if (const auto cursor = optional_text(params, "cursor", kMaxCursor)) {
        const std::size_t split = cursor->find('|');
        if (split == std::string::npos) refuse_params("cursor is not valid");
        out.after = Place(cursor->substr(0, split), cursor->substr(split + 1));
    }
    return out;
}

Json list_page(const Record& pull_requests, const ListQuery& query, const BasisOf& in_force) {
    std::vector<std::pair<Place, const Record*>> found;
    for (const Record& record : pull_requests) {
        if (query.state != "all" && text_of(record, "status") != query.state) continue;
        if (query.updated_after && text_of(record, "updatedAt") <= *query.updated_after) continue;
        Place place(text_of(record, "createdAt"), text_of(record, "id"));
        if (query.after && place >= *query.after) continue;
        found.emplace_back(std::move(place), &record);
    }
    std::ranges::sort(found, std::ranges::greater{}, &std::pair<Place, const Record*>::first);
    Json items = Json::array();
    std::size_t bytes = 0;
    std::size_t taken = 0;
    for (const auto& [place, record] : found) {
        if (taken == query.limit) break;
        Json item = to_wire(query.summary ? server::pull_request_summary(*record) : without_bodies(*record));
        add_basis(item, *record, in_force);
        const portus::CborEncoded size = portus::cbor_encode(item);
        if (!size.bytes) throw std::runtime_error(std::string("cannot encode a pull request: ") + portus::to_string(size.failure));
        bytes += size.bytes->size();
        if (taken > 0 && bytes > kMaxPageBytes) break;
        items.push_back(std::move(item));
        ++taken;
    }
    Json out = Json::object({{"items", std::move(items)}});
    if (taken > 0 && taken < found.size()) out.set("next", found[taken - 1].first.first + "|" + found[taken - 1].first.second);
    return out;
}

Json list_pull_requests(const ReadSources& sources, const Json& params) {
    const ListQuery query = read_list_query(params);
    const BasisOf in_force = sources.basis_in_force ? sources.basis_in_force() : nullptr;
    Json out;
    sources.pull_requests([&](const Record& pull_requests) { out = list_page(pull_requests, query, in_force); });
    return out;
}

// --- local-pr.read ---------------------------------------------------------------------------------

std::optional<std::string> id_of_number(const ReadSources& sources, std::int64_t number) {
    std::optional<std::string> id;
    sources.pull_requests([&](const Record& pull_requests) {
        for (const Record& record : pull_requests) {
            const Record* value = js::get(&record, "number");
            if (value == nullptr || !value->is_number() || value->get<double>() != static_cast<double>(number)) continue;
            id = text_of(record, "id");
            return;
        }
    });
    return id;
}

Json read_pull_request(const ReadSources& sources, const Json& params) {
    known_members(params, {"localPrId", "number"});
    const Record record = named_pull_request(sources, params);
    Json out = to_wire(without_bodies(record));
    add_basis(out, record, sources.basis_in_force ? sources.basis_in_force() : nullptr);
    if (const Json outline = review_outline(js::get(&record, "reviewReport")); outline.is_object()) out.set("review", outline);
    if (const auto chain = sources.review_chain(text_of(record, "id"))) out.set("reviewChain", *chain);
    return out;
}

// --- local-pr.report.read --------------------------------------------------------------------------

bool inside_a_character(const std::string& text, std::size_t at) {
    return at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0U) == 0x80U;
}

Json read_report(const ReadSources& sources, const Json& params) {
    known_members(params, {"localPrId", "part", "offset"});
    const std::string id = required_text(params, "localPrId", 96);
    const std::string part = required_text(params, "part", 16);
    if (part != "review" && part != "anatomia") refuse_params("part must be review or anatomia");
    const auto offset = static_cast<std::size_t>(optional_integer(params, "offset", 0, 9007199254740991).value_or(0));
    const Record record = sources.pull_request(id);
    if (!record.is_object()) throw Refused(ErrorCode::LocalPrNotFound, false, "the pull request was not found");
    const Record* report = js::get(&record, part == "review" ? "reviewReport" : "anatomia");
    if (js::nullish(report)) throw Refused(ErrorCode::ReportNotReady, true, "the review has not written it yet");
    const std::string text = lapilli::json::stringify(*report);
    if (offset > text.size() || inside_a_character(text, offset)) refuse_params("offset is not one that an answer gave");
    std::size_t end = std::min(text.size(), offset + kMaxPageBytes);
    while (inside_a_character(text, end)) --end;
    Json out = Json::object({{"headSha", text_of(record, "headSha")}, {"digest", portus::hex(portus::sha256(text))}, {"text", text.substr(offset, end - offset)}});
    if (end < text.size()) out.set("next", static_cast<std::int64_t>(end));
    return out;
}

} // namespace

Record named_pull_request(const ReadSources& sources, const Json& params) {
    std::optional<std::string> id = optional_text(params, "localPrId", 96);
    const std::optional<std::int64_t> number = optional_integer(params, "number", 1, 9007199254740991);
    if (id.has_value() == number.has_value()) refuse_params("give either localPrId or number");
    if (number) id = id_of_number(sources, *number);
    Record record = id ? sources.pull_request(*id) : Record(nullptr);
    if (!record.is_object()) throw Refused(ErrorCode::LocalPrNotFound, false, "the pull request was not found");
    return record;
}

std::vector<celeritas::Operation> read_operations(ReadSources sources, const Log& log) {
    std::vector<celeritas::Operation> out;
    const auto add = [&](OperationNumber number, std::vector<std::string> callers, std::function<Json(const Json& params)> answer, bool workers = false) {
        out.push_back(single_call({.number = number, .callers = std::move(callers), .workers = workers, .at_once = kReadsAtOnce, .answer = std::move(answer)}, log));
    };
    add(OperationNumber::LocalPrList, {"concordia", "memoria", "augur"}, [sources](const Json& params) { return list_pull_requests(sources, params); }, true);
    add(OperationNumber::LocalPrRead, {"concordia"}, [sources](const Json& params) { return read_pull_request(sources, params); }, true);
    add(OperationNumber::LocalPrReportRead, {"concordia"}, [sources](const Json& params) { return read_report(sources, params); });
    add(OperationNumber::RepositoryList, {"concordia"}, [sources = std::move(sources)](const Json& params) {
        known_members(params, {});
        return Json::object({{"repositories", to_wire(sources.repositories())}});
    });
    return out;
}

} // namespace revisor::wire
