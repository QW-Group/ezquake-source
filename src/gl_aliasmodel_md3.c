/*
Copyright (C) 2011 fuh and ezQuake team

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// Code to display .md3 files

#include "quakedef.h"
#include "gl_model.h"
#include "gl_local.h"
#include "r_aliasmodel_md3.h"
#include "r_aliasmodel.h"
#include "vx_vertexlights.h" 
#include "r_matrix.h"

void GL_AliasModelFixNormals(vbo_model_vert_t* vbo_buffer, int v, int vertsPerPose);

// Preserve surface seams and triangle order. Zero means the vertex has not been used yet.
static int GL_MD3BuildIndexes(md3Header_t* header, uint32_t* indexes)
{
	md3Surface_t* surf;
	int surfnum, count = 0;

	MD3_ForEachSurface(header, surf, surfnum) {
		md3Triangle_t* triangles = MD3_SurfaceTriangles(surf);
		uint32_t* remap;
		int t, i;

		if (!surf->numTriangles) {
			continue;
		}
		remap = Q_calloc(surf->numVerts, sizeof(*remap));
		for (t = 0; t < surf->numTriangles; ++t) {
			for (i = 0; i < 3; ++i) {
				int vertex = triangles[t].indexes[i];

				if (!remap[vertex]) {
					remap[vertex] = ++count;
				}
				*indexes++ = remap[vertex] - 1;
			}
		}
		Q_free(remap);
	}
	return count;
}

void GLM_MakeAlias3DisplayLists(model_t* model)
{
	md3model_t* md3Model = (md3model_t *)Mod_Extradata(model);
	md3Header_t* pheader = MD3_HeaderForModel(md3Model);
	md3Surface_t* surf;
	int surfnum, framenum, vertsPerPose;
	vbo_model_vert_t *vbo, *pose;
	uint32_t* indexes;
	size_t indexBytes;

	model->indexesInVBO = 0;
	MD3_ForEachSurface(pheader, surf, surfnum) {
		model->indexesInVBO += 3 * surf->numTriangles;
	}
	if (!model->indexesInVBO) {
		model->vertsInVBO = 0;
		return;
	}

	indexBytes = model->indexesInVBO * sizeof(*indexes);
	indexes = Q_malloc(indexBytes);
	vertsPerPose = GL_MD3BuildIndexes(pheader, indexes);
	model->vertsInVBO = vertsPerPose * pheader->numFrames;
	model->temp_vbo_buffer = vbo = Q_malloc(sizeof(*vbo) * model->vertsInVBO + indexBytes);

	// Smoothing weights every triangle corner, including duplicates across surfaces.
	pose = Q_malloc(sizeof(*pose) * model->indexesInVBO);
	for (framenum = 0; framenum < pheader->numFrames; ++framenum) {
		int v = 0;

		MD3_ForEachSurface(pheader, surf, surfnum) {
			md3St_t* texCoords = MD3_SurfaceTextureCoords(surf);
			ezMd3XyzNormal_t* vertices = MD3_SurfaceVertices(surf) + framenum * surf->numVerts;
			md3Triangle_t* triangles = MD3_SurfaceTriangles(surf);
			int t, i;

			for (t = 0; t < surf->numTriangles; ++t) {
				for (i = 0; i < 3; ++i, ++v) {
					int vertex = triangles[t].indexes[i];

					VectorCopy(vertices[vertex].xyz, pose[v].position);
					VectorCopy(vertices[vertex].normal, pose[v].normal);
					pose[v].texture_coords[0] = texCoords[vertex].s;
					pose[v].texture_coords[1] = texCoords[vertex].t;
					pose[v].flags = 0;
				}
			}
		}

		GL_AliasModelFixNormals(pose, 0, model->indexesInVBO);
		for (v = 0; v < model->indexesInVBO; ++v) {
			vbo[framenum * vertsPerPose + indexes[v]] = pose[v];
		}
	}
	Q_free(pose);
	memcpy(MD3_TempIndexes(model), indexes, indexBytes);
	Q_free(indexes);
}
