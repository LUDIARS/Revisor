// Domain: local-pr-lifecycle
// What the cloud-build files share: text checks, times, digests and files. Internal to cloud_build*.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::cli::cloud_build {

bool all_of(std::string_view text, bool (*accept)(char));
bool repo_char(char c);
bool arch_char(char c);
bool digit(char c);
/** /^[A-Za-z0-9._-]{1,max}$/ */
bool is_id(std::string_view text, std::size_t max);
/** /^[0-9a-f]{n}$/ */
bool is_hex(std::string_view text, std::size_t n);
/** RegExp#test(value) converts its argument with String(value). */
std::string regex_input(const Json* value);
bool is_string(const Json* value);
const std::string& str(const Json* value);
/** Number.isInteger(value) */
bool is_integer(const Json* value);
bool is_integer(double number);
double number_of_text(const std::string& text);
std::string ascii_lower(std::string text);
bool ends_with(std::string_view text, std::string_view suffix);
bool starts_with(std::string_view text, std::string_view prefix);
std::vector<std::string> split(std::string_view text, char separator);
/** JS's default sort order of strings: UTF-16 code units. */
bool utf16_less(const std::string& left, const std::string& right);
[[noreturn]] void fail(const std::string& message);
/** The value when it is an ISO time; fails with `label` otherwise. */
Json iso_time(const Json* value, const std::string& label);

bool is_directory(const std::string& path);
void mkdir_recursive(const std::string& path);
std::string read_bytes(const std::string& path);
void write_bytes(const std::string& path, std::string_view bytes);
/** readdirSync(dir): names in the order libuv's scandir gives them (sorted by bytes). */
std::vector<std::string> read_dir(const std::string& path);

} // namespace revisor::cli::cloud_build
