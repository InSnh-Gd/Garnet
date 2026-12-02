/*
 * garnet_texdesc.h - Clean-room compatibility shim delegating to core/gm_texture_format.h.
 */
#ifndef GARNET_TEXDESC_H
#define GARNET_TEXDESC_H

#include "core/gm_texture_format.h"

#define RDNA4TD_MTL_1D        GM_TEX_1D
#define RDNA4TD_MTL_1DARRAY   GM_TEX_1D_ARRAY
#define RDNA4TD_MTL_2D        GM_TEX_2D
#define RDNA4TD_MTL_2DARRAY   GM_TEX_2D_ARRAY
#define RDNA4TD_MTL_2DMS      GM_TEX_2D_MS
#define RDNA4TD_MTL_CUBE      GM_TEX_CUBE
#define RDNA4TD_MTL_CUBEARRAY GM_TEX_CUBE_ARRAY
#define RDNA4TD_MTL_3D        GM_TEX_3D
#define RDNA4TD_MTL_2DMSARRAY GM_TEX_2D_MS_ARR
#define RDNA4TD_MTL_BUFFER    GM_TEX_BUFFER
#define RDNA4TD_CUBE_FACES    6u
#define RDNA4TD_K_2D          2u
#define RDNA4TD_K_3D          3u

#endif /* GARNET_TEXDESC_H */
