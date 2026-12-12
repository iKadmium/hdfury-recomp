#version 450
// RmlUi geometry: pixel positions, premultiplied colours, texture coordinates.
layout(push_constant) uniform Push {
    mat4 mvp;         // pixels -> clip space, with RmlUi's transform applied
    vec2 translate;   // RenderGeometry's translation, in pixels
} pc;
layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec4 in_colour;
layout(location = 2) in vec2 in_uv;
layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec2 v_uv;
void main()
{
    v_colour = in_colour;
    v_uv = in_uv;
    gl_Position = pc.mvp * vec4(in_pos + pc.translate, 0.0, 1.0);
}
