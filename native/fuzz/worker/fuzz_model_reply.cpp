// Domain: review-plan
// @spec SPEC-NATIVE-FUZZ
// The replies of the reviewing models: free text with JSON somewhere in it.
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "worker/registered_checks.hpp"
#include "worker/review_flow.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string text = fuzz::text_of(data, size);
    const lapilli::Json reply(text);
    for (const std::string& object : worker::parse_advisor_objects(&reply)) {
        fuzz::require(object.size() >= 2 && object.front() == '{' && object.back() == '}', "an object is cut at its braces");
    }
    fuzz::refuses<js::ThrownError>([&] { static_cast<void>(worker::parse_advisor_response(&reply)); });
    fuzz::refuses<js::ThrownError>([&] { static_cast<void>(worker::parse_narrative(&reply)); });
    static_cast<void>(worker::sanitize_title(&reply));
    static_cast<void>(worker::sanitize_explanation(&reply));
    static_cast<void>(worker::parse_written_lines(text));
    static_cast<void>(worker::slice_tail_units(text, 16));
    return 0;
}
