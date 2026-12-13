// kos3ds: one captured Tile Accelerator scene, handed from pvr.cpp to render.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>

struct Scene {
    uint8_t* data;          // the TA stream: 32-byte parameter blocks, as the SH-4 sent them
    size_t bytes;
    int w, h;               // the console framebuffer the coordinates address
    float bg[3];
    uint32_t pal_format;    // PVR_PALETTE_CFG
    uint32_t pt_alpha_ref;
    uint32_t palette[1024];
    uint32_t fog_color, fog_density;
    uint32_t fog_table[128];
    uint32_t frame;
};

#ifdef __cplusplus
extern "C" {
#endif
Scene* k3ds_scene_take(void);
void k3ds_scene_done(Scene* s, uint64_t render_us);
uint32_t k3ds_vram_gen(uint32_t offset, uint32_t bytes);
#ifdef __cplusplus
}
#endif
