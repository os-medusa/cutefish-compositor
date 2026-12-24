varying vec2 vTexCoord;
#ifdef CUTEFISH_MANAGED_COLOR
uniform highp sampler2D uTexture;
#else
uniform sampler2D uTexture;
#endif
uniform float uAlpha;
uniform float uSwizzle;
uniform float uHasAlpha;

#ifdef CUTEFISH_MANAGED_COLOR
uniform vec4 uColorDescription;
uniform vec2 uTextureSize;
uniform float uReferenceWhite;
uniform float uDestinationPeak;
uniform float uEncodeSdr;
#endif

void shade() {
#ifdef CUTEFISH_MANAGED_COLOR
    gl_FragColor = decodeBilinear(uTexture, vTexCoord, uTextureSize, uSwizzle, uHasAlpha,
                                  uColorDescription, uReferenceWhite, uDestinationPeak);
    if (uEncodeSdr > 0.5)
        gl_FragColor = encodeSdrLayer(gl_FragColor);
    gl_FragColor *= uAlpha;
#else
    vec4 texel = texture2D(uTexture, vTexCoord);
    vec3 rgb = mix(texel.rgb, texel.bgr, uSwizzle);
    float a = mix(1.0, texel.a, uHasAlpha);
    gl_FragColor = vec4(rgb, a) * uAlpha;
#endif
}
