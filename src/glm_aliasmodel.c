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

// Alias model rendering (modern)
#ifdef RENDERER_OPTION_MODERN_OPENGL

#include "quakedef.h"
#include "gl_model.h"
#include "gl_local.h"
#include "r_aliasmodel.h"
#include "tr_types.h"
#include "glsl/constants.glsl"
#include "rulesets.h"
#include "r_matrix.h"
#include "glm_vao.h"
#include "glm_local.h"
#include "r_texture.h"
#include "r_brushmodel.h" // R_PointIsUnderwater only
#include "r_buffers.h"
#include "r_program.h"
#include "r_renderer.h"
#include "gl_texture_internal.h"

void GLM_StateBeginAliasModelZPassBatch(void);
void GLM_StateBeginAliasModelBatch(qbool translucent, qbool additive);
void GLM_StateBeginAliasOutlineBatch(void);

// Retain complete CPU batches and upload disjoint GPU ranges once per view.
#define MAXIMUM_ALIASMODEL_DRAWCALLS 512
#define MAXIMUM_MATERIAL_SAMPLERS 32

typedef enum aliasmodel_draw_type_s {
	aliasmodel_draw_std,
	aliasmodel_draw_alpha,
	aliasmodel_draw_outlines,
	aliasmodel_draw_outlines_spec,
	aliasmodel_draw_shells,
	aliasmodel_draw_postscene,
	aliasmodel_draw_postscene_additive,
	aliasmodel_draw_postscene_shells,

	aliasmodel_draw_max
} aliasmodel_draw_type_t;

typedef struct aliasmodel_command_s {
	GLuint count;
	GLuint instanceCount;
	GLuint first; // First vertex for arrays, first index for elements.
	GLint baseVertex; // Negative for arrays until the indirect upload.
	GLuint baseInstance;
} aliasmodel_command_t;

// Material bindings for one draw call, allocated only for calls actually queued.
typedef struct aliasmodel_material_call_s {
	texture_ref textures[MAXIMUM_MATERIAL_SAMPLERS];
	int num_textures;
	int num_cmds;
} aliasmodel_material_call_t;

// Internal structure, filled in during initial pass over entities
typedef struct aliasmodel_draw_data_s {
	// Need to split standard & alpha model draws to cope with # of texture units available
	//   Outlines & shells are easier as they have 0 & 1 textures respectively
	aliasmodel_command_t indirect_buffer[MAXIMUM_ALIASMODEL_DRAWCALLS];
	aliasmodel_material_call_t* calls; // Retained sampler tables, independent of world capacity.
	int call_capacity;
	int total_cmds;
	int num_calls;
	int current_call;

	unsigned int indirect_buffer_offset;
} aliasmodel_draw_instructions_t;

typedef struct uniform_block_aliasmodel_s {
	float modelViewMatrix[16];
	// offset: 16 * float
	float color[4];
	float plrtopcolor[4];
	float plrbotcolor[4];
	int amFlags;
	float yaw_angle_rad;
	float shadelight;
	float ambientlight;
	int materialSamplerMapping;
	float lerpFraction;
	float minLumaMix;
	int pose2Offset;             // vertices from the drawn pose to the pose being lerped towards
} uniform_block_aliasmodel_t;

typedef struct block_aliasmodels_s {
	uniform_block_aliasmodel_t models[MAXIMUM_ALIASMODEL_DRAWCALLS];
} uniform_block_aliasmodels_t;

extern float r_framelerp;

#define DRAW_DETAIL_TEXTURES      (1 << 0)
#define DRAW_CAUSTIC_TEXTURES     (1 << 1)
#define DRAW_LERP_MUZZLEHACK      (1 << 3)
#define DRAW_FLAT_SHADING         (1 << 4)
#define DRAW_INSTANCED            (1 << 5)

// CPU records survive until every render pass has consumed every batch.
typedef struct aliasmodel_batch_s {
	uniform_block_aliasmodels_t data;
	texture_ref textures[MAXIMUM_ALIASMODEL_DRAWCALLS];
	aliasmodel_draw_instructions_t instructions[aliasmodel_draw_max];
	int count;
	int model_buffer_offset; // Byte offset of this batch in the shared GPU model buffer.
	struct aliasmodel_batch_s* next;
} aliasmodel_batch_t;

static aliasmodel_batch_t first_alias_batch;
static aliasmodel_batch_t* alias_batch = &first_alias_batch;
static aliasmodel_batch_t* bound_alias_batch; // Selected GPU range, invalidated at view/model reset.

// Retained contiguous staging avoids replacing a batch while another pass still needs it.
static byte* alias_model_upload;
static int alias_model_upload_capacity;
static byte* alias_indirect_upload;
static int alias_indirect_upload_capacity;

static int cached_mode;

// Without SSBOs (OpenGL < 4.3) the model data is read through a uniform block holding a
// section of MAX_ALIASMODEL_UNIFORM_BLOCK_MODELS models, and without base instance the
// model is picked with a uniform, so each model is drawn on its own.
static qbool GLM_AliasModelsDrawnIndividually(void)
{
	return !GL_ShaderBindingsSupported() || !GL_Supported(R_SUPPORT_INSTANCED_RENDERING);
}

