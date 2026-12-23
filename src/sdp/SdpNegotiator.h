/**
 * @file SdpNegotiator.h
 * @brief Public API and transaction state for SDP offer/answer negotiation.
 */

#ifndef PACKETIA_SDP_NEGOTIATOR_H_
#define PACKETIA_SDP_NEGOTIATOR_H_

#include "SdpMode.h"

namespace sdp
{

/// @brief Identify which side has an outstanding offer, if any.
enum class SdpNegotiationState
{
    Stable, HaveLocalOffer, HaveRemoteOffer
};

/// @brief Stage local and remote descriptions until the caller commits or rolls back.
class SdpNegotiator
{
public:
    /// @brief Start in the stable state with no committed descriptions.
    SdpNegotiator() = default;
    /// @brief Prevent copying a negotiation and its origin sequence.
    SdpNegotiator(const SdpNegotiator&) = delete;
    /// @brief Keep each negotiation bound to its own transaction state.
    SdpNegotiator& operator=(const SdpNegotiator&) = delete;

    /// @brief Prepare a local offer while retaining established media positions.
    bool CreateOffer(const SdpSession& local, SdpSession& offer);

    /// @brief Stage a remote offer after checking the origin and established m-line order.
    bool ApplyOffer(const SdpSession& offer);

    /// @brief Generate a local answer and prepare the effective remote description.
    bool CreateAnswer(const SdpSession& local, SdpSession& answer, bool singleCodecPerMedia = false);

    /// @brief Validate a remote answer against the outstanding local offer.
    bool ApplyAnswer(const SdpSession& answer);

    /// @brief Publish both pending descriptions together if the exchange is complete.
    bool Commit() noexcept;

    /// @brief Discard pending descriptions while retaining the last committed exchange.
    void Rollback() noexcept;
    /// @brief Report the offer state independently of answer readiness.
    SdpNegotiationState State() const noexcept { return state_; }
    /// @brief Check whether a description pair has ever been committed.
    bool HasCurrent() const noexcept { return has_current_; }
    /// @brief Check whether the pending exchange is ready for Commit().
    bool PendingReady() const noexcept { return pending_ready_; }
    /// @brief Return the latest negotiation error recorded by this instance.
    const std::string& LastError() const noexcept { return last_error_; }

    /// @brief Inspect the local description staged for the current exchange.
    const SdpSession& PendingLocal() const noexcept { return pending_.local; }
    /// @brief Inspect the remote description staged for the current exchange.
    const SdpSession& PendingRemote() const noexcept { return pending_.remote; }
    /// @brief Return the last committed local description.
    const SdpSession& CurrentLocal() const noexcept { return current_.local; }
    /// @brief Return the last committed remote description.
    const SdpSession& CurrentRemote() const noexcept { return current_.remote; }

private:
    /// @brief Record a failure reason and return false to the caller.
    bool Reject(const std::string& error);
    /// @brief Assign the stable local session ID and reserve the next origin version.
    bool SetLocalOrigin(SdpSession& local);
    SdpNegotiationState state_ = SdpNegotiationState::Stable;
    bool has_current_ = false;
    bool pending_ready_ = false;
    /// @brief Keep both descriptions and the normalized remote SDP used for version checks together.
    struct DescriptionPair
    {
        SdpSession local;
        SdpSession remote;
        // Preserve the normalized wire SDP for origin checks before codec projection.
        std::string remote_sdp;
    };
    DescriptionPair current_, pending_;
    SdpSession wire_offer_;
    std::string local_origin_id_;
    uint64_t next_origin_version_ = 0;
    bool origin_version_exhausted_ = false;
    std::string last_error_;
};

} // namespace sdp

#endif // PACKETIA_SDP_NEGOTIATOR_H_
