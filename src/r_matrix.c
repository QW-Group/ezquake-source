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

#include "quakedef.h"
#include "gl_model.h"
#include "r_local.h"
#include "glc_matrix.h"
#include "r_draw.h"
#include "tr_types.h"

static float projectionMatrix[16];
static float modelMatrix[16];
static float identityMatrix[16] = {
	1, 0, 0, 0,
	0, 1, 0, 0,
	0, 0, 1, 0,
	0, 0, 0, 1
};

static void R_SetMatrix(float* target, const float* source)
{
	memcpy(target, source, sizeof(float) * 16);
}

void R_SetIdentityMatrix(float* matrix)
{
	R_SetMatrix(matrix, identityMatrix);
}

// 
static const float* R_OrthoMatrix(float left, float right, float top, float bottom, float zNear, float zFar)
{
	static float matrix[16];

	memset(matrix, 0, sizeof(matrix));
	matrix[0] = 2 / (right - left);
	matrix[5] = 2 / (top - bottom);
	matrix[10] = -2 / (zFar - zNear);
	matrix[12] = -(right + left) / (right - left);
	matrix[13] = -(top + bottom) / (top - bottom);
	matrix[14] = -(zFar + zNear) / (zFar - zNear);
	matrix[15] = 1;

	return matrix;
}

float* R_ModelviewMatrix(void)
{
	return modelMatrix;
}

float* R_ProjectionMatrix(void)
{
	return projectionMatrix;
}

void R_OrthographicProjection(float left, float right, float top, float bottom, float zNear, float zFar)
{
	// Deliberately inverting top & bottom here...
	R_SetMatrix(projectionMatrix, R_OrthoMatrix(left, right, bottom, top, zNear, zFar));
	R_Cache2DMatrix();

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_OrthographicProjection(left, right, top, bottom, zNear, zFar);
	}
#endif
}

void R_RotateMatrix(float* matrix, float angle, float x, float y, float z)
{
	vec3_t vec = { x, y, z };
	double s = sin(angle * M_PI / 180);
	double c = cos(angle * M_PI / 180);
	float rotation[16];
	float result[16];

	VectorNormalize(vec);
	x = vec[0];
	y = vec[1];
	z = vec[2];

	// Taken from https://www.khronos.org/registry/OpenGL-Refpages/gl2.1/xhtml/glRotate.xml
	rotation[0] = x * x * (1 - c) + c;
	rotation[4] = x * y * (1 - c) - z * s;
	rotation[8] = x * z * (1 - c) + y * s;
	rotation[12] = 0;
	rotation[1] = y * x * (1 - c) + z * s;
	rotation[5] = y * y * (1 - c) + c;
	rotation[9] = y * z * (1 - c) - x * s;
	rotation[13] = 0;
	rotation[2] = x * z * (1 - c) - y * s;
	rotation[6] = y * z * (1 - c) + x * s;
	rotation[10] = z * z * (1 - c) + c;
	rotation[14] = 0;
	rotation[3] = rotation[7] = rotation[11] = 0;
	rotation[15] = 1;

	R_MultiplyMatrix(rotation, matrix, result);
	R_SetMatrix(matrix, result);
}

void R_RotateVector(vec3_t vector, float angle, float x, float y, float z)
{
	vec3_t vec = { x, y, z };
	double s = sin(angle * M_PI / 180);
	double c = cos(angle * M_PI / 180);
	float rotation[16];
	float input[4] = { vector[0], vector[1], vector[2], 1 };
	float output[4];

	VectorNormalize(vec);
	x = vec[0];
	y = vec[1];
	z = vec[2];

	// Taken from https://www.khronos.org/registry/OpenGL-Refpages/gl2.1/xhtml/glRotate.xml
	rotation[0] = x * x * (1 - c) + c;
	rotation[4] = x * y * (1 - c) - z * s;
	rotation[8] = x * z * (1 - c) + y * s;
	rotation[12] = 0;
	rotation[1] = y * x * (1 - c) + z * s;
	rotation[5] = y * y * (1 - c) + c;
	rotation[9] = y * z * (1 - c) - x * s;
	rotation[13] = 0;
	rotation[2] = x * z * (1 - c) - y * s;
	rotation[6] = y * z * (1 - c) + x * s;
	rotation[10] = z * z * (1 - c) + c;
	rotation[14] = 0;
	rotation[3] = rotation[7] = rotation[11] = 0;
	rotation[15] = 1;

	R_MultiplyVector(rotation, input, output);
	VectorCopy(output, vector);
}

void R_TransformMatrix(float* matrix, float x, float y, float z)
{
	matrix[12] += matrix[0] * x + matrix[4] * y + matrix[8] * z;
	matrix[13] += matrix[1] * x + matrix[5] * y + matrix[9] * z;
	matrix[14] += matrix[2] * x + matrix[6] * y + matrix[10] * z;
	matrix[15] += matrix[3] * x + matrix[7] * y + matrix[11] * z;
}

