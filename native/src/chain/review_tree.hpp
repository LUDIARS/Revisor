// Domain: review-chain
// The unit tree of one review (spec/interface/local-pr.md, 「審査の単位」), built from the facts of its journal.
// The same facts give the same tree, with the same unit numbers and the same seq.
#pragma once

#include "chain/review_journal.hpp"

#include <portus/chain_tree.hpp>

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace revisor::chain {

/** A value of the state DB as Portus carries it. */
portus::Json to_portus(const Json& value);

/** Thread-safety: not thread-safe, like the tree it works on. */
class ReviewTree {
public:
    ReviewTree() = default;
    /** `root` is the unit the review stands under; empty for the root of the chain. */
    explicit ReviewTree(std::string root) : root_(std::move(root)) {}
    /** Applies one fact, at the time it was written. A fact the tree has no place for (a stage that runs again) is dropped. */
    void apply(portus::ChainTree& tree, const ReviewFact& fact);

private:
    const std::string& root(const portus::ChainTree& tree) const { return root_.empty() ? tree.call() : root_; }
    struct Unit {
        std::string step;
        std::string unit;
    };
    const std::string* unit_of(std::string_view step) const;
    portus::UnitStatus status_of(const portus::ChainTree& tree, std::string_view step) const;
    void place(portus::ChainTree& tree, std::string_view step, bool start, std::int64_t now_ms);
    void begin(portus::ChainTree& tree, std::string_view step, std::int64_t now_ms);
    void end(portus::ChainTree& tree, std::string_view step, const Json& result, portus::UnitEffect effect, std::int64_t now_ms);
    void end_running(portus::ChainTree& tree, std::int64_t now_ms);
    void settle(portus::ChainTree& tree, const Json& body, std::int64_t now_ms);
    void fail(portus::ChainTree& tree, std::int64_t now_ms);
    void supersede(portus::ChainTree& tree, std::int64_t now_ms);

    std::string root_;
    std::vector<Unit> units_; // in the order they were added: a parent comes before its children
};

} // namespace revisor::chain
