// Domain: node-semantics
// @spec SPEC-NATIVE-FUZZ
// Case mapping, splitting and trimming of any UTF-8, broken sequences included.
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "fuzz_support.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string text = fuzz::text_of(data, size);
    const std::string clean = js::decode_utf8_lossy(text);
    fuzz::require(js::decode_utf8_lossy(clean) == clean, "decoding is idempotent");
    fuzz::require(js::from_units(js::to_units(clean)) == clean, "UTF-16 and back keeps the text");
    const std::string lower = js::to_lower_case(clean);
    static_cast<void>(js::to_lower_case(text));
    static_cast<void>(js::trim(text));
    std::size_t joined = 0;
    for (const std::string& line : js::split_lines(clean)) joined += line.size();
    fuzz::require(joined <= clean.size(), "split_lines adds nothing");
    return lower.empty() && !clean.empty() ? 1 : 0;
}
