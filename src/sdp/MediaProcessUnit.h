/**
 * @file MediaProcessUnit.h
 * @brief Per-media processing units for one offer/answer exchange.
 */

#pragma once

#include "SdpMode.h"
#include <memory>

namespace sdp::negotiation
{
/// @brief Process one capability for a single m-line and transaction.
/// Both roles read the offer and apply the answer. Only the answerer negotiates and fills the draft.
class IMediaProcessUnit
{
public:
    /// @brief Release state owned by this unit when the transaction ends.
    virtual ~IMediaProcessUnit() = default;
    /// @brief Read the parameters offered for this media section.
    virtual bool ReadSdp(const SdpMedia& offer, std::string& error) = 0;
    /// @brief Match local capabilities against the offer and the draft built by earlier units.
    virtual bool Negotiate(const SdpMedia& capability, const SdpMedia& draft, std::string& error) = 0;
    /// @brief Write the selected parameters into the draft answer.
    virtual void FillSdp(SdpMedia& draft) const = 0;

    /// @brief Validate the answer and project its parameters into the pending offer.
    /// The caller commits the resulting description separately.
    virtual bool Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const = 0;
};

/// @brief Run the units for one m-line in dependency order.
class MediaProcess
{
public:
    /// @brief Create a fresh chain with the requested codec selection policy.
    explicit MediaProcess(bool singleCodec);
    /// @brief Pass the same offered media section to every unit.
    bool ReadSdp(const SdpMedia& offer, std::string& error);
    /// @brief Build the draft incrementally and stop if no codec matches.
    bool BuildAnswer(const SdpMedia& capability, SdpMedia& draft, std::string& error);
    /// @brief Check the final answer and update the pending offer-side description.
    bool Apply(const SdpMedia& answer, SdpMedia& effectiveOffer, std::string& error) const;

private:
    std::vector<std::unique_ptr<IMediaProcessUnit>> units_;
};
} // namespace sdp::negotiation
