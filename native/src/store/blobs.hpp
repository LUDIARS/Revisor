// Domain: persistent-review-state
// The compressed blobs of a pull request: src/pull-request-blobs.mjs, src/pull-request-anatomia.mjs
// and src/pull-request-review-report.mjs.
//
// A missing value (JavaScript undefined) is std::nullopt; JSON null is a value.
#pragma once

#include "store/db_port.hpp"

#include "lapilli/json.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace revisor::store {

using lapilli::Json;

enum class BlobKind { anatomia, review_report };
/** "anatomia" / "review_report". */
const char* blob_kind_name(BlobKind kind) noexcept;
/** The version 1 text table of the kind. */
const char* legacy_blob_table(BlobKind kind) noexcept;
inline constexpr BlobKind kBlobKinds[] = {BlobKind::anatomia, BlobKind::review_report};
inline constexpr int kLegacyBlobBatch = 5;

struct EncodedBlob {
    std::string sha256;
    std::int64_t raw_bytes = 0;
    std::int64_t stored_bytes = 0;
    std::string body;
};

/** gzip of the UTF-8 text with its SHA-256 and sizes (encodeBlobText). */
EncodedBlob encode_blob_text(std::string_view text);
/** decodeBlob: checks the encoding and the hash, then JSON.parse. Throws BlobIntegrityError. */
Json decode_blob(const Row& row);
/** gzip / gunzip (zlib with the gzip wrapper). Throws ThrownError("Error") on corrupt input. */
std::string gzip(std::string_view bytes);
std::string gunzip(std::string_view bytes);

/** new Date().toISOString() (the default `at` of a blob write). */
std::string wallclock_iso();

std::optional<Json> read_blob(Executor& db, const std::string& id, BlobKind kind);
/**
 * writeBlob: nullopt deletes the blob (the record had no key), anything else (null included) is
 * stored. `attempt_id` is bound as node:sqlite binds it; `at` defaults to the wall clock.
 */
void write_blob(Executor& tx, const std::string& id, BlobKind kind, const std::optional<Json>& value,
                const Json& attempt_id = nullptr, const std::optional<std::string>& at = std::nullopt);
std::int64_t delete_blob(Executor& tx, const std::string& id, BlobKind kind);
std::int64_t delete_all_blobs(Executor& tx, const std::string& id);
std::set<std::string> pull_request_ids_with_blobs(Executor& db);
bool has_blobs(Executor& db, const std::string& id);
std::int64_t count_orphan_blobs(Executor& db);
std::int64_t delete_orphan_blobs(Executor& tx);
std::int64_t count_legacy_blobs(Executor& db);
std::int64_t convert_legacy_blob_batch(Executor& tx, BlobKind kind, const std::string& at, int limit = kLegacyBlobBatch);

class Db;
struct LegacyConversion {
    std::int64_t converted = 0;
    std::int64_t remaining = 0;
};
/** convertLegacyBlobs: one write transaction per batch, at most `max_batches` batches (-1: all). */
LegacyConversion convert_legacy_blobs(Db& db, long long max_batches, const std::function<std::string()>& now);

// --- anatomia / review report --------------------------------------------------------------------

inline constexpr std::string_view kAnatomiaSplitKey = "anatomia_split";
inline constexpr std::string_view kReviewReportSplitKey = "review_report_split";
inline constexpr std::string_view kReviewReportVersionKey = "reviewReportVersion";

struct Detached {
    Json light;
    std::optional<Json> value;
    bool inline_ = false;
};
/** detachAnatomia. */
Detached detach_anatomia(const Json& record);
/** detachReviewReport (the light record keeps `reviewReportVersion`). */
Detached detach_review_report(const Json& record);
/** attachReviewReport. */
Json attach_review_report(const Json& light, const std::optional<Json>& report);

inline std::optional<Json> read_anatomia(Executor& db, const std::string& id) {
    return read_blob(db, id, BlobKind::anatomia);
}
inline std::optional<Json> read_review_report(Executor& db, const std::string& id) {
    return read_blob(db, id, BlobKind::review_report);
}
void write_anatomia(Executor& tx, const std::string& id, const std::optional<Json>& anatomia, const Json& attempt_id,
                    const std::optional<std::string>& at);
void write_review_report(Executor& tx, const std::string& id, const std::optional<Json>& report, const Json& attempt_id,
                         const std::optional<std::string>& at);

bool needs_anatomia_split(Executor& db);
std::int64_t split_inline_anatomia(Executor& tx);
bool needs_review_report_split(Executor& db);
std::int64_t split_inline_review_reports(Db& db);

} // namespace revisor::store
