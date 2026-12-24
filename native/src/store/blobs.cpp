// Domain: persistent-review-state
#include "store/blobs.hpp"

#include "cli/github_access.hpp"
#include "common/bytes.hpp"
#include "common/js_json.hpp"
#include "common/js_string.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/crypto.hpp"

#include <array>
#include <zlib.h>


namespace revisor::store {

namespace {

constexpr std::string_view kEncoding = "gzip";

[[noreturn]] void integrity(const std::string& message) { throw js::ThrownError("BlobIntegrityError", message); }

std::string zlib_message(const z_stream& stream, int code) {
    if (stream.msg != nullptr) return stream.msg;
    if (code == Z_BUF_ERROR) return "unexpected end of file";
    return zError(code);
}

} // namespace

const char* blob_kind_name(BlobKind kind) noexcept {
    return kind == BlobKind::anatomia ? "anatomia" : "review_report";
}

const char* legacy_blob_table(BlobKind kind) noexcept {
    return kind == BlobKind::anatomia ? "pull_request_anatomia" : "pull_request_review_reports";
}

std::string gzip(std::string_view bytes) {
    z_stream stream{};
    const uInt input_size = js::narrow<uInt>(bytes.size());
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw js::ThrownError("Error", "zlib could not start compressing");
    }
    std::string out;
    out.resize(deflateBound(&stream, input_size));
    stream.next_in = const_cast<Bytef*>(js::as_bytes(bytes));
    stream.avail_in = input_size;
    stream.next_out = js::as_writable_bytes(out);
    stream.avail_out = static_cast<uInt>(out.size());
    const int code = deflate(&stream, Z_FINISH);
    if (code != Z_STREAM_END) {
        deflateEnd(&stream);
        throw js::ThrownError("Error", "zlib could not compress the blob");
    }
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
}

std::string gunzip(std::string_view bytes) {
    z_stream stream{};
    const uInt input_size = js::narrow<uInt>(bytes.size());
    if (inflateInit2(&stream, 15 + 16) != Z_OK) throw js::ThrownError("Error", "zlib could not start inflating");
    stream.next_in = const_cast<Bytef*>(js::as_bytes(bytes));
    stream.avail_in = input_size;
    std::string out;
    std::array<unsigned char, 1 << 16> buffer{};
    for (;;) {
        stream.next_out = buffer.data();
        stream.avail_out = static_cast<uInt>(buffer.size());
        const int code = inflate(&stream, Z_NO_FLUSH);
        out.append(js::as_chars(buffer.data()), buffer.size() - stream.avail_out);
        if (code == Z_STREAM_END) {
            // Node reads concatenated gzip members as one stream.
            if (stream.avail_in > 0) {
                if (inflateReset(&stream) != Z_OK) break;
                continue;
            }
            break;
        }
        if (code != Z_OK) {
            const std::string message = zlib_message(stream, code == Z_BUF_ERROR && stream.avail_in == 0 ? Z_BUF_ERROR : code);
            inflateEnd(&stream);
            throw js::ThrownError("Error", message);
        }
        if (stream.avail_in == 0 && stream.avail_out != 0) {
            inflateEnd(&stream);
            throw js::ThrownError("Error", "unexpected end of file");
        }
    }
    inflateEnd(&stream);
    return out;
}

EncodedBlob encode_blob_text(std::string_view text) {
    EncodedBlob encoded;
    encoded.sha256 = lapilli::crypto::sha256_hex(text);
    encoded.raw_bytes = static_cast<std::int64_t>(text.size());
    encoded.body = gzip(text);
    encoded.stored_bytes = static_cast<std::int64_t>(encoded.body.size());
    return encoded;
}

Json decode_blob(const Row& row) {
    const std::string encoding_text = row.is_null("encoding") ? "null" : row.text("encoding");
    if (encoding_text != kEncoding) integrity("A pull request blob uses an unknown encoding '" + encoding_text + "'.");
    const std::string raw = gunzip(row.text("body"));
    if (lapilli::crypto::sha256_hex(raw) != row.text("sha256")) {
        integrity("A pull request blob does not match its recorded hash.");
    }
    return js::parse_json(js::decode_utf8_lossy(raw));
}