// The section size (64 * 144 bytes) satisfies GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT.
static int bound_model_section;

static void GLM_BindAliasModelSection(int section)
{
	uintptr_t section_size = sizeof(alias_batch->data.models[0]) * MAX_ALIASMODEL_UNIFORM_BLOCK_MODELS;

	buffers.BindRange(r_buffer_aliasmodel_model_data, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_ALIASMODEL_DRAWDATA), buffers.BufferOffset(r_buffer_aliasmodel_model_data) + alias_batch->model_buffer_offset + section * section_size, section_size);
	bound_model_section = section;
}

#define GET_COLOR_VALUES(colr) (float[]){(float)gl_outline_color_##colr.color[0] / 255.0f,(float)gl_outline_color_##colr.color[1] / 255.0f,(float)gl_outline_color_##colr.color[2] / 255.0f}

static void R_SetAliasModelUniforms(int mode)
{
	extern cvar_t gl_outline_use_player_color, gl_outline_color_model, gl_outline_color_team, gl_outline_color_enemy;
	float scale = RuleSets_ModelOutlineScale();
	float *color_model, *color_enemy, *color_team;
	int use_player_color = gl_outline_use_player_color.integer;
	color_model = GET_COLOR_VALUES(model);
	color_enemy = gl_outline_color_enemy.string[0] ? GET_COLOR_VALUES(enemy) : color_model;
	color_team  = gl_outline_color_team .string[0] ? GET_COLOR_VALUES(team)  : color_model;

	if (cached_mode != mode) {
		R_ProgramUniform1i(r_program_uniform_aliasmodel_drawmode, mode);
		cached_mode = mode;
	}

	R_ProgramUniform1f(r_program_uniform_aliasmodel_outline_scale, scale);
	R_ProgramUniform1i(r_program_uniform_aliasmodel_outline_use_player_color, use_player_color);
	R_ProgramUniform3fv(r_program_uniform_aliasmodel_outline_color_model, color_model);
	R_ProgramUniform3fv(r_program_uniform_aliasmodel_outline_color_enemy, color_enemy);
	R_ProgramUniform3fv(r_program_uniform_aliasmodel_outline_color_team, color_team);
}

#undef GET_COLOR_VALUES

static int material_samplers_max;
static int material_sampler_units; // material samplers declared in the shader
static int TEXTURE_UNIT_MATERIAL;
static int TEXTURE_UNIT_CAUSTICS;
static const int TEXTURE_UNIT_POSES = 0;

// Buffer texture over the vertex data, so the vertex shader can read any second pose
texture_ref aliasmodel_pose_texture;

#ifdef C_ASSERT
C_ASSERT(sizeof(vbo_model_vert_t) == 16 * AM_VERTEX_TEXELS);
#endif

