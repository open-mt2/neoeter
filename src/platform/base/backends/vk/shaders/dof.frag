#version 450
// Depth-of-field pass ported from GLRenderBackend::EnsureDepthOfFieldProgram:
// same linearised depth, circle of confusion and 12-tap disc blur.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;

layout(set = 0, binding = 0) uniform sampler2D uScene;
layout(set = 0, binding = 1) uniform sampler2D uDepth;

layout(push_constant) uniform DofParams
{
	vec2 uTexel;
	float uNear;
	float uFar;
	float uFocus;
	float uRange;
	float uBlur;
} pc;

float LinearDepth(float d)
{
	return (pc.uNear * pc.uFar) / (pc.uFar - d * (pc.uFar - pc.uNear));
}

void main()
{
	float viewZ = LinearDepth(texture(uDepth, vUv).r);
	float coc = clamp((abs(viewZ - pc.uFocus) - pc.uRange) / max(pc.uRange, 1.0), 0.0, 1.0);
	coc = coc * coc * (3.0 - 2.0 * coc);
	vec3 color = texture(uScene, vUv).rgb;

	if (coc > 0.001 && pc.uBlur > 0.001)
	{
		vec2 offset = pc.uTexel * (coc * pc.uBlur);
		vec3 accum = color;
		float weight = 1.0;

		accum += texture(uScene, vUv + vec2(0.5, 0.0) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(0.25, 0.433) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(-0.25, 0.433) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(-0.5, 0.0) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(-0.25, -0.433) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(0.25, -0.433) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(0.866, 0.5) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(0.0, 1.0) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(-0.866, 0.5) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(-0.866, -0.5) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(0.0, -1.0) * offset).rgb;
		weight += 1.0;
		accum += texture(uScene, vUv + vec2(0.866, -0.5) * offset).rgb;
		weight += 1.0;

		color = accum / weight;
	}

	fragColor = vec4(color, 1.0);
}
