// Common color operations for the managed (highp) programs.
// Working RGB is absolute BT.2020 linear light, with 1.0 = 100 cd/m².
const float pqM1 = 2610.0 / 16384.0;
const float pqM2 = 2523.0 / 32.0;
const float pqC1 = 3424.0 / 4096.0;
const float pqC2 = 2413.0 / 128.0;
const float pqC3 = 2392.0 / 128.0;
const vec3 bt2020Luma = vec3(0.2627002120, 0.6779980715, 0.0593017165);
const vec3 srgbLuma = vec3(0.2126390059, 0.7151686788, 0.0721923154);
const mat3 srgbToBt2020 = mat3(
    0.6274038959, 0.0690972894, 0.0163914389,
    0.3292830384, 0.9195403951, 0.0880133079,
    0.0433130657, 0.0113623156, 0.8955952532);
const mat3 bt2020ToSrgb = mat3(
     1.6604910021, -0.1245504745, -0.0181507634,
    -0.5876411388,  1.1328998971, -0.1005788980,
    -0.0728498633, -0.0083494226,  1.1187296614);

// Column-major versions of the two CIE/Bradford matrices in hdr_color.h.
const mat3 displayP3ToBt2020 = mat3(
     .7538330344,.0457438489,-.0012103404,
     .1985973691,.9417772198, .0176017173,
     .0475695965,.0124789313, .9836086231);
const mat3 dciP3ToBt2020 = mat3(
     .7117832306,.0416151636,-.0008447284,
     .2436603170,.9498416297, .0191095072,
     .0445564524,.0085432067, .9817352212);

vec3 srgbDecode(vec3 x)
{
    return mix(x / 12.92, pow((x + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), x));
}

vec3 srgbEncode(vec3 x)
{
    return mix(x * 12.92, 1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055,
               step(vec3(0.0031308), x));
}

vec3 pqDecode(vec3 x)
{
    vec3 p = pow(clamp(x, 0.0, 1.0), vec3(1.0 / pqM2));
    return 100.0 * pow(max(p - pqC1, 0.0) / (pqC2 - pqC3 * p), vec3(1.0 / pqM1));
}

vec3 pqEncode(vec3 x)
{
    vec3 p = pow(clamp(x / 100.0, 0.0, 1.0), vec3(pqM1));
    return pow((pqC1 + pqC2 * p) / (1.0 + pqC3 * p), vec3(pqM2)) * sign(x);
}

vec3 rollHighlights(vec3 rgb, float peak, float knee)
{
    float luminance = dot(rgb, bt2020Luma);
    if (luminance <= knee)
        return rgb;
    float excess = luminance - knee;
    float headroom = peak - knee;
    return rgb * ((knee + headroom * excess / (excess + headroom)) / luminance);
}

vec3 fitGamut(vec3 rgb, vec3 weights, float maximum)
{
    float neutral = clamp(dot(rgb, weights), 0.0, maximum);
    float saturation = 1.0;
    for (int i = 0; i < 3; ++i) {
        if (rgb[i] < 0.0)
            saturation = min(saturation, neutral / (neutral - rgb[i]));
        else if (rgb[i] > maximum)
            saturation = min(saturation, (maximum - neutral) / (rgb[i] - neutral));
    }
    return clamp(vec3(neutral) + saturation * (rgb - neutral), 0.0, maximum);
}

