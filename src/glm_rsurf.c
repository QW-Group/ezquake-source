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
// glm_surf.c: surface-related refresh code (modern OpenGL)

#ifdef RENDERER_OPTION_MODERN_OPENGL

#include "quakedef.h"
#include "gl_model.h"
#include "gl_local.h"
#include "rulesets.h"
#include "utils.h"
#include "tr_types.h"
#include "glsl/constants.glsl"
#include "glm_brushmodel.h"
#include "r_brushmodel_sky.h"
#include "r_matrix.h"
#include "glm_vao.h"
#include "glm_local.h"
#include "r_texture.h"
#include "r_brushmodel.h"
#include "r_buffers.h"
#include "r_program.h"
#include "r_renderer.h"

#define GLM_DRAWCALL_INCREMENT 8

static GLuint index_count;

typedef struct glm_worldmodel_req_s {
	// This is DrawElementsIndirectCmd, from OpenGL spec
	GLuint count;           // Number of indexes to pull
	GLuint instanceCount;   // Always 1... ?
	GLuint firstIndex;      // Position of first index in array
	GLuint baseVertex;      // Offset of vertices in VBO
	GLuint baseInstance;    // We use this to pull from array of uniforms in shader

	float mvMatrix[16];
	int flags;
	int samplerMappingBase;
	int samplerMappingCount;
	int firstTexture;
	qbool isAlphaTested;
	float alpha;
	qbool polygonOffset;
	qbool worldmodel;
	model_t* model;
	int nonDynamicSampler;
} glm_worldmodel_req_t;

typedef struct glm_brushmodel_drawcall_s {
	uniform_block_world_calldata_t calls[MAX_WORLDMODEL_BATCH];
	sampler_mapping_t mappings[MAX_SAMPLER_MAPPINGS];

	glm_worldmodel_req_t worldmodel_requests[MAX_WORLDMODEL_BATCH];
	texture_ref allocated_samplers[MAXIMUM_MATERIAL_SAMPLERS];
	int material_samplers;
	int sampler_mappings;
	int batch_count;
	GLintptr indirectDrawOffset;
	GLintptr drawDataOffset;
	GLintptr samplerDataOffset;

	glm_brushmodel_drawcall_type type;

	struct glm_brushmodel_drawcall_s* next;
} glm_brushmodel_drawcall_t;

static glm_brushmodel_drawcall_t* GL_PrepareWorldModelBatch(glm_brushmodel_drawcall_type type);
static void GL_SortDrawCalls(glm_brushmodel_drawcall_t* drawcall);

static glm_brushmodel_drawcall_t* drawcalls;
static int maximum_drawcalls = 0;
static int current_drawcall = 0;

static void GLM_CheckDrawCallSize(void)
{
	if (current_drawcall >= maximum_drawcalls) {
		maximum_drawcalls += GLM_DRAWCALL_INCREMENT;
		drawcalls = Q_realloc(drawcalls, sizeof(glm_brushmodel_drawcall_t) * maximum_drawcalls);
	}
}

#define DRAW_DETAIL_TEXTURES       (1 <<  0)
#define DRAW_CAUSTIC_TEXTURES      (1 <<  1)
#define DRAW_LUMA_TEXTURES         (1 <<  2)
#define DRAW_SKYBOX                (1 <<  3)
#define DRAW_SKYDOME               (1 <<  4)
#define DRAW_FLATFLOORS            (1 <<  5)
#define DRAW_FLATWALLS             (1 <<  6)
#define DRAW_LUMA_TEXTURES_FB      (1 <<  7)
#define DRAW_TEXTURELESS           (1 <<  8)
#define DRAW_GEOMETRY              (1 <<  9)
#define DRAW_DRAWFLAT_NORMAL       (1 << 10)
#define DRAW_DRAWFLAT_TINTED       (1 << 11)
#define DRAW_DRAWFLAT_BRIGHT       (1 << 12)
#define DRAW_ALPHATESTED           (1 << 13)
#define DRAW_SKYWIND               (1 << 14)
#define DRAW_INSTANCED             (1 << 15)

static int material_samplers_max;  // texture arrays a drawcall can use
static int material_sampler_units; // material samplers declared in the shader
static int TEXTURE_UNIT_MATERIAL; // Must always be the first non-standard texture unit
static int TEXTURE_UNIT_LIGHTMAPS;
static int TEXTURE_UNIT_DETAIL;
static int TEXTURE_UNIT_CAUSTICS;
static int TEXTURE_UNIT_SKYBOX;
static int TEXTURE_UNIT_SKYDOME_TEXTURE;
static int TEXTURE_UNIT_SKYDOME_CLOUD_TEXTURE;
static int TEXTURE_UNIT_SURFACES;

// Without base instance (OpenGL < 4.2) each request is drawn on its own from the request
// itself, so the indirect draw buffer isn't read.
static qbool GLM_WorldDrawnIndirect(void)
{
	return GL_Supported(R_SUPPORT_INSTANCED_RENDERING);
}

