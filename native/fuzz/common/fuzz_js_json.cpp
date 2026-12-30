// Domain: node-semantics
// @spec SPEC-NATIVE-FUZZ
// JSON.parse of request bodies, stored records and other programs' output.
#include "common/js_json.hpp"
#include "common/js_value.hpp"
#include "fuzz_support.hpp"

#include "lapilli/json.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string text = fuzz::text_of(data, size);
    fuzz::refuses<js::ThrownError>([&] {
        const js::Json value = js::parse_json(text);
        const std::string written = lapilli::json::stringify(value);
        fuzz::require(lapilli::json::stringify(js::parse_json(written)) == written, "a written value reads back the same");
        const js::Json copy = js::spread_copy(value);
        fuzz::require(copy.is_object(), "spread_copy gives an object");
    });
    return 0;
}
