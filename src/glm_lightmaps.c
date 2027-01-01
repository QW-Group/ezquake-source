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

#ifdef RENDERER_OPTION_MODERN_OPENGL

#include "quakedef.h"
#include "gl_model.h"
#include "r_local.h"
#include "gl_local.h"
#include "r_lightmaps.h"
#include "r_lighting.h"
#include "r_texture.h"
#include "glsl/constants.glsl"
#include "r_lightmaps_internal.h"
#include "glm_local.h"
#include "gl_texture_internal.h"
#include "r_program.h"
#include "r_renderer.h"
#include "tr_types.h"

// Hardware lighting: flag surfaces as we add them
static texture_ref lightmap_texture_array;
static texture_ref lightmap_data_array;
static texture_ref lightmap_source_array;
static unsigned int lightmap_depth;
static int lightmap_texture_size;
static unsigned int lightmap_compute_depth;
static int lightmap_compute_size;
static qbool lightmap_compute_arrays_current; // source & data arrays hold the current lightmaps
static unsigned int* surfaceTodoData;
static int surfaceTodoLength;
static int maximumSurfaceNumber;

texture_ref GLM_LightmapArray(void)
{
	return lightmap_texture_array;
}

qbool GLM_CompileLightmapComputeProgram(void)
{
	if (!GL_Supported(R_SUPPORT_COMPUTE_SHADERS)) {
		return false;
	}

	if (R_ProgramRecompileNeeded(r_program_lightmap_compute, 0) && R_ProgramCompile(r_program_lightmap_compute)) {
		R_ProgramComputeSetMemoryBarrierFlag(r_program_lightmap_compute, r_program_memory_barrier_image_access);
		R_ProgramComputeSetMemoryBarrierFlag(r_program_lightmap_compute, r_program_memory_barrier_texture_access);
	}

	return R_ProgramReady(r_program_lightmap_compute);
}

static void GLM_UploadComputeLightmap(int i, const compute_lightmap_t* lm)
{
	GL_TexSubImage3D(
		0, lightmap_source_array, 0, 0, 0, i,
		lightmap_size, lightmap_size, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT,
		lm->sourcedata
	);

	GL_TexSubImage3D(
		0, lightmap_data_array, 0, 0, 0, i,
		lightmap_size, lightmap_size, 1, GL_RGBA_INTEGER, GL_INT,
		lm->computeData
	);
}

static void GLM_DeleteComputeLightmapArrays(void)
{
	if (R_TextureReferenceIsValid(lightmap_data_array)) {
		R_DeleteTextureArray(&lightmap_data_array);
	}

	if (R_TextureReferenceIsValid(lightmap_source_array)) {
		R_DeleteTextureArray(&lightmap_source_array);
	}

	lightmap_compute_depth = 0;
	lightmap_compute_size = 0;
}

// The source & data arrays are only read by the lighting compute shader, so they're only
// created when hardware lighting is used, and must be filled if it was enabled later on.
static void GLM_CreateComputeLightmapArrays(void)
{
	GLenum error;

	if (R_TextureReferenceIsValid(lightmap_source_array) && lightmap_compute_depth >= lightmap_array_size && lightmap_compute_size == lightmap_size) {
		return;
	}

	GLM_DeleteComputeLightmapArrays();

	GL_ConsumeErrors();
	GL_CreateTexturesWithIdentifier(texture_type_2d_array, 1, &lightmap_source_array, "lightmap_source_array");
	error = GL_TexStorage3D(GL_TEXTURE0, lightmap_source_array, 1, GL_RGBA32UI, lightmap_size, lightmap_size, lightmap_array_size, false);
	if (error != GL_NO_ERROR) {
		Sys_Error("Unable to create lightmap source array: error %u\n", error);
		return;
	}
	R_SetTextureArraySize(lightmap_source_array, lightmap_size, lightmap_size, lightmap_array_size, 16);
#ifdef DEBUG_MEMORY_ALLOCATIONS
	Sys_Printf("\nopengl-texture,alloc,%u,%d,%d,%d,%s\n", lightmap_source_array.index, lightmap_size, lightmap_size, lightmap_size * lightmap_size * lightmap_array_size * 16, "lightmap_source_array");
#endif

	GL_ConsumeErrors();
	GL_CreateTexturesWithIdentifier(texture_type_2d_array, 1, &lightmap_data_array, "lightmap_data_array");
	error = GL_TexStorage3D(GL_TEXTURE0, lightmap_data_array, 1, GL_RGBA32I, lightmap_size, lightmap_size, lightmap_array_size, false);
	if (error != GL_NO_ERROR) {
		Sys_Error("Unable to create lightmap data array: error %u\n", error);
		return;
	}
	R_SetTextureArraySize(lightmap_data_array, lightmap_size, lightmap_size, lightmap_array_size, 16);
#ifdef DEBUG_MEMORY_ALLOCATIONS
	Sys_Printf("\nopengl-texture,alloc,%u,%d,%d,%d,%s\n", lightmap_data_array.index, lightmap_size, lightmap_size, lightmap_size * lightmap_size * lightmap_array_size * 16, "lightmap_data_array");
#endif
	lightmap_compute_depth = lightmap_array_size;
	lightmap_compute_size = lightmap_size;
}

