// Independent shader for raw NV12/P010 plane sampling (GLSL ES 3).
// Requires integer textures: R8UI/RG8UI or R16UI/RG16UI, not a driver-
// converted external RGB sampler. No Wayland capability is enabled by this
// helper. Plane import and modifier validation must qualify it first.
uvec2 yuv420ChromaCode(highp usampler2D uv, ivec2 index, uint sampleShift)
{
    return texelFetch(uv, clamp(index, ivec2(0), textureSize(uv, 0)-ivec2(1)),0).rg >> uvec2(sampleShift);
}

vec2 yuv420SampleChroma(highp usampler2D uv, vec2 lumaPosition, vec2 siting, uint sampleShift)
{
    vec2 p=(lumaPosition-siting)*.5;
    ivec2 i=ivec2(floor(p));
    vec2 f=fract(p);
    vec2 a=mix(vec2(yuv420ChromaCode(uv,i,sampleShift)),
               vec2(yuv420ChromaCode(uv,i+ivec2(1,0),sampleShift)),f.x);
    vec2 b=mix(vec2(yuv420ChromaCode(uv,i+ivec2(0,1),sampleShift)),
               vec2(yuv420ChromaCode(uv,i+ivec2(1,1),sampleShift)),f.x);
    return mix(a,b,f.y);
}

// krKb: H.273 non-constant-luminance coefficients (Kr,Kb).
// scale: 2^(depth-8); maxCode: 2^depth-1; use limited=1.0 for narrow range.
vec3 yuv420ElectricalRgb(float y, vec2 cbcr, vec2 krKb, float scale,
                         float maxCode, float limited)
{
    float center=128.*scale;
    if (limited>.5) {
        y=(y-16.*scale)/(219.*scale);
        cbcr=(cbcr-vec2(center))/(224.*scale);
    } else {
        y/=maxCode;
        cbcr=(cbcr-vec2(center))/maxCode;
    }
    float r=y+2.*(1.-krKb.x)*cbcr.y;
    float b=y+2.*(1.-krKb.y)*cbcr.x;
    float g=(y-krKb.x*r-krKb.y*b)/(1.-krKb.x-krKb.y);
    return vec3(r,g,b); // Do not clip electrical RGB.
}

// Reconstruct one luma texel. The caller can decode each such sample to
// optical light before spatial filtering, as with the RGB managed path.
vec3 yuv420DecodePixel(highp usampler2D yPlane, highp usampler2D uvPlane,
                       ivec2 pixel, vec2 siting, vec2 krKb, uint sampleShift,
                       float scale, float maxCode, float limited)
{
    ivec2 xy=clamp(pixel,ivec2(0),textureSize(yPlane,0)-ivec2(1));
    float y=float(texelFetch(yPlane,xy,0).r >> sampleShift);
    vec2 cbcr=yuv420SampleChroma(uvPlane,vec2(xy),siting,sampleShift);
    return yuv420ElectricalRgb(y,cbcr,krKb,scale,maxCode,limited);
}
