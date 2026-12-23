$input a_position, a_normal, a_texcoord0, a_color0
$output v_texcoord0, v_facing

// Port of shader/outline.vs
#include <bgfx_shader.sh>
#include "outline.sh"

void main()
{
    float facing;
    gl_Position = outlineVertex(a_position, a_normal, a_color0.g, facing);
    v_texcoord0 = a_texcoord0;
    v_facing = facing;
}
