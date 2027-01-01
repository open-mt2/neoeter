#version 300 es
precision highp float;

layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aTexCoord;
layout(location = 3) in vec3 aNormal;
layout(location = 4) in vec2 aTexCoord1;

uniform mat4 uProj;
uniform mat4 uView;
uniform mat4 uWorld;
uniform mat4 uTexMatrix;
uniform mat4 uTexMatrix1;
uniform vec4 uPrimaryColor;
uniform bool uHasColor;
uniform bool uHasTexCoord;
uniform vec4 uStage0Params; // x tci mode, y projected, z transform active, w vertex texcoords
uniform vec4 uStage1Params; // x tci mode, y projected, z transform active, w vertex texcoords

// Fixed-function lighting, mirroring the GL backend's GL_LIGHT/glMaterial
// state; light positions and directions arrive in eye space.
uniform bool uLighting;
uniform bool uSpecularEnable;
// D3DRS_RANGEFOGENABLE (vertex fog): the fog coordinate is the eye-space
// distance instead of the eye-space depth.
uniform bool uFogRange;
uniform vec4 uGlobalAmbient;
uniform vec4 uMatAmbient;
uniform vec4 uMatDiffuse;
uniform vec4 uMatEmissive;
uniform vec4 uMatSpecular;
uniform vec4 uMatPower;
uniform vec4 uLightPos[8];
uniform vec4 uLightDir[8];
uniform vec4 uLightDiffuse[8];
uniform vec4 uLightAmbient[8];
uniform vec4 uLightSpecular[8];
uniform vec4 uLightAtten[8];
uniform vec4 uLightParam[8];
uniform vec4 uNormalMat0;
uniform vec4 uNormalMat1;
uniform vec4 uNormalMat2;

out vec4 vColor;
out vec2 vTexCoord;
out float vFogCoord;
out vec2 vTexCoord1;

vec4 FixedFunctionLighting(vec3 eyePos, vec3 objectNormal)
{
	mat3 normalMat = mat3(uNormalMat0.xyz, uNormalMat1.xyz, uNormalMat2.xyz);
	vec3 n = normalize(normalMat * objectNormal);
	vec3 color = uMatEmissive.rgb + uMatAmbient.rgb * uGlobalAmbient.rgb;
	for (int i = 0; i < 8; ++i)
	{
		vec4 param = uLightParam[i];
		if (param.z < 0.5)
			continue;
		vec4 pos = uLightPos[i];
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
			vec4 a = uLightAtten[i];
			att = 1.0 / (a.x + a.y * dist + a.z * dist * dist);
		}
		float spot = 1.0;
		vec4 dir = uLightDir[i];
		if (dir.w > 0.5)
		{
			float c = dot(-toLight, dir.xyz);
			spot = (c >= param.x) ? pow(max(c, 0.0), param.y) : 0.0;
		}
		float f = att * spot;
		float ndl = max(dot(n, toLight), 0.0);
		color += f * (uMatAmbient.rgb * uLightAmbient[i].rgb +
					  uMatDiffuse.rgb * uLightDiffuse[i].rgb * ndl);
		if (uSpecularEnable)
		{
			vec3 h = normalize(toLight + vec3(0.0, 0.0, 1.0));
			float exponent = uMatPower.x;
			float ndh = max(dot(n, h), 0.0);
			float spec = (exponent <= 0.0) ? 1.0 : pow(ndh, exponent);
			color += f * uMatSpecular.rgb * uLightSpecular[i].rgb * spec;
		}
	}
	return vec4(clamp(color, 0.0, 1.0), uMatDiffuse.a);
}

// Texture coordinate generation, mirroring GLRenderBackend::ApplyState: the
// stage texture matrix multiplies the generated (or vertex-provided)
// coordinates. Mode values are the D3DTSS_TCI_* selector bits (TCI >> 16):
// 0 passthru, 1 cameraspace-normal, 2 cameraspace-position,
// 3 cameraspace-reflection, 4 spheremap.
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
	vec4 viewPos = uView * (uWorld * vec4(aPosition, 1.0));
	gl_Position = uProj * viewPos;

	// D3DCOLOR is stored BGRA; the attribute arrives as (B, G, R, A).
	vColor = uHasColor ? vec4(aColor.b, aColor.g, aColor.r, aColor.a) : uPrimaryColor;
	if (uLighting)
		vColor = FixedFunctionLighting(viewPos.xyz, aNormal);

	mat3 normalMat = mat3(uNormalMat0.xyz, uNormalMat1.xyz, uNormalMat2.xyz);
	vec3 eyeNormal = normalize(normalMat * aNormal);
	vTexCoord = StageTexCoord(aTexCoord, uStage0Params.w, uStage0Params, uTexMatrix, viewPos, eyeNormal);
	vTexCoord1 = StageTexCoord(aTexCoord1, uStage1Params.w, uStage1Params, uTexMatrix1, viewPos, eyeNormal);

	// GL fixed-function fog uses the eye-space depth as the fog coordinate;
	// D3D9 RANGEFOGENABLE (vertex fog) switches to the eye-space distance.
	vFogCoord = uFogRange ? length(viewPos.xyz) : -viewPos.z;
	// Point lists and polygon-point fill rasterize with an explicit size; the
	// vertex shader must write it (unwritten gl_PointSize is undefined).
	gl_PointSize = 1.0;
}