void R_ScaleMatrix(float* matrix, float x_scale, float y_scale, float z_scale)
{
	matrix[0] *= x_scale;
	matrix[1] *= x_scale;
	matrix[2] *= x_scale;
	matrix[3] *= x_scale;
	matrix[4] *= y_scale;
	matrix[5] *= y_scale;
	matrix[6] *= y_scale;
	matrix[7] *= y_scale;
	matrix[8] *= z_scale;
	matrix[9] *= z_scale;
	matrix[10] *= z_scale;
	matrix[11] *= z_scale;
}

void R_MultiplyMatrix(const float* lhs, const float* rhs, float* target)
{
	target[0] = lhs[0] * rhs[0] + lhs[1] * rhs[4] + lhs[2] * rhs[8] + lhs[3] * rhs[12];
	target[1] = lhs[0] * rhs[1] + lhs[1] * rhs[5] + lhs[2] * rhs[9] + lhs[3] * rhs[13];
	target[2] = lhs[0] * rhs[2] + lhs[1] * rhs[6] + lhs[2] * rhs[10] + lhs[3] * rhs[14];
	target[3] = lhs[0] * rhs[3] + lhs[1] * rhs[7] + lhs[2] * rhs[11] + lhs[3] * rhs[15];

	target[4] = lhs[4] * rhs[0] + lhs[5] * rhs[4] + lhs[6] * rhs[8] + lhs[7] * rhs[12];
	target[5] = lhs[4] * rhs[1] + lhs[5] * rhs[5] + lhs[6] * rhs[9] + lhs[7] * rhs[13];
	target[6] = lhs[4] * rhs[2] + lhs[5] * rhs[6] + lhs[6] * rhs[10] + lhs[7] * rhs[14];
	target[7] = lhs[4] * rhs[3] + lhs[5] * rhs[7] + lhs[6] * rhs[11] + lhs[7] * rhs[15];

	target[8] = lhs[8] * rhs[0] + lhs[9] * rhs[4] + lhs[10] * rhs[8] + lhs[11] * rhs[12];
	target[9] = lhs[8] * rhs[1] + lhs[9] * rhs[5] + lhs[10] * rhs[9] + lhs[11] * rhs[13];
	target[10] = lhs[8] * rhs[2] + lhs[9] * rhs[6] + lhs[10] * rhs[10] + lhs[11] * rhs[14];
	target[11] = lhs[8] * rhs[3] + lhs[9] * rhs[7] + lhs[10] * rhs[11] + lhs[11] * rhs[15];

	target[12] = lhs[12] * rhs[0] + lhs[13] * rhs[4] + lhs[14] * rhs[8] + lhs[15] * rhs[12];
	target[13] = lhs[12] * rhs[1] + lhs[13] * rhs[5] + lhs[14] * rhs[9] + lhs[15] * rhs[13];
	target[14] = lhs[12] * rhs[2] + lhs[13] * rhs[6] + lhs[14] * rhs[10] + lhs[15] * rhs[14];
	target[15] = lhs[12] * rhs[3] + lhs[13] * rhs[7] + lhs[14] * rhs[11] + lhs[15] * rhs[15];
}

void R_MultiplyVector3f(const float* matrix, float x, float y, float z, float* result)
{
	const float vector[4] = { x, y, z, 1 };

	result[0] = matrix[0] * vector[0] + matrix[4] * vector[1] + matrix[8] * vector[2] + matrix[12] * vector[3];
	result[1] = matrix[1] * vector[0] + matrix[5] * vector[1] + matrix[9] * vector[2] + matrix[13] * vector[3];
	result[2] = matrix[2] * vector[0] + matrix[6] * vector[1] + matrix[10] * vector[2] + matrix[14] * vector[3];
	result[3] = matrix[3] * vector[0] + matrix[7] * vector[1] + matrix[11] * vector[2] + matrix[15] * vector[3];
}

void R_MultiplyVector(const float* matrix, const float* vector, float* result)
{
	result[0] = matrix[0] * vector[0] + matrix[4] * vector[1] + matrix[8] * vector[2] + matrix[12] * vector[3];
	result[1] = matrix[1] * vector[0] + matrix[5] * vector[1] + matrix[9] * vector[2] + matrix[13] * vector[3];
	result[2] = matrix[2] * vector[0] + matrix[6] * vector[1] + matrix[10] * vector[2] + matrix[14] * vector[3];
	result[3] = matrix[3] * vector[0] + matrix[7] * vector[1] + matrix[11] * vector[2] + matrix[15] * vector[3];
}