// Reuse one pair of compute inputs across all layers.
static void GLM_PrepareComputeLightmaps(void)
{
	compute_lightmap_t lm;
	int i;

	GLM_CreateComputeLightmapArrays();
	lm.computeData = Q_malloc(4 * lightmap_size * lightmap_size * sizeof(lm.computeData[0]));
	lm.sourcedata = Q_malloc(4 * lightmap_size * lightmap_size * sizeof(lm.sourcedata[0]));
	for (i = 0; i < lightmap_array_size && lightmaps[i].allocated[0]; ++i) {
		R_BuildComputeLightmap(i, &lm);
		GLM_UploadComputeLightmap(i, &lm);
	}
	Q_free(lm.computeData);
	Q_free(lm.sourcedata);
	lightmap_compute_arrays_current = true;
}

void GLM_ComputeLightmaps(void)
{
	int i, start;

	if (!GLM_CompileLightmapComputeProgram()) {
		return;
	}

	if (!lightmap_compute_arrays_current) {
		GLM_PrepareComputeLightmaps();
	}

	if (!R_BufferReferenceIsValid(r_buffer_brushmodel_lightstyles_ssbo)) {
		buffers.Create(r_buffer_brushmodel_lightstyles_ssbo, buffertype_storage, "lightstyles", sizeof(d_lightstylevalue), d_lightstylevalue, bufferusage_once_per_frame);
	}
	else {
		buffers.Update(r_buffer_brushmodel_lightstyles_ssbo, sizeof(d_lightstylevalue), d_lightstylevalue);
	}
	buffers.BindRange(r_buffer_brushmodel_lightstyles_ssbo, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_LIGHTSTYLES), buffers.BufferOffset(r_buffer_brushmodel_lightstyles_ssbo), sizeof(d_lightstylevalue));
	buffers.Update(r_buffer_brushmodel_surfacestolight_ssbo, surfaceTodoLength, surfaceTodoData);
	buffers.BindRange(r_buffer_brushmodel_surfacestolight_ssbo, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_SURFACES_TO_LIGHT), buffers.BufferOffset(r_buffer_brushmodel_surfacestolight_ssbo), surfaceTodoLength);

	GL_BindImageTexture(0, lightmap_source_array, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA32UI);
	GL_BindImageTexture(1, lightmap_texture_array, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
	GL_BindImageTexture(2, lightmap_data_array, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA32I);

	start = -1;
	for (i = 0; i < lightmap_array_size; ++i) {
		if (lightmaps[i].modified) {
			if (start < 0) {
				start = i;
			}
			lightmaps[i].modified = false;
		}
		else if (start >= 0) {
			R_ProgramUniform1i(r_program_uniform_lighting_firstLightmap, start);
			R_ProgramComputeDispatch(r_program_lightmap_compute, lightmap_size / HW_LIGHTING_BLOCK_SIZE, lightmap_size / HW_LIGHTING_BLOCK_SIZE, i - start);

			start = -1;
		}
	}

	if (start >= 0) {
		R_ProgramUniform1i(r_program_uniform_lighting_firstLightmap, start);
		R_ProgramComputeDispatch(r_program_lightmap_compute, lightmap_size / HW_LIGHTING_BLOCK_SIZE, lightmap_size / HW_LIGHTING_BLOCK_SIZE, lightmap_array_size - start);
	}
	R_ProgramMemoryBarrier(r_program_lightmap_compute);
}

