// Domain: local-pr-lifecycle
#include "cli/cloud_build_request.hpp"

#include "cli/cloud_build_support.hpp"
#include "cli/git.hpp"
#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <set>
#include <system_error>

namespace revisor::cli::cloud_build {
namespace {

namespace stdfs = std::filesystem;

constexpr const char* kRequestSchema = "revisor.cloud-build.request/1";

constexpr double kMaxInputBytes = 64.0 * 1024 * 1024;
constexpr double kHourMs = 60.0 * 60 * 1000;

bool looks_secret(const std::string& path) {
    const std::string lower = ascii_lower(path);
    const std::vector<std::string> segments = split(lower, '/');
    const std::string& last = segments.back();
    for (std::size_t i = 0; i < segments.size(); ++i) {
        // (^|\/)\.env($|\.)
        if (segments[i] == ".env" && i + 1 == segments.size()) return true;
        if (starts_with(segments[i], ".env.")) return true;
    }
    for (const char* suffix : {".pem", ".key", ".pfx", ".p12", ".db"})
        if (ends_with(lower, suffix)) return true;
    if (starts_with(last, "credentials")) return true;
    for (const char* prefix : {"id_rsa", "id_ed25519", "id_ecdsa"})
        if (starts_with(last, prefix)) return true;
    return last.find(".sqlite") != std::string::npos;
}

std::string normalize_input_path(const Json* value) {
    if (!is_string(value) || js::trim(str(value)).empty()) fail("input path must be a non-empty string.");
    const std::string& raw = str(value);
    std::string path = js::trim(raw);
    std::replace(path.begin(), path.end(), '\\', '/');
    const bool drive = path.size() >= 2 && path[1] == ':'
                       && ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z'));
    if (starts_with(path, "/") || drive) fail("input '" + raw + "' must be relative to the repository.");
    const std::vector<std::string> segments = split(path, '/');
    for (const std::string& segment : segments) {
        if (segment == ".." || segment == "." || segment.empty()) {
            fail("input '" + raw + "' must not contain empty, '.' or '..' segments.");
        }
    }
    if (segments[0] == ".git") fail("input '" + raw + "' is inside .git.");
    if (looks_secret(path)) fail("input '" + raw + "' looks like a secret or database and is not transferred.");
    return path;
}

void assert_input_size(const std::string& path, const Json* size) {
    if (!is_integer(size) || size->get<double>() < 0) fail("input '" + path + "' has an invalid size.");
    if (size->get<double>() > kMaxInputBytes) fail("input '" + path + "' exceeds 67108864 bytes.");
}

std::string git_output(const std::string& repo, const Args& args) {
    const GitRun run = run_git(repo, args, std::chrono::seconds(60));
    if (!run.ok) fail("git " + args[0] + " failed: " + js::slice_units(js::trim(run.stderr_text), 300));
    return js::trim(run.stdout_text);
}

std::string require_id(const std::string& value, const std::string& label) {
    if (!is_id(value, 80)) fail(label + " must match /^[A-Za-z0-9._-]{1,80}$/.");
    return value;
}

bool is_repository(const std::string& value) {
    const std::size_t slash = value.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == value.size()) return false;
    return all_of(std::string_view(value).substr(0, slash), repo_char)
           && all_of(std::string_view(value).substr(slash + 1), repo_char);
}

Json parse_tests(const std::vector<std::string>& tests) {
    if (tests.empty()) fail("at least one test is required.");
    Json names = Json::array();
    std::set<std::string> seen;
    for (const std::string& name : tests) {
        if (js::trim(name).empty()) fail("test names must be non-empty strings.");
        names.push_back(js::trim(name));
        seen.insert(js::trim(name));
    }
    if (seen.size() != names.size()) fail("test names must be unique.");
    return names;
}

Json parse_inputs(const std::vector<ManifestEntry>& inputs) {
    if (inputs.empty()) fail("at least one input file is required.");
    std::vector<Json> parsed;
    for (const ManifestEntry& input : inputs) {
        const Json raw_path(input.path);
        const std::string path = normalize_input_path(&raw_path);
        const Json size = js::number(input.size);
        assert_input_size(path, &size);
        if (!is_hex(input.sha256, 64)) fail("input '" + path + "' needs a sha256.");
        if (!is_hex(input.git_blob, 40) && !is_hex(input.git_blob, 64)) fail("input '" + path + "' needs a git blob id.");
        Json entry = Json::object();
        entry["path"] = path;
        entry["size"] = size;
        entry["sha256"] = input.sha256;
        entry["gitBlob"] = input.git_blob;
        parsed.push_back(entry);
    }
    std::stable_sort(parsed.begin(), parsed.end(), [](const Json& left, const Json& right) {
        return utf16_less(str(&left["path"]), str(&right["path"]));
    });
    for (std::size_t i = 1; i < parsed.size(); ++i) {
        if (parsed[i]["path"] == parsed[i - 1]["path"]) fail("input '" + str(&parsed[i]["path"]) + "' is listed twice.");
    }
    Json out = Json::array();
    for (Json& entry : parsed) out.push_back(std::move(entry));
    return out;
}

} // namespace

