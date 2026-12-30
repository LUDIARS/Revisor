// Domain: review-gate
// @spec SPEC-NATIVE-FUZZ
// The unified diff and the texts of a pull request, which anyone who opens one writes.
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "logic/change_classification.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/leakage.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    static const std::vector<logic::ConfidentialTerm> terms = logic::normalize_confidential_terms(lapilli::Json::parse(
        R"({"keywords":["Aurora",{"id":"team","value":"極秘","match":"word"},{"value":"X9","match":"token","caseSensitive":true}]})"));
    const std::string diff = fuzz::text_of(data, size);
    const logic::DiffLineStats stats = logic::diff_line_stats(diff);
    fuzz::require(stats.added >= 0 && stats.removed >= 0 && stats.changed_lines() <= static_cast<long long>(diff.size()),
                  "a diff has at most one changed line per byte");
    static_cast<void>(logic::scan_added_diff_for_leaks(diff));
    static_cast<void>(logic::scan_text_for_leaks(diff));
    static_cast<void>(logic::redact_secret_lines(diff));
    static_cast<void>(logic::classify_path(diff));
    logic::ScanOptions options;
    options.detectors = {{"private-ip", "private-ip"}, {"local-path", "local-path"}};
    static_cast<void>(logic::scan_added_diff_for_confidential_terms(lapilli::Json(diff), terms, options));
    return 0;
}
