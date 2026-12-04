#version 450
/* Fullscreen triangle. No vertex buffer: three vertices derived from
   gl_VertexIndex so the whole pass is one draw with no geometry upload.
   push_constant.xy scales the quad inside the viewport (letterbox/pillarbox),
   .zw offsets it. Stretch mode is (1,1,0,0). */
layout(push_constant) uniform PC {
    vec4 scaleOffset;
} pc;

layout(location = 0) out vec2 vUv;

void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    vUv = p;
    vec2 ndc = p * 2.0 - 1.0;
    gl_Position = vec4(ndc * pc.scaleOffset.xy + pc.scaleOffset.zw, 0.0, 1.0);
}
