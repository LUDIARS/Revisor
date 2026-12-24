// Domain: review-ui
// The UI pages of src/ui-server.mjs (PAGES), embedded from the Node renderers by
// native/scripts/gen-ui-pages.mjs. The session token goes where the generator put its placeholder.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace revisor::server {

/** The page for a pathname of PAGES ("/", "/dashboard", ...) with the session token, or nullopt. */
std::optional<std::string> render_embedded_page(std::string_view pathname, std::string_view session_token);

}  // namespace revisor::server