void GLM_CreateLightmapTextures(void)
{
	int i, j;
	GLenum error;

	maximumSurfaceNumber = 0;
	for (j = 1; j < MAX_MODELS; j++) {
		model_t* m = cl.model_precache[j];
		if (!m) {
			break;
		}
		if (m->name[0] == '*') {
			continue;
		}
		if (m->isworldmodel) {
			maximumSurfaceNumber = max(maximumSurfaceNumber, m->numsurfaces);
		}
	}

	// Round up to nearest 32
	surfaceTodoLength = ((maximumSurfaceNumber + 31) / 32) * sizeof(unsigned int);
	Q_free(surfaceTodoData);
	surfaceTodoData = (unsigned int*)Q_malloc(surfaceTodoLength);
	if (!R_BufferReferenceIsValid(r_buffer_brushmodel_surfacestolight_ssbo)) {
		buffers.Create(r_buffer_brushmodel_surfacestolight_ssbo, buffertype_storage, "surfaces-to-light", surfaceTodoLength, NULL, bufferusage_once_per_frame);
	}
	else {
		buffers.EnsureSize(r_buffer_brushmodel_surfacestolight_ssbo, surfaceTodoLength);
	}

	lightmap_compute_arrays_current = false;
	if (R_HardwareLighting()) {
		GLM_PrepareComputeLightmaps();
	}
	else {
		GLM_DeleteComputeLightmapArrays();
	}

	if (R_TextureReferenceIsValid(lightmap_texture_array) && lightmap_depth >= lightmap_array_size && lightmap_texture_size == lightmap_size) {
		return;
	}

	if (R_TextureReferenceIsValid(lightmap_texture_array)) {
		R_DeleteTextureArray(&lightmap_texture_array);
	}

	GL_ConsumeErrors();
	GL_CreateTexturesWithIdentifier(texture_type_2d_array, 1, &lightmap_texture_array, "lightmap_texture_array");
	error = GL_TexStorage3D(GL_TEXTURE0, lightmap_texture_array, 1, GL_RGBA8, lightmap_size, lightmap_size, lightmap_array_size, true);
	if (error != GL_NO_ERROR) {
		Sys_Error("Unable to create lightmap texture array: error %u\n", error);
		return;
	}
	R_SetTextureArraySize(lightmap_texture_array, lightmap_size, lightmap_size, lightmap_array_size, 4);
#ifdef DEBUG_MEMORY_ALLOCATIONS
	Sys_Printf("\nopengl-texture,alloc,%u,%d,%d,%d,%s\n", lightmap_texture_array.index, lightmap_size, lightmap_size, lightmap_size * lightmap_size * lightmap_array_size * 4, "lightmap_texture_array");
#endif
	renderer.TextureSetFiltering(lightmap_texture_array, texture_minification_linear, texture_magnification_linear);
	renderer.TextureWrapModeClamp(lightmap_texture_array);
	lightmap_depth = lightmap_array_size;
	lightmap_texture_size = lightmap_size;
	for (i = 0; i < lightmap_array_size; ++i) {
		lightmaps[i].gl_texref = lightmap_texture_array;
	}
}

void GLM_InvalidateLightmapTextures(void)
{
	R_TextureReferenceInvalidate(lightmap_texture_array);
	R_TextureReferenceInvalidate(lightmap_data_array);
	R_TextureReferenceInvalidate(lightmap_source_array);
	lightmap_depth = 0;
	lightmap_compute_depth = 0;
	lightmap_compute_arrays_current = false;
}

void GLM_LightmapFrameInit(void)
{
	memset(surfaceTodoData, 0, surfaceTodoLength);
}

void GLM_LightmapShutdown(void)
{
	Q_free(surfaceTodoData);
	surfaceTodoLength = 0;
}

void GLM_RenderDynamicLightmaps(msurface_t* s, qbool world)
{
	R_RenderDynamicLightmaps(s, world);

	if (world && surfaceTodoData && s->surfacenum < maximumSurfaceNumber) {
		surfaceTodoData[s->surfacenum / 32] |= (1u << (s->surfacenum % 32));
		if (s->lightmaptexturenum >= 0 && s->lightmaptexturenum < lightmap_array_size) {
			lightmaps[s->lightmaptexturenum].modified = true;
		}
	}
}

void GLM_BuildLightmap(int i)
{
	GLenum format = GL_Supported(R_SUPPORT_BGRA_LIGHTMAPS) ? GL_BGRA : GL_RGBA;
	GLenum type = GL_UNSIGNED_INT_8_8_8_8_REV;

	GL_TexSubImage3D(
		0, lightmap_texture_array, 0, 0, 0, i, lightmap_size, lightmap_size, 1, format, type,
		lightmaps[i].rawdata
	);
}

void GLM_UploadLightmap(int textureUnit, int lightmapnum)
{
	const lightmap_data_t* lm = &lightmaps[lightmapnum];
	const void* data_source = lm->rawdata + (lm->change_area.t * lightmap_size + lm->change_area.l) * 4;
	GLenum format = GL_Supported(R_SUPPORT_BGRA_LIGHTMAPS) ? GL_BGRA : GL_RGBA;
	GLenum type = GL_Supported(R_SUPPORT_INT8888R_LIGHTMAPS) ? GL_UNSIGNED_INT_8_8_8_8_REV : GL_UNSIGNED_BYTE;

	glPixelStorei(GL_UNPACK_ROW_LENGTH, lightmap_size);
	GL_TexSubImage3D(textureUnit, lightmap_texture_array, 0, lm->change_area.l, lm->change_area.t, lightmapnum, lm->change_area.w, lm->change_area.h, 1, format, type, data_source);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

#endif // #ifdef RENDERER_OPTION_MODERN_OPENGL
