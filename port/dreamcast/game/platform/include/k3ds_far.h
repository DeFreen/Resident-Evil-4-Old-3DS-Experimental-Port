#pragma once
// 3DS (v96) draw distance for whole model parts: the part's origin in view space (modelview row 2, column 3) is
// more than the draw distance (plus 3 m for the part's own size) in front of the camera. Nothing is drawn there
// but the fog colour (kos3ds pvr.cpp sets the fog to end at the draw distance).
#if defined(__arm__)
extern "C" float k3ds_draw_far;
extern "C" int k3ds_far_cull;
static inline bool k3ds_part_far(const Re4dcModelPart* p)
{
    return p && k3ds_far_cull && k3ds_draw_far > 0.0f && -p->modelview[11] > k3ds_draw_far + 3000.0f;
}
#endif
