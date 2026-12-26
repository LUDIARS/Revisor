// Domain: review-ui
#include "server/ui_pages.hpp"

#include <cstddef>
#include <iterator>

namespace revisor::server {
namespace {
#include "server/ui_pages.inc"
}  // namespace

std::optional<std::string> render_embedded_page(std::string_view pathname, std::string_view session_token) {
    for (const EmbeddedPage& page : kPages) {
        if (page.pathname != pathname) continue;
        std::string html;
        for (std::size_t index = 0; index < page.count; ++index) html.append(page.pieces[index]);
        std::string rendered;
        rendered.reserve(html.size() + 4 * session_token.size());
        std::size_t start = 0;
        for (std::size_t found = html.find(kPagePlaceholder); found != std::string::npos;
             found = html.find(kPagePlaceholder, start)) {
            rendered.append(html, start, found - start);
            rendered.append(session_token);
            start = found + kPagePlaceholder.size();
        }
        rendered.append(html, start, std::string::npos);
        return rendered;
    }
    return std::nullopt;
}

}  // namespace revisor::server
