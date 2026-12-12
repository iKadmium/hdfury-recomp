#version 450
// Untextured geometry samples a 1x1 white texture.
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec4 v_colour;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
void main()
{
    out_colour = v_colour * texture(tex, v_uv);
}
