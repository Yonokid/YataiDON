$input v_texcoord0, v_color0

// Port of shader/colortransform.fs: recolors by moving sourceColor's HSV onto targetColor's.
#include <bgfx_shader.sh>
#include "color_transform.sh"

SAMPLER2D(s_texColor, 0);
uniform vec4 sourceColor; // rgb 0-1
uniform vec4 targetColor; // rgb 0-1

void main()
{
    vec4 texColor = texture2D(s_texColor, v_texcoord0);

    vec3 sourceHSV = rgb2hsv(sourceColor.rgb);
    vec3 targetHSV = rgb2hsv(targetColor.rgb);
    vec3 pixelHSV = rgb2hsv(texColor.rgb);

    float hueShift = targetHSV.x - sourceHSV.x;
    float satScale = sourceHSV.y > 0.0 ? targetHSV.y / sourceHSV.y : 1.0;
    float valScale = sourceHSV.z > 0.0 ? targetHSV.z / sourceHSV.z : 1.0;

    pixelHSV.x = fract(pixelHSV.x + hueShift);
    pixelHSV.y = clamp(pixelHSV.y * satScale, 0.0, 1.0);
    pixelHSV.z = clamp(pixelHSV.z * valScale, 0.0, 1.0);

    gl_FragColor = vec4(hsv2rgb(pixelHSV), texColor.a) * v_color0;
}
