/*
Copyright (C) 1996-1997 Id Software, Inc.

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

#include "quakedef.h"
#include <limits.h>
#include "gl_model.h"
#include "r_vao.h"
#include "r_renderer.h"
#include "r_state.h"
#include "tr_types.h"
#include "rulesets.h"
#include "r_trace.h"
#include "r_matrix.h"
#include "r_brushmodel.h"
#include "r_lightmaps.h"
#include "r_lighting.h"
#include "glc_state.h"
#ifdef RENDERER_OPTION_MODERN_OPENGL
#include "glm_local.h"
#include "glm_brushmodel.h"
#endif

unsigned int* modelIndexes;
unsigned int modelIndexMaximum;

// Keep the usual reserve, growing only for scenes that actually need more indices.
void R_BrushModelEnsureIndexCapacity(size_t required)
{
	size_t capacity;
	const size_t maximum = INT_MAX / sizeof(*modelIndexes);

	if (required <= modelIndexMaximum) {
		return;
	}
	if (required > maximum) {
		Host_Error("Brush model index buffer is too large");
	}
	capacity = max((size_t)modelIndexMaximum, 1024U);
	while (capacity < required) {
		capacity = min(capacity * 2, maximum);
	}
	modelIndexes = Q_realloc(modelIndexes, capacity * sizeof(*modelIndexes));
	modelIndexMaximum = (unsigned int)capacity;
}

static int R_BrushModelMeasureVBOSize(model_t* m);
static int R_BrushModelPopulateVBO(model_t* m, void* vbo_buffer, int vbo_pos);
void R_BrushModelClearTextureChains(model_t *clmodel);

static int R_BrushModelMeasureIndexSize(model_t* m)
{
	int j, total_surf_verts = 0, total_surfaces = 0;

	for (j = 0; j < m->nummodelsurfaces; ++j) {
		msurface_t* surf = m->surfaces + m->firstmodelsurface + j;
		glpoly_t* poly;

		for (poly = surf->polys; poly; poly = poly->next) {
			total_surf_verts += poly->numverts;
			++total_surfaces;
		}
	}

	if (total_surf_verts <= 0 || total_surfaces < 1) {
		return 0;
	}

	// Every vert in every surface, + surface terminator
	return (total_surf_verts)+(total_surfaces - 1);
}

// Keep each model once for the lifetime of the map, even if a server slot
// is reused. Its polygons, atlas space and texture arrays all live that long.
static model_t *brush_models[MAX_MODELS];
static int brush_model_count;
static int prepared_count;

static void R_ListBrushModel(model_t *mod)
{
	int i;

	if (!mod || mod->type != mod_brush || mod->needload) {
		return;
	}
	for (i = 0; i < brush_model_count; ++i) {
		if (brush_models[i] == mod) {
			return;
		}
	}
	if (brush_model_count >= MAX_MODELS) {
		Host_Error("Too many brush models");
	}
	// CSQC can draw a reused model before the next frame imports its textures.
	// Don't let a sprite array from the previous map bypass the pending BSP.
	memset(mod->simpletexture_array, 0, sizeof(mod->simpletexture_array));
	brush_models[brush_model_count++] = mod;
}

void R_ClearBrushModels(void)
{
	brush_model_count = prepared_count = 0;
}

model_t *R_BrushModelAt(int index)
{
	return index >= 0 && index < brush_model_count ? brush_models[index] : NULL;
}

void R_BrushModelNewMap(qbool vid_restart)
{
	int i;

	if (!vid_restart) {
		R_ClearBrushModels();
	}
	if (!cl.worldmodel) {
		return;
	}
	for (i = 1; i < MAX_MODELS; ++i) {
		R_ListBrushModel(cl.model_precache[i]);
	}
	for (i = 0; i < MAX_VWEP_MODELS; ++i) {
		R_ListBrushModel(cl.vw_model_precache[i]);
	}
	r_framecount = 1;		// no dlightcache
	R_BuildLightmaps(brush_models, brush_model_count, false);
	prepared_count = brush_model_count;
}

void R_BrushModelListedLate(model_t *mod)
{
	if (mod && !mod->isworldmodel && mod->name[0] != '*') {
		R_ListBrushModel(mod);
	}
}

// Batch all arrivals before the first draw. Only the shared vertex buffer
// needs the old geometry again, the atlas and material arrays can grow.
void R_BrushModelBuffersFrame(void)
{
	model_t **models = brush_models + prepared_count;
	int count = brush_model_count - prepared_count;

	if (!count || !prepared_count || !cl.worldmodel || cl.worldmodel->needload || cls.state < ca_onserver) {
		return;
	}
	if (R_LightmapsFit(models, count)) {
		R_BuildLightmaps(models, count, true);
	}
	else {
		// Larger lightmaps move every surface, so start over with all models.
		R_BuildLightmaps(brush_models, brush_model_count, false);
	}
#ifdef RENDERER_OPTION_MODERN_OPENGL
	if (R_UseModernOpenGL()) {
		GLM_BuildLateTextureArrays(models, count);
	}
#endif
	if (buffers.supported) {
		R_BrushModelCreateVBO();
#ifdef RENDERER_OPTION_MODERN_OPENGL
		if (R_UseModernOpenGL()) {
			GLM_BindBrushModelBuffers();
		}
#endif
	}
	prepared_count = brush_model_count;
}

void R_BrushModelCreateVBO(void)
{
	int i;
	size_t size = 0;
	int position = 0;
	size_t indexes = 0;
	int max_entity_indexes = 0;
	void* buffer = NULL;
	size_t vertex_size = R_UseModernOpenGL() ? sizeof(vbo_world_vert_t) : sizeof(glc_vbo_world_vert_t);
	int buffer_size;

	for (i = 0; i < brush_model_count; ++i) {
		model_t *mod = brush_models[i];
		int index_count;

		// A BSP without a texture table has no materials to put in the VBO.
		if (!mod->numtextures) {
			continue;
		}
		index_count = R_BrushModelMeasureIndexSize(mod);
		size += R_BrushModelMeasureVBOSize(mod);
		if (mod->isworldmodel) {
			indexes += index_count;
		}
		else {
			max_entity_indexes = max(max_entity_indexes, index_count);
		}
	}

	// One large external BSP need not reserve space for thousands of copies.
	// GLM grows the buffer on submission and GLC flushes full batches.
	indexes += max_entity_indexes;
	if (indexes > INT_MAX / sizeof(modelIndexes[0])) {
		Host_Error("Brush model index buffer is too large");
	}

	// The brush VAO is rebuilt even when the existing index buffer fits.
	R_BindVertexArray(vao_none);
	if (!R_BufferReferenceIsValid(r_buffer_brushmodel_index_data) || indexes > buffers.Size(r_buffer_brushmodel_index_data) / sizeof(modelIndexes[0])) {
		Q_free(modelIndexes);
		modelIndexMaximum = (unsigned int)indexes;
		modelIndexes = Q_malloc(sizeof(*modelIndexes) * modelIndexMaximum);

		if (R_BufferReferenceIsValid(r_buffer_brushmodel_index_data)) {
			buffers.Resize(r_buffer_brushmodel_index_data, modelIndexMaximum * sizeof(modelIndexes[0]), NULL);
		}
		else {
			buffers.Create(r_buffer_brushmodel_index_data, buffertype_index, "brushmodel-elements", modelIndexMaximum * sizeof(modelIndexes[0]), NULL, bufferusage_once_per_frame);
		}
	}

	// Create vbo buffer
	if (size > INT_MAX / vertex_size) {
		Host_Error("Brush model vertex buffer is too large");
	}
	buffer_size = (int)(size * vertex_size);
	buffer = Q_malloc(buffer_size);

	for (i = 0; i < brush_model_count; ++i) {
		if (brush_models[i]->numtextures) {
			position = R_BrushModelPopulateVBO(brush_models[i], buffer, position);
		}
	}

	// Copy VBO buffer across
	buffers.Create(r_buffer_brushmodel_vertex_data, buffertype_vertex, "brushmodel-vbo", buffer_size, buffer, bufferusage_reuse_many_frames);

	Q_free(buffer);
}

static int R_BrushModelMeasureVBOSize(model_t* m)
{
	int j, total_surf_verts = 0, total_surfaces = 0;

	for (j = 0; j < m->nummodelsurfaces; ++j) {
		msurface_t* surf = m->surfaces + m->firstmodelsurface + j;
		glpoly_t* poly;

		if (!(surf->flags & (SURF_DRAWTURB | SURF_DRAWSKY))) {
			if (surf->texinfo->flags & TEX_SPECIAL) {
				continue;
			}
		}
		if (!m->textures[surf->texinfo->miptex]) {
			continue;
		}

		for (poly = surf->polys; poly; poly = poly->next) {
			total_surf_verts += poly->numverts;
			++total_surfaces;
		}
	}

	if (total_surf_verts <= 0 || total_surfaces < 1) {
		return 0;
	}

	return (total_surf_verts);// +2 * (total_surfaces - 1));
}

// Create VBO, ordering by texture array
static int R_BrushModelPopulateVBO(model_t* m, void* vbo_buffer, int vbo_pos)
{
	int i, j;
	int* first_surf = Q_malloc(m->numtextures * sizeof(int));
	int* next_surf = Q_malloc(m->nummodelsurfaces * sizeof(int));

	// Chain surfaces by texture, to avoid scanning them all per texture
	memset(first_surf, -1, m->numtextures * sizeof(int));
	for (j = m->nummodelsurfaces - 1; j >= 0; --j) {
		int miptex = m->surfaces[m->firstmodelsurface + j].texinfo->miptex;

		if (miptex >= 0 && miptex < m->numtextures) {
			next_surf[j] = first_surf[miptex];
			first_surf[miptex] = j;
		}
	}

	// Order vertices in the VBO by texture & lightmap
	for (i = 0; i < m->numtextures; ++i) {
		qbool has_fb = false, has_luma = false;

		if (!m->textures[i]) {
			continue;
		}

		has_fb = R_TextureReferenceIsValid(m->textures[i]->fb_texturenum);
		has_luma = has_fb & m->textures[i]->isLumaTexture;
		for (j = first_surf[i]; j >= 0; j = next_surf[j]) {
			msurface_t* surf = m->surfaces + m->firstmodelsurface + j;
			qbool isTurbOrSky = surf->flags & (SURF_DRAWTURB | SURF_DRAWSKY);
			qbool isLitTurb = surf->texinfo->texture->isLitTurb;
			int lightmap = isTurbOrSky && !isLitTurb ? -1 : surf->lightmaptexturenum;
			glpoly_t* poly;

			// copy verts into buffer (alternate to turn fan into triangle strip)
			for (poly = surf->polys; poly; poly = poly->next) {
				int k = 0;
				int material = i;
				float scaleS = m->textures[i]->gl_texture_scaleS;
				float scaleT = m->textures[i]->gl_texture_scaleT;

				if (!poly->numverts) {
					continue;
				}

				// Store position for drawing individual polys
				poly->vbo_start = vbo_pos;
				for (k = 0; k < poly->numverts; ++k) {
					vbo_pos = renderer.BrushModelCopyVertToBuffer(m, vbo_buffer, vbo_pos, poly->verts[k], lightmap, material, scaleS, scaleT, surf, has_fb, has_luma);
				}

			}
		}
	}

	Q_free(first_surf);
	Q_free(next_surf);
	return vbo_pos;
}

void R_BrushModelFreeMemory(void)
{
	modelIndexMaximum = 0;
	Q_free(modelIndexes);
}

void R_BrushModelDrawEntity(entity_t *e)
{
	int k;
	unsigned int li;
	unsigned int lj;
	vec3_t mins, maxs;
	model_t *clmodel;
	qbool rotated, world_submodel;
	float model_scale;
	float oldMatrix[16];
	extern cvar_t gl_brush_polygonoffset;
	qbool caustics = false;
	extern cvar_t gl_flashblend;
	extern msurface_t* skychain;

	// Get rid of Z-fighting for textures by offsetting the
	// drawing of entity models compared to normal polygons.
	// dimman: disabled for qcon
	qbool polygonOffset = gl_brush_polygonoffset.value > 0 && Ruleset_AllowPolygonOffset(e);

	clmodel = e->model;
	if (!clmodel->nummodelsurfaces || !clmodel->numtextures) {
		return;
	}

	// CSQC can register a model during rendering, after the frame's upload.
	for (k = prepared_count; k < brush_model_count; ++k) {
		if (brush_models[k] == clmodel) {
			return;
		}
	}

	model_scale = R_EntityScale(e);
	if (e->angles[0] || e->angles[1] || e->angles[2]) {
		rotated = true;
		if (R_CullSphere(e->origin, model_scale * clmodel->radius)) {
			return;
		}
	}
	else {
		rotated = false;
		VectorMA(e->origin, model_scale, clmodel->mins, mins);
		VectorMA(e->origin, model_scale, clmodel->maxs, maxs);

		if (R_CullBox(mins, maxs)) {
			return;
		}
	}

	R_TraceEnterRegion(va("%s(%s)", __func__, e->model->name), true);

	VectorSubtract(r_refdef.vieworg, e->origin, modelorg);
	if (rotated) {
		vec3_t	temp;
		vec3_t	forward, right, up;

		VectorCopy(modelorg, temp);
		AngleVectors(e->angles, forward, right, up);
		modelorg[0] = DotProduct(temp, forward);
		modelorg[1] = -DotProduct(temp, right);
		modelorg[2] = DotProduct(temp, up);
	}
	if (model_scale != 1) {
		// modelorg is the view origin in model space, undo the uniform scale
		VectorScale(modelorg, 1.0f / model_scale, modelorg);
	}

	// calculate dynamic lighting for bmodel if it's an inline model of the
	// world, which shares the world's surfaces and nodes: R_MarkLights marks
	// the world's surfaces. Any other brush model is instanced, whatever its
	// first surface. A submodel whose head node is the node count has no
	// nodes to mark.
	world_submodel = clmodel->firstmodelsurface && clmodel->surfaces == cl.worldmodel->surfaces;
	if (world_submodel && clmodel->firstnode < clmodel->numnodes) {
		for (li = 0; li < MAX_DLIGHTS / 32; li++) {
			if (cl_dlight_active[li]) {
				for (lj = 0; lj < 32; lj++) {
					if ((cl_dlight_active[li] & (1u << lj)) && li * 32 + lj < MAX_DLIGHTS) {
						k = li * 32 + lj;

						if (!gl_flashblend.integer || (cl_dlights[k].bubble && gl_flashblend.integer != 2)) {
							R_MarkLights(&cl_dlights[k], 1u << k, clmodel->nodes + clmodel->firstnode);
						}
					}
				}
			}
		}
	}

	R_BrushModelClearTextureChains(clmodel);
	renderer.ChainBrushModelSurfaces(clmodel, e);

	if (clmodel->last_texture_chained >= 0 || clmodel->drawflat_todo || skychain) {
		R_PushModelviewMatrix(oldMatrix);
		R_RotateForEntity(e);

		// START shaman FIX for no simple textures on world brush models {
		//draw the textures chains for the model
		if (clmodel->last_texture_chained >= 0 || clmodel->drawflat_todo) {
			if (world_submodel) {
				R_RenderAllDynamicLightmaps(clmodel);
			}

			//R00k added contents point for underwater bmodels
			if (r_refdef2.drawCaustics) {
				if (clmodel->isworldmodel) {
					vec3_t midpoint;

					VectorAdd(clmodel->mins, clmodel->maxs, midpoint);
					VectorMA(e->origin, 0.5f * model_scale, midpoint, midpoint);

					caustics = R_PointIsUnderwater(midpoint);
				}
				else {
					caustics = R_PointIsUnderwater(e->origin);
				}
			}
		}

		renderer.DrawBrushModel(e, polygonOffset, caustics);
		// } END shaman FIX for no simple textures on world brush models

		R_PopModelviewMatrix(oldMatrix);
	}

	R_TraceLeaveRegion(true);
}

// Convert ordering of verts for convex polygons to triangle strip
void R_BrushModelPolygonToTriangleStrip(glpoly_t* poly)
{
	float tempVert[VERTEXSIZE];
	int i;

	// Apart from first vertex, replace odd verts with vert at end of list
	for (i = 2; i < poly->numverts - 1; i += 2) {
		memcpy(tempVert, poly->verts[poly->numverts - 1], sizeof(tempVert));
		memmove(poly->verts[i + 1], poly->verts[i], sizeof(tempVert) * (poly->numverts - i - 1));
		memcpy(poly->verts[i], tempVert, sizeof(tempVert));
	}
}
