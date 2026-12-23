$input a_position, a_normal, a_texcoord0, a_color0, a_indices, a_weight
$output v_texcoord0, v_facing

#include <bgfx_shader.sh>
#include "skin.sh"
#include "outline.sh"

void main()
{
    vec3 position, normal;
    skinVertex(a_position, a_normal, a_indices, a_weight, position, normal);
    float facing;
    gl_Position = outlineVertex(position, normal, a_color0.g, facing);
    v_texcoord0 = a_texcoord0;
    v_facing = facing;
}
