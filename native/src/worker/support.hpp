// Domain: review-plan
// Small readers that several files of worker/ use. Internal to worker/.
#pragma once

#include "lapilli/json.hpp"
#include "worker/process.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::worker::detail {

using lapilli::Json;

[[noreturn]] void type_error(const std::string& message);
/** This process's environment. */
EnvList process_env();
std::optional<std::string> env_value(const EnvList& env, std::string_view key);
/** value?.key, nullptr for undefined. */
const Json* member(const Json* value, std::string_view key);
/** JSON.parse(text) or nullopt. */
std::optional<Json> try_parse(const std::string& text);
bool is_safe_integer(const Json* value);
bool is_integer(const Json* value);
/** The message of the TypeError reading `key` of undefined / null throws. */
[[noreturn]] void cannot_read(const Json* value, std::string_view key);
/** `value.key` where value must not be nullish. */
const Json* read_property(const Json* value, std::string_view key);
/** Lines split on /\r?\n/. */
std::vector<std::string> split_lines(const std::string& text);
std::string join_words(const std::vector<std::string>& parts, const std::string& separator);
Json or_null(const Json* value);

} // namespace revisor::worker::detail