// We re-compile whenever certain options change, to save texture bindings/lookups
static qbool GLM_CompileDrawWorldProgramImpl(r_program_id program_id, qbool alpha_test)
{
	extern cvar_t gl_lumatextures;
	extern cvar_t gl_textureless;
	extern cvar_t gl_outline;

	qbool detail_textures = gl_detail.integer && R_TextureReferenceIsValid(detailtexture);
	qbool caustic_textures = r_refdef2.drawCaustics;
	qbool luma_textures = gl_lumatextures.integer && r_refdef2.allow_lumas;
	qbool skybox = r_skyboxloaded && !r_fastsky.integer;
	qbool skydome = !skybox && !r_fastsky.integer && R_TextureReferenceIsValid(solidskytexture);
	qbool skywind = skybox && Skywind_Active();
	qbool geometry = (gl_outline.integer & 2) && GLM_WorldSurfaceDataReadable();

	int drawworld_desiredOptions =
		(detail_textures ? DRAW_DETAIL_TEXTURES : 0) |
		(caustic_textures ? DRAW_CAUSTIC_TEXTURES : 0) |
		(luma_textures ? DRAW_LUMA_TEXTURES : 0) |
		(gl_fb_bmodels.integer ? DRAW_LUMA_TEXTURES_FB : 0) |
		(skybox ? DRAW_SKYBOX : (skydome ? DRAW_SKYDOME : 0)) |
		(r_drawflat_mode.integer == 0 && r_drawflat.integer != 0 ? DRAW_DRAWFLAT_NORMAL : 0) |
		(r_drawflat_mode.integer == 1 && r_drawflat.integer != 0 ? DRAW_DRAWFLAT_TINTED : 0) |
		(r_drawflat_mode.integer == 2 && r_drawflat.integer != 0 ? DRAW_DRAWFLAT_BRIGHT : 0) |
		(r_drawflat.integer == 1 || r_drawflat.integer == 2 ? DRAW_FLATFLOORS : 0) |
		(r_drawflat.integer == 1 || r_drawflat.integer == 3 ? DRAW_FLATWALLS : 0) |
		(gl_textureless.integer ? DRAW_TEXTURELESS : 0) |
		(geometry ? DRAW_GEOMETRY : 0) |
		(alpha_test ? DRAW_ALPHATESTED : 0) |
		(skywind ? DRAW_SKYWIND : 0) |
		(GL_Supported(R_SUPPORT_INSTANCED_RENDERING) ? DRAW_INSTANCED : 0);

	if (R_ProgramRecompileNeeded(program_id, drawworld_desiredOptions)) {
		static char included_definitions[2048];
		int samplers = 0;

		memset(included_definitions, 0, sizeof(included_definitions));
		if (detail_textures) {
			TEXTURE_UNIT_DETAIL = samplers++;

			strlcat(included_definitions, "#define DRAW_DETAIL_TEXTURES\n", sizeof(included_definitions));
			strlcat(included_definitions, va("#define SAMPLER_DETAIL_TEXTURE %d\n", TEXTURE_UNIT_DETAIL), sizeof(included_definitions));
		}
		if (caustic_textures) {
			TEXTURE_UNIT_CAUSTICS = samplers++;

			strlcat(included_definitions, "#define DRAW_CAUSTIC_TEXTURES\n", sizeof(included_definitions));
			strlcat(included_definitions, va("#define SAMPLER_CAUSTIC_TEXTURE %d\n", TEXTURE_UNIT_CAUSTICS), sizeof(included_definitions));
		}
		if (r_drawflat.integer != 1 || r_drawflat_mode.integer != 0) {
			if (luma_textures) {
				strlcat(included_definitions, "#define DRAW_LUMA_TEXTURES\n", sizeof(included_definitions));
			}
			if (gl_fb_bmodels.integer) {
				strlcat(included_definitions, "#define DRAW_LUMA_TEXTURES_FB\n", sizeof(included_definitions));
			}
		}
		if (drawworld_desiredOptions & DRAW_DRAWFLAT_NORMAL) {
			strlcat(included_definitions, "#define DRAW_DRAWFLAT_NORMAL\n", sizeof(included_definitions));
		}
		else if (drawworld_desiredOptions & DRAW_DRAWFLAT_TINTED) {
			strlcat(included_definitions, "#define DRAW_DRAWFLAT_TINTED\n", sizeof(included_definitions));
		}
		else if (drawworld_desiredOptions & DRAW_DRAWFLAT_BRIGHT) {
			strlcat(included_definitions, "#define DRAW_DRAWFLAT_BRIGHT\n", sizeof(included_definitions));
		}
		if (drawworld_desiredOptions & DRAW_ALPHATESTED) {
			strlcat(included_definitions, "#define DRAW_ALPHATEST_ENABLED\n", sizeof(included_definitions));
		}

		if (skybox) {
			TEXTURE_UNIT_SKYBOX = samplers++;

			strlcat(included_definitions, "#define DRAW_SKYBOX\n", sizeof(included_definitions));
			if (skywind) {
				strlcat(included_definitions, "#define DRAW_SKYWIND\n", sizeof(included_definitions));
			}
			strlcat(included_definitions, va("#define SAMPLER_SKYBOX_TEXTURE %d\n", TEXTURE_UNIT_SKYBOX), sizeof(included_definitions));

		}
		else if (skydome) {
			TEXTURE_UNIT_SKYDOME_TEXTURE = samplers++;
			TEXTURE_UNIT_SKYDOME_CLOUD_TEXTURE = samplers++;

			strlcat(included_definitions, "#define DRAW_SKYDOME\n", sizeof(included_definitions));
			strlcat(included_definitions, va("#define SAMPLER_SKYDOME_TEXTURE %d\n", TEXTURE_UNIT_SKYDOME_TEXTURE), sizeof(included_definitions));
			strlcat(included_definitions, va("#define SAMPLER_SKYDOME_CLOUDTEXTURE %d\n", TEXTURE_UNIT_SKYDOME_CLOUD_TEXTURE), sizeof(included_definitions));
		}
		if (geometry) {
			strlcat(included_definitions, "#define DRAW_GEOMETRY\n", sizeof(included_definitions));
			if (!GL_ShaderBindingsSupported()) {
				TEXTURE_UNIT_SURFACES = samplers++;
			}
		}
		TEXTURE_UNIT_LIGHTMAPS = samplers++;
		strlcat(included_definitions, va("#define SAMPLER_LIGHTMAP_TEXTURE %d\n", TEXTURE_UNIT_LIGHTMAPS), sizeof(included_definitions));
		TEXTURE_UNIT_MATERIAL = samplers++;
		strlcat(included_definitions, va("#define SAMPLER_MATERIAL_TEXTURE_START %d\n", TEXTURE_UNIT_MATERIAL), sizeof(included_definitions));
		if (GLM_WorldDrawnIndirect()) {
			material_samplers_max = min(glConfig.texture_units - TEXTURE_UNIT_MATERIAL, MAXIMUM_MATERIAL_SAMPLERS);
			material_sampler_units = material_samplers_max;
		}
		else {
			// Requests are drawn one at a time with their texture array bound, and the driver
			// sets up every sampler the program declares for each draw, so declare just one
			material_samplers_max = MAXIMUM_MATERIAL_SAMPLERS;
			material_sampler_units = 1;
		}
		strlcat(included_definitions, va("#define SAMPLER_MATERIAL_TEXTURE_COUNT %d\n", material_sampler_units), sizeof(included_definitions));
		strlcat(included_definitions, va("#define MAX_INSTANCEID %d\n", MAX_WORLDMODEL_BATCH), sizeof(included_definitions));
		if (r_drawflat.integer == 1 || r_drawflat.integer == 2) {
			strlcat(included_definitions, "#define DRAW_FLATFLOORS\n", sizeof(included_definitions));
		}
		if (r_drawflat.integer == 1 || r_drawflat.integer == 3) {
			strlcat(included_definitions, "#define DRAW_FLATWALLS\n", sizeof(included_definitions));
		}
		if (gl_textureless.integer) {
			strlcat(included_definitions, "#define DRAW_TEXTURELESS\n", sizeof(included_definitions));
		}

		// Initialise program for drawing image
		R_ProgramCompileWithInclude(program_id, included_definitions);

		// Set sampler uniforms for GL < 4.3 (no layout(binding=N) support)
		if (!GL_ShaderBindingsSupported() && R_ProgramReady(program_id)) {
			int base = alpha_test ? r_program_uniform_brushmodel_at_detailtex : r_program_uniform_brushmodel_detailtex;
			R_ProgramUse(program_id);
			if (detail_textures) {
				R_ProgramUniform1i(base + 0, TEXTURE_UNIT_DETAIL);
			}
			if (caustic_textures) {
				R_ProgramUniform1i(base + 1, TEXTURE_UNIT_CAUSTICS);
			}
			if (skybox) {
				R_ProgramUniform1i(base + 2, TEXTURE_UNIT_SKYBOX);
			}
			else if (skydome) {
				R_ProgramUniform1i(base + 3, TEXTURE_UNIT_SKYDOME_TEXTURE);
				R_ProgramUniform1i(base + 4, TEXTURE_UNIT_SKYDOME_CLOUD_TEXTURE);
			}
			R_ProgramUniform1i(base + 5, TEXTURE_UNIT_LIGHTMAPS);
			R_ProgramUniform1iArrayBase(base + 6, material_sampler_units, TEXTURE_UNIT_MATERIAL);
			if (geometry) {
				R_ProgramUniform1i(base + 7, TEXTURE_UNIT_SURFACES);
			}
		}

		R_ProgramSetCustomOptions(program_id, drawworld_desiredOptions);
	}

	if (!R_BufferReferenceIsValid(r_buffer_brushmodel_drawcall_data)) {
		buffers.Create(r_buffer_brushmodel_drawcall_data, buffertype_storage, "ssbo_worldcvars", sizeof(drawcalls[0].calls) * GLM_DRAWCALL_INCREMENT, NULL, bufferusage_once_per_frame);
	}
	if (!R_BufferReferenceIsValid(r_buffer_brushmodel_worldsamplers_ssbo)) {
		buffers.Create(r_buffer_brushmodel_worldsamplers_ssbo, buffertype_storage, "ssbo_worldsamplers", sizeof(drawcalls[0].mappings) * GLM_DRAWCALL_INCREMENT, NULL, bufferusage_once_per_frame);
	}

	if (!R_BufferReferenceIsValid(r_buffer_brushmodel_drawcall_indirect)) {
		buffers.Create(r_buffer_brushmodel_drawcall_indirect, buffertype_indirect, "world-indirect", sizeof(drawcalls[0].worldmodel_requests) * GLM_DRAWCALL_INCREMENT, NULL, bufferusage_once_per_frame);
	}

	return R_ProgramReady(program_id);
}

