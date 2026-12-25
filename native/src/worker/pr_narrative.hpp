// Domain: review-plan
// The title and explanation of a pull request, kept in step with its diff: src/pr-narrative.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/plan_advisor.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

std::string narrative_prompt(const Json* pull_request, const Json* commit_subjects, const Json* diff_text);
/** sanitizeTitle(value): the string or null. */
Json sanitize_title(const Json* value);
Json sanitize_explanation(const Json* value);
/** parseNarrative(text): { title, explanation } or null. */
Json parse_narrative(const Json* text);
/** applyNarrativeToBody(body, { explanation, previousTitle }). */
std::string apply_narrative_to_body(const Json* body, const Json* explanation, const Json* previous_title);
/** reconcileNarrative({ pullRequest, commitSubjects, diffText, reviewer, cwd, review }): { title, body } or null. */
Json reconcile_narrative(const Json* pull_request, const Json* commit_subjects, const Json* diff_text, const Json* reviewer,
                         const Json* cwd, const ReviewCall& review);
using CommitSubjectsLoader = std::function<Json(const std::string& cwd, const Json& merge_base)>;
CommitSubjectsLoader default_commit_subjects_loader();
/** reconcileNarrativeForReview(input): input { request, diffText, leakage, reviewer, cwd, mergeBase, enabled }. */
Json reconcile_narrative_for_review(const Json& input, const ReviewCall& review,
                                    const std::function<void(const Json&)>* on_reconciled,
                                    const CommitSubjectsLoader& load_commit_subjects);

} // namespace revisor::worker