qbool GLM_CompileAliasModelProgram(void)
{
	extern cvar_t r_lerpmuzzlehack, gl_smoothmodels;

	unsigned int drawAlias_desiredOptions =
		(r_refdef2.drawCaustics ? DRAW_CAUSTIC_TEXTURES : 0) |
		(r_lerpmuzzlehack.integer ? DRAW_LERP_MUZZLEHACK : 0) |
		(gl_smoothmodels.integer ? 0 : DRAW_FLAT_SHADING) |
		(GLM_AliasModelsDrawnIndividually() ? 0 : DRAW_INSTANCED);

	if (R_ProgramRecompileNeeded(r_program_aliasmodel, drawAlias_desiredOptions)) {
		static char included_definitions[1024];

		included_definitions[0] = '\0';
		strlcat(included_definitions, va("#define SAMPLER_POSE_TEXTURE %d\n", TEXTURE_UNIT_POSES), sizeof(included_definitions));
		if (drawAlias_desiredOptions & DRAW_CAUSTIC_TEXTURES) {
			material_samplers_max = min(glConfig.texture_units - 2, MAXIMUM_MATERIAL_SAMPLERS);
			TEXTURE_UNIT_CAUSTICS = 1;
			TEXTURE_UNIT_MATERIAL = 2;

			strlcat(included_definitions, "#define DRAW_CAUSTIC_TEXTURES\n", sizeof(included_definitions));
			strlcat(included_definitions, "#define SAMPLER_CAUSTIC_TEXTURE 1\n", sizeof(included_definitions));
			strlcat(included_definitions, "#define SAMPLER_MATERIAL_TEXTURE_START 2\n", sizeof(included_definitions));
		}
		else {
			material_samplers_max = min(glConfig.texture_units - 1, MAXIMUM_MATERIAL_SAMPLERS);
			TEXTURE_UNIT_MATERIAL = 1;

			strlcat(included_definitions, "#define SAMPLER_MATERIAL_TEXTURE_START 1\n", sizeof(included_definitions));
		}

		if (GLM_AliasModelsDrawnIndividually()) {
			// Models are drawn one at a time with their texture bound, and the driver sets up
			// every sampler the program declares for each draw, so declare just one
			material_sampler_units = 1;
		}
		else {
			material_sampler_units = material_samplers_max;
		}
		strlcat(included_definitions, va("#define SAMPLER_COUNT %d\n", material_sampler_units), sizeof(included_definitions));
		if (drawAlias_desiredOptions & DRAW_LERP_MUZZLEHACK) {
			strlcat(included_definitions, "#define EZQ_ALIASMODEL_MUZZLEHACK\n", sizeof(included_definitions));
		}
		if (drawAlias_desiredOptions & DRAW_FLAT_SHADING) {
			strlcat(included_definitions, "#define EZQ_ALIASMODEL_FLATSHADING\n", sizeof(included_definitions));
		}

		// Initialise program for drawing image
		R_ProgramCompileWithInclude(r_program_aliasmodel, included_definitions);

		// Set sampler uniforms for GL < 4.3 (no layout(binding=N) support)
		if (!GL_ShaderBindingsSupported() && R_ProgramReady(r_program_aliasmodel)) {
			R_ProgramUse(r_program_aliasmodel);
			R_ProgramUniform1i(r_program_uniform_aliasmodel_posetex, TEXTURE_UNIT_POSES);
			if (drawAlias_desiredOptions & DRAW_CAUSTIC_TEXTURES) {
				R_ProgramUniform1i(r_program_uniform_aliasmodel_causticstex, TEXTURE_UNIT_CAUSTICS);
			}
			R_ProgramUniform1iArrayBase(r_program_uniform_aliasmodel_samplers, material_sampler_units, TEXTURE_UNIT_MATERIAL);
		}

		R_ProgramSetCustomOptions(r_program_aliasmodel, drawAlias_desiredOptions);
	}
	cached_mode = R_ProgramUniformGet1i(r_program_uniform_aliasmodel_drawmode, 0);

	if (!R_BufferReferenceIsValid(r_buffer_aliasmodel_drawcall_indirect)) {
		// Another view may replace data still used by earlier draws in the same frame.
		buffers.Create(r_buffer_aliasmodel_drawcall_indirect, buffertype_indirect, "aliasmodel-indirect-draw", sizeof(alias_batch->instructions[0].indirect_buffer) * aliasmodel_draw_max, NULL, bufferusage_reuse_per_frame);
	}

	if (!R_BufferReferenceIsValid(r_buffer_aliasmodel_model_data)) {
		buffers.Create(r_buffer_aliasmodel_model_data, buffertype_storage, "alias-data", sizeof(alias_batch->data), NULL, bufferusage_reuse_per_frame);
	}

	return R_ProgramReady(r_program_aliasmodel);
}

void GLM_CreateAliasModelVAO(void)
{
	GLM_FreeAliasModelBatches();
	R_GenVertexArray(vao_aliasmodel);

	GLM_ConfigureVertexAttribPointer(vao_aliasmodel, r_buffer_aliasmodel_vertex_data, 0, 3, GL_FLOAT, GL_FALSE, sizeof(vbo_model_vert_t), VBO_FIELDOFFSET(vbo_model_vert_t, position), 0);
	GLM_ConfigureVertexAttribPointer(vao_aliasmodel, r_buffer_aliasmodel_vertex_data, 1, 2, GL_FLOAT, GL_FALSE, sizeof(vbo_model_vert_t), VBO_FIELDOFFSET(vbo_model_vert_t, texture_coords), 0);
	GLM_ConfigureVertexAttribPointer(vao_aliasmodel, r_buffer_aliasmodel_vertex_data, 2, 3, GL_FLOAT, GL_FALSE, sizeof(vbo_model_vert_t), VBO_FIELDOFFSET(vbo_model_vert_t, normal), 0);
	GLM_ConfigureVertexAttribIPointer(vao_aliasmodel, r_buffer_instance_number, 3, 1, GL_UNSIGNED_INT, sizeof(GLuint), 0, 1);

	// Leave this VAO bound for the index upload, including builds with no MD3s.
	R_BindVertexArrayElementBuffer(r_buffer_none);

	{
		GLint max_texels = 0;

		// On macOS, reusing the pose texture can keep the previous vertex buffer alive.
		R_DeleteTexture(&aliasmodel_pose_texture);
		GL_CreateTexturesWithIdentifier(texture_type_buffer, 1, &aliasmodel_pose_texture, "aliasmodel-poses");
		R_TextureSetFlag(aliasmodel_pose_texture, TEX_NO_TEXTUREMODE);

		glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
		if (buffers.Size(r_buffer_aliasmodel_vertex_data) / 16 > (size_t)max_texels ||!GL_TexBuffer(aliasmodel_pose_texture, GL_RGBA32F, r_buffer_aliasmodel_vertex_data)) {
			Con_Printf("Alias model vertex data can't be read as a buffer texture, frames won't be interpolated\n");
			R_DeleteTexture(&aliasmodel_pose_texture);
		}
	}
}

