// Domain: review-queue-scheduling
// Standalone synthetic contract probe, compiled against Concordia's actual parser.
#include "ana/contract/flow.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace concordia::ana;

Json read_fixture(const char* name) {
    std::ifstream in(name);
    return lapilli::json::parse_strict(std::string(std::istreambuf_iterator<char>(in), {}));
}

int main() {
    auto catalog = parse_catalog(read_fixture("catalog.json"));
    auto flow = parse_flow(read_fixture("flow.json"));
    if (!catalog || !flow) {
        std::cerr << (!catalog ? catalog.error().text() : flow.error().text()) << '\n';
        return 1;
    }
    const auto resolve = [&](std::string_view s) { return catalog->action(s); };
    auto errors = check_flow(*flow, resolve);
    for (const auto& error : errors) std::cerr << error.text() << '\n';
    auto input = read_fixture("input.json");
    if (auto error = check_values(flow->inputs, input, "input")) {
        std::cerr << error->text() << '\n';
        return 1;
    }
    input["head"] = "short";
    if (!check_values(flow->inputs, input, "input")) return 2;
    if (check_flow(*flow, [](std::string_view) -> const Action* { return nullptr; }).empty()) return 3;
    if (!flow->by_person || flow->by_schedule || !flow->on.empty() || flow->publication) return 4;
    auto unapproved = *flow;
    unapproved.states.front().decision.reset();
    if (check_flow(unapproved, resolve).empty()) return 5;
    if (!errors.empty()) return 6;
    std::cout << "Cc ANA flow, catalog, inputs OK; short SHA, missing provider and removed approval rejected\n";
}
