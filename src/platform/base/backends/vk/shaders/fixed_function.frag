#version 450
// Fixed-function emulation fragment shader (Vulkan backend).
// Same combine/alpha-test/fog logic as the GLES backend's fragment shader:
// the two texture stages are chained like the GL backend's GL_COMBINE texture
// environment, with the GL backend's operand semantics (D3DTA_COMPLEMENT,
// D3DTA_ALPHAREPLICATE, D3DTA_SPECULAR/TEMP/CONSTANT aliases).

layout(location = 0) in vec4 vColor;
layout(location = 1) in vec2 vTexCoord;
layout(location = 2) in float vFogCoord;
layout(location = 3) in vec2 vTexCoord1;

layout(set = 0, binding = 0, std140) uniform Frame
{
	mat4 uProj;
	mat4 uView;
	mat4 uWorld;
	mat4 uTexMatrix;
	vec4 uPrimaryColor;
	vec4 uTexFactor;
	vec4 uFogColor;
	vec4 uFogParams; // x start, y end, z density, w mode (0 off, 1 linear, 2 exp, 3 exp2)
	vec4 uFlags;     // x hasColor, y hasTexCoord, z useTexture, w alphaTest
	vec4 uAlpha;     // x alphaFunc, y alphaRef
	vec4 uColorOp;   // x colorOp, y colorArg1, z colorArg2, w alphaOp
	vec4 uAlphaOp;   // x alphaArg1, y alphaArg2
	vec4 uLightFlags;    // x lighting enabled, y specular enabled
	vec4 uGlobalAmbient; // rgb
	vec4 uMatAmbient;    // rgb
	vec4 uMatDiffuse;    // rgb, a
	vec4 uMatEmissive;   // rgb
	vec4 uMatSpecular;   // rgb
	vec4 uMatPower;      // x shininess
	vec4 uLightPos[8];   // xyz eye-space (w 1 positional, 0 directional); directional xyz normalized
	vec4 uLightDir[8];   // xyz eye-space spot direction, w 1 spot
	vec4 uLightDiffuse[8];
	vec4 uLightAmbient[8];
	vec4 uLightSpecular[8];
	vec4 uLightAtten[8]; // x constant, y linear, z quadratic
	vec4 uLightParam[8]; // x spot cutoff cosine, y spot exponent, z enabled
	vec4 uNormalMat0;    // inverse-transpose modelview, columns
	vec4 uNormalMat1;
	vec4 uNormalMat2;
	mat4 uTexMatrix1;    // stage 1 texture transform
	vec4 uStage0Params;  // x tci mode, y projected, z texture transform active, w vertex texcoords present
	vec4 uStage1Params;  // x tci mode, y projected, z texture transform active, w stage 1 texture bound
	vec4 uStage1ColorOp; // x colorOp, y colorArg1, z colorArg2, w alphaOp
	vec4 uStage1AlphaOp; // x alphaArg1, y alphaArg2, z vertex texcoords present, w reserved
} frame;

layout(set = 0, binding = 1) uniform sampler2D uTexture;
layout(set = 1, binding = 0) uniform sampler2D uTexture1;

layout(location = 0) out vec4 fragColor;

// Source selection for a D3DTA_* argument, matching GLRenderBackend::ToGLStageSource.
vec4 ArgSource(int arg, vec4 texel, vec4 current, vec4 primary, vec4 tfactor)
{
	int sel = arg & 0x0F;
	if (sel == 2) return texel;            // D3DTA_TEXTURE
	if (sel == 0) return primary;          // D3DTA_DIFFUSE
	if (sel == 4) return primary;          // D3DTA_SPECULAR (GL: primary colour)
	if (sel == 1) return current;          // D3DTA_CURRENT
	if (sel == 5) return current;          // D3DTA_TEMP (GL: previous)
	if (sel == 3) return tfactor;          // D3DTA_TFACTOR
	if (sel == 6) return tfactor;          // D3DTA_CONSTANT (GL: constant colour)
	return texel;
}