static int AssignSampler(aliasmodel_draw_instructions_t* instr, texture_ref texture)
{
	int i;
	texture_ref* allocated_samplers;

	if (!R_TextureReferenceIsValid(texture)) {
		return 0;
	}
	if (instr->current_call >= instr->num_calls) {
		return -1;
	}

	allocated_samplers = instr->calls[instr->current_call].textures;
	for (i = 0; i < instr->calls[instr->current_call].num_textures; ++i) {
		if (R_TextureReferenceEqual(texture, allocated_samplers[i])) {
			return i;
		}
	}

	if (instr->calls[instr->current_call].num_textures < material_samplers_max) {
		allocated_samplers[instr->calls[instr->current_call].num_textures] = texture;
		return instr->calls[instr->current_call].num_textures++;
	}

	return -1;
}

static void GLM_NextAliasModelDrawCall(aliasmodel_draw_instructions_t* instr, qbool bind_default_textures)
{
	if (instr->num_calls == instr->call_capacity) {
		int capacity = instr->call_capacity ? instr->call_capacity * 2 : 8;
		if (capacity > MAXIMUM_ALIASMODEL_DRAWCALLS) {
			Host_Error("Alias model material batch overflow");
		}
		instr->calls = Q_realloc(instr->calls, capacity * sizeof(instr->calls[0]));
		instr->call_capacity = capacity;
	}

	instr->current_call = instr->num_calls;
	instr->num_calls++;
	memset(&instr->calls[instr->current_call], 0, sizeof(instr->calls[0]));
	if (bind_default_textures) {
		if (R_ProgramCustomOptions(r_program_aliasmodel) & DRAW_CAUSTIC_TEXTURES) {
			instr->calls[instr->current_call].textures[0] = underwatertexture;
			instr->calls[instr->current_call].num_textures++;
		}
	}
}

static void GLM_QueueDrawCall(aliasmodel_draw_type_t type, int vbo_start, int count, int firstIndex, int instance)
{
	int pos;
	aliasmodel_draw_instructions_t* instr = &alias_batch->instructions[type];
	aliasmodel_command_t* indirect;

	if (!instr->num_calls) {
		GLM_NextAliasModelDrawCall(instr, false);
	}

	if (instr->total_cmds >= MAXIMUM_ALIASMODEL_DRAWCALLS) {
		Host_Error("Alias model command batch overflow");
	}

	// Each call's commands follow the previous call's
	pos = instr->total_cmds++;
	instr->calls[instr->current_call].num_cmds++;
	indirect = &instr->indirect_buffer[pos];
	indirect->instanceCount = 1;
	indirect->baseInstance = instance;
	indirect->first = firstIndex < 0 ? vbo_start : firstIndex;
	indirect->baseVertex = firstIndex < 0 ? -1 : vbo_start;
	indirect->count = count;
}

