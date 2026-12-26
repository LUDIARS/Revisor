// Domain: ui-http-boundary
// The request-body checks of src/server-cli-contracts.mjs (the CLI / hook API) and
// src/release-contracts.mjs (manual release, version initialisation). Each throws an Error
// (js::ThrownError "Error" or RevisorError) whose message the route answers with 400.
#pragma once

#include "lapilli/json.hpp"

namespace revisor::server {

using lapilli::Json;

/** validateMergeOptions(body) -> { deferPush } */
Json validate_merge_options(const Json* body);
/** validateBypassMerge(body) -> { reason, deferPush } */
Json validate_bypass_merge(const Json* body);
/** validateForceRetry(body) -> { fastLane } */
Json validate_force_retry(const Json* body);
/** validateBypassReviewed(body) -> { note } */
Json validate_bypass_reviewed(const Json* body);
/** validateWorkflowChange(body) -> { workflow } */
Json validate_workflow_change(const Json* body);
/** validatePublishPending(body) -> { repository } */
Json validate_publish_pending(const Json* body);
/** validatePushGuardRecord(body) -> the record */
Json validate_push_guard_record(const Json* body);
/** validateHandoffCreation(body) -> { handoff, sessionId, digest, now } */
Json validate_handoff_creation(const Json* body);
/** validateHandoffTransition(body) -> { from, to, detail, now } */
Json validate_handoff_transition(const Json* body);

/** validateVersionInitialization(value) -> { version } */
Json validate_version_initialization(const Json* value);
/** validateManualRelease(value) -> { kind, expectedVersion, title, notes[, githubRelease] } */
Json validate_manual_release(const Json* value);

} // namespace revisor::server
