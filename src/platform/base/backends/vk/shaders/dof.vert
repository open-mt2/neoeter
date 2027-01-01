#version 450
// Depth-of-field full-screen quad (Vulkan backend): same NDC/UV layout as the
// GL/GLES DOF pass, generated from gl_VertexIndex so no vertex buffer is needed.

layout(location = 0) out vec2 vUv;

void main()
{
	vec2 pos[4] = vec2[4](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0), vec2(1.0, 1.0));
	vec2 uv[4] = vec2[4](vec2(0.0, 1.0), vec2(1.0, 1.0), vec2(0.0, 0.0), vec2(1.0, 0.0));
	gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
	vUv = uv[gl_VertexIndex];
}