Json parse_environment(const Json* value, const std::string& label) {
    if (value == nullptr || !js::truthy(value) || !(value->is_object() || value->is_array())) {
        fail(label + " must be an object.");
    }
    const Json* os = js::get(value, "os");
    if (!(js::equals(os, "windows") || js::equals(os, "linux") || js::equals(os, "macos"))) {
        fail(label + ".os must be one of windows, linux, macos.");
    }
    const Json* arch = js::get(value, "arch");
    if (!is_string(arch) || str(arch).size() < 2 || str(arch).size() > 16 || !all_of(str(arch), arch_char)) {
        fail(label + ".arch is invalid.");
    }
    const Json* toolchain = js::get(value, "toolchain");
    const Json* name = js::truthy(toolchain) ? js::get(toolchain, "name") : nullptr;
    const Json* version = js::truthy(toolchain) ? js::get(toolchain, "version") : nullptr;
    if (!js::truthy(toolchain) || !is_string(name) || js::trim(str(name)).empty() || !is_string(version)
        || js::trim(str(version)).empty()) {
        fail(label + ".toolchain needs name and version.");
    }
    const Json* cmake = js::get(value, "cmake");
    if (cmake != nullptr && (!is_string(cmake) || js::trim(str(cmake)).empty())) fail(label + ".cmake must be a non-empty string.");
    Json out = Json::object();
    out["os"] = *os;
    out["arch"] = *arch;
    out["toolchain"] = Json::object();
    out["toolchain"]["name"] = js::trim(str(name));
    out["toolchain"]["version"] = js::trim(str(version));
    if (cmake != nullptr) out["cmake"] = js::trim(str(cmake));
    return out;
}

std::vector<ManifestEntry> build_input_manifest(const std::string& repo, const std::string& head_sha,
                                                const std::vector<std::string>& paths) {
    std::vector<ManifestEntry> manifest;
    for (const std::string& raw : paths) {
        const Json raw_json(raw);
        ManifestEntry entry;
        entry.path = normalize_input_path(&raw_json);
        std::vector<std::string> parts{repo};
        for (const std::string& segment : split(entry.path, '/')) parts.push_back(segment);
        entry.absolute = node_path::join(parts);
        std::error_code code;
        const auto native = lapilli::fs::from_utf8(entry.absolute);
        const auto status = stdfs::status(native, code);
        if (code || !stdfs::exists(status)) fail("ENOENT: no such file or directory, stat '" + entry.absolute + "'");
        entry.size = stdfs::is_directory(status) ? 4096 : static_cast<double>(stdfs::file_size(native, code));
        const Json size = js::number(entry.size);
        assert_input_size(entry.path, &size);
        const std::string head_blob = git_output(repo, {"rev-parse", "--verify", head_sha + ":" + entry.path});
        const std::string worktree_blob = git_output(repo, {"hash-object", "--", entry.path});
        if (head_blob != worktree_blob) {
            fail("input '" + entry.path + "' in the working tree differs from " + head_sha.substr(0, 12)
                 + "; check out the head first.");
        }
        entry.sha256 = lapilli::crypto::sha256_hex(read_bytes(entry.absolute));
        entry.git_blob = head_blob;
        manifest.push_back(std::move(entry));
    }
    return manifest;
}

Json build_request(const RequestParams& params, double now) {
    const std::string pull_request_id = require_id(params.pull_request_id, "pull request id");
    if (!is_integer(params.pull_request_number) || params.pull_request_number < 1) {
        fail("pull request number must be a positive integer.");
    }
    if (!is_repository(params.repository)) fail("repository must be owner/name.");
    if (!is_hex(params.head_sha, 40)) fail("head must be a 40-digit lowercase hex sha.");
    const std::string run_id = require_id(params.run_id, "run id");
    if (!is_integer(params.shard_count) || params.shard_count < 1 || params.shard_count > 1000) {
        fail("shard count must be 1..1000.");
    }
    if (!is_integer(params.shard_index) || params.shard_index < 0 || params.shard_index >= params.shard_count) {
        fail("shard index must be 0..count-1.");
    }
    const std::string shard_id = js::number_to_string(params.shard_index + 1) + "of" + js::number_to_string(params.shard_count);
    const double ttl_hours = params.ttl_hours.value_or(24);
    if (!std::isfinite(ttl_hours) || ttl_hours <= 0 || ttl_hours > 24 * 14) fail("ttl hours must be within 0..336.");
    Json request = Json::object();
    request["schema"] = kRequestSchema;
    std::string request_id =
        pull_request_id.substr(0, 12) + "-" + params.head_sha.substr(0, 12) + "-" + run_id + "-" + shard_id;
    request["requestId"] = request_id.substr(0, 120);
    request["pullRequest"] = Json::object();
    request["pullRequest"]["id"] = pull_request_id;
    request["pullRequest"]["number"] = js::number(params.pull_request_number);
    request["pullRequest"]["repository"] = params.repository;
    request["headSha"] = params.head_sha;
    request["runId"] = run_id;
    request["shardId"] = shard_id;
    request["shard"] = Json::object();
    request["shard"]["index"] = js::number(params.shard_index);
    request["shard"]["count"] = js::number(params.shard_count);
    request["tests"] = parse_tests(params.tests);
    request["environment"] = parse_environment(&params.environment, "environment");
    request["inputs"] = parse_inputs(params.inputs);
    std::string nonce;
    for (unsigned char byte : lapilli::crypto::random_bytes(16)) {
        static const char* const kHex = "0123456789abcdef";
        nonce += kHex[byte >> 4];
        nonce += kHex[byte & 15];
    }
    request["nonce"] = nonce;
    request["issuedAt"] = js::iso_time(static_cast<long long>(now));
    request["expiresAt"] = js::iso_time(static_cast<long long>(now + ttl_hours * kHourMs));
    return request;
}

} // namespace revisor::cli::cloud_build
