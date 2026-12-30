// Domain: persistent-review-state
// Which environment a child gets: src/db-credentials.mjs, src/db-access-boundary.mjs and
// src/test-environment.mjs.
#pragma once

#include "lapilli/process.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace revisor::worker {

using EnvList = lapilli::process::EnvList;

/** adoptDbCredentials: take the DB / KVS URLs out of `env` and hold them in this process. */
void adopt_db_credentials(EnvList& env);
void forget_db_credentials();
std::optional<std::string> db_credential(std::string_view name, const EnvList& env);
EnvList without_db_credentials(const EnvList& env);
EnvList test_database_environment(const EnvList& env);
EnvList worker_credential_environment(const EnvList& env);
EnvList without_db_access(const EnvList& env);
/** registeredTestEnvironment of src/test-environment.mjs. */
EnvList registered_test_environment(const EnvList& env);
/** { ...left, ...right } over two environments. */
EnvList spread_env(const EnvList& left, const EnvList& right);

} // namespace revisor::worker
