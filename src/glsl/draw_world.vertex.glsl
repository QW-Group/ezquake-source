#ezquake-definitions

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 tex;
layout(location = 2) in vec3 lightmapCoord;
layout(location = 3) in vec2 detailCoord;
layout(location = 4) in int _instanceId;
layout(location = 5) in int vboFlags;
layout(location = 6) in vec3 flatColor;
layout(location = 7) in int surfaceNumber;

#ifndef DRAW_INSTANCED
uniform int instanceOffset;
#endif

centroid out vec3 TexCoordLightmap;
out vec3 TextureCoord;
#ifdef DRAW_TEXTURELESS
out vec3 TextureLessCoord;
#endif
#if defined(DRAW_LUMA_TEXTURES) || defined(DRAW_LUMA_TEXTURES_FB)
out vec3 LumaCoord;
#endif
#ifdef DRAW_DETAIL_TEXTURES
out vec2 DetailCoord;
#endif
out vec3 FlatColor;
flat out int Flags;
#if defined(DRAW_SKYBOX) || defined(DRAW_SKYDOME)
out vec3 Direction;
#endif
#ifdef DRAW_GEOMETRY
out vec3 Normal;
out vec4 UnClipped;

#ifdef EZ_HAS_SSBO
EZ_SSBO_LAYOUT(std140, EZQ_GL_BINDINGPOINT_WORLDMODEL_SURFACES) EZ_SSBO(surface_data) {
	model_surface surfaces[EZ_SSBO_ARRAY_SIZE(8192)];
};
#else
uniform samplerBuffer surfaceTex;
#endif
#endif

#ifdef DRAW_FLATFLOORS
out float mix_floor;
#endif
#ifdef DRAW_FLATWALLS
out float mix_wall;
#endif
#ifdef DRAW_ALPHATEST_ENABLED
out float alpha;
#endif
flat out int SamplerNumber;

EZ_SSBO_LAYOUT(std140, EZQ_GL_BINDINGPOINT_BRUSHMODEL_DRAWDATA) EZ_SSBO(WorldCvars) {
	WorldDrawInfo drawInfo[EZ_SSBO_ARRAY_SIZE(64)];
};
EZ_SSBO_LAYOUT(std140, EZQ_GL_BINDINGPOINT_BRUSHMODEL_SAMPLERS) EZ_SSBO(SamplerMappingsBuffer) {
	SamplerMapping samplerMapping[EZ_SSBO_ARRAY_SIZE(256)];
};


void main()
{
#ifndef DRAW_INSTANCED
	int modelId = _instanceId + instanceOffset;
#else
	int modelId = _instanceId;
#endif
	int materialNumber = int(tex.z);
	int drawCallFlags = drawInfo[modelId].drawFlags;
	float materialArrayIndex = 0.0;
	int textureFlags = 0;
	if ((drawCallFlags & EZQ_SURFACE_NO_MATERIAL) == 0) {
		materialArrayIndex = samplerMapping[drawInfo[modelId].samplerBase + materialNumber].layer;
		textureFlags = samplerMapping[drawInfo[modelId].samplerBase + materialNumber].flags;
	}
#ifdef DRAW_ALPHATEST_ENABLED
	alpha = drawInfo[modelId].alpha;
#endif
	SamplerNumber = drawInfo[modelId].sampler;

	gl_Position = projectionMatrix * drawInfo[modelId].mvMatrix * vec4(position, 1.0);
#ifdef DRAW_GEOMETRY
#ifdef EZ_HAS_SSBO
	Normal = surfaces[surfaceNumber].normal.xyz;
#else
	Normal = texelFetch(surfaceTex, surfaceNumber * WORLD_SURFACE_TEXELS).xyz;
#endif
	UnClipped = drawInfo[modelId].mvMatrix * vec4(position, 1.0);
#endif

	FlatColor = flatColor;
	Flags = vboFlags | drawCallFlags | textureFlags;

	if (lightmapCoord.z < 0) {
		TextureCoord = vec3(tex.xy, materialArrayIndex);
#if defined(DRAW_TEXTURELESS) && defined(DRAW_ALPHATEST_ENABLED)
		TextureLessCoord = TextureCoord;
#endif
		TexCoordLightmap = vec3(0, 0, 0);
#if defined(DRAW_SKYBOX) || defined(DRAW_SKYDOME)
		Direction = (position - cameraPosition);
#if defined(DRAW_SKYBOX)
		Direction = vec3(-Direction.y, Direction.z, Direction.x);
#endif
#endif
#ifdef DRAW_DETAIL_TEXTURES
		DetailCoord = vec2(0, 0);
#endif
#if defined(DRAW_LUMA_TEXTURES) || defined(DRAW_LUMA_TEXTURES_FB)
		LumaCoord = TextureCoord;
#endif

#ifdef DRAW_FLATFLOORS
		mix_floor = 0;
#endif
#ifdef DRAW_FLATWALLS
		mix_wall = 0;
#endif
	}
	else {
#if defined(DRAW_TEXTURELESS) && !defined(DRAW_ALPHATEST_ENABLED)
		TextureCoord = vec3(mix(tex.xy, vec2(0, 0), min(Flags & EZQ_SURFACE_WORLD, 1)), materialArrayIndex);
#elif defined(DRAW_TEXTURELESS)
		TextureLessCoord = vec3(mix(tex.xy, vec2(0, 0), min(Flags & EZQ_SURFACE_WORLD, 1)), materialArrayIndex);
		TextureCoord = vec3(tex.xy, materialArrayIndex);
#else
		TextureCoord = vec3(tex.xy, materialArrayIndex);
#endif

#if defined(DRAW_LUMA_TEXTURES) || defined(DRAW_LUMA_TEXTURES_FB)
		LumaCoord = (Flags & (EZQ_SURFACE_HAS_LUMA | EZQ_SURFACE_HAS_FB)) != 0 ? vec3(TextureCoord.st, TextureCoord.z + 1) : TextureCoord;
#endif
		TexCoordLightmap = lightmapCoord;
#ifdef DRAW_DETAIL_TEXTURES
		DetailCoord = detailCoord;
#endif

#if defined(DRAW_FLATFLOORS) || defined(DRAW_FLATWALLS)
		float is_floor = min(1, (Flags & EZQ_SURFACE_WORLD) * (Flags & EZQ_SURFACE_IS_FLOOR));
#endif
#ifdef DRAW_FLATFLOORS
		mix_floor = is_floor;
#endif
#ifdef DRAW_FLATWALLS
		mix_wall = min(1, (Flags & EZQ_SURFACE_WORLD) * (1 - is_floor));
#endif
	}
}
