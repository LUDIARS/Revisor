// Domain: service-quiz
// The service-quiz domain (stage 6): src/quiz-model.mjs, src/quiz-selection.mjs,
// src/quiz-material.mjs and src/quiz-prompt.mjs. Pure functions and the git reads of the material;
// the store and the service are in quiz_store.hpp and quiz_service.hpp.
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::quiz {

using lapilli::Json;

inline constexpr int kQuizSize = 10;
inline constexpr int kChoiceCount = 4;
inline constexpr int kMinPerCategory = 3;
inline constexpr double kMergeQuizRisk = 100;
inline constexpr const char* kDefaultQuizSince = "2026-12-09T15:00:00.000Z";
inline constexpr std::size_t kMaxFeatureDocs = 6;
inline constexpr std::size_t kMaxSweepStarts = 2;
inline constexpr std::size_t kMaxMaterialChars = 60'000;

/** The categories, in order. */
const std::vector<std::string>& quiz_categories();

// ---- quiz-model.mjs ----

/** validateQuestions(raw, { allowedEvidence }): { ok: true, questions } or { ok: false, reason }. */
Json validate_questions(const Json* raw, const std::optional<std::vector<std::string>>& allowed_evidence);
/** publicQuiz(quiz). */
Json public_quiz(const Json& quiz);
/** validateAttempt(body). */
Json validate_attempt(const Json* body);
/** scoreAttempt(quiz, answers). */
Json score_attempt(const Json& quiz, const Json& answers);

// ---- quiz-selection.mjs ----

/** Date.parse for the ISO forms the records hold (YYYY-MM-DD, and date-times with Z or ±HH:MM). */
std::optional<double> parse_time(std::string_view text);
/** jstDate(now). */
std::string jst_date(double now_ms);
/**
 * isQuizDate(value). Node throws a RangeError for a month outside 1-12 or a day over 31 (an invalid
 * Date); here every date that is not on the calendar is simply not a quiz date.
 */
bool is_quiz_date(const Json* value);
/** dayNumber(date). Throws TypeError for a date that is not a quiz date. */
double day_number(const std::string& date);
/** dailyRepositoryOrder(repositories, date). */
Json daily_repository_order(const Json& repositories, const std::string& date);
/** pickFeatureDocs(paths, date, maximum). A JS index outside the array reads "undefined". */
std::vector<std::string> pick_feature_docs(const std::vector<std::string>& paths, const std::string& date,
                                           std::size_t maximum = kMaxFeatureDocs);
std::string merge_quiz_id(const Json& pull_request);
std::string daily_quiz_id(const std::string& date);
/** isMergeQuizSubject(pullRequest, { since }). */
bool is_merge_quiz_subject(const Json* pull_request, const std::string& since = kDefaultQuizSince);
/** mergeQuizCandidates(pullRequests, { since, existingIds, limit }). */
Json merge_quiz_candidates(const Json& pull_requests, const std::string& since,
                           const std::vector<std::string>& existing_ids, std::size_t limit = kMaxSweepStarts);

// ---- quiz-material.mjs ----

/** git(cwd, args): trimmed stdout (src/workspace.mjs). Throws on failure. */
using QuizGit = std::function<std::string(const std::string& cwd, const std::vector<std::string>& args)>;
QuizGit default_quiz_git();

/** boundDocuments(documents, budget). */
Json bound_documents(const Json& documents, std::size_t budget = kMaxMaterialChars);
/** collectDailyMaterial({ repository, date, git }): the material, or null. */
Json collect_daily_material(const Json& repository, const std::string& date, const QuizGit& git);
/** collectMergeMaterial({ repository, pullRequest, git }): the material, or null. */
Json collect_merge_material(const Json& repository, const Json& pull_request, const QuizGit& git);
/** evidencePaths(material). */
std::vector<std::string> evidence_paths(const Json& material);

// ---- quiz-prompt.mjs ----

/** quizPrompt(material). */
std::string quiz_prompt(const Json& material);
/** parseQuizReply(text): { title, questions } or null. */
Json parse_quiz_reply(const Json* text);

} // namespace revisor::quiz
