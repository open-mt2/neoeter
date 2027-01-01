#version 300 es
precision highp float;

in vec4 vColor;
in vec2 vTexCoord;
in float vFogCoord;
in vec2 vTexCoord1;

uniform sampler2D uTexture;
uniform bool uUseTexture;
uniform int uColorOp;
uniform int uColorArg0;
uniform int uColorArg1;
uniform int uColorArg2;
uniform int uAlphaOp;
uniform int uAlphaArg1;
uniform int uAlphaArg2;
uniform sampler2D uTexture1;
uniform bool uUseTexture1;
uniform vec4 uStage1ColorOp; // x colorOp, y colorArg1, z colorArg2, w alphaOp
uniform vec4 uStage1AlphaOp; // x alphaArg1, y alphaArg2
uniform int uStage1ColorArg0;
uniform vec4 uTexFactor;
uniform bool uAlphaTest;
uniform int uAlphaFunc;
uniform float uAlphaRef;
uniform bool uFogEnable;
uniform int uFogMode;
uniform float uFogStart;
uniform float uFogEnd;
uniform float uFogDensity;
uniform vec4 uFogColor;

out vec4 fragColor;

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

vec3 ColorOperand(int arg, vec4 s)
{
	if ((arg & 0x20) != 0) return vec3(s.a);        // D3DTA_ALPHAREPLICATE -> GL_SRC_ALPHA
	if ((arg & 0x10) != 0) return vec3(1.0) - s.rgb; // D3DTA_COMPLEMENT -> ONE_MINUS_SRC_COLOR
	return s.rgb;
}

float AlphaOperand(int arg, vec4 s)
{
	if ((arg & 0x10) != 0) return 1.0 - s.a;        // D3DTA_COMPLEMENT -> ONE_MINUS_SRC_ALPHA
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
	// GL reference operand mapping: DISABLE/SELECTARG2 keep the arg1 modifier
	// on the source placed in slot 0 (GLRenderBackend::SetStageColorCombine).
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
	// Mirrors GLRenderBackend::SetStageAlphaCombine op-for-op (GL is the
	// reference: ADD and ADDSIGNED both emit GL_ADD, the rest MODULATE; slot 0
	// keeps arg1's alpha modifier even for DISABLE/SELECTARG2).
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

// D3D9 alpha test operates on the 8-bit alpha domain: ALPHAREF is an integer
// and the fragment alpha after texture blending is an 8-bit value. The
// backend passes the reference as ref/255 and the sampler returns the same
// 8-bit alpha as a float; comparing the two float encodings directly is not
// bit-exact across drivers (RADV unorm conversion vs the CPU-computed
// reference differ by one ULP, so EQUAL(128) discarded alpha 128). Quantise
// both sides to the 8-bit domain and compare integers.
int QuantizeAlpha(float a)
{
	return int(clamp(a, 0.0, 1.0) * 255.0 + 0.5);
}

bool AlphaPass(float a)
{
	int qa = QuantizeAlpha(a);
	int qr = QuantizeAlpha(uAlphaRef);
	if (uAlphaFunc == 1) return false;           // NEVER
	if (uAlphaFunc == 2) return qa < qr;         // LESS
	if (uAlphaFunc == 3) return qa == qr;        // EQUAL
	if (uAlphaFunc == 4) return qa <= qr;        // LESSEQUAL
	if (uAlphaFunc == 5) return qa > qr;         // GREATER
	if (uAlphaFunc == 6) return qa != qr;        // NOTEQUAL
	if (uAlphaFunc == 7) return qa >= qr;        // GREATEREQUAL
	return true;                                 // ALWAYS
}

void main()
{
	vec4 color = vColor;
	if (uUseTexture)
	{
		vec4 texel = texture(uTexture, vTexCoord);
		color.rgb = clamp(CombineColor(uColorOp, uColorArg0, uColorArg1, uColorArg2, texel, vColor, vColor,
									   uTexFactor), 0.0, 1.0);
		color.a = clamp(CombineAlpha(uAlphaOp, uAlphaArg1, uAlphaArg2, texel, vColor, vColor, uTexFactor), 0.0, 1.0);
	}

	// Stage 1, chained on the stage 0 result (GL_PREVIOUS).
	if (uUseTexture1)
	{
		vec4 texel = texture(uTexture1, vTexCoord1);
		vec4 previous = color;
		color.rgb = clamp(CombineColor(int(uStage1ColorOp.x), uStage1ColorArg0, int(uStage1ColorOp.y),
									   int(uStage1ColorOp.z), texel, previous, vColor, uTexFactor), 0.0, 1.0);
		color.a = clamp(CombineAlpha(int(uStage1ColorOp.w), int(uStage1AlphaOp.x), int(uStage1AlphaOp.y),
									 texel, previous, vColor, uTexFactor), 0.0, 1.0);
	}

	if (uAlphaTest && !AlphaPass(color.a))
		discard;

	if (uFogEnable)
	{
		float factor = 1.0;
		if (uFogMode == 0)
			factor = clamp((uFogEnd - vFogCoord) / max(uFogEnd - uFogStart, 1e-6), 0.0, 1.0);
		else if (uFogMode == 1)
			factor = clamp(exp(-uFogDensity * vFogCoord), 0.0, 1.0);
		else
			factor = clamp(exp(-(uFogDensity * vFogCoord) * (uFogDensity * vFogCoord)), 0.0, 1.0);
		color.rgb = mix(uFogColor.rgb, color.rgb, factor);
	}

	fragColor = color;
}
