#version 450
// Fixed-function emulation vertex shader (Vulkan backend).
// Same logic as the GLES backend's vertex shader; the state arrives in a
// std140 uniform block instead of individual uniforms.
// Lighting mirrors the GL backend's GL_LIGHT/glMaterial state (eye space).

layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aTexCoord;
layout(location = 3) in vec3 aNormal;
layout(location = 4) in vec2 aTexCoord1;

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
	vec4 uAlpha;     // x alphaFunc, y alphaRef, z range fog (RANGEFOGENABLE)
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

layout(location = 0) out vec4 vColor;
layout(location = 1) out vec2 vTexCoord;
layout(location = 2) out float vFogCoord;
layout(location = 3) out vec2 vTexCoord1;

vec4 FixedFunctionLighting(vec3 eyePos, vec3 objectNormal)
{
	mat3 normalMat = mat3(frame.uNormalMat0.xyz, frame.uNormalMat1.xyz, frame.uNormalMat2.xyz);
	vec3 n = normalize(normalMat * objectNormal);
	vec3 color = frame.uMatEmissive.rgb + frame.uMatAmbient.rgb * frame.uGlobalAmbient.rgb;
	for (int i = 0; i < 8; ++i)
	{
		vec4 param = frame.uLightParam[i];
		if (param.z < 0.5)
			continue;
		vec4 pos = frame.uLightPos[i];
		vec3 toLight;
		float att = 1.0;
		if (pos.w < 0.5)
		{
			toLight = pos.xyz; // eye-space direction toward the light, already normalized
		}
		else
		{
			vec3 d = pos.xyz - eyePos;
			float dist = length(d);
			toLight = d / max(dist, 1e-20);
			vec4 a = frame.uLightAtten[i];
			att = 1.0 / (a.x + a.y * dist + a.z * dist * dist);
		}
		float spot = 1.0;
		vec4 dir = frame.uLightDir[i];
		if (dir.w > 0.5)
		{
			float c = dot(-toLight, dir.xyz);
			spot = (c >= param.x) ? pow(max(c, 0.0), param.y) : 0.0;
		}
		float f = att * spot;
		float ndl = max(dot(n, toLight), 0.0);
		color += f * (frame.uMatAmbient.rgb * frame.uLightAmbient[i].rgb +
					  frame.uMatDiffuse.rgb * frame.uLightDiffuse[i].rgb * ndl);
		if (frame.uLightFlags.y > 0.5)
		{
			vec3 h = normalize(toLight + vec3(0.0, 0.0, 1.0));
			float exponent = frame.uMatPower.x;
			float ndh = max(dot(n, h), 0.0);
			float spec = (exponent <= 0.0) ? 1.0 : pow(ndh, exponent);
			color += f * frame.uMatSpecular.rgb * frame.uLightSpecular[i].rgb * spec;
		}
	}
	return vec4(clamp(color, 0.0, 1.0), frame.uMatDiffuse.a);
}

// Texture coordinate generation, mirroring GLRenderBackend::ApplyState:
// the stage texture matrix multiplies the generated (or vertex-provided)
// coordinates, exactly as GL's texture matrix does. Mode values are the
// D3DTSS_TCI_* selector bits (TCI >> 16): 0 passthru, 1 cameraspace-normal,
// 2 cameraspace-position, 3 cameraspace-reflection, 4 spheremap.
vec2 StageTexCoord(vec2 vertexCoord, float hasVertexCoord, vec4 params, mat4 texMatrix,
				   vec4 eyePos, vec3 eyeNormal)
{
	int mode = int(params.x + 0.5);
	vec4 c;
	if (mode == 2)
		c = texMatrix * vec4(eyePos.xyz, 1.0);
	else if (mode == 1)
		c = texMatrix * vec4(eyeNormal, 1.0);
	else if (mode == 3)
	{
		vec3 u = normalize(eyePos.xyz);
		c = texMatrix * vec4(2.0 * dot(eyeNormal, u) * eyeNormal - u, 1.0);
	}
	else if (mode == 4)
	{
		vec3 u = normalize(eyePos.xyz);
		float m = 2.0 * sqrt(max(u.x * u.x + u.y * u.y + (u.z + 1.0) * (u.z + 1.0), 1e-20));
		c = texMatrix * vec4(u.x / m + 0.5, u.y / m + 0.5, 0.0, 1.0);
	}
	else if (hasVertexCoord > 0.5)
		c = texMatrix * vec4(vertexCoord, 0.0, 1.0);
	else
		// No per-vertex coordinates for this stage: the GL backend keeps the
		// legacy eye-linear behaviour applied through the texture matrix.
		c = texMatrix * vec4(eyePos.xyz, 1.0);
	if (params.y > 0.5)
		return c.xy / (abs(c.w) > 1e-20 ? c.w : 1.0);
	return c.xy;
}

void main()
{
	vec4 viewPos = frame.uView * (frame.uWorld * vec4(aPosition, 1.0));
	gl_Position = frame.uProj * viewPos;

	// D3DCOLOR is stored BGRA; the attribute arrives as (B, G, R, A).
	vColor = frame.uFlags.x > 0.5 ? vec4(aColor.b, aColor.g, aColor.r, aColor.a) : frame.uPrimaryColor;
	if (frame.uLightFlags.x > 0.5)
		vColor = FixedFunctionLighting(viewPos.xyz, aNormal);

	mat3 normalMat = mat3(frame.uNormalMat0.xyz, frame.uNormalMat1.xyz, frame.uNormalMat2.xyz);
	vec3 eyeNormal = normalize(normalMat * aNormal);
	vTexCoord = StageTexCoord(aTexCoord, frame.uStage0Params.w, frame.uStage0Params, frame.uTexMatrix,
							  viewPos, eyeNormal);
	vTexCoord1 = StageTexCoord(aTexCoord1, frame.uStage1AlphaOp.z, frame.uStage1Params, frame.uTexMatrix1,
							   viewPos, eyeNormal);

	// GL fixed-function fog uses the eye-space depth as the fog coordinate;
	// D3D9 RANGEFOGENABLE (vertex fog) switches to the eye-space distance.
	vFogCoord = (frame.uAlpha.z > 0.5) ? length(viewPos.xyz) : -viewPos.z;
	// Point lists and polygon-point fill rasterize with an explicit size; the
	// vertex shader must write it (unwritten PointSize is undefined).
	gl_PointSize = 1.0;
}
