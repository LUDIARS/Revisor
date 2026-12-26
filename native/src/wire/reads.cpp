// Domain: service-link
#include "wire/reads.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "server/request_handler.hpp"

#include "lapilli/text.hpp"

#include <portus/cbor.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <tuple>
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
constexpr double kMaxInteger = 9007199254740991.0;

/** What a record holds beside its state: the analysis (megabytes) and the texts of the review. */
constexpr std::array<std::string_view, 3> kBodies = {"anatomia", "reviewReport", "reviewerOutput"};

[[noreturn]] void refuse(const std::string& message) { throw Refused(ErrorCode::InvalidArgument, false, message); }

/** The transport has no fractions: a number with one travels as its decimal text. */
Json number_to_wire(double value) {
    if (!std::isfinite(value)) return nullptr;
    if (std::floor(value) == value && std::fabs(value) <= kMaxInteger) return value;
    return js::number_to_string(value);
}

Json to_wire(const Record& value) {
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number()) return number_to_wire(value.get<double>());
    if (value.is_string()) return lapilli::text::sanitize_utf8(value.get<std::string>());
    if (value.is_array()) {
        Json::Array items;
        items.reserve(value.size());
        for (const Record& item : value) items.push_back(to_wire(item));
        return items;
    }
    if (value.is_object()) {
        Json::Object members;
        members.reserve(value.size());
        for (const auto& [key, member] : value.items()) {
            if (!member.is_discarded()) members.emplace_back(lapilli::text::sanitize_utf8(key), to_wire(member));
        }
        return Json::from_members(std::move(members));
    }
    return nullptr;
}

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

void known_members(const Json& params, std::initializer_list<std::string_view> names) {
    for (const auto& [name, value] : params.members()) {
        if (std::ranges::find(names, std::string_view(name)) == names.end()) refuse("unknown member");
    }
}

std::optional<std::string> optional_text(const Json& params, const char* name, std::size_t max) {
    const Json* value = params.find(name);
    if (value == nullptr) return std::nullopt;
    if (!value->is_string() || value->as_string().empty() || value->as_string().size() > max) refuse(std::string(name) + " is not valid");
    return value->as_string();
}

std::optional<std::int64_t> optional_integer(const Json& params, const char* name, std::int64_t min, std::int64_t max) {
    const Json* value = params.find(name);
    if (value == nullptr) return std::nullopt;
    const double number = value->as_number(-1);
    if (!value->is_number() || number < static_cast<double>(min) || number > static_cast<double>(max)) refuse(std::string(name) + " is out of range");
    return static_cast<std::int64_t>(number);
}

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
        if (*view != "summary" && *view != "full") refuse("view must be summary or full");
        out.summary = *view == "summary";
    }
    if (const auto state = optional_text(params, "state", 16)) {
        if (*state != "open" && *state != "merged" && *state != "closed" && *state != "all") refuse("state must be open, merged, closed or all");
        out.state = *state;
    }
    out.updated_after = optional_text(params, "updatedAfter", 32);
    if (out.updated_after && !is_time(*out.updated_after)) refuse("updatedAfter must be a time in UTC");
    out.limit = static_cast<std::size_t>(optional_integer(params, "limit", 1, kMaxLimit).value_or(kDefaultLimit));
    if (const auto cursor = optional_text(params, "cursor", kMaxCursor)) {
        const std::size_t split = cursor->find('|');
        if (split == std::string::npos) refuse("cursor is not valid");
        out.after = Place(cursor->substr(0, split), cursor->substr(split + 1));
    }
    return out;
}

std::string text_of(const Record& record, const char* name) {
    const Record* value = js::get(&record, name);
    return value != nullptr && value->is_string() ? value->get<std::string>() : std::string();
}

Json list_page(const Record& pull_requests, const ListQuery& query) {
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
    Json out;
    sources.pull_requests([&](const Record& pull_requests) { out = list_page(pull_requests, query); });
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
    std::optional<std::string> id = optional_text(params, "localPrId", 96);
    const std::optional<std::int64_t> number = optional_integer(params, "number", 1, 9007199254740991);
    if (id.has_value() == number.has_value()) refuse("give either localPrId or number");
    if (number) id = id_of_number(sources, *number);
    const Record record = id ? sources.pull_request(*id) : Record(nullptr);
    if (!record.is_object()) throw Refused(ErrorCode::LocalPrNotFound, false, "the pull request was not found");
    Json out = to_wire(without_bodies(record));
    if (const Json outline = review_outline(js::get(&record, "reviewReport")); outline.is_object()) out.set("review", outline);
    if (const auto chain = sources.review_chain(*id)) out.set("reviewChain", *chain);
    return out;
}

} // namespace

std::vector<celeritas::Operation> read_operations(ReadSources sources, const Log& log) {
    std::vector<celeritas::Operation> out;
    out.push_back(single_call({.number = OperationNumber::LocalPrList,
                               .callers = {"concordia", "memoria", "augur"},
                               .at_once = kReadsAtOnce,
                               .answer = [sources](const Json& params) { return list_pull_requests(sources, params); }},
                              log));
    out.push_back(single_call({.number = OperationNumber::LocalPrRead,
                               .callers = {"concordia"},
                               .at_once = kReadsAtOnce,
                               .answer = [sources = std::move(sources)](const Json& params) { return read_pull_request(sources, params); }},
                              log));
    return out;
}

} // namespace revisor::wire
