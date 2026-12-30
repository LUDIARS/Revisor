// Domain: persistent-review-state
// @spec SPEC-NATIVE-FUZZ
// The compressed bodies the state DB holds.
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "store/blobs.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string bytes = fuzz::text_of(data, size);
    fuzz::refuses<js::ThrownError>([&] { static_cast<void>(store::gunzip(bytes)); });
    fuzz::require(store::gunzip(store::gzip(bytes)) == bytes, "gunzip undoes gzip");
    return 0;
}