// RGB operand (GL: SRC_ALPHA for ALPHAREPLICATE, ONE_MINUS_SRC_COLOR for COMPLEMENT).
vec3 ColorOperand(int arg, vec4 s)
{
	if ((arg & 0x20) != 0) return vec3(s.a);
	if ((arg & 0x10) != 0) return vec3(1.0) - s.rgb;
	return s.rgb;
}

// Alpha operand (GL: ONE_MINUS_SRC_ALPHA for COMPLEMENT).
float AlphaOperand(int arg, vec4 s)
{
	if ((arg & 0x10) != 0) return 1.0 - s.a;
	return s.a;
}

vec3 CombineColor(int op, int arg0, int arg1, int arg2, vec4 texel, vec4 current, vec4 primary, vec4 tfactor)
{
	vec4 s0v = ArgSource(arg1, texel, current, primary, tfactor);
	vec4 s1v = ArgSource(arg2, texel, current, primary, tfactor);
	vec4 sAv = ArgSource(arg0, texel, current, primary, tfactor);
	vec3 s0 = ColorOperand(arg1, s0v);
	vec3 s1 = ColorOperand(arg2, s1v);
	vec3 sA = ColorOperand(arg0, sAv);
	float a1 = AlphaOperand(arg1, s0v);
	// GL reference operand mapping: REPLACE/DISABLE/SELECTARG2 keep the
	// arg1 modifier on the source placed in slot 0 (GLRenderBackend::
	// SetStageColorCombine sets OPERAND0_RGB once from arg1).
	if (op == 1) return ColorOperand(arg1, current);     // D3DTOP_DISABLE
	if (op == 2) return s0;                              // D3DTOP_SELECTARG1
	if (op == 3) return ColorOperand(arg1, s1v);         // D3DTOP_SELECTARG2
	if (op == 5) return s0 * s1 * 2.0;                   // D3DTOP_MODULATE2X
	if (op == 6) return s0 * s1 * 4.0;                   // D3DTOP_MODULATE4X
	if (op == 7) return s0 + s1;                         // D3DTOP_ADD
	if (op == 8) return s0 + s1 - 0.5;                   // D3DTOP_ADDSIGNED
	if (op == 9) return (s0 + s1 - 0.5) * 2.0;           // D3DTOP_ADDSIGNED2X
	if (op == 10) return s0 - s1;                        // D3DTOP_SUBTRACT
	if (op == 11) return s0 + s1 * (1.0 - s0);           // D3DTOP_ADDSMOOTH
	// D3D blends use the fixed secondary source alpha (diffuse/texture/factor/current).
	if (op == 12) return s0 * primary.a + s1 * (1.0 - primary.a);       // BLENDDIFFUSEALPHA
	if (op == 13) return s0 * texel.a + s1 * (1.0 - texel.a);           // BLENDTEXTUREALPHA
	if (op == 14) return s0 * tfactor.a + s1 * (1.0 - tfactor.a);       // BLENDFACTORALPHA
	if (op == 15) return s0 + s1 * (1.0 - texel.a);                     // BLENDTEXTUREALPHAPM
	if (op == 16) return s0 * current.a + s1 * (1.0 - current.a);       // BLENDCURRENTALPHA
	if (op == 17) return s0;                                            // D3DTOP_PREMODULATE
	if (op == 18) return s0 + a1 * s1;                                  // MODULATEALPHA_ADDCOLOR
	if (op == 19) return s0 * s1 + vec3(a1);                            // MODULATECOLOR_ADDALPHA
	if (op == 20) return s0 + (1.0 - a1) * s1;                          // MODULATEINVALPHA_ADDCOLOR
	if (op == 21) return (vec3(1.0) - s0) * s1 + vec3(a1);              // MODULATEINVCOLOR_ADDALPHA
	if (op == 25) return sA + s0 * s1;                                  // D3DTOP_MULTIPLYADD
	if (op == 26) return sA * s0 + (vec3(1.0) - sA) * s1;               // D3DTOP_LERP
	return s0 * s1;                                        // D3DTOP_MODULATE / default
}

