// Explicit raw normalized plane sampling. Only the independently verified
// R8/GR88 or R16/GR1616 2D plane import may enter this shader.
varying vec2 vTexCoord;
uniform highp sampler2D uTexture;
uniform highp sampler2D uChroma;
uniform vec2 uTextureSize;
uniform vec2 uChromaSize;
uniform vec4 uColorDescription;
uniform vec2 uKrKb;
uniform vec2 uChromaSiting;
// (wordMaximum, significantBitsDivisor, codeMaximum, rangeScale)
uniform vec4 uRawWords;
uniform float uLimitedRange;
uniform float uAlpha;
uniform float uReferenceWhite;
uniform float uDestinationPeak;
uniform float uEncodeSdr;

vec2 rawCode(vec2 normalized)
{
    // P010 uses its high ten bits; recover the 16-bit normalized word before
    // discarding the low six bits. NV12 divisor is one.
    return floor(floor(normalized*uRawWords.x+.5)/uRawWords.y);
}
vec2 chromaCode(vec2 index)
{
    vec2 uv=(clamp(index,vec2(0.),uChromaSize-vec2(1.))+.5)/uChromaSize;
    return rawCode(texture2D(uChroma,uv).rg);
}
vec2 chromaAt(vec2 pixel)
{
    vec2 p=(pixel-uChromaSiting)*.5;
    vec2 i=floor(p), f=fract(p);
    vec2 a=mix(chromaCode(i),chromaCode(i+vec2(1.,0.)),f.x);
    vec2 b=mix(chromaCode(i+vec2(0.,1.)),chromaCode(i+vec2(1.,1.)),f.x);
    return mix(a,b,f.y);
}
vec4 decodedYuvPixel(vec2 index)
{
    vec2 pixel=clamp(index,vec2(0.),uTextureSize-vec2(1.));
    vec2 uv=(pixel+.5)/uTextureSize;
    float y=rawCode(vec2(texture2D(uTexture,uv).r)).r;
    vec2 cbcr=chromaAt(pixel)-vec2(128.*uRawWords.w);
    if (uLimitedRange>.5) {
        y=(y-16.*uRawWords.w)/(219.*uRawWords.w);
        cbcr/=224.*uRawWords.w;
    } else {
        y/=uRawWords.z;
        cbcr/=uRawWords.z;
    }
    float r=y+2.*(1.-uKrKb.x)*cbcr.y;
    float b=y+2.*(1.-uKrKb.y)*cbcr.x;
    float g=(y-uKrKb.x*r-uKrKb.y*b)/(1.-uKrKb.x-uKrKb.y);
    // Apply the actual color description before interpolation. YUV input is
    // opaque; alpha representation mode never changes these three channels.
    return decodeLayer(vec4(r,g,b,1.),0.,0.,uColorDescription,
                       uReferenceWhite,uDestinationPeak);
}
void shade()
{
    vec2 p=vTexCoord*uTextureSize-.5;
    vec2 i=floor(p),f=fract(p);
    vec4 a=mix(decodedYuvPixel(i),decodedYuvPixel(i+vec2(1.,0.)),f.x);
    vec4 b=mix(decodedYuvPixel(i+vec2(0.,1.)),decodedYuvPixel(i+vec2(1.,1.)),f.x);
    gl_FragColor=mix(a,b,f.y);
    if (uEncodeSdr>.5)
        gl_FragColor=encodeSdrLayer(gl_FragColor);
    gl_FragColor*=uAlpha;
}
