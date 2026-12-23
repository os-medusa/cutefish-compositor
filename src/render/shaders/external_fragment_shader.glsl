varying vec2 vTexCoord;
#ifdef CUTEFISH_MANAGED_COLOR
uniform highp samplerExternalOES uTexture;
#else
uniform samplerExternalOES uTexture;
#endif
uniform float uAlpha;
uniform float uHasAlpha;

#ifdef CUTEFISH_MANAGED_COLOR
uniform vec4 uColorDescription;
uniform vec2 uTextureSize;
uniform float uReferenceWhite;
uniform float uDestinationPeak;
uniform float uEncodeSdr;

vec4 sampleLinear(vec2 uv) {
    return decodeLayer(texture2D(uTexture, uv), 0.0, uHasAlpha, uColorDescription,
                       uReferenceWhite, uDestinationPeak);
}
#endif

void shade() {
#ifdef CUTEFISH_MANAGED_COLOR
    vec4 cell = sampleCell(vTexCoord, uTextureSize);
    vec2 dx = vec2(1.0 / uTextureSize.x, 0.0);
    vec2 dy = vec2(0.0, 1.0 / uTextureSize.y);
    gl_FragColor = mix(mix(sampleLinear(cell.xy), sampleLinear(cell.xy + dx), cell.z),
                       mix(sampleLinear(cell.xy + dy), sampleLinear(cell.xy + dx + dy), cell.z),
                       cell.w);
    if (uEncodeSdr > 0.5)
        gl_FragColor = encodeSdrLayer(gl_FragColor);
    gl_FragColor *= uAlpha;
#else
    vec4 texel = texture2D(uTexture, vTexCoord);
    float a = mix(1.0, texel.a, uHasAlpha);
    gl_FragColor = vec4(texel.rgb, a) * uAlpha;
#endif
}