void R_MultiplyVector3fv(const float* matrix, const vec3_t vector, float* result)
{
	result[0] = matrix[0] * vector[0] + matrix[4] * vector[1] + matrix[8] * vector[2] + matrix[12];
	result[1] = matrix[1] * vector[0] + matrix[5] * vector[1] + matrix[9] * vector[2] + matrix[13];
	result[2] = matrix[2] * vector[0] + matrix[6] * vector[1] + matrix[10] * vector[2] + matrix[14];
	result[3] = matrix[3] * vector[0] + matrix[7] * vector[1] + matrix[11] * vector[2] + matrix[15];
}

void R_IdentityModelView(void)
{
	R_SetIdentityMatrix(R_ModelviewMatrix());

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_IdentityModelview();
	}
#endif
}

void R_GetModelviewMatrix(float* matrix)
{
	memcpy(matrix, modelMatrix, sizeof(modelMatrix));
}

void R_GetProjectionMatrix(float* matrix)
{
	memcpy(matrix, projectionMatrix, sizeof(projectionMatrix));
}

/*
==================
R_GetRefdefMatrices

Build the world modelview and projection matrices for the current r_refdef camera
into caller buffers, without touching the live matrices. Used by CSQC #310/#311
project/unproject, so the result reflects the current camera wherever in the frame
they are called, not whatever matrices are loaded (e.g. the 2D ortho of the HUD
pass). Mirrors R_StateDefault3D (modelview) and R_Frustum (projection) for a single
view; multiview adjustments are not applied.
==================
*/
void R_GetRefdefMatrices(float *model, float *proj)
{
	double zNear = R_NearPlaneZ();
	double zFar = R_FarPlaneZ();
	double aspect = (r_refdef.vrect.height > 0) ? (double)r_refdef.vrect.width / (double)r_refdef.vrect.height : 1.0;
	double ymax = zNear * tan(r_refdef.fov_y * M_PI / 360.0);
	double ymin = -ymax;
	double xmin = ymin * aspect;
	double xmax = ymax * aspect;

	// modelview: R_StateDefault3D sequence
	R_SetIdentityMatrix(model);
	R_RotateMatrix(model, -90, 1, 0, 0);
	R_RotateMatrix(model, 90, 0, 0, 1);
	R_RotateMatrix(model, -r_refdef.viewangles[2], 1, 0, 0);
	R_RotateMatrix(model, -r_refdef.viewangles[0], 0, 1, 0);
	R_RotateMatrix(model, -r_refdef.viewangles[1], 0, 0, 1);
	R_TransformMatrix(model, -r_refdef.vieworg[0], -r_refdef.vieworg[1], -r_refdef.vieworg[2]);

	// projection: R_Frustum formula
	memset(proj, 0, sizeof(float) * 16);
	proj[0] = (float)((2 * zNear) / (xmax - xmin));
	proj[5] = (float)((2 * zNear) / (ymax - ymin));
	proj[8] = (float)((xmax + xmin) / (xmax - xmin));
	proj[9] = (float)((ymax + ymin) / (ymax - ymin));
	proj[11] = -1;
	if (glConfig.reversed_depth) {
		proj[10] = 0;
		proj[14] = (float)zNear;
	}
	else {
		proj[10] = (float)(-(zFar + zNear) / (zFar - zNear));
		proj[14] = (float)(-2 * (zFar * zNear) / (zFar - zNear));
	}
}

void R_RotateModelview(float angle, float x, float y, float z)
{
	if (fmodf(angle, 360.0f) != 0) {
		R_RotateMatrix(modelMatrix, angle, x, y, z);

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
		if (R_UseImmediateOpenGL()) {
			GLC_RotateModelview(angle, x, y, z);
		}
#endif
	}
}

void R_TranslateModelview(float x, float y, float z)
{
	if (x != 0 || y != 0 || z != 0) {
		R_TransformMatrix(modelMatrix, x, y, z);

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
		if (R_UseImmediateOpenGL()) {
			GLC_TranslateModelview(x, y, z);
		}
#endif
	}
}

void R_IdentityProjectionView(void)
{
	R_SetIdentityMatrix(R_ProjectionMatrix());

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_IdentityProjectionView();
	}
#endif
}

void R_PushModelviewMatrix(float* matrix)
{
	memcpy(matrix, modelMatrix, sizeof(modelMatrix));
}

void R_PushProjectionMatrix(float* matrix)
{
	memcpy(matrix, projectionMatrix, sizeof(projectionMatrix));
}

void R_PopModelviewMatrix(const float* matrix)
{
	memcpy(modelMatrix, matrix, sizeof(modelMatrix));

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_PopModelviewMatrix(matrix);
	}
#endif
}

void R_PopProjectionMatrix(const float* matrix)
{
	memcpy(projectionMatrix, matrix, sizeof(projectionMatrix));

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_PopProjectionMatrix(matrix);
	}