// vec4(primaries + 4 * alpha mode, transfer, shoulder knee, inverse span or signed-power exponent).
// Negative transfer indices are *internal* surface snapshots, not source TFs.
vec4 decodeLayer(vec4 texel, float swizzle, float hasAlpha, vec4 desc, float white,
                 float peak)
{
    vec3 rgb = mix(texel.rgb, texel.bgr, swizzle);
    float alpha = clamp(mix(1.0, texel.a, hasAlpha),0.0,1.0);
    if (alpha <= 0.0)
        return vec4(0.0);
    if (desc.y < -0.5) {
        if (desc.y < -2.5)
            rgb *= white; // Frozen SDR snapshot on HDR destination.
        else if (desc.y < -1.5)
            rgb = rollHighlights(rgb / (alpha * max(desc.x, 0.01)), 1.0, 0.75) * alpha;
        return vec4(rgb, alpha);
    }
    float alphaMode = floor(desc.x / 4.0);
    float primaries = mod(desc.x, 4.0);
    // Electrical alpha is normalized before EOTF; optical alpha after EOTF.
    if (alphaMode < 0.5)
        rgb /= alpha;
    vec3 x=clamp(rgb,0.,1.);
    if (desc.y < .5)
        rgb=srgbDecode(x)*white;
    else if (desc.y < 1.5)
        rgb=pqDecode(x);
    else if (desc.y < 2.5)
        rgb*=white; // Signed relative-linear is not UNORM.
    else if (desc.y < 3.5) {
        const float beta=0.010710213523;
        vec3 e=x*(1.-beta)+beta;
        rgb=mix(e*e/3.,(exp((e-.55991073)/.17883277)+.28466892)/12.,step(vec3(.5),e));
    } else if (desc.y < 4.5)
        rgb=pow(x,vec3(2.2))*white;
    else if (desc.y < 5.5)
        rgb=pow(x,vec3(2.4))*white;
    else if (desc.y < 6.5)
        rgb=pow(x,vec3(2.6))*white;
    else if (desc.y < 7.5) {
        const float b=0.02154434690; // (0.01/100)^(1/2.4)
        rgb=pow(vec3(b)+(1.-b)*x,vec3(2.4))*white;
    } else if (desc.y < 8.5)
        rgb*=.8; // Signed Windows-scRGB, 1.0 = 80 cd/m².
    else
        rgb=sign(rgb)*min(pow(abs(rgb),vec3(desc.w))*white,vec3(1e30));
    if (alphaMode > 0.5 && alphaMode < 1.5)
        rgb /= alpha;
    if (primaries < .5)
        rgb=srgbToBt2020*rgb;
    else if (primaries > 2.5)
        rgb=dciP3ToBt2020*rgb;
    else if (primaries > 1.5)
        rgb=displayP3ToBt2020*rgb;
    if (desc.y > 2.5 && desc.y < 3.5)
        rgb *= 10.*pow(max(0.,dot(rgb,bt2020Luma)),.2);
    if (desc.z >= 0.) {
        float lum=dot(rgb,bt2020Luma);
        if (lum>desc.z) {
            float excess=lum-desc.z;
            rgb *= min(peak,desc.z+excess/(1.+excess*desc.w))/lum;
        }
    }
    if (desc.y >= 8.5)
        return vec4(clamp(rgb*alpha,-65504.,65504.),alpha);
    return vec4(rgb * alpha, alpha);
}

// Four fetches at texel centers, followed by interpolation *after* decoding
// premultiplied colours to light. Normal hardware filtering of encoded texels
// would darken interpolated edges and mix HDR highlights incorrectly.
vec4 sampleCell(vec2 uv, vec2 size)
{
    vec2 pixel = uv * size - vec2(0.5);
    return vec4((floor(pixel) + vec2(0.5)) / size, fract(pixel));
}

vec4 decodeBilinear(highp sampler2D tex, vec2 uv, vec2 size, float swizzle, float hasAlpha,
                    vec4 description, float white, float peak)
{
    if (description.y < -0.5)
        return decodeLayer(texture2D(tex, uv), swizzle, hasAlpha, description, white, peak);
    vec4 cell = sampleCell(uv, size);
    vec2 dx = vec2(1.0 / size.x, 0.0);
    vec2 dy = vec2(0.0, 1.0 / size.y);
    vec4 a = decodeLayer(texture2D(tex, cell.xy), swizzle, hasAlpha, description, white, peak);
    vec4 b = decodeLayer(texture2D(tex, cell.xy + dx), swizzle, hasAlpha, description, white, peak);
    vec4 c = decodeLayer(texture2D(tex, cell.xy + dy), swizzle, hasAlpha, description, white, peak);
    vec4 d = decodeLayer(texture2D(tex, cell.xy + dx + dy), swizzle, hasAlpha, description, white, peak);
    return mix(mix(a, b, cell.z), mix(c, d, cell.z), cell.w);
}


vec4 encodeSdrLayer(vec4 light)
{
    if (light.a <= 0.0)
        return vec4(0.0);
    vec3 linear = fitGamut(bt2020ToSrgb * (light.rgb / light.a), srgbLuma, 1.0);
    return vec4(srgbEncode(linear) * light.a, light.a);
}
