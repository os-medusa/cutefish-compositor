varying vec2 vTexCoord;
#ifdef CUTEFISH_MANAGED_COLOR
uniform highp sampler2D uFromTexture;
uniform highp sampler2D uToTexture;
#else
uniform sampler2D uFromTexture;
uniform sampler2D uToTexture;
#endif
uniform vec4 uFromTransform;
uniform vec4 uToTransform;
uniform vec4 uFromBounds;
uniform vec4 uToBounds;
uniform vec4 uFlags;
uniform float uBlend;
uniform float uAlpha;

#ifdef CUTEFISH_MANAGED_COLOR
uniform vec4 uFromDescription;
uniform vec4 uToDescription;
uniform vec4 uLayerSizes;
uniform float uReferenceWhite;
uniform float uDestinationPeak;
uniform float uEncodeSdr;

vec4 sampleLayer(highp sampler2D tex, vec2 uv, vec4 bounds, float swizzle, float hasAlpha,
                 vec2 size, vec4 description) {
#else
vec4 sampleLayer(sampler2D tex, vec2 uv, vec4 bounds, float swizzle, float hasAlpha) {
#endif
    if (uv.x < bounds.x || uv.y < bounds.y || uv.x > bounds.z || uv.y > bounds.w)
        return vec4(0.0);
#ifdef CUTEFISH_MANAGED_COLOR
    return decodeBilinear(tex, uv, size, swizzle, hasAlpha, description, uReferenceWhite, uDestinationPeak);
#else
    vec4 texel = texture2D(tex, uv);
    vec3 rgb = mix(texel.rgb, texel.bgr, swizzle);
    float a = mix(1.0, texel.a, hasAlpha);
    return vec4(rgb, a);
#endif
}

void shade() {
#ifdef CUTEFISH_MANAGED_COLOR
    vec4 fromTexel = sampleLayer(uFromTexture, vTexCoord * uFromTransform.xy + uFromTransform.zw,
                                 uFromBounds, uFlags.x, uFlags.y, uLayerSizes.xy, uFromDescription);
    vec4 toTexel = sampleLayer(uToTexture, vTexCoord * uToTransform.xy + uToTransform.zw,
                               uToBounds, uFlags.z, uFlags.w, uLayerSizes.zw, uToDescription);
#else
    vec4 fromTexel = sampleLayer(uFromTexture, vTexCoord * uFromTransform.xy + uFromTransform.zw,
                                 uFromBounds, uFlags.x, uFlags.y);
    vec4 toTexel = sampleLayer(uToTexture, vTexCoord * uToTransform.xy + uToTransform.zw,
                               uToBounds, uFlags.z, uFlags.w);
#endif
    vec4 layer = mix(fromTexel, toTexel, uBlend);
#ifdef CUTEFISH_MANAGED_COLOR
    if (uEncodeSdr > 0.5)
        layer = encodeSdrLayer(layer);
#endif
    gl_FragColor = layer * uAlpha;
}
