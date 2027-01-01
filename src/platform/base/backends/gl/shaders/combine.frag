#version 120
uniform sampler2D uTex0;
uniform sampler2D uTex1;
uniform vec4 uStage0C; // x colorOp, y colorArg0, z colorArg1, w colorArg2
uniform vec4 uStage0A; // x alphaOp, y alphaArg1, z alphaArg2, w active
uniform vec4 uStage1C;
uniform vec4 uStage1A;
uniform vec4 uTexFactor;
uniform vec4 uFogColor;
uniform vec4 uFogParams; // x start, y end, z density, w fog mode (0 off, 1 linear, 2 exp, 3 exp2)
// Portable fog input: eye-space depth reconstructed from the same
// projection matrix the fixed transform uses, never gl_FogFragCoord (which
// the native Mesa 26.3.2 llvmpipe stack returns unfogged for a fragment
// shader over the fixed-function vertex pipeline).
uniform mat4 uProjInv;
uniform vec4 uViewport; // x, y, width, height
uniform float uFogRange; // 1 range fog (radial eye distance), 0 fragment depth
uniform float uDepthZeroToOne; // 1 when clip depth is [0,1] (ARB_clip_control, as the client)

vec4 ArgSource(int arg, vec4 texel, vec4 current, vec4 primary, vec4 tfactor)
{
	int sel = arg - (arg / 16) * 16;
	if (sel == 2) return texel;
	if (sel == 0) return primary;
	if (sel == 4) return primary;
	if (sel == 1) return current;
	if (sel == 5) return current;
	if (sel == 3) return tfactor;
	if (sel == 6) return tfactor;
	return texel;
}

vec3 ColorOperand(int arg, vec4 s)
{
	int q = arg / 16;
	int arep = q / 2;
	int comp = q - (q / 2) * 2;
	if (arep != 0) return vec3(s.a);
	if (comp != 0) return vec3(1.0) - s.rgb;
	return s.rgb;
}

float AlphaOperand(int arg, vec4 s)
{
	int q = arg / 16;
	int comp = q - (q / 2) * 2;
	if (comp != 0) return 1.0 - s.a;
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
	if (op == 1) return current.rgb;
	if (op == 2) return s0;
	if (op == 3) return s1;
	if (op == 5) return s0 * s1 * 2.0;
	if (op == 6) return s0 * s1 * 4.0;
	if (op == 7) return s0 + s1;
	if (op == 8) return s0 + s1 - 0.5;
	if (op == 9) return (s0 + s1 - 0.5) * 2.0;
	if (op == 10) return s0 - s1;
	if (op == 11) return s0 + s1 * (1.0 - s0);
	if (op == 12) return s0 * primary.a + s1 * (1.0 - primary.a);
	if (op == 13) return s0 * texel.a + s1 * (1.0 - texel.a);
	if (op == 14) return s0 * tfactor.a + s1 * (1.0 - tfactor.a);
	if (op == 15) return s0 + s1 * (1.0 - texel.a);
	if (op == 16) return s0 * current.a + s1 * (1.0 - current.a);
	if (op == 17) return s0;
	if (op == 18) return s0 + a1 * s1;
	if (op == 19) return s0 * s1 + vec3(a1);
	if (op == 20) return s0 + (1.0 - a1) * s1;
	if (op == 21) return (vec3(1.0) - s0) * s1 + vec3(a1);
	if (op == 25) return sA + s0 * s1;
	if (op == 26) return sA * s0 + (vec3(1.0) - sA) * s1;
	return s0 * s1;
}

float CombineAlpha(int op, int arg1, int arg2, vec4 texel, vec4 current, vec4 primary, vec4 tfactor)
{
	vec4 s1v = ArgSource(arg1, texel, current, primary, tfactor);
	vec4 s2v = ArgSource(arg2, texel, current, primary, tfactor);
	if (op == 1) return current.a;
	if (op == 2) return AlphaOperand(arg1, s1v);
	if (op == 3) return AlphaOperand(arg2, s2v);
	float s0 = AlphaOperand(arg1, s1v);
	float s1 = AlphaOperand(arg2, s2v);
	if (op == 7 || op == 8) return s0 + s1;
	if (op == 10) return s0 - s1;
	return s0 * s1;
}

float FogFactor(float c)
{
	if (uFogParams.w < 1.5)
		return clamp((uFogParams.y - c) / max(uFogParams.y - uFogParams.x, 1e-6), 0.0, 1.0);
	if (uFogParams.w < 2.5)
		return clamp(exp(-uFogParams.z * c), 0.0, 1.0);
	float d = uFogParams.z * c;
	return clamp(exp(-(d * d)), 0.0, 1.0);
}

float FogCoordFromDepth()
{
	vec2 ndc = ((gl_FragCoord.xy - uViewport.xy) / max(uViewport.zw, vec2(1.0))) * 2.0 - 1.0;
	// D3D-style clip depth [0,1] (ARB_clip_control, used by the client and
	// the harness) puts gl_FragCoord.z directly in NDC range; plain GL
	// maps NDC [-1,1] to [0,1].
	float ndcZ = uDepthZeroToOne > 0.5 ? gl_FragCoord.z : gl_FragCoord.z * 2.0 - 1.0;
	vec4 eyeH = uProjInv * vec4(ndc, ndcZ, 1.0);
	vec3 eye = eyeH.xyz / eyeH.w;
	return uFogRange > 0.5 ? length(eye) : abs(eye.z);
}

void main()
{
	vec4 primary = gl_Color;
	vec4 current = primary;
	if (uStage0A.w > 0.5)
	{
		// Projective divide: GL divides the transformed (s,t) by q at the
		// texture access; texture2DProj does the same for every q.
		vec4 texel = texture2DProj(uTex0, gl_TexCoord[0]);
		vec4 previous = current;
		current.rgb = clamp(CombineColor(int(uStage0C.x + 0.5), int(uStage0C.y + 0.5),
										 int(uStage0C.z + 0.5), int(uStage0C.w + 0.5),
										 texel, previous, primary, uTexFactor), 0.0, 1.0);
		current.a = clamp(CombineAlpha(int(uStage0A.x + 0.5), int(uStage0A.y + 0.5),
									   int(uStage0A.z + 0.5), texel, previous, primary, uTexFactor), 0.0, 1.0);
	}
	if (uStage1A.w > 0.5)
	{
		vec4 texel = texture2DProj(uTex1, gl_TexCoord[1]);
		vec4 previous = current;
		current.rgb = clamp(CombineColor(int(uStage1C.x + 0.5), int(uStage1C.y + 0.5),
										 int(uStage1C.z + 0.5), int(uStage1C.w + 0.5),
										 texel, previous, primary, uTexFactor), 0.0, 1.0);
		current.a = clamp(CombineAlpha(int(uStage1A.x + 0.5), int(uStage1A.y + 0.5),
									   int(uStage1A.z + 0.5), texel, previous, primary, uTexFactor), 0.0, 1.0);
	}
	vec3 color = current.rgb;
	if (uFogParams.w > 0.5)
		color = mix(uFogColor.rgb, color, FogFactor(FogCoordFromDepth()));
	gl_FragColor = vec4(color, current.a);
}
