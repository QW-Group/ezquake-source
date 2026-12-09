#ezquake-definitions

EZ_LAYOUT_BINDING(0) uniform sampler2DArray materialTex;
uniform bool alpha_test;

in vec3 TextureCoord;
in vec4 fsColor;

out vec4 frag_color;

void main()
{
	frag_color = texture(materialTex, TextureCoord);

	// Test the texture's own alpha, so that an entity's alpha fades the sprite instead of cutting it
	if (alpha_test && frag_color.a < 0.3) {
		discard;
	}

	frag_color *= fsColor;

#ifdef DRAW_FOG
	frag_color = applyFogBlend(frag_color, fogFragDepth());
#endif
}