#endif
}

void R_ScaleModelview(float xScale, float yScale, float zScale)
{
	R_ScaleMatrix(modelMatrix, xScale, yScale, zScale);

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_ScaleModelview(xScale, yScale, zScale);
	}
#endif
}

void R_Frustum(double left, double right, double bottom, double top, double zNear, double zFar)
{
	float perspective[16] = { 0 };
	float new_projection[16];

	perspective[0] = (2 * zNear) / (right - left);
	perspective[8] = (right + left) / (right - left);
	perspective[5] = (2 * zNear) / (top - bottom);
	perspective[9] = (top + bottom) / (top - bottom);
	perspective[10] = -(zFar + zNear) / (zFar - zNear);
	perspective[11] = -1;
	perspective[14] = -2 * (zFar * zNear) / (zFar - zNear);

	if (glConfig.reversed_depth) {
		// infinite far plane: z_ndc = zNear/dist, so near->1, infinity->0 (zFar unused)
		perspective[10] = 0;
		perspective[14] = zNear;
	}

	R_MultiplyMatrix(perspective, R_ProjectionMatrix(), new_projection);
	R_SetMatrix(R_ProjectionMatrix(), new_projection);

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		// all callers run R_IdentityProjectionView() first, so loading the computed
		// matrix is equivalent to multiplying here; glClipControl applies to the
		// fixed-function pipeline so GLC needs nothing else
		if (glConfig.reversed_depth) {
			GLC_PopProjectionMatrix(R_ProjectionMatrix());
		}
		else {
			GLC_Frustum(left, right, bottom, top, zNear, zFar);
		}
	}
#endif
}

// An orthographic projection for 3D drawing, with depth in the range R_Frustum gives
void R_Orthographic3D(float left, float right, float bottom, float top, float zNear, float zFar)
{
	float ortho[16];

	memcpy(ortho, R_OrthoMatrix(left, right, top, bottom, zNear, zFar), sizeof(ortho));
	if (glConfig.reversed_depth) {
		ortho[10] = 1 / (zFar - zNear);
		ortho[14] = zFar / (zFar - zNear);
	}
	R_SetMatrix(projectionMatrix, ortho);

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_PopProjectionMatrix(projectionMatrix);
	}
#endif
}

void GLM_MultiplyMatrixVector(float* matrix, vec3_t vector, float* result)
{
	result[0] = matrix[0] * vector[0] + matrix[4] * vector[1] + matrix[8] * vector[2] + matrix[12] * vector[3];
	result[1] = matrix[1] * vector[0] + matrix[5] * vector[1] + matrix[9] * vector[2] + matrix[13] * vector[3];
	result[2] = matrix[2] * vector[0] + matrix[6] * vector[1] + matrix[10] * vector[2] + matrix[14] * vector[3];
	result[3] = matrix[3] * vector[0] + matrix[7] * vector[1] + matrix[11] * vector[2] + matrix[15] * vector[3];
}

void R_RotateForEntity(const struct entity_s *e)
{
	R_TranslateModelview(e->origin[0], e->origin[1], e->origin[2]);

	R_RotateModelview(e->angles[1], 0, 0, 1);
	R_RotateModelview(-e->angles[0], 0, 1, 0);
	R_RotateModelview(e->angles[2], 1, 0, 0);

	if (e->scale && e->scale != 1) {
		R_ScaleModelview(e->scale, e->scale, e->scale);
	}
}

qbool R_Project3DCoordinates(float objx, float objy, float objz, float* winx, float* winy, float* winz)
{
	float model[16], proj[16];
	float in[4] = { objx, objy, objz, 1.0f };
	float out[4];
	int view[4];
	int i;

	R_GetModelviewMatrix(model);
	R_GetProjectionMatrix(proj);
	R_GetViewport(view);

	for (i = 0; i < 4; i++) {
		out[i] = in[0] * model[0 * 4 + i] + in[1] * model[1 * 4 + i] + in[2] * model[2 * 4 + i] + in[3] * model[3 * 4 + i];
	}

	for (i = 0; i < 4; i++) {
		in[i] = out[0] * proj[0 * 4 + i] + out[1] * proj[1 * 4 + i] + out[2] * proj[2 * 4 + i] + out[3] * proj[3 * 4 + i];
	}

	if (!in[3]) {
		return false;
	}

	VectorScale(in, 1 / in[3], in);
	*winx = view[0] + (1 + in[0]) * view[2] / 2;
	*winy = view[1] + (1 + in[1]) * view[3] / 2;
	// winz assumes [-1,1] NDC; under reverse-z this value is wrong, but it is
	// computed-and-ignored by all callers
	*winz = (1 + in[2]) / 2;

	return true;
}