std::string wallclock_iso() {
    return cli::iso_time(cli::now_millis());
}

std::optional<Json> read_blob(Executor& db, const std::string& id, BlobKind kind) {
    if (auto legacy = query_one(db, std::string("SELECT record FROM ") + legacy_blob_table(kind) + " WHERE id = ?", {id})) {
        return js::parse_json(legacy->text("record"));
    }
    auto row = query_one(db, "SELECT encoding, sha256, body FROM pull_request_blobs WHERE pull_request_id = ? AND kind = ?",
                         {id, std::string(blob_kind_name(kind))});
    if (!row) return std::nullopt;
    return decode_blob(*row);
}

namespace {

void upsert_encoded(Executor& tx, const std::string& id, BlobKind kind, const EncodedBlob& encoded,
                    const Json& attempt_id, const std::string& at) {
    tx.exec("INSERT INTO pull_request_blobs"
            " (pull_request_id, kind, attempt_id, encoding, sha256, raw_bytes, stored_bytes, body, updated_at)"
            " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)"
            " ON CONFLICT(pull_request_id, kind) DO UPDATE SET attempt_id = excluded.attempt_id,"
            " encoding = excluded.encoding, sha256 = excluded.sha256, raw_bytes = excluded.raw_bytes,"
            " stored_bytes = excluded.stored_bytes, body = excluded.body, updated_at = excluded.updated_at",
            {id, std::string(blob_kind_name(kind)), bind_json(&attempt_id, 3), std::string(kEncoding), encoded.sha256,
             encoded.raw_bytes, encoded.stored_bytes, Blob{encoded.body}, at});
    tx.exec(std::string("DELETE FROM ") + legacy_blob_table(kind) + " WHERE id = ?", {id});
}

} // namespace

void write_blob(Executor& tx, const std::string& id, BlobKind kind, const std::optional<Json>& value,
                const Json& attempt_id, const std::optional<std::string>& at) {
    const std::string when = at.value_or(wallclock_iso());
    if (!value) {
        delete_blob(tx, id, kind);
        return;
    }
    upsert_encoded(tx, id, kind, encode_blob_text(lapilli::json::stringify(*value)), attempt_id, when);
}

std::int64_t delete_blob(Executor& tx, const std::string& id, BlobKind kind) {
    const auto current = tx.exec("DELETE FROM pull_request_blobs WHERE pull_request_id = ? AND kind = ?",
                                 {id, std::string(blob_kind_name(kind))});
    const auto legacy = tx.exec(std::string("DELETE FROM ") + legacy_blob_table(kind) + " WHERE id = ?", {id});
    return current.changes + legacy.changes;
}

std::int64_t delete_all_blobs(Executor& tx, const std::string& id) {
    std::int64_t removed = 0;
    for (BlobKind kind : kBlobKinds) removed += delete_blob(tx, id, kind);
    return removed;
}

std::set<std::string> pull_request_ids_with_blobs(Executor& db) {
    std::set<std::string> ids;
    for (const Row& row : db.query("SELECT DISTINCT pull_request_id AS id FROM pull_request_blobs")) ids.insert(row.text("id"));
    for (BlobKind kind : kBlobKinds) {
        for (const Row& row : db.query(std::string("SELECT id FROM ") + legacy_blob_table(kind))) ids.insert(row.text("id"));
    }
    return ids;
}

bool has_blobs(Executor& db, const std::string& id) {
    if (query_one(db, "SELECT 1 AS present FROM pull_request_blobs WHERE pull_request_id = ? LIMIT 1", {id})) return true;
    for (BlobKind kind : kBlobKinds) {
        if (query_one(db, std::string("SELECT 1 AS present FROM ") + legacy_blob_table(kind) + " WHERE id = ?", {id})) {
            return true;
        }
    }
    return false;
}

