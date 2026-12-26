#include "SimulcastLayerSelector.h"

namespace media
{

std::optional<size_t> SimulcastLayerSelector::SelectLayer(const std::vector<uint32_t>& layer_bps, uint64_t available_bps) const
{
    for(size_t i = layer_bps.size(); i > 0; --i)
    {
        const auto& bps = layer_bps[i - 1];
        if(bps == 0) continue;
        if(bps <= available_bps) return i - 1;
    }
    return std::nullopt;
}

std::optional<size_t> SimulcastLayerSelector::SelectLayer(const std::vector<uint32_t>& layer_bps, uint64_t available_bps, size_t current_layer, uint32_t margin_percent) const
{
    if(current_layer >= layer_bps.size()) return std::nullopt;
    const auto& current_bps = layer_bps[current_layer];
    if(current_bps == 0) return std::nullopt;

    const uint64_t margin_bps = current_bps * margin_percent / 100;
    if(current_bps <= available_bps + margin_bps) return current_layer;

    for(size_t i = current_layer; i > 0; --i)
    {
        const auto& bps = layer_bps[i - 1];
        if(bps == 0) continue;
        uint64_t required_bps = bps;
        if(bps > current_bps)
        {
            required_bps += required_bps * margin_percent / 100;
        }

        if(required_bps <= available_bps)
            return bps;
    }
    return std::nullopt;
}

}