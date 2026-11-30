#pragma once
#include <SDL.h>
extern "C" {
#include <libavutil/pixfmt.h>
}

namespace fog::detail {
inline SDL_YUV_CONVERSION_MODE mediaYuvConversionMode(int colorspace, int range, bool fogHub) noexcept {
    if (range == AVCOL_RANGE_JPEG) return SDL_YUV_CONVERSION_JPEG;
    if (colorspace == AVCOL_SPC_BT709) return SDL_YUV_CONVERSION_BT709;
    if (colorspace == AVCOL_SPC_BT470BG || colorspace == AVCOL_SPC_SMPTE170M) return SDL_YUV_CONVERSION_BT601;
    // Moonlight requests Rec.709 at stream negotiation. MTS has no equivalent
    // validated contract, so unspecified or unsupported metadata stays automatic.
    if (fogHub && colorspace == AVCOL_SPC_UNSPECIFIED) return SDL_YUV_CONVERSION_BT709;
    return SDL_YUV_CONVERSION_AUTOMATIC;
}
}