qbool GLM_CompileDrawWorldProgram(void)
{
	return GLM_CompileDrawWorldProgramImpl(r_program_brushmodel, false);
}

qbool GLM_CompileDrawWorldProgramAlphaTested(void)
{
	return GLM_CompileDrawWorldProgramImpl(r_program_brushmodel_alphatested, true);
}

static glm_worldmodel_req_t* GLM_CurrentRequest(void)
{
	glm_brushmodel_drawcall_t* call = &drawcalls[current_drawcall];

	return &call->worldmodel_requests[call->batch_count - 1];
}

static void GL_StartWorldBatch(qbool alphatest_enabled)
{
	texture_ref std_textures[MAX_STANDARD_TEXTURES];
	r_program_id program_id = (alphatest_enabled ? r_program_brushmodel_alphatested : r_program_brushmodel);
	int options = R_ProgramCustomOptions(program_id);

	R_ProgramUse(program_id);
	R_BindVertexArray(vao_brushmodel);

	// Bind standard textures
	std_textures[TEXTURE_UNIT_LIGHTMAPS] = GLM_LightmapArray();
	if (options & DRAW_DETAIL_TEXTURES) {
		std_textures[TEXTURE_UNIT_DETAIL] = detailtexture;
	}
	if (options & DRAW_CAUSTIC_TEXTURES) {
		std_textures[TEXTURE_UNIT_CAUSTICS] = underwatertexture;
	}
	if (options & DRAW_SKYBOX) {
		extern texture_ref skybox_cubeMap;

		std_textures[TEXTURE_UNIT_SKYBOX] = skybox_cubeMap;
	}
	else if (options & DRAW_SKYDOME) {
		extern texture_ref solidskytexture, alphaskytexture;

		std_textures[TEXTURE_UNIT_SKYDOME_TEXTURE] = solidskytexture;
		std_textures[TEXTURE_UNIT_SKYDOME_CLOUD_TEXTURE] = alphaskytexture;
	}
	if ((options & DRAW_GEOMETRY) && !GL_ShaderBindingsSupported()) {
		extern texture_ref brushmodel_surface_texture;

		std_textures[TEXTURE_UNIT_SURFACES] = brushmodel_surface_texture;
	}
	renderer.TextureUnitMultiBind(0, TEXTURE_UNIT_MATERIAL, std_textures);
}

