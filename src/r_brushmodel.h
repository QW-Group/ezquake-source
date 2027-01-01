/*
Copyright (C) 2018 ezQuake team

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
*/

#ifndef R_BRUSHMODEL_HEADER
#define R_BRUSHMODEL_HEADER

#include "r_buffers.h"
#include "r_framestats.h"

qbool R_PointIsUnderwater(vec3_t point);

void GLC_StateBeginWaterSurfaces(void);
void GLC_StateBeginAlphaChain(void);
void GLC_StateBeginAlphaChainSurface(msurface_t* s);

// gl_rsurf.c
void GLC_EmitDetailPolys_GLSL(void);
void GLC_EmitDetailPolys(qbool use_vbo);
void R_BrushModelDrawEntity(entity_t *e);
void R_DrawWorld(void);
void GLC_DrawAlphaChain(msurface_t* alphachain, frameStatsPolyType polyType);

// gl_warp.c
void R_TurbSurfacesSubdivide(msurface_t *fa);
void R_SkySurfacesBuildPolys(msurface_t *fa);
void R_InitSky(texture_t *mt);	// called at level load
void R_DrawSky(void);
qbool R_DrawWorldOutlines(void);
float R_TurbTextureAlpha(texture_t* texture);

// internal
#define CHAIN_SURF_B2F(surf, chain) 			\
	{											\
		(surf)->texturechain = (chain);			\
		(chain) = (surf);						\
	}
void chain_surfaces_simple(msurface_t** chain_head, msurface_t* surf);
void chain_surfaces_simple_drawflat(msurface_t** chain_head, msurface_t* surf);
void chain_surfaces_by_lightmap(msurface_t** chain_head, msurface_t* surf);
extern unsigned int* modelIndexes;
extern unsigned int modelIndexMaximum;
void R_ClearBrushModels(void);
model_t *R_BrushModelAt(int index);
void R_BrushModelNewMap(qbool vid_restart);
void R_BrushModelCreateVBO(void);
// Grow CPU index storage for the surfaces actually submitted this frame.
void R_BrushModelEnsureIndexCapacity(size_t required);

#define BRUSHMODEL_MAX_SURFACE_EXTENTS +999999999
#define BRUSHMODEL_MIN_SURFACE_EXTENTS -999999999

#endif // R_BRUSHMODEL_HEADER
