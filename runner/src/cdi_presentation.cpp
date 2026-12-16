/* Thin C binding over the pinned recomp-presentation-core layout header. */
#include "cdi_presentation.h"

#include <retro_presentation/layout.hpp>

namespace rp = retro::presentation;

static CdiPresentationLayout from_core(const rp::PresentationLayout &layout) {
    return {layout.x, layout.y, layout.width, layout.height, layout.integer_scale};
}

static rp::PresentationLayout to_core(const CdiPresentationLayout &layout) {
    rp::PresentationLayout result;
    result.x = layout.x;
    result.y = layout.y;
    result.width = layout.width;
    result.height = layout.height;
    result.integer_scale = layout.integer_scale;
    return result;
}

extern "C" CdiPresentationLayout cdi_presentation_fit(int drawable_width, int drawable_height,
                                                      int logical_width, int logical_height) {
    return from_core(rp::compute_adaptive_presentation_layout(
        drawable_width, drawable_height, logical_width, logical_height));
}

extern "C" int cdi_presentation_point_to_logical(const CdiPresentationLayout *layout,
                                                 int logical_width, int logical_height,
                                                 float drawable_x, float drawable_y,
                                                 float *logical_x, float *logical_y) {
    if (!layout) return 0;
    return rp::presentation_point_to_logical(to_core(*layout), logical_width, logical_height,
                                             drawable_x, drawable_y, logical_x, logical_y) ? 1 : 0;
}