void GLM_EnterBatchedWorldRegion(void)
{
	GLM_CompileDrawWorldProgram();
	GLM_CompileDrawWorldProgramAlphaTested();

	current_drawcall = 0;
	index_count = 0;
	GLM_CheckDrawCallSize();
	memset(drawcalls, 0, sizeof(drawcalls[0]) * maximum_drawcalls);
}

static void GLM_AssignTexture(int texture_num, texture_t* texture)
{
	glm_worldmodel_req_t* req = GLM_CurrentRequest();
	int index = req->samplerMappingBase + texture_num;
	int i;
	int sampler = -1;
	glm_brushmodel_drawcall_t* drawcall = &drawcalls[current_drawcall];

	if (index >= sizeof(drawcall->mappings) / sizeof(drawcall->mappings[0])) {
		return;
	}

	for (i = 0; i < drawcall->material_samplers; ++i) {
		if (R_TextureReferenceEqual(texture->gl_texture_array, drawcall->allocated_samplers[i])) {
			sampler = i;
			break;
		}
	}

	if (sampler < 0) {
		if (drawcall->material_samplers >= material_samplers_max) {
			// GLM_NextBatchRequest() reserves the sampler, so this should never happen
			return;
		}

		sampler = drawcall->material_samplers++;
		drawcall->allocated_samplers[sampler] = texture->gl_texture_array;
	}

	drawcall->mappings[index].samplerIndex = sampler;
	drawcall->mappings[index].arrayIndex = texture->gl_texture_index;
	drawcall->mappings[index].flags = R_TextureReferenceIsValid(texture->fb_texturenum) && texture->isLumaTexture ? EZQ_SURFACE_HAS_LUMA : 0;
	drawcall->mappings[index].flags |= R_TextureReferenceIsValid(texture->fb_texturenum) && !texture->isLumaTexture ? EZQ_SURFACE_HAS_FB : 0;
	drawcall->mappings[index].flags |= R_TextureReferenceIsValid(texture->fb_texturenum) && texture->isAlphaTested ? EZQ_SURFACE_ALPHATEST : 0;
	drawcall->mappings[index].flags |= texture->isLitTurb ? EZQ_SURFACE_LIT_TURB : 0;
}

static qbool GLM_TextureDrawable(texture_t* tex)
{
	return tex && tex->loaded && tex->texturechain && R_TextureReferenceIsValid(tex->gl_texture_array);
}

static glm_brushmodel_drawcall_type GLM_BrushModelDrawcallType(float alpha)
{
	// Both the material default and explicit full opacity contribute to world outlines.
	return (alpha == 0.0f || alpha == 1.0f) ? opaque_world : alpha_surfaces;
}

// Texture numbers of the model's chained textures by material index, -1 if not drawn
static int* chained_materials;
static int chained_materials_size;

static qbool GLM_DuplicatePreviousRequest(entity_t* ent, qbool polygonOffset, qbool caustics, int first_material, int last_material)
{
	glm_worldmodel_req_t* req;
	glm_worldmodel_req_t* newreq;
	model_t* model = ent->model;
	int num_materials = last_material - first_material + 1;
	qbool worldmodel = model->isworldmodel;
	int flags = (caustics ? EZQ_SURFACE_UNDERWATER : 0);
	glm_brushmodel_drawcall_type desired_type = GLM_BrushModelDrawcallType(ent->alpha);
	glm_brushmodel_drawcall_t* drawcall = &drawcalls[current_drawcall];
	int i;

	// Drawflat surfaces are in a separate request that wouldn't be duplicated
	if (num_materials <= 0 || !drawcall->batch_count || drawcall->batch_count >= MAX_WORLDMODEL_BATCH || drawcall->type != desired_type || model->drawflat_chain) {
		return false;
	}

	// See if previous request was for all surfaces of the same model
	req = &drawcall->worldmodel_requests[drawcall->batch_count - 1];
	if (model != req->model || req->samplerMappingCount != num_materials || req->firstTexture != first_material) {
		return false;
	}

	// Animated textures depend on the entity, so must match the previous request's
	for (i = first_material; i <= last_material; ++i) {
		sampler_mapping_t* mapping = &drawcall->mappings[req->samplerMappingBase + i];
		texture_t* tex;

		if (chained_materials[i] < 0) {
			continue;
		}

		tex = R_TextureAnimation(ent, model->textures[chained_materials[i]]);
		if (mapping->arrayIndex != tex->gl_texture_index || !R_TextureReferenceEqual(drawcall->allocated_samplers[mapping->samplerIndex], tex->gl_texture_array)) {
			return false;
		}
	}

	// Duplicate details from previous request, but with different matrix
	newreq = &drawcall->worldmodel_requests[drawcall->batch_count];
	memcpy(newreq, req, sizeof(*newreq));
	R_GetModelviewMatrix(newreq->mvMatrix);
	newreq->alpha = ent->alpha;
	newreq->flags = flags;
	newreq->polygonOffset = polygonOffset;
	newreq->worldmodel = worldmodel;
	newreq->baseInstance = drawcall->batch_count;
	++drawcall->batch_count;

	return true;
}

static qbool GLM_SamplerAvailable(glm_brushmodel_drawcall_t* drawcall, texture_t* texture)
{
	int i;

	for (i = 0; i < drawcall->material_samplers; ++i) {
		if (R_TextureReferenceEqual(texture->gl_texture_array, drawcall->allocated_samplers[i])) {
			return true;
		}
	}

	return drawcall->material_samplers < material_samplers_max;
}

// Unused sampler mappings allowed between two textures merged into one request
#define GLM_MAX_MAPPING_GAP 4

