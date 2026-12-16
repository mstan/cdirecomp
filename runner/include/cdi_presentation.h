/* C view of recomp-presentation-core's layout.hpp for the SDL frontend.
 * Geometry only: no renderer, window, guest frame or pacing state. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CdiPresentationLayout {
    int x, y, width, height;
    int integer_scale; /* >0 when the destination is a whole-pixel multiple */
} CdiPresentationLayout;

/* Largest destination with the logical aspect inside the drawable, rounded
 * to physical pixels (compute_adaptive_presentation_layout). */
CdiPresentationLayout cdi_presentation_fit(int drawable_width, int drawable_height,
                                           int logical_width, int logical_height);

/* Drawable pixel -> continuous logical coordinate inside `layout`
 * (presentation_point_to_logical). Returns nonzero inside the image. */
int cdi_presentation_point_to_logical(const CdiPresentationLayout *layout,
                                      int logical_width, int logical_height,
                                      float drawable_x, float drawable_y,
                                      float *logical_x, float *logical_y);

#ifdef __cplusplus
}
#endif
