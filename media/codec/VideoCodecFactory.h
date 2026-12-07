#pragma once

#include "IVideoCodec.h"

namespace media::codec
{


class VideoCodecFactory
{
public:
    static std::vector<VideoCodecCapability> Capabilities();
    static std::unique_ptr<IVideoDecoder> CreateDecoder(const VideoDecoderConfig& config, const BackendRequest& request, CodecError& error);
    static std::unique_ptr<IVideoEncoder> CreateEncoder(const VideoEncoderConfig& config, const BackendRequest& request, CodecError& error);
    static std::unique_ptr<IVideoFrameScaler> CreateScaler(int width, int height, CodecError& error);
};

} // namespace media::codec
