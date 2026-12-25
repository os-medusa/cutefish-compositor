// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "render/yuv420_color.h"

namespace cutefish::render {
namespace {
using namespace yuv420;

TEST(Yuv420Decoder, LimitedAndFullAnchorsAtEightAndTenBits)
{
    for (auto layout:{Layout::Nv12,Layout::P010}) {
        const double scale=1u<<(depth(layout)-8), maxCode=(1u<<depth(layout))-1;
        Description d{Matrix::Bt601,Range::Limited,layout,Siting::Type0};
        for (double c : toElectricalRgb(16*scale,128*scale,128*scale,d)) EXPECT_DOUBLE_EQ(c,0.);
        for (double c : toElectricalRgb(235*scale,128*scale,128*scale,d)) EXPECT_DOUBLE_EQ(c,1.);
        const auto red=toElectricalRgb(81*scale,90*scale,240*scale,d);
        EXPECT_NEAR(red[0],1.,.005);
        EXPECT_NEAR(red[1],0.,.005);
        EXPECT_NEAR(red[2],0.,.005);
        EXPECT_LT(toElectricalRgb(0,128*scale,128*scale,d)[0],0.);
        d.range=Range::Full;
        for (double c : toElectricalRgb(0,128*scale,128*scale,d)) EXPECT_DOUBLE_EQ(c,0.);
        for (double c : toElectricalRgb(maxCode,128*scale,128*scale,d)) EXPECT_DOUBLE_EQ(c,1.);
    }
    const Description tenBit{Matrix::Bt709,Range::Limited,Layout::P010,Siting::Type0};
    for (double c:toElectricalRgb(65,512,512,tenBit)) EXPECT_NEAR(c,1./876,1e-12);
}

TEST(Yuv420Decoder, EveryChromaLocationAndOddSizedEdgeHasDefinedReconstruction)
{
    const uint16_t y[9]={128,128,128,128,128,128,128,128,128};
    const std::array<uint16_t,2> uv[4]={{100,128},{140,128},{180,128},{220,128}};
    Planes planes{y,uv,3,3};
    ASSERT_TRUE(planes.valid());
    const std::pair<Siting,double> cases[]={{Siting::Type0,140.}, {Siting::Type1,130.},
                                 {Siting::Type2,160.}, {Siting::Type3,150.},
                                 {Siting::Type4,120.}, {Siting::Type5,110.}};
    for (auto [s,cb]:cases) {
        Description d{Matrix::Bt709,Range::Full,Layout::Nv12,s};
        EXPECT_NEAR(planes.rgbAt(1,1,d)[2],128./255+1.8556*(cb-128.)/255,1e-12);
        EXPECT_EQ(planes.rgbAt(-1,-1,d),planes.rgbAt(0,0,d));
        EXPECT_EQ(planes.rgbAt(3,3,d),planes.rgbAt(2,2,d));
    }
    EXPECT_FALSE((Planes{y,std::span<const std::array<uint16_t,2>>(uv,3),3,3}.valid()));
}

struct GlSession {
    EGLDisplay display=EGL_NO_DISPLAY;
    EGLContext context=EGL_NO_CONTEXT;
    EGLSurface surface=EGL_NO_SURFACE;
    bool create()
    {
        display=eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,EGL_DEFAULT_DISPLAY,nullptr);
        if (display==EGL_NO_DISPLAY || !eglInitialize(display,nullptr,nullptr)) return false;
        if (!eglBindAPI(EGL_OPENGL_ES_API)) return false;
        EGLConfig config;
        EGLint count;
        const EGLint cfg[]={EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES3_BIT,
                            EGL_RED_SIZE,8,EGL_NONE};
        if (!eglChooseConfig(display,cfg,&config,1,&count) || !count) return false;
        const EGLint ctx[]={EGL_CONTEXT_CLIENT_VERSION,3,EGL_NONE}, pb[]={EGL_WIDTH,5,EGL_HEIGHT,3,EGL_NONE};
        context=eglCreateContext(display,config,EGL_NO_CONTEXT,ctx);
        surface=eglCreatePbufferSurface(display,config,pb);
        return context!=EGL_NO_CONTEXT && surface!=EGL_NO_SURFACE
                && eglMakeCurrent(display,surface,surface,context);
    }
    ~GlSession()
    {
        if (display==EGL_NO_DISPLAY) return;
        eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
        if (surface!=EGL_NO_SURFACE) eglDestroySurface(display,surface);
        if (context!=EGL_NO_CONTEXT) eglDestroyContext(display,context);
        eglTerminate(display);
    }
};

GLuint shader(GLenum kind,const std::string &code)
{
    GLuint id=glCreateShader(kind);
    const char *p=code.c_str();
    glShaderSource(id,1,&p,nullptr);
    glCompileShader(id);
    GLint ok=0;
    glGetShaderiv(id,GL_COMPILE_STATUS,&ok);
    if (!ok) {
        char log[8192]{};
        glGetShaderInfoLog(id,sizeof(log),nullptr,log);
        ADD_FAILURE()<<log;
        glDeleteShader(id);
        return 0;
    }
    return id;
}

TEST(Yuv420DecoderGl, RealIntegerPlaneTexturesWithAllMatricesRangesAndSiting)
{
    GlSession session;
    if (!session.create()) GTEST_SKIP()<<"No surfaceless GLES3 context";
    std::ifstream src(CUTEFISH_YUV_SHADER);
    ASSERT_TRUE(src);
    std::ostringstream fragment;
    fragment<<"#version 300 es\nprecision highp float;precision highp int;\n"<<src.rdbuf()
        <<"\nuniform highp usampler2D yPlane,uvPlane;uniform vec2 krKb,siting;uniform uint sampleShift;"
          "uniform float scale,maxCode,limited;out vec4 color;"
          "void main(){color=vec4(yuv420DecodePixel(yPlane,uvPlane,ivec2(gl_FragCoord.xy),siting,"
          "krKb,sampleShift,scale,maxCode,limited),1.);}\n";
    const auto vs=shader(GL_VERTEX_SHADER,"#version 300 es\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,"
                                          "gl_VertexID&2);gl_Position=vec4(p*2.-1.,0.,1.);}");
    const auto fs=shader(GL_FRAGMENT_SHADER,fragment.str());
    ASSERT_NE(vs,0u);
    ASSERT_NE(fs,0u);
    GLuint program=glCreateProgram(); glAttachShader(program,vs);glAttachShader(program,fs);glLinkProgram(program);
    GLint linked=0;glGetProgramiv(program,GL_LINK_STATUS,&linked);ASSERT_TRUE(linked);
    glUseProgram(program);
    auto uniform=[&](const char *name){return glGetUniformLocation(program,name);};
    glUniform1i(uniform("yPlane"),0);glUniform1i(uniform("uvPlane"),1);
    GLuint tex[3]{},fbo=0; glGenTextures(3,tex);glGenFramebuffers(1,&fbo);
    glActiveTexture(GL_TEXTURE2);glBindTexture(GL_TEXTURE_2D,tex[2]);
    glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA16F,5,3);
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex[2],0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),GL_FRAMEBUFFER_COMPLETE);
    glViewport(0,0,5,3);glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    for (auto layout:{Layout::Nv12,Layout::P010}) {
        std::array<uint16_t,15> y{};
        std::array<std::array<uint16_t,2>,6> uv{};
        const unsigned bits=depth(layout),sc=1u<<(bits-8),sh=shift(layout);
        for (unsigned i=0;i<y.size();++i)
            y[i]=uint16_t(((17*i)*sc)<<sh);
        for (unsigned i=0;i<uv.size();++i)
            uv[i]={uint16_t((50+30*i)*sc<<sh),uint16_t((230-30*i)*sc<<sh)};
        // Distinct low-order padding bits verify that P010 is not incorrectly
        // sampled as normalized unsigned 16-bit 0..65535.
        if (layout==Layout::P010) {
            for (size_t i=0;i<y.size();++i) y[i]|=uint16_t(((i%4)<<6)|i);
            for (size_t i=0;i<uv.size();++i) uv[i][0]|=uint16_t(((i%4)<<6)|(i+7));
            // The first luma texel is exactly one *ten-bit* code above black,
            // with neutral chroma. Truncating to eight bits would turn it off.
            y[0]=uint16_t((65u<<6)|3);
            uv[0]={512u<<6,512u<<6};
        }
        std::array<uint8_t,15> y8{};std::array<std::array<uint8_t,2>,6> uv8{};
        for(size_t i=0;i<y.size();++i) y8[i]=uint8_t(y[i]);
        for(size_t i=0;i<uv.size();++i) uv8[i]={uint8_t(uv[i][0]),uint8_t(uv[i][1])};
        const bool ten=layout==Layout::P010;
        auto bind=[&](int i) {
            glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_2D,tex[i]);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        };
        bind(0);
        glTexImage2D(GL_TEXTURE_2D,0,ten?GL_R16UI:GL_R8UI,5,3,0,GL_RED_INTEGER,
                     ten?GL_UNSIGNED_SHORT:GL_UNSIGNED_BYTE,ten?static_cast<const void*>(y.data()):y8.data());
        bind(1);
        glTexImage2D(GL_TEXTURE_2D,0,ten?GL_RG16UI:GL_RG8UI,3,2,0,GL_RG_INTEGER,
                     ten?GL_UNSIGNED_SHORT:GL_UNSIGNED_BYTE,ten?static_cast<const void*>(uv.data()):uv8.data());
        ASSERT_EQ(glGetError(),GL_NO_ERROR);
        glUniform1ui(uniform("sampleShift"),sh);
        glUniform1f(uniform("scale"),sc);glUniform1f(uniform("maxCode"),(1u<<bits)-1);
        Planes cpu{y,uv,5,3};
        for(auto matrix:{Matrix::Bt601,Matrix::Bt709,Matrix::Bt2020Ncl}) {
            const auto [kr,kb]=weights(matrix);glUniform2f(uniform("krKb"),kr,kb);
            for(auto range:{Range::Full,Range::Limited}) {
                glUniform1f(uniform("limited"),range==Range::Limited?1.f:0.f);
                for(auto s:{Siting::Type0,Siting::Type1,Siting::Type2,Siting::Type3,Siting::Type4,Siting::Type5}) {
                    const auto [x,yoff]=offset(s);glUniform2f(uniform("siting"),x,yoff);
                    glDrawArrays(GL_TRIANGLES,0,3);
                    float actual[5*3*4]{};
                    glReadPixels(0,0,5,3,GL_RGBA,GL_FLOAT,actual);
                    ASSERT_EQ(glGetError(),GL_NO_ERROR);
                    for(int p=0;p<5*3;++p) {
                        auto expected=cpu.rgbAt(p%5,p/5,{matrix,range,layout,s});
                        for(int c=0;c<3;++c) {
                            // FP16 attachment storage may round towards zero
                            // instead of nearest on Mesa. Allow one actual
                            // representable half-float step, plus highp math
                            // error. This remains tight near one ten-bit code.
                            const double value=std::abs(expected[c]);
                            const double step=std::ldexp(1.,value>0.
                                    ? std::max(-24,std::ilogb(value)-10) : -24);
                            EXPECT_NEAR(actual[p*4+c],expected[c],step+3e-6)
                                    <<int(layout)<<"/"<<int(matrix)<<"/"<<int(range)<<"/"<<int(s)
                                    <<" pixel="<<p<<" channel="<<c;
                        }
                    }
                }
            }
        }
    }
    glDeleteFramebuffers(1,&fbo);glDeleteTextures(3,tex);glDeleteProgram(program);
    glDeleteShader(fs);glDeleteShader(vs);
}
} // namespace
} // namespace cutefish::render
