varying vec2 vTexCoord;
uniform highp sampler2D uTexture;
uniform float uPqOutput;
uniform float uPeak;
uniform float uLuminanceGain;
uniform vec3 uOutputGains;
uniform vec3 uHdrNightLightGains;

void main()
{
    vec4 light = texture2D(uTexture, vTexCoord);
    if (light.a <= 0.0) {
        gl_FragColor = vec4(0.0);
        return;
    }
    vec3 rgb = light.rgb / light.a;
    if (uPqOutput > 0.5) {
        rgb = fitGamut(rgb, bt2020Luma, uPeak);
        rgb = pqEncode(rgb * uHdrNightLightGains * uLuminanceGain);
        // Spatially stable, sub-code-value dither for the final RGB10 write.
        // Keep exact black and preserve the destination peak.
        float noise = fract(52.9829189 * fract(dot(floor(gl_FragCoord.xy),
                                                   vec2(0.06711056, 0.00583715)))) - 0.5;
        rgb = clamp(rgb + sign(rgb) * (noise / 1023.0), 0.0, pqEncode(vec3(uPeak * uLuminanceGain)).r);
    } else {
        rgb = srgbEncode(fitGamut(bt2020ToSrgb * rgb, srgbLuma, 1.0)
                         * uLuminanceGain) * uOutputGains;
    }
    gl_FragColor = vec4(rgb * light.a, light.a);
}