// The shader looks up each surface's material with samplerBase + material number, so a
// request can draw several textures as long as they share a sampler (texture array).
// Their mappings must be contiguous, gaps are filled with unused mappings.
static qbool GLM_ExtendRequest(glm_brushmodel_drawcall_t* drawcall, glm_worldmodel_req_t* req, model_t* model, int texture_num, texture_t* texture)
{
	sampler_mapping_t* first_mapping;
	int mapped_end;
	int i;

	if (req->model != model || !req->samplerMappingCount || texture_num < req->firstTexture) {
		return false;
	}

	first_mapping = &drawcall->mappings[req->samplerMappingBase + req->firstTexture];
	if (!R_TextureReferenceEqual(drawcall->allocated_samplers[first_mapping->samplerIndex], texture->gl_texture_array)) {
		return false;
	}

	mapped_end = req->firstTexture + req->samplerMappingCount;
	if (texture_num < mapped_end) {
		// Already in range, fine if unused or mapped to the same layer
		sampler_mapping_t* mapping = &drawcall->mappings[req->samplerMappingBase + texture_num];

		return mapping->arrayIndex < 0 || mapping->arrayIndex == texture->gl_texture_index;
	}

	// The request's mappings must be the last allocated, so they can grow
	if (req->samplerMappingBase + mapped_end != drawcall->sampler_mappings || texture_num - mapped_end > GLM_MAX_MAPPING_GAP || drawcall->sampler_mappings + texture_num - mapped_end + 1 > MAX_SAMPLER_MAPPINGS) {
		return false;
	}

	for (i = mapped_end; i < texture_num; ++i) {
		sampler_mapping_t* unused = &drawcall->mappings[req->samplerMappingBase + i];

		unused->samplerIndex = first_mapping->samplerIndex;
		unused->arrayIndex = -1;
		unused->flags = 0;
	}

	drawcall->sampler_mappings += texture_num - mapped_end + 1;
	req->samplerMappingCount = texture_num - req->firstTexture + 1;
	return true;
}

// texture is the material that will be assigned to the request, NULL if none
static glm_worldmodel_req_t* GLM_NextBatchRequest(model_t* model, float alpha, int num_textures, int first_texture, texture_t* texture, qbool polygonOffset, qbool caustics, qbool isAlphaTested)
{
	glm_worldmodel_req_t* req;
	qbool worldmodel = model ? model->isworldmodel : false;
	// Surfaces in requests without materials still carry their material number, so
	// keep them apart from requests with materials & tell the shader not to look it up
	int flags = (caustics ? EZQ_SURFACE_UNDERWATER : 0) | (num_textures ? 0 : EZQ_SURFACE_NO_MATERIAL);
	glm_brushmodel_drawcall_t* drawcall = &drawcalls[current_drawcall];
	float mvMatrix[16];

	glm_brushmodel_drawcall_type desired_type = GLM_BrushModelDrawcallType(alpha);

	R_GetModelviewMatrix(mvMatrix);

	if (drawcall->type != desired_type) {
		drawcall = GL_PrepareWorldModelBatch(desired_type);
	}
	else if (drawcall->batch_count) {
		// Try and continue the previous request. Requests in alpha drawcalls must be
		// drawn in the predetermined order, so only continue those for the same model
		// (and with the matrix check, the same entity).
		req = &drawcall->worldmodel_requests[drawcall->batch_count - 1];

		if ((drawcall->type == opaque_world || model == req->model) && worldmodel == req->worldmodel && req->alpha == alpha && !memcmp(req->mvMatrix, mvMatrix, sizeof(req->mvMatrix)) && polygonOffset == req->polygonOffset && req->flags == flags && req->isAlphaTested == isAlphaTested) {
			if (num_textures == 0) {
				// Neither request uses materials, so can draw with previous request
				return req;
			}
			else if (GLM_ExtendRequest(drawcall, req, model, first_texture, texture)) {
				return req;
			}
		}
	}

	// The request's mapping must be written to the drawcall the request is in, so
	// start a new drawcall now if there's no sampler left for its texture.
	if (drawcall->sampler_mappings >= MAX_SAMPLER_MAPPINGS || drawcall->batch_count >= MAX_WORLDMODEL_BATCH || (texture && !GLM_SamplerAvailable(drawcall, texture))) {
		drawcall = GL_PrepareWorldModelBatch(drawcall->type);
	}

	req = &drawcall->worldmodel_requests[drawcall->batch_count];

	// If matrix list was full previously, will be okay now
	memcpy(req->mvMatrix, mvMatrix, sizeof(req->mvMatrix));
	req->alpha = alpha;
	req->samplerMappingBase = drawcall->sampler_mappings - first_texture;
	req->samplerMappingCount = min(num_textures, MAX_SAMPLER_MAPPINGS - drawcall->sampler_mappings);
	req->flags = flags;
	req->polygonOffset = polygonOffset;
	req->worldmodel = worldmodel;
	req->model = model;
	req->firstTexture = first_texture;
	req->isAlphaTested = isAlphaTested;

	req->count = 0;
	req->instanceCount = 1;
	req->firstIndex = index_count;
	req->baseVertex = 0;
	req->baseInstance = drawcall->batch_count;

	drawcall->sampler_mappings += req->samplerMappingCount;
	++drawcall->batch_count;
	return req;
}

void GLM_DrawWaterSurfaces(void)
{
	extern msurface_t* waterchain;
	msurface_t* surf;
	glm_worldmodel_req_t* req = NULL;
	int v;

	if (!waterchain) {
		return;
	}

	// Waterchain has list of alpha-blended surfaces
	R_TraceEnterNamedRegion(__func__);

	for (surf = waterchain; surf; surf = surf->texturechain) {
		glpoly_t* poly;
		texture_t* tex = R_TextureAnimation(NULL, surf->texinfo->texture);

		req = GLM_NextBatchRequest(NULL, R_TurbTextureAlpha(surf->texinfo->texture), 1, surf->texinfo->texture->gl_material_index, tex, false, false, tex->isAlphaTested);
		GLM_AssignTexture(surf->texinfo->texture->gl_material_index, tex);
		for (poly = surf->polys; poly; poly = poly->next) {
			int newVerts = poly->numverts;

			R_BrushModelEnsureIndexCapacity((size_t)index_count + 1 + newVerts);

			if (req->count) {
				modelIndexes[index_count++] = ~(GLuint)0;
				req->count++;
			}

			for (v = 0; v < newVerts; ++v) {
				modelIndexes[index_count++] = poly->vbo_start + v;
				req->count++;
			}
		}
	}

	R_TraceLeaveNamedRegion();

	waterchain = NULL;
}

