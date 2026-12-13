// kos3ds: PVR textures (twiddled / VQ / paletted, in the emulated PVR RAM) decoded to PICA200 textures.
#pragma once
#include <citro3d.h>
#include <stdint.h>
#include "scene.h"

void k3ds_tex_init(void);
void k3ds_tex_frame(uint32_t frame);
// tcw: texture control word (header word 3); tsp: TSP word (header word 2, size / filter / wrap bits).
const C3D_Tex* k3ds_tex_get(uint32_t tcw, uint32_t tsp, const Scene& s);
extern bool k3ds_tex_deferred;
