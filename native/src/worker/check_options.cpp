// Domain: review-gate
#include "worker/check_options.hpp"

#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_process.hpp"
#include "worker/process.hpp"

#include <algorithm>

namespace revisor::worker::detail {
double elapsed_since(double started) { return std::max(0.0, static_cast<double>(js::now_millis()) - started); }

std::string platform_of(const CheckOptions& options) { return options.platform.empty() ? node_process::platform() : options.platform; }

EnvList env_of(const CheckOptions& options) {
    return options.env ? *options.env : lapilli::process::current_environment();
}

void started(const CheckOptions& options, const std::string& name) {
    if (!options.on_check_started) return;
    Json event = Json::object();
    event["name"] = name;
    options.on_check_started(event);
}

void reported(const CheckOptions& options, const Json& outcome) {
    if (options.on_check_result) options.on_check_result(outcome);
}

/** text.slice(0, limit) and text.length > limit, in UTF-16 units. */
Json limited_output(const std::string& text, std::size_t limit) {
    Json output = Json::object();
    output["text"] = js::slice_units(text, limit);
    output["truncated"] = js::utf16_length(text) > limit;
    return output;
}

} // namespace revisor::worker::detail