static void GLM_QueueAliasModelDrawImpl(
	entity_t* ent, model_t* model, float* color, int vbo_start, int count, int firstIndex, texture_ref texture,
	int effects, float lerpFraction, int poseVertIndex2, qbool outline, int render_effects
)
{
	qbool shell = (effects & (EF_RED | EF_BLUE | EF_GREEN)) && R_TextureReferenceIsValid(shelltexture) && Ruleset_AllowPowerupShell(model);
	uniform_block_aliasmodel_t* uniform;
	aliasmodel_draw_type_t type = aliasmodel_draw_std;
	aliasmodel_draw_type_t shelltype = aliasmodel_draw_shells;
	aliasmodel_draw_instructions_t* instr;
	int textureSampler = -1;
	extern cvar_t gl_spec_xray;
	int i;

	// Compile here so we can work out how many samplers we have free to allocate per draw-call
	if (!GLM_CompileAliasModelProgram()) {
		return;
	}

	if (render_effects & RF_ADDITIVEBLEND) {
		type = aliasmodel_draw_postscene_additive;
		shell = false;
		outline = false;
	}
	else if ((render_effects & RF_WEAPONMODEL) && color[3] < 1) {
		type = aliasmodel_draw_postscene;
		shelltype = aliasmodel_draw_postscene_shells;
		outline = false;
	}
	else if (color[3] < 1) {
		type = aliasmodel_draw_alpha;
		outline = false;
	}

	if (alias_batch->count == MAXIMUM_ALIASMODEL_DRAWCALLS) {
		if (!alias_batch->next) {
			alias_batch->next = Q_calloc(1, sizeof(*alias_batch));
		}
		alias_batch = alias_batch->next;
	}
	instr = &alias_batch->instructions[type];

	if (!instr->num_calls) {
		GLM_NextAliasModelDrawCall(instr, true);
	}

	// Start another material call when the sampler table is full.
	textureSampler = (GLM_AliasModelsDrawnIndividually() ? 0 : AssignSampler(instr, texture));
	if (textureSampler < 0) {
		GLM_NextAliasModelDrawCall(instr, true);

		textureSampler = AssignSampler(instr, texture);
	}

	// Store static data ready for upload
	memset(&alias_batch->data.models[alias_batch->count], 0, sizeof(alias_batch->data.models[alias_batch->count]));
	uniform = &alias_batch->data.models[alias_batch->count];
	R_GetModelviewMatrix(uniform->modelViewMatrix);
	uniform->amFlags =
		(effects & EF_RED ? AMF_SHELLMODEL_RED : 0) |
		(effects & EF_GREEN ? AMF_SHELLMODEL_GREEN : 0) |
		(effects & EF_BLUE ? AMF_SHELLMODEL_BLUE : 0) |
		(R_TextureReferenceIsValid(texture) ? AMF_TEXTURE_MATERIAL : 0) |
		(render_effects & RF_CAUSTICS ? AMF_CAUSTICS : 0) |
		(render_effects & RF_WEAPONMODEL ? AMF_WEAPONMODEL : 0) |
		(ent->scoreboard != NULL ? ent->scoreboard->teammate ? AMF_TEAMMATE : 0 : 0) |
		(ent->renderfx & RF_BEHINDWALL ? AMF_BEHINDWALL : 0) |
		(ent->renderfx & RF_PLAYERMODEL ? AMF_PLAYERMODEL : 0) |
		(ent->renderfx & RF_VWEPMODEL ? AMF_VWEPMODEL : 0) |
		(model->renderfx & RF_LIMITLERP ? AMF_LIMITLERP : 0);
	uniform->yaw_angle_rad = ent->angles[YAW] * M_PI / 180.0;
	uniform->shadelight = ent->shadelight;
	uniform->ambientlight = ent->ambientlight;
	if (R_TextureReferenceIsValid(aliasmodel_pose_texture)) {
		uniform->lerpFraction = lerpFraction;
		uniform->pose2Offset = poseVertIndex2 - vbo_start;
	}
	uniform->color[0] = color[0];
	uniform->color[1] = color[1];
	uniform->color[2] = color[2];
	uniform->color[3] = color[3];
	uniform->materialSamplerMapping = textureSampler;
	alias_batch->textures[alias_batch->count] = texture;
	uniform->minLumaMix = 1.0f - (ent->full_light ? bound(0, gl_fb_models.integer, 1) : 0);
	if(ent->scoreboard != NULL) {
		int tc = 16 * (bound(0, ent->scoreboard->topcolor, 13)) + 8;
		int bc = 16 * (bound(0, ent->scoreboard->bottomcolor, 13)) + 8;
		byte top[] = { host_basepal[tc * 3], host_basepal[tc * 3 + 1], host_basepal[tc * 3 + 2] };
		byte bot[] = { host_basepal[bc * 3], host_basepal[bc * 3 + 1], host_basepal[bc * 3 + 2] };
		for(i = 0; i < 3; i++) uniform->plrtopcolor[i] = (float)top[i] / 256.0f;
		for(i = 0; i < 3; i++) uniform->plrbotcolor[i] = (float)bot[i] / 256.0f;
	}

	// Add to queues
	GLM_QueueDrawCall(type, vbo_start, count, firstIndex, alias_batch->count);
	if (outline) {
		GLM_QueueDrawCall(aliasmodel_draw_outlines, vbo_start, count, firstIndex, alias_batch->count);
	}
	if (shell) {
		GLM_QueueDrawCall(shelltype, vbo_start, count, firstIndex, alias_batch->count);
	}
	if((render_effects & RF_PLAYERMODEL) && (render_effects & RF_BEHINDWALL) &&
	   (cls.demoplayback || cls.mvdplayback) && gl_spec_xray.value)
	{
		GLM_QueueDrawCall(aliasmodel_draw_outlines_spec, vbo_start, count, firstIndex, alias_batch->count);
	}

	alias_batch->count++;
}

// Called for .mdl & .md3
void GLM_DrawAliasModelFrame(
	entity_t* ent, model_t* model, int poseVertIndex, int poseVertIndex2, int count, int firstIndex,
	texture_ref texture, qbool outline, int effects, int render_effects, float lerp_fraction
)
{
	float color[4];
	qbool invalidate_texture;

	if (lerp_fraction == 1) {
		poseVertIndex = poseVertIndex2;
		lerp_fraction = 0;
	}

	// TODO: Vertex lighting etc
	// TODO: Coloured lighting per-vertex?
	R_AliasModelColor(ent, color, &invalidate_texture);

	if (invalidate_texture) {
		R_TextureReferenceInvalidate(texture);
	}

	if (r_refdef2.drawCaustics && !r_refdef.noworld && R_PointIsUnderwater(ent->origin)) {
		render_effects |= RF_CAUSTICS;
	}

	GLM_QueueAliasModelDrawImpl(
		ent, model, color, poseVertIndex, count, firstIndex,
		texture, effects, lerp_fraction, poseVertIndex2, outline, render_effects
	);
}

// .mdl rendering
void GLM_DrawAliasFrame(
	entity_t* ent, model_t* model, int pose1, int pose2,
	texture_ref texture, texture_ref fb_texture,
	qbool outline, int effects, int render_effects, float lerpfrac
)
{
	aliashdr_t* paliashdr = (aliashdr_t*) Mod_Extradata(model);
	int vertIndex = model->vbo_start + pose1 * paliashdr->vertsPerPose;
	int nextVertIndex = model->vbo_start + pose2 * paliashdr->vertsPerPose;

	GLM_DrawAliasModelFrame(
		ent, model, vertIndex, nextVertIndex, paliashdr->vertsPerPose, -1,
		texture, outline, effects, render_effects, lerpfrac
	);
}

