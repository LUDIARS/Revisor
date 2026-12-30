// Domain: ui-http-boundary
#include "common/js_value.hpp"
#include "logic/host_policy.hpp"

#include "lapilli/test/check.hpp"

#include <optional>
#include <string>

using namespace revisor::logic;

LAPILLI_TEST("hostName canonicalises like new URL") {
    LAPILLI_CHECK_EQ(host_name(" LocalHost:4240 "), std::string("localhost"));
    LAPILLI_CHECK_EQ(host_name("127.1"), std::string("127.0.0.1"));
    LAPILLI_CHECK_EQ(host_name("example.com."), std::string("example.com"));
    LAPILLI_CHECK_EQ(host_name("a/b"), std::string(""));
    LAPILLI_CHECK_EQ(host_name("http://x"), std::string(""));
    LAPILLI_CHECK_EQ(host_name("*"), std::string(""));
}

LAPILLI_TEST("what a page of another site sent is told from what the page itself, a service or the CLI sent") {
    const std::string host = "127.0.0.1:4240";
    LAPILLI_CHECK(!is_cross_site_request(std::nullopt, std::nullopt, host));
    LAPILLI_CHECK(!is_cross_site_request("none", std::nullopt, host));
    LAPILLI_CHECK(!is_cross_site_request("same-origin", "http://127.0.0.1:4240", host));
    LAPILLI_CHECK(is_cross_site_request("cross-site", std::nullopt, host));
    LAPILLI_CHECK(is_cross_site_request("same-site", std::nullopt, host));
    LAPILLI_CHECK(is_cross_site_request(std::nullopt, "http://127.0.0.1:9999", host));
    LAPILLI_CHECK(is_cross_site_request(std::nullopt, "null", host));
}

LAPILLI_TEST("loopback and allowed hosts") {
    LAPILLI_CHECK(is_loopback_host("[::1]:80"));
    LAPILLI_CHECK(is_loopback_address("::ffff:127.0.0.2"));
    LAPILLI_CHECK(!is_loopback_address("10.0.0.1"));
    LAPILLI_CHECK(is_allowed_host("dev-pc:4240", {"dev-pc"}));
    LAPILLI_CHECK(!is_allowed_host("other", {"dev-pc"}));
    const auto hosts = normalize_allowed_hosts({"A.example", "a.example.", "b"});
    LAPILLI_CHECK_EQ(hosts.size(), std::size_t{2});
    LAPILLI_CHECK_THROWS(normalize_allowed_hosts({"bad host"}));
}
