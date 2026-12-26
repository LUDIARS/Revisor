// Domain: review-ui
#include "server/ui_pages.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using revisor::server::render_embedded_page;

LAPILLI_TEST("embedded pages carry the session token where the Node page puts it") {
    const auto board = render_embedded_page("/", "tok_EN-1");
    LAPILLI_CHECK(board.has_value());
    LAPILLI_CHECK(board->find("<script nonce=\"tok_EN-1\">") != std::string::npos);
    LAPILLI_CHECK(board->find("const sessionToken = \"tok_EN-1\";") != std::string::npos);
    LAPILLI_CHECK(board->find("RevisorSessionTokenPlaceholder") == std::string::npos);
    for (const char* pathname : {"/dashboard", "/releases", "/settings", "/quizzes"}) {
        const auto page = render_embedded_page(pathname, "t");
        LAPILLI_CHECK(page.has_value());
        LAPILLI_CHECK(page->rfind("<!doctype html>", 0) == 0 || page->rfind("<!DOCTYPE html>", 0) == 0);
    }
}

LAPILLI_TEST("paths outside PAGES have no page") {
    LAPILLI_CHECK(!render_embedded_page("/api/state", "t").has_value());
    LAPILLI_CHECK(!render_embedded_page("/dashboard/", "t").has_value());
}
