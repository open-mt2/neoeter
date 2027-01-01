#version 300 es
precision highp float;
in vec2 vUv;
uniform sampler2D uScene;
uniform sampler2D uDepth;
uniform vec2 uTexel;
uniform float uNear;
uniform float uFar;
uniform float uFocus;
uniform float uRange;
uniform float uBlur;
out vec4 fragColor;

float LinearDepth(float d)
{
	return (uNear * uFar) / (uFar - d * (uFar - uNear));
}

void main()
{
	float viewZ = LinearDepth(texture(uDepth, vUv).r);
	float coc = clamp((abs(viewZ - uFocus) - uRange) / max(uRange, 1.0), 0.0, 1.0);
	coc = coc * coc * (3.0 - 2.0 * coc);
	vec3 color = texture(uScene, vUv).rgb;

	if (coc > 0.001 && uBlur > 0.001)
	{
		vec2 offset = uTexel * (coc * uBlur);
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