std::int64_t count_orphan_blobs(Executor& db) {
    std::int64_t count = query_one(db, "SELECT count(*) AS count FROM pull_request_blobs WHERE pull_request_id NOT IN"
                                       " (SELECT id FROM pull_requests)")
                             ->integer("count");
    for (BlobKind kind : kBlobKinds) {
        count += query_one(db, std::string("SELECT count(*) AS count FROM ") + legacy_blob_table(kind)
                                   + " WHERE id NOT IN (SELECT id FROM pull_requests)")
                     ->integer("count");
    }
    return count;
}

std::int64_t delete_orphan_blobs(Executor& tx) {
    std::int64_t removed =
        tx.exec("DELETE FROM pull_request_blobs WHERE pull_request_id NOT IN (SELECT id FROM pull_requests)").changes;
    for (BlobKind kind : kBlobKinds) {
        removed += tx.exec(std::string("DELETE FROM ") + legacy_blob_table(kind)
                           + " WHERE id NOT IN (SELECT id FROM pull_requests)")
                       .changes;
    }
    return removed;
}

std::int64_t count_legacy_blobs(Executor& db) {
    std::int64_t count = 0;
    for (BlobKind kind : kBlobKinds) {
        count += query_one(db, std::string("SELECT count(*) AS count FROM ") + legacy_blob_table(kind))->integer("count");
    }
    return count;
}

namespace {

Json attempt_id_of(BlobKind kind, const Json& value, const Json& pull_request) {
    if (kind == BlobKind::review_report) {
        const Json* attempt = js::get(&value, "attemptId");
        if (attempt != nullptr && attempt->is_string() && !attempt->get_ref<const std::string&>().empty()) return *attempt;
    }
    const Json* job = js::get(&pull_request, "jobId");
    return job != nullptr && job->is_string() ? *job : Json(nullptr);
}

} // namespace

std::int64_t convert_legacy_blob_batch(Executor& tx, BlobKind kind, const std::string& at, int limit) {
    const std::string table = legacy_blob_table(kind);
    const auto rows = tx.query("SELECT id, record FROM " + table + " ORDER BY id LIMIT ?", {std::int64_t{limit}});
    for (const Row& row : rows) {
        const std::string id = row.text("id");
        const std::string record = row.text("record");
        auto owner = query_one(tx, "SELECT record FROM pull_requests WHERE id = ?", {id});
        if (!owner) {
            tx.exec("DELETE FROM " + table + " WHERE id = ?", {id});
            continue;
        }
        const Json value = js::parse_json(record);
        upsert_encoded(tx, id, kind, encode_blob_text(record), attempt_id_of(kind, value, js::parse_json(owner->text("record"))),
                       at);
    }
    return static_cast<std::int64_t>(rows.size());
}

LegacyConversion convert_legacy_blobs(Db& db, long long max_batches, const std::function<std::string()>& now) {
    LegacyConversion result;
    long long batches = 0;
    for (BlobKind kind : kBlobKinds) {
        for (;;) {
            if (max_batches >= 0 && batches >= max_batches) {
                result.remaining = count_legacy_blobs(db);
                return result;
            }
            const std::int64_t moved = db.transaction([&](Tx& tx) { return convert_legacy_blob_batch(tx, kind, now()); });
            ++batches;
            result.converted += moved;
            if (moved == 0) break;
        }
    }
    result.remaining = count_legacy_blobs(db);
    return result;
}

// --- anatomia / review report --------------------------------------------------------------------

Detached detach_anatomia(const Json& record) {
    if (!js::has_own(record, "anatomia")) return {record, std::nullopt, false};
    Detached out{record, record.at("anatomia"), true};
    js::erase_key(out.light, "anatomia");
    return out;
}

Detached detach_review_report(const Json& record) {
    if (!js::has_own(record, "reviewReport")) return {record, std::nullopt, false};
    Detached out{record, record.at("reviewReport"), true};
    js::erase_key(out.light, "reviewReport");
    const Json* version = js::get(&*out.value, "version");
    out.light[std::string(kReviewReportVersionKey)] = js::nullish(version) ? Json(nullptr) : *version;
    return out;
}

