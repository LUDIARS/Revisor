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
bool file_exists(const std::string& path);
/** The text of a file, or nullopt when it cannot be read as one. */
std::optional<std::string> read_text(const std::string& path);
std::string lower_ascii(std::string_view text);
/** JS default sort order (UTF-16 code units) for two UTF-8 strings. */
bool utf16_less(const std::string& left, const std::string& right);
/** Runs a command and waits for it. */
ProcessResult run(const std::string& command, const std::vector<std::string>& args, const std::string& cwd,
                  const EnvList& env, long long timeout_ms, const std::string& stdin_data = "");
/** throw new Error(message). */
[[noreturn]] void plain_error(const std::string& message);
bool is_string(const Json* value);
std::string str_or_empty(const Json* value);
/** typeof value === "object" && value !== null (arrays included). */
bool is_object_like(const Json* value);
/** `{ key: value }` for a value that may be undefined (nullptr: the key is left out). */
void put(Json& object, const std::string& key, const Json* value);
/** The message of a caught exception, as `error instanceof Error ? error.message : String(error)`. */
std::string message_of(const std::exception& error);
/** `String(value).toLowerCase()`. */
std::string lower(const std::string& text);
bool contains_value(const Json& array, const Json& value);
/** for (const x of value ?? []) over an array (other iterables are not produced by the callers). */
std::vector<Json> iterate(const Json* value);

} // namespace revisor::worker::detail