float CombineAlpha(int op, int arg1, int arg2, vec4 texel, vec4 current, vec4 primary, vec4 tfactor)
{
	// Mirrors GLRenderBackend::SetStageAlphaCombine op-for-op (the GL backend is
	// the reference: ADD and ADDSIGNED both emit GL_ADD, the rest MODULATE;
	// slot 0 keeps arg1's alpha modifier even for DISABLE/SELECTARG2).
	vec4 s1v = ArgSource(arg1, texel, current, primary, tfactor);
	vec4 s2v = ArgSource(arg2, texel, current, primary, tfactor);
	if (op == 1) return AlphaOperand(arg1, current);
	if (op == 2) return AlphaOperand(arg1, s1v);
	if (op == 3) return AlphaOperand(arg1, s2v);
	float s0 = AlphaOperand(arg1, s1v);
	float s1 = AlphaOperand(arg2, s2v);
	if (op == 7 || op == 8) return s0 + s1;                // GL_ADD
	if (op == 10) return s0 - s1;                          // GL_SUBTRACT
	return s0 * s1;                                        // GL_MODULATE / default
}

bool AlphaPass(float a, int func, float ref)
{
	if (func == 1) return false;           // NEVER
	if (func == 2) return a < ref;         // LESS
	if (func == 3) return a == ref;        // EQUAL
	if (func == 4) return a <= ref;        // LESSEQUAL
	if (func == 5) return a > ref;         // GREATER
	if (func == 6) return a != ref;        // NOTEQUAL
	if (func == 7) return a >= ref;        // GREATEREQUAL
	return true;                           // ALWAYS
}

void main()
{
	vec4 color = vColor;

	// Stage 0. A disabled stage (both ops DISABLE) or a missing texture leaves
	// the incoming colour untouched, like GL's disabled texture unit.
	if (frame.uFlags.z > 0.5)
	{
		vec4 texel = texture(uTexture, vTexCoord);
		const int colorArg0 = int(frame.uAlphaOp.z);
		color.rgb = clamp(CombineColor(int(frame.uColorOp.x), colorArg0, int(frame.uColorOp.y),
									   int(frame.uColorOp.z), texel, vColor, vColor,
									   frame.uTexFactor), 0.0, 1.0);
		color.a = clamp(CombineAlpha(int(frame.uColorOp.w), int(frame.uAlphaOp.x), int(frame.uAlphaOp.y),
									 texel, vColor, vColor, frame.uTexFactor), 0.0, 1.0);
	}

	// Stage 1, chained on the stage 0 result (GL_PREVIOUS).
	if (frame.uStage1Params.w > 0.5)
	{
		vec4 texel = texture(uTexture1, vTexCoord1);
		vec4 previous = color;
		const int stage1ColorArg0 = int(frame.uStage1AlphaOp.w);
		color.rgb = clamp(CombineColor(int(frame.uStage1ColorOp.x), stage1ColorArg0,
									   int(frame.uStage1ColorOp.y), int(frame.uStage1ColorOp.z), texel,
									   previous, vColor, frame.uTexFactor), 0.0, 1.0);
		color.a = clamp(CombineAlpha(int(frame.uStage1ColorOp.w), int(frame.uStage1AlphaOp.x),
									 int(frame.uStage1AlphaOp.y), texel, previous, vColor,
									 frame.uTexFactor), 0.0, 1.0);
	}

	if (frame.uFlags.w > 0.5 && !AlphaPass(color.a, int(frame.uAlpha.x), frame.uAlpha.y))
		discard;

	float fogMode = frame.uFogParams.w;
	if (fogMode > 0.5)
	{
		float factor = 1.0;
		if (fogMode < 1.5)
			factor = clamp((frame.uFogParams.y - vFogCoord) / max(frame.uFogParams.y - frame.uFogParams.x, 1e-6), 0.0, 1.0);
		else if (fogMode < 2.5)
			factor = clamp(exp(-frame.uFogParams.z * vFogCoord), 0.0, 1.0);
		else
			factor = clamp(exp(-(frame.uFogParams.z * vFogCoord) * (frame.uFogParams.z * vFogCoord)), 0.0, 1.0);
		color.rgb = mix(frame.uFogColor.rgb, color.rgb, factor);
	}

	fragColor = color;
}
