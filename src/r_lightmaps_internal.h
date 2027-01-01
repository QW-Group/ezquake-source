
#ifndef EZQUAKE_R_LIGHTMAPS_INTERNAL_HEADER
#define EZQUAKE_R_LIGHTMAPS_INTERNAL_HEADER

// Lightmaps are square, and sized to hold the largest surface of the map. See lightmap_size.
#define LIGHTMAP_SIZE_MIN 128
#define LIGHTMAP_SIZE_MAX 2048

typedef struct glRect_s {
	unsigned int l, t, w, h;
} glRect_t;

typedef struct {
	int* computeData;           // [4 * lightmap_size * lightmap_size]
	unsigned int* sourcedata;   // [4 * lightmap_size * lightmap_size]
} compute_lightmap_t;

typedef struct {
	const msurface_t* surface;
	int surfnum;
} lightmap_surface_t;

typedef struct lightmap_data_s {
	byte* rawdata;              // [4 * lightmap_size * lightmap_size]
	int* allocated;             // [lightmap_size]

	lightmap_surface_t* surfaces;
	int num_surfaces;
	int max_surfaces;

	texture_ref gl_texref;
	glpoly_t* poly_chain;
	msurface_t* drawflat_chain;
	msurface_t** drawflat_chain_tail;
	glRect_t change_area;
	qbool modified;
} lightmap_data_t;

extern lightmap_data_t* lightmaps;
extern unsigned int lightmap_array_size;
extern int lightmap_size;

void R_BuildComputeLightmap(int i, compute_lightmap_t* lm);
void GLM_LightmapFrameInit(void);
void GLM_RenderDynamicLightmaps(msurface_t* surface, qbool world);
void GLM_ComputeLightmaps(void);

#endif // EZQUAKE_R_LIGHTMAPS_INTERNAL_HEADER