static glm_worldmodel_req_t* GLM_DrawFlatChain(glm_worldmodel_req_t* req, msurface_t* surf)
{
	glpoly_t* poly;
	int v;

	while (surf) {
		for (poly = surf->polys; poly; poly = poly->next) {
			int newVerts = poly->numverts;

			R_BrushModelEnsureIndexCapacity((size_t)index_count + 1 + newVerts);

			if (req->count) {
				modelIndexes[index_count++] = ~(GLuint)0;
				req->count++;
			}

			for (v = 0; v < newVerts; ++v) {
				modelIndexes[index_count++] = poly->vbo_start + v;
				req->count++;
			}
		}

		surf = surf->drawflatchain;
	}

	return req;
}

static glm_worldmodel_req_t* GLM_DrawTexturedChain(glm_worldmodel_req_t* req, msurface_t* surf)
{
	glpoly_t* poly;
	int v;

	while (surf) {
		for (poly = surf->polys; poly; poly = poly->next) {
			int newVerts = poly->numverts;

			R_BrushModelEnsureIndexCapacity((size_t)index_count + 1 + newVerts);

			if (req->count) {
				modelIndexes[index_count++] = ~(GLuint)0;
				req->count++;
			}

			for (v = 0; v < newVerts; ++v) {
				modelIndexes[index_count++] = poly->vbo_start + v;
				req->count++;
			}
		}

		surf = surf->texturechain;
	}

	return req;
}

qbool GLM_CompilePostProcessVAO(void);

qbool GLM_CompileSimple3dProgram(void)
{
	if (R_ProgramRecompileNeeded(r_program_simple3d, 0)) {
		R_ProgramCompile(r_program_simple3d);
	}

	return R_ProgramReady(r_program_simple3d) && GLM_CompilePostProcessVAO();
}

static glm_brushmodel_drawcall_t* GL_PrepareWorldModelBatch(glm_brushmodel_drawcall_type type)
{
	glm_brushmodel_drawcall_t* prev = &drawcalls[current_drawcall];
	glm_brushmodel_drawcall_t* current;

	if (prev->batch_count == 0)	{
		prev->type = type;
		return prev;
	}

	current_drawcall++;

	GLM_CheckDrawCallSize();

	current = &drawcalls[current_drawcall];

	memset(current, 0, sizeof(*current));
	current->type = type;
	return current;
}

// Without SSBOs (OpenGL < 4.3) the draw data is read through uniform blocks sized for
// a single drawcall, so each drawcall gets its own section, bound before it's drawn.
// The section sizes (5120 & 4096 bytes) satisfy GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT.
static qbool GLM_WorldDataBoundPerDrawcall(void)
{
	return !GL_ShaderBindingsSupported();
}

void GLM_PrepareWorldModelBatch(void)
{
	GLintptr drawOffset = 0;
	GLintptr indexOffset;
	qbool bound_per_drawcall = GLM_WorldDataBoundPerDrawcall();
	qbool indirect = GLM_WorldDrawnIndirect();
	int samplerMappingOffset = 0;
	int batchOffset = 0;
	int draw, i;

	R_TraceEnterNamedRegion(__func__);
	if (sizeof(modelIndexes[0]) * index_count > buffers.Size(r_buffer_brushmodel_index_data)) {
		// Immutable storage may get a new GL name; resize with its owning VAO bound.
		R_BindVertexArray(vao_brushmodel);
		buffers.EnsureSize(r_buffer_brushmodel_index_data, sizeof(modelIndexes[0]) * index_count);
	}
	buffers.Update(r_buffer_brushmodel_index_data, sizeof(modelIndexes[0]) * index_count, modelIndexes);
	indexOffset = buffers.BufferOffset(r_buffer_brushmodel_index_data) / sizeof(modelIndexes[0]);
	if (indirect) {
		buffers.EnsureSize(r_buffer_brushmodel_drawcall_indirect, sizeof(drawcalls[0].worldmodel_requests) * maximum_drawcalls);
	}
	buffers.EnsureSize(r_buffer_brushmodel_drawcall_data, sizeof(drawcalls[0].calls) * maximum_drawcalls);
	buffers.EnsureSize(r_buffer_brushmodel_worldsamplers_ssbo, sizeof(drawcalls[0].mappings) * maximum_drawcalls);

	if (!bound_per_drawcall) {
		buffers.BindRange(r_buffer_brushmodel_drawcall_data, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_BRUSHMODEL_DRAWDATA), buffers.BufferOffset(r_buffer_brushmodel_drawcall_data), sizeof(drawcalls[0].calls) * maximum_drawcalls);
		buffers.BindRange(r_buffer_brushmodel_worldsamplers_ssbo, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_BRUSHMODEL_SAMPLERS), buffers.BufferOffset(r_buffer_brushmodel_worldsamplers_ssbo), sizeof(drawcalls[0].mappings) * maximum_drawcalls);
	}

	for (draw = 0; draw <= current_drawcall; ++draw) {
		glm_brushmodel_drawcall_t* drawcall = &drawcalls[draw];

		if (!drawcall->batch_count) {
			break;
		}

		GL_SortDrawCalls(drawcall);

		if (bound_per_drawcall) {
			// Indexes are relative to the drawcall's own section
			batchOffset = 0;
			samplerMappingOffset = 0;
			drawcall->drawDataOffset = sizeof(drawcall->calls) * draw;
			drawcall->samplerDataOffset = sizeof(drawcall->mappings) * draw;
		}
		else {
			drawcall->drawDataOffset = sizeof(drawcall->calls[0]) * batchOffset;
			drawcall->samplerDataOffset = sizeof(drawcall->mappings[0]) * samplerMappingOffset;
		}

		for (i = 0; i < drawcall->batch_count; ++i) {
			drawcall->calls[i].samplerBase += samplerMappingOffset;
			drawcall->worldmodel_requests[i].baseInstance += batchOffset;
			drawcall->worldmodel_requests[i].firstIndex += indexOffset;
		}

		if (indirect) {
			drawcall->indirectDrawOffset = drawOffset;
			buffers.UpdateSection(r_buffer_brushmodel_drawcall_indirect, drawOffset, sizeof(drawcall->worldmodel_requests[0]) * drawcall->batch_count, &drawcall->worldmodel_requests);
			drawOffset += sizeof(drawcall->worldmodel_requests[0]) * drawcall->batch_count;
		}

		buffers.UpdateSection(r_buffer_brushmodel_drawcall_data, drawcall->drawDataOffset, sizeof(drawcall->calls[0]) * drawcall->batch_count, &drawcall->calls);
		buffers.UpdateSection(r_buffer_brushmodel_worldsamplers_ssbo, drawcall->samplerDataOffset, sizeof(drawcall->mappings[0]) * drawcall->sampler_mappings, &drawcall->mappings);

		batchOffset += drawcall->batch_count;
		samplerMappingOffset += drawcall->sampler_mappings;
	}

	R_TraceLeaveNamedRegion();
}

