#ifndef _SIMULCAST_LAYER_SELECTOR_H_
#define _SIMULCAST_LAYER_SELECTOR_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace media
{

class SimulcastLayerSelector
{
public:
    /**
     * @brief 根据可用带宽选择最高可转发的编码层
     * @param layer_bps 各编码层码率，按清晰度从低到高排列
     * @param available_bps 当前可用带宽
     * @return 编码层索引，无合适层时返回 std::nullopt
     */
    std::optional<size_t> SelectLayer(const std::vector<uint32_t>& layer_bps, uint64_t available_bps) const;

    std::optional<size_t> SelectLayer(const std::vector<uint32_t>& layer_bps, uint64_t available_bps, size_t current_layer, uint32_t margin_percent = 20) const;
};


}

#endif /* _SIMULCAST_LAYER_SELECTOR_H_ */