// Domain: remote-publication
// @spec SPEC-NATIVE-FUZZ
// Remote URLs and push arguments, which come from a checkout's own git config.
#include "cli/push_guard.hpp"
#include "common/js_value.hpp"
#include "fuzz_support.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string text = fuzz::text_of(data, size);
    static_cast<void>(cli::normalize_remote_url(text));
    static_cast<void>(cli::non_special_location(text));
    cli::Args args;
    for (std::string_view rest = text; !rest.empty();) args.emplace_back(fuzz::take_line(rest));
    fuzz::refuses<cli::CliError, js::ThrownError>([&] { static_cast<void>(cli::guard_push_destinations(args)); });
    return 0;
}
