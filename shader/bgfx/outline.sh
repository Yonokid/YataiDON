uniform vec4 outlineParam;
uniform vec4 screenSize;

// Inverted hull: pushes the vertex out along its view-space normal by outlineParam.x pixels,
// scaled by the vertex colour's green channel. Returns the clip position and the facing in `facing`.
vec4 outlineVertex(vec3 position, vec3 normal, float thickness, out float facing)
{
    vec4 clip = mul(u_modelViewProj, vec4(position, 1.0));
    // the model matrix is rotation * uniform scale, so it stands in for the normal matrix
    vec3 n = normalize(mul(u_modelView, vec4(normal, 0.0)).xyz);
    if (dot(n.xy, n.xy) > 1e-12)
    {
        vec2 px = outlineParam.x * thickness * normalize(n.xy);
        px.y *= sign(u_proj[1][1]); // render targets flip the projection's y
        clip.xy += px * 2.0 / screenSize.xy * clip.w;
    }
    facing = n.z;
    return clip;
}