// Select a retained GPU range without uploading it again for another pass.
static void GLM_SelectAliasModelBatch(aliasmodel_batch_t* batch)
{
	alias_batch = batch;
	if (bound_alias_batch == batch) {
		return;
	}
	bound_alias_batch = batch;

	if (GL_ShaderBindingsSupported()) {
		buffers.BindRange(r_buffer_aliasmodel_model_data, EZQ_STORAGE_BLOCK_BINDING(EZQ_GL_BINDINGPOINT_ALIASMODEL_DRAWDATA), buffers.BufferOffset(r_buffer_aliasmodel_model_data) + batch->model_buffer_offset, sizeof(batch->data.models[0]) * batch->count);
	}
	else {
		GLM_BindAliasModelSection(0);
	}
}

void GLM_PrepareAliasModelBatches(void)
{
	aliasmodel_batch_t* batch;
	int i, model_size = 0, model_used = 0, indirect_size = 0;
	int model_stride = sizeof(first_alias_batch.data);
	int alignment = GL_ShaderBindingsSupported() ? glConfig.shaderStorageBufferOffsetAlignment : glConfig.uniformBufferOffsetAlignment;
	qbool individual = GLM_AliasModelsDrawnIndividually();

	if (!first_alias_batch.count || !GLM_CompileAliasModelProgram()) {
		return;
	}

	if (alignment > 1) {
		model_stride = ((model_stride + alignment - 1) / alignment) * alignment;
	}

	// Assign ranges before resizing; commands keep batch-local model indices.
	for (batch = &first_alias_batch; batch && batch->count; batch = batch->next) {
		batch->model_buffer_offset = model_size;
		model_used = model_size + sizeof(batch->data.models[0]) * batch->count;
		model_size += model_stride;
		if (!individual) {
			for (i = 0; i < aliasmodel_draw_max; ++i) {
				aliasmodel_draw_instructions_t* instr = &batch->instructions[i];

				instr->indirect_buffer_offset = indirect_size;
				indirect_size += sizeof(instr->indirect_buffer[0]) * instr->total_cmds;
			}
		}
	}

	if (model_size > alias_model_upload_capacity) {
		alias_model_upload = Q_realloc(alias_model_upload, model_size);
		memset(alias_model_upload + alias_model_upload_capacity, 0, model_size - alias_model_upload_capacity);
		alias_model_upload_capacity = model_size;
	}
	buffers.EnsureSize(r_buffer_aliasmodel_model_data, model_size);
	if (indirect_size) {
		if (indirect_size > alias_indirect_upload_capacity) {
			alias_indirect_upload = Q_realloc(alias_indirect_upload, indirect_size);
			alias_indirect_upload_capacity = indirect_size;
		}
		buffers.EnsureSize(r_buffer_aliasmodel_drawcall_indirect, indirect_size);
	}

	R_TraceEnterNamedRegion(__func__);
	for (batch = &first_alias_batch; batch && batch->count; batch = batch->next) {
		memcpy(alias_model_upload + batch->model_buffer_offset, batch->data.models, sizeof(batch->data.models[0]) * batch->count);
		if (!individual) {
			for (i = 0; i < aliasmodel_draw_max; ++i) {
				aliasmodel_draw_instructions_t* instr = &batch->instructions[i];

				if (instr->total_cmds) {
					aliasmodel_command_t* dst = (aliasmodel_command_t*)(alias_indirect_upload + instr->indirect_buffer_offset);
					int j;

					// DrawElementsIndirect uses all five words. DrawArraysIndirect reads baseInstance in the fourth.
					for (j = 0; j < instr->total_cmds; ++j) {
						dst[j] = instr->indirect_buffer[j];
						if (dst[j].baseVertex < 0) {
							dst[j].baseVertex = dst[j].baseInstance;
						}
					}
				}
			}
		}
	}

	buffers.Update(r_buffer_aliasmodel_model_data, model_used, alias_model_upload);
	if (indirect_size) {
		buffers.Update(r_buffer_aliasmodel_drawcall_indirect, indirect_size, alias_indirect_upload);
	}
	bound_alias_batch = NULL;
	R_TraceLeaveNamedRegion();
}