static void GLM_DrawWorldExecuteCalls(glm_brushmodel_drawcall_t* drawcall, uintptr_t offset, int begin, int count, qbool alphablended)
{
	int i;
	qbool no_base_instance = !GLM_WorldDrawnIndirect();

	for (i = begin; i < begin + count; ++i) {
		glm_worldmodel_req_t* req = &drawcall->worldmodel_requests[i];
		// Only the alpha-tested program applies the request's alpha, so translucent requests always use it
		qbool alphatested_program = alphablended || req->isAlphaTested;
		int batchCount = 1;

		// Program is not tracked across calls, R_ProgramUse() skips redundant switches
		R_ProgramUse(alphatested_program ? r_program_brushmodel_alphatested : r_program_brushmodel);

		if (no_base_instance) {
			if (req->samplerMappingCount) {
				renderer.TextureUnitBind(TEXTURE_UNIT_MATERIAL, drawcall->allocated_samplers[req->nonDynamicSampler]);
			}

			// GL 4.1: no baseInstance support, _instanceId is always 0
			// Use instanceOffset uniform so shader reads drawInfo[0 + baseInstance]
			R_ProgramUniform1i(alphatested_program ? r_program_uniform_brushmodel_alphatested_instanceOffset : r_program_uniform_brushmodel_instanceOffset, req->baseInstance);
			GL_DrawElementsBaseVertex(
				GL_TRIANGLE_STRIP,
				req->count,
				GL_UNSIGNED_INT,
				(void*)(req->firstIndex * sizeof(GLuint)),
				req->baseVertex
			);
			continue;
		}

		while (i + batchCount < begin + count && (alphablended || drawcall->worldmodel_requests[i + batchCount].isAlphaTested == req->isAlphaTested)) {
			++batchCount;
		}

		if (batchCount == 1) {
			GL_DrawElementsInstancedBaseVertexBaseInstance(
				GL_TRIANGLE_STRIP,
				req->count,
				GL_UNSIGNED_INT,
				(void*)(req->firstIndex * sizeof(GLuint)),
				req->instanceCount,
				req->baseVertex,
				req->baseInstance
			);
		}
		else {
			GL_MultiDrawElementsIndirect(GL_TRIANGLE_STRIP, GL_UNSIGNED_INT, (void*)(offset + (i - begin) * sizeof(drawcall->worldmodel_requests[0])), batchCount, sizeof(drawcall->worldmodel_requests[0]));
			i += batchCount - 1;
		}
	}
}

void GLM_DrawWorldModelBatch(glm_brushmodel_drawcall_type type)
{
	int draw, begin, count;
	qbool first = true;
	unsigned int extra_offset = 0;
	qbool alphablended = (type == alpha_surfaces);
	qbool bound_per_drawcall = GLM_WorldDataBoundPerDrawcall();

	for (draw = 0; draw <= current_drawcall; ++draw) {
		glm_brushmodel_drawcall_t* drawcall = &drawcalls[draw];

		if (!drawcall->batch_count || drawcall->type != type) {
			continue;
		}

		if (first) {
			R_TraceEnterNamedRegion(__func__);
			GL_StartWorldBatch(alphablended);
			buffers.Bind(r_buffer_brushmodel_index_data);
			if (GLM_WorldDrawnIndirect()) {
				buffers.Bind(r_buffer_brushmodel_drawcall_indirect);
				extra_offset = buffers.BufferOffset(r_buffer_brushmodel_drawcall_indirect);
			}

			first = false;
		}

		R_TraceEnterNamedRegion(va("WorldModelBatch(%d/%d)", draw, current_drawcall));

		if (bound_per_drawcall) {
			buffers.BindRange(r_buffer_brushmodel_drawcall_data, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_BRUSHMODEL_DRAWDATA), buffers.BufferOffset(r_buffer_brushmodel_drawcall_data) + drawcall->drawDataOffset, sizeof(drawcall->calls));
			buffers.BindRange(r_buffer_brushmodel_worldsamplers_ssbo, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_BRUSHMODEL_SAMPLERS), buffers.BufferOffset(r_buffer_brushmodel_worldsamplers_ssbo) + drawcall->samplerDataOffset, sizeof(drawcall->mappings));
		}

		// Bind texture units, requests drawn individually bind their own
		if (GLM_WorldDrawnIndirect()) {
			renderer.TextureUnitMultiBind(TEXTURE_UNIT_MATERIAL, drawcall->material_samplers, drawcall->allocated_samplers);
		}

		// Opaque requests are sorted by polygon offset, translucent requests keep their
		// order, so draw each run of requests with the same polygon offset
		for (begin = 0; begin < drawcall->batch_count; begin += count) {
			qbool polygonOffset = drawcall->worldmodel_requests[begin].polygonOffset;
			uintptr_t offset = extra_offset + drawcall->indirectDrawOffset + sizeof(drawcall->worldmodel_requests[0]) * begin;

			count = 1;
			while (begin + count < drawcall->batch_count && drawcall->worldmodel_requests[begin + count].polygonOffset == polygonOffset) {
				++count;
			}

			GLM_BeginDrawWorld(alphablended, polygonOffset);
			GLM_DrawWorldExecuteCalls(drawcall, offset, begin, count, alphablended);
		}

		R_TraceLeaveNamedRegion();

		frameStats.subdraw_calls += drawcall->batch_count;
		drawcall->batch_count = 0;
		drawcall->material_samplers = 0;
		drawcall->sampler_mappings = 0;
	}

	if (!first) {
		R_TraceLeaveNamedRegion();
	}
}

