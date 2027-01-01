#version 300 es
precision highp float;
out vec2 vUv;
void main()
{
	bool right = (gl_VertexID == 1 || gl_VertexID == 3);
	bool top = (gl_VertexID == 2 || gl_VertexID == 3);
	gl_Position = vec4(right ? 1.0 : -1.0, top ? 1.0 : -1.0, 0.0, 1.0);
	vUv = vec2(right ? 1.0 : 0.0, top ? 0.0 : 1.0);
}