// Each command is drawn with the instanceOffset uniform picking its model, but consecutive
// models drawn with the same pose & texture are drawn instanced, the _instanceId vertex
// attribute counting up from 0 (there's no base instance) picking each model in the run.
static int GLM_DrawAliasModelsIndividually(aliasmodel_draw_instructions_t* instr, int cmd_start, int call_index, qbool bind_materials)
{
	aliasmodel_command_t* cmds = &instr->indirect_buffer[cmd_start];
	int num_cmds = instr->calls[call_index].num_cmds;
	qbool sections = !GL_ShaderBindingsSupported();
	int j, run;

	for (j = 0; j < num_cmds; j += run) {
		aliasmodel_command_t* cmd = &cmds[j];
		qbool instanced = cmd->baseVertex >= 0 ? GL_DrawElementsInstancedBaseVertexAvailable() : GL_DrawArraysInstancedAvailable();
		int model = cmd->baseInstance;
		int section = 0;

		if (sections) {
			section = model / MAX_ALIASMODEL_UNIFORM_BLOCK_MODELS;
			if (section != bound_model_section) {
				GLM_BindAliasModelSection(section);
			}
			model -= section * MAX_ALIASMODEL_UNIFORM_BLOCK_MODELS;
		}

		for (run = 1; j + run < num_cmds && instanced; ++run) {
			aliasmodel_command_t* next = &cmds[j + run];

			if (next->first != cmd->first || next->baseVertex != cmd->baseVertex || next->count != cmd->count || next->baseInstance != cmd->baseInstance + run) {
				break;
			}
			if (sections && next->baseInstance / MAX_ALIASMODEL_UNIFORM_BLOCK_MODELS != section) {
				break;
			}
			if (bind_materials && !R_TextureReferenceEqual(alias_batch->textures[next->baseInstance], alias_batch->textures[cmd->baseInstance])) {
				break;
			}
		}

		if (bind_materials && R_TextureReferenceIsValid(alias_batch->textures[cmd->baseInstance])) {
			renderer.TextureUnitBind(TEXTURE_UNIT_MATERIAL, alias_batch->textures[cmd->baseInstance]);
		}
		R_ProgramUniform1i(r_program_uniform_aliasmodel_instanceOffset, model);

		if (cmd->baseVertex >= 0) {
			void* indices = (void*)((uintptr_t)cmd->first * sizeof(uint32_t));

			if (run > 1) {
				GL_DrawElementsInstancedBaseVertex(GL_TRIANGLES, cmd->count, GL_UNSIGNED_INT, indices, run, cmd->baseVertex);
			}
			else {
				GL_DrawElementsBaseVertex(GL_TRIANGLES, cmd->count, GL_UNSIGNED_INT, indices, cmd->baseVertex);
			}
		}
		else if (run > 1) {
			GL_DrawArraysInstanced(GL_TRIANGLES, cmd->first, cmd->count, run);
		}
		else {
			GL_DrawArrays(GL_TRIANGLES, cmd->first, cmd->count);
		}
	}

	return num_cmds;
}

// Draws the models queued in one call, returns the number of commands drawn
static int GLM_DrawAliasModelCall(aliasmodel_draw_instructions_t* instr, int cmd_start, int call_index, uintptr_t extra_offset, qbool bind_materials)
{
	int limit = cmd_start + instr->calls[call_index].num_cmds;
	int start, end;

	if (GLM_AliasModelsDrawnIndividually()) {
		return GLM_DrawAliasModelsIndividually(instr, cmd_start, call_index, bind_materials);
	}

	if (bind_materials && instr->calls[call_index].num_textures) {
		renderer.TextureUnitMultiBind(TEXTURE_UNIT_MATERIAL, instr->calls[call_index].num_textures, instr->calls[call_index].textures);
	}

	// Preserve draw order and the material table across mixed MDL and MD3 runs.
	for (start = cmd_start; start < limit; start = end) {
		qbool indexed = instr->indirect_buffer[start].baseVertex >= 0;
		const void* offset = (const void*)(extra_offset + instr->indirect_buffer_offset + start * sizeof(aliasmodel_command_t));

		end = start + 1;
		while (end < limit && (instr->indirect_buffer[end].baseVertex >= 0) == indexed) {
			++end;
		}
		if (indexed) {
			GL_MultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, offset, end - start, sizeof(aliasmodel_command_t));
		}
		else {
			GL_MultiDrawArraysIndirect(GL_TRIANGLES, offset, end - start, sizeof(aliasmodel_command_t));
		}
	}
	return instr->calls[call_index].num_cmds;
}

// Check the complete frame, rather than only the last batch selected for upload.
static qbool GLM_HasAliasModelCalls(aliasmodel_draw_type_t type)
{
	aliasmodel_batch_t* batch;
	for (batch = &first_alias_batch; batch && batch->count; batch = batch->next) {
		if (batch->instructions[type].num_calls) {
			return true;
		}
	}
	return false;
}

// Consume every batch in one pass before starting outlines, alpha or the next pass.
static void GLM_DrawPreparedAliasCalls(aliasmodel_draw_type_t type, qbool bind_materials)
{
	aliasmodel_batch_t* batch;
	for (batch = &first_alias_batch; batch && batch->count; batch = batch->next) {
		aliasmodel_draw_instructions_t* instr = &batch->instructions[type];
		uintptr_t extra_offset = 0;
		int i, call_start = 0;
		if (!instr->num_calls) {
			continue;
		}
		GLM_SelectAliasModelBatch(batch);
		if (!GLM_AliasModelsDrawnIndividually()) {
			buffers.Bind(r_buffer_aliasmodel_drawcall_indirect);
			extra_offset = buffers.BufferOffset(r_buffer_aliasmodel_drawcall_indirect);
		}
		for (i = 0; i < instr->num_calls; ++i) {
			call_start += GLM_DrawAliasModelCall(instr, call_start, i, extra_offset, bind_materials);
		}
	}
}

