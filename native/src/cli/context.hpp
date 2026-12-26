// Domain: service-bootstrap
// What every native CLI command shares: the error type main() prints as "Error: <message>", the
// environment snapshot (process.env), the option reader of src/local-pr-commands.mjs, stdin, and
// JSON.parse with JavaScript's property order.
#pragma once

#include "lapilli/json.hpp"
#include "lapilli/process.hpp"

#include <istream>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::cli {

using lapilli::Json;
using Args = std::vector<std::string>;

/** An Error the Node CLI would throw; main() prints `Error: <message>` and exits 1. */
class CliError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/** process.env at start (after the session hook strip). */
class Env {
public:
    Env() = default;
    explicit Env(lapilli::process::EnvList list) : list_(std::move(list)) {}
    /** The process environment now. */
    static Env current();
    /** `env.NAME` (nullopt for undefined; "" is a value). */
    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;
    /** `env.NAME` as a JS truthy test (set and non-empty). */
    [[nodiscard]] std::optional<std::string> non_empty(std::string_view name) const;
    [[nodiscard]] const lapilli::process::EnvList& list() const noexcept { return list_; }

private:
    lapilli::process::EnvList list_;
};

/** Where the command reads and writes. */
struct Io {
    std::istream& in;
    std::ostream& out;
    std::ostream& err;
    /** The rest of stdin as UTF-8 (invalid bytes as U+FFFD, like Buffer#toString). */
    std::string read_stdin() const;
};

/** option(args, name) of src/local-pr-commands.mjs: the value after `name`, or nullopt when it is missing or starts with "--". */
std::optional<std::string> option(const Args& args, std::string_view name);
/** args.includes(name). */
bool has(const Args& args, std::string_view name);

/** JSON.parse(text): the parser plus the property order JavaScript gives (array-index keys first). Throws CliError. */
Json parse_js_json(std::string_view text);
/** Moves array-index keys of every object to the front in ascending order, as JS objects hold them. */
void order_like_js(Json& value);
/** readFileSync(path, "utf8"). Throws CliError with Node's ENOENT wording. */
std::string read_text_file(const std::string& path);
/** existsSync(path). */
bool exists(const std::string& path);

/** The directory of the running executable (the native counterpart of Revisor's src/). */
std::string executable_directory();

/**
 * src/session-hook-env.mjs: drops the core.hooksPath slots a Concordia session injected
 * (GIT_CONFIG_COUNT / GIT_CONFIG_KEY_i / GIT_CONFIG_VALUE_i) and CONCORDIA_SESSION_HOOK_*,
 * renumbering the slots it keeps. Returns nullopt when nothing changes.
 */
std::optional<lapilli::process::EnvList> strip_session_hook_injection(const lapilli::process::EnvList& env);
/** Sets (or, for nullopt, removes) one variable of this process's environment; children inherit it. */
void set_process_env(const std::string& name, const std::optional<std::string>& value);
/** Applies strip_session_hook_injection to this process's environment (children inherit it). */
bool apply_session_hook_injection_strip();

} // namespace revisor::cli