Json attach_review_report(const Json& light, const std::optional<Json>& report) {
    Json rest = light;
    js::erase_key(rest, kReviewReportVersionKey);
    if (report) rest["reviewReport"] = *report;
    return rest;
}

void write_anatomia(Executor& tx, const std::string& id, const std::optional<Json>& anatomia, const Json& attempt_id,
                    const std::optional<std::string>& at) {
    write_blob(tx, id, BlobKind::anatomia, anatomia, attempt_id, at);
}

void write_review_report(Executor& tx, const std::string& id, const std::optional<Json>& report, const Json& attempt_id,
                         const std::optional<std::string>& at) {
    Json attempt = attempt_id;
    if (report) {
        const Json* own = js::get(&*report, "attemptId");
        if (own != nullptr && own->is_string() && !own->get_ref<const std::string&>().empty()) attempt = *own;
    }
    write_blob(tx, id, BlobKind::review_report, report, attempt, at);
}

bool needs_anatomia_split(Executor& db) {
    auto value = get_meta(db, kAnatomiaSplitKey);
    return !value || value->empty();
}

namespace {

Json job_id_or_null(const Json& light) {
    const Json* job = js::get(&light, "jobId");
    return js::nullish(job) ? Json(nullptr) : *job;
}

} // namespace

std::int64_t split_inline_anatomia(Executor& tx) {
    if (!needs_anatomia_split(tx)) return 0;
    const auto ids = tx.query("SELECT id FROM pull_requests WHERE instr(record, ?) > 0", {std::string("\"anatomia\":")});
    std::int64_t moved = 0;
    for (const Row& found : ids) {
        const std::string id = found.text("id");
        auto row = query_one(tx, "SELECT record FROM pull_requests WHERE id = ?", {id});
        Detached detached = detach_anatomia(js::parse_json(row->text("record")));
        if (!detached.inline_) continue;
        write_anatomia(tx, id, detached.value, job_id_or_null(detached.light), std::nullopt);
        tx.exec("UPDATE pull_requests SET record = ? WHERE id = ?", {lapilli::json::stringify(detached.light), id});
        ++moved;
    }
    set_meta(tx, kAnatomiaSplitKey, "1");
    return moved;
}

bool needs_review_report_split(Executor& db) {
    auto value = get_meta(db, kReviewReportSplitKey);
    return !value || value->empty();
}

std::int64_t split_inline_review_reports(Db& db) {
    std::string after_id;
    std::int64_t moved = 0;
    for (;;) {
        struct Batch {
            std::int64_t moved = 0;
            std::string last_id;
            bool done = false;
        };
        const Batch batch = db.transaction([&](Tx& tx) {
            Batch out;
            if (!needs_review_report_split(tx)) {
                out.done = true;
                return out;
            }
            const auto ids = tx.query(
                "SELECT id FROM pull_requests WHERE id > ? AND instr(record, ?) > 0 ORDER BY id LIMIT ?",
                {after_id, std::string("\"reviewReport\":"), std::int64_t{50}});
            if (ids.empty()) {
                set_meta(tx, kReviewReportSplitKey, "1");
                out.done = true;
                return out;
            }
            for (const Row& found : ids) {
                const std::string id = found.text("id");
                auto row = query_one(tx, "SELECT record FROM pull_requests WHERE id = ?", {id});
                Detached detached = detach_review_report(js::parse_json(row->text("record")));
                if (!detached.inline_) continue;
                write_review_report(tx, id, detached.value, job_id_or_null(detached.light), std::nullopt);
                tx.exec("UPDATE pull_requests SET record = ? WHERE id = ?", {lapilli::json::stringify(detached.light), id});
                ++out.moved;
            }
            out.last_id = ids.back().text("id");
            return out;
        });
        moved += batch.moved;
        if (batch.done) return moved;
        after_id = batch.last_id;
    }
}

} // namespace revisor::store