void GLM_DrawBrushModel(entity_t* ent, qbool polygonOffset, qbool caustics)
{
	int i;
	glm_worldmodel_req_t* req = NULL;
	model_t* model = ent->model;
	int first_material = model->numtextures, last_material = -1;

	// Requests map materials to texture array layers, and the textures in an array have
	// consecutive material numbers, so go through the textures by material
	if (chained_materials_size < model->numtextures) {
		chained_materials_size = model->numtextures;
		chained_materials = Q_realloc(chained_materials, sizeof(chained_materials[0]) * chained_materials_size);
	}
	for (i = model->first_texture_chained; i <= model->last_texture_chained; ++i) {
		if (GLM_TextureDrawable(model->textures[i])) {
			first_material = min(first_material, model->textures[i]->gl_material_index);
			last_material = max(last_material, model->textures[i]->gl_material_index);
		}
	}
	for (i = first_material; i <= last_material; ++i) {
		chained_materials[i] = -1;
	}
	for (i = model->first_texture_chained; i <= model->last_texture_chained; ++i) {
		if (GLM_TextureDrawable(model->textures[i])) {
			chained_materials[model->textures[i]->gl_material_index] = i;
		}
	}

	if (GLM_DuplicatePreviousRequest(ent, polygonOffset, caustics, first_material, last_material)) {
		return;
	}

	if (model->drawflat_chain) {
		req = GLM_NextBatchRequest(model, ent->alpha, 0, 0, NULL, polygonOffset, caustics, false);

		req = GLM_DrawFlatChain(req, model->drawflat_chain);

		model->drawflat_chain = NULL;
	}

	for (i = first_material; i <= last_material; ++i) {
		texture_t* tex;
		texture_t* frame;

		if (chained_materials[i] < 0) {
			continue;
		}

		tex = model->textures[chained_materials[i]];
		frame = R_TextureAnimation(ent, tex);
		req = GLM_NextBatchRequest(model, ent->alpha, 1, i, frame, polygonOffset, caustics, tex->isAlphaTested);
		GLM_AssignTexture(i, frame);

		req = GLM_DrawTexturedChain(req, tex->texturechain);
	}
}

static int GL_DrawCallComparison(const void* lhs_, const void* rhs_)
{
	const glm_worldmodel_req_t* lhs = (glm_worldmodel_req_t*)lhs_;
	const glm_worldmodel_req_t* rhs = (glm_worldmodel_req_t*)rhs_;

	if (lhs->polygonOffset && !rhs->polygonOffset) {
		return 1;
	}
	if (!lhs->polygonOffset && rhs->polygonOffset) {
		return -1;
	}

	if (lhs->isAlphaTested && !rhs->isAlphaTested) {
		return 1;
	}
	else if (!lhs->isAlphaTested && rhs->isAlphaTested) {
		return -1;
	}

	// Requests drawn individually bind their own texture array, so group them to bind fewer.
	// Otherwise the sampler is per-request data so doesn't affect batching, keep submission order.
	if (!GLM_WorldDrawnIndirect() && lhs->nonDynamicSampler != rhs->nonDynamicSampler) {
		return lhs->nonDynamicSampler - rhs->nonDynamicSampler;
	}
	return (int)lhs->baseInstance - (int)rhs->baseInstance;
}

static void GL_SortDrawCalls(glm_brushmodel_drawcall_t* drawcall)
{
	int i;

	if (drawcall->batch_count == 0) {
		return;
	}

	for (i = 0; i < drawcall->batch_count; ++i) {
		glm_worldmodel_req_t* thisReq = &drawcall->worldmodel_requests[i];
		int mappingIndex = bound(0, thisReq->samplerMappingBase + thisReq->firstTexture, sizeof(drawcall->mappings) / sizeof(drawcall->mappings[0]) - 1);

		thisReq->nonDynamicSampler = (thisReq->samplerMappingCount ? drawcall->mappings[mappingIndex].samplerIndex : 0);
	}

	// Translucent bmodels are put into requests based on their distance from view and sorting here will break that order.
	if (drawcall->type == opaque_world) {
		qsort(drawcall->worldmodel_requests, drawcall->batch_count, sizeof(drawcall->worldmodel_requests[0]), GL_DrawCallComparison);
	}

	for (i = 0; i < drawcall->batch_count; ++i) {
		glm_worldmodel_req_t* thisReq = &drawcall->worldmodel_requests[i];

		drawcall->calls[i].alpha = thisReq->alpha == 0.0f ? 1.0f : thisReq->alpha;
		drawcall->calls[i].flags = thisReq->flags;
		memcpy(drawcall->calls[i].modelMatrix, thisReq->mvMatrix, sizeof(drawcall->calls[i].modelMatrix));
		drawcall->calls[i].samplerBase = thisReq->samplerMappingBase;
		drawcall->calls[i].sampler = (GLM_WorldDrawnIndirect() ? thisReq->nonDynamicSampler : 0);
		thisReq->baseInstance = i;
	}
}

void GLM_DrawWorld(void)
{
	entity_t ent;

	memset(&ent, 0, sizeof(ent));
	ent.model = cl.worldmodel;

	GLM_EnterBatchedWorldRegion();
	GLM_DrawBrushModel(&ent, false, false);
}

#endif // #ifdef RENDERER_OPTION_MODERN_OPENGL
