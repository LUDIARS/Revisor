// Domain: remote-publication
// Who follows a merge step by step (spec/interface/local-pr.md, local-pr.merge). Without one a merge does the same.
#pragma once

#include "lapilli/json.hpp"

#include <cstdint>

namespace revisor::merge {

/** In the order a merge takes them. The last two may fail without undoing it. */
enum class MergeStep : std::uint8_t { Turn, Prepare, Reland, Security, Publish, Settle, CheckoutSync, Announce };

/** What a failed publication left on the hosting service, as far as it could be read back. */
enum class PublishEffect : std::uint8_t { None, Committed, Unknown };

/**
 * Called on the merge's thread, in order; must not throw. When the base moved, a merge starts over from Prepare inside
 * its Publish: a step may be reported again after a later one has begun.
 */
class MergeProgress {
public:
    virtual ~MergeProgress() = default;
    /** It is this merge's turn. False gives it up before anything has happened. */
    virtual bool entered() = 0;
    /** The step is done and the next one begins. */
    virtual void passed(MergeStep step, const lapilli::Json& result) = 0;
    /** The step failed and the merge goes on without it. */
    virtual void missed(MergeStep step) = 0;
    /** The publication failed; its exception follows. */
    virtual void publish_failed(PublishEffect effect) = 0;
};

} // namespace revisor::merge