static void GLM_RenderPreparedEntities(aliasmodel_draw_type_t type)
{
	GLint mode = (type == aliasmodel_draw_shells || type == aliasmodel_draw_postscene_shells ? EZQ_ALIAS_MODE_SHELLS : EZQ_ALIAS_MODE_NORMAL);
	qbool translucent = (type != aliasmodel_draw_std && type != aliasmodel_draw_postscene_additive);
	qbool additive = (type == aliasmodel_draw_postscene_additive);
	qbool shells = (type == aliasmodel_draw_shells || type == aliasmodel_draw_postscene_shells);

	if (!GLM_HasAliasModelCalls(type) || !GLM_CompileAliasModelProgram()) {
		return;
	}

	R_ProgramUse(r_program_aliasmodel);
	R_SetAliasModelUniforms(mode);
	if (R_TextureReferenceIsValid(aliasmodel_pose_texture)) {
		renderer.TextureUnitBind(TEXTURE_UNIT_POSES, aliasmodel_pose_texture);
	}
	// We have prepared the draw calls earlier in the frame so very trival logic here
	if (r_refdef2.drawCaustics) {
		renderer.TextureUnitBind(TEXTURE_UNIT_CAUSTICS, underwatertexture);
	}
	if (shells) {
		renderer.TextureUnitBind(TEXTURE_UNIT_MATERIAL, shelltexture);
	}

	// Depth pre-pass to make viewmodel look good.
	if (type == aliasmodel_draw_postscene) {
		GLM_StateBeginAliasModelZPassBatch();
		GLM_DrawPreparedAliasCalls(type, false);
	}

	GLM_StateBeginAliasModelBatch(translucent, additive);
	GLM_DrawPreparedAliasCalls(type, !shells);

	if (type == aliasmodel_draw_std && GLM_HasAliasModelCalls(aliasmodel_draw_outlines_spec)) {
		R_TraceEnterNamedRegion("GLM_DrawOutlineBatch");
		R_SetAliasModelUniforms(EZQ_ALIAS_MODE_OUTLINES_SPEC);

		R_ApplyRenderingState(r_state_aliasmodel_outline_spec);

		GLM_DrawPreparedAliasCalls(aliasmodel_draw_outlines_spec, false);
		R_TraceLeaveNamedRegion();
	}

	if (type == aliasmodel_draw_std && GLM_HasAliasModelCalls(aliasmodel_draw_outlines)) {
		R_TraceEnterNamedRegion("GLM_DrawOutlineBatch");
		R_SetAliasModelUniforms(EZQ_ALIAS_MODE_OUTLINES);

		GLM_StateBeginAliasOutlineBatch();

		GLM_DrawPreparedAliasCalls(aliasmodel_draw_outlines, false);
		R_TraceLeaveNamedRegion();
	}
}

void GLM_DrawAliasModelBatches(void)
{
	GLM_RenderPreparedEntities(aliasmodel_draw_std);
	GLM_RenderPreparedEntities(aliasmodel_draw_alpha);
	GLM_RenderPreparedEntities(aliasmodel_draw_shells);
}

void GLM_DrawAliasModelPostSceneBatches(void)
{
	GLM_RenderPreparedEntities(aliasmodel_draw_postscene);
	GLM_RenderPreparedEntities(aliasmodel_draw_postscene_additive);
	GLM_RenderPreparedEntities(aliasmodel_draw_postscene_shells);
}

void GLM_InitialiseAliasModelBatches(void)
{
	aliasmodel_batch_t* batch;
	int i;
	for (batch = &first_alias_batch; batch; batch = batch->next) {
		batch->count = 0;
		for (i = 0; i < aliasmodel_draw_max; ++i) {
			aliasmodel_draw_instructions_t* instr = &batch->instructions[i];
			instr->num_calls = instr->current_call = instr->total_cmds = 0;
		}
	}
	alias_batch = &first_alias_batch;
	bound_alias_batch = NULL;
}

// Release retained CPU batches at map/model recreation and renderer shutdown.
void GLM_FreeAliasModelBatches(void)
{
	aliasmodel_batch_t* batch = &first_alias_batch;
	while (batch) {
		aliasmodel_batch_t* next = batch->next;
		int i;
		for (i = 0; i < aliasmodel_draw_max; ++i) {
			Q_free(batch->instructions[i].calls);
		}
		if (batch != &first_alias_batch) {
			Q_free(batch);
		}
		batch = next;
	}
	Q_free(alias_model_upload);
	Q_free(alias_indirect_upload);
	alias_model_upload_capacity = alias_indirect_upload_capacity = 0;
	memset(&first_alias_batch, 0, sizeof(first_alias_batch));
	alias_batch = &first_alias_batch;
	bound_alias_batch = NULL;
}

void GLM_AliasModelShadow(entity_t* ent)
{
	// MEAG: TODO
	// aliashdr_t* paliashdr = (aliashdr_t *)Mod_Extradata(ent->model); // locate the proper data
}

#endif // RENDERER_OPTION_MODERN_OPENGL
