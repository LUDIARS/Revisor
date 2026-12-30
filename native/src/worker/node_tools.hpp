// Domain: review-gate
// Where the Node tools are: Node itself, Revisor's Node sources and the Anatomia command.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

using lapilli::Json;

/** The program that runs Node tools (Augur, Anatomia, the bridges), Node's process.execPath:
 *  REVISOR_NODE of this process, else `node` on PATH. */
std::string node_program();
/** The Revisor checkout whose Node sources the bridges load: REVISOR_NODE_ROOT of this process, else
 *  the nearest directory above this executable whose package.json names @ludiars/revisor. */
std::string node_root();
/** resolveAnatomiaCli(anatomiaFolder): <folder>/bin/anatomia.mjs. Throws when unset or missing. */
std::string resolve_anatomia_cli(const Json& anatomia_folder);

} // namespace revisor::worker
