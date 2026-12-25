// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "render/icc_display_pass.h"
#include "core/logging.h"

namespace cutefish::render {
namespace {
constexpr char vertex[] = R"(
attribute vec2 aPosition;
varying highp vec2 uv;
void main() { gl_Position = vec4(aPosition, 0., 1.); uv = aPosition * .5 + .5; }
)";
constexpr char fragment[] = R"(
precision highp float;
varying highp vec2 uv;
uniform sampler2D scene;
uniform sampler2D atlas;
uniform float edge;
uniform vec3 gains;
void main() {
    vec4 col = texture2D(scene, uv);
    if (col.a <= 0.) { gl_FragColor = vec4(0.); return; }
    vec3 grid = clamp(col.rgb / col.a, 0., 1.) * (edge - 1.);
    float blue = floor(grid.b);
    // Two in-slice bilinear samples, then lerp between adjacent blue slices.
    // Sampling at texel centers prevents interpolation across the tile edge.
    vec2 p = vec2((grid.r + blue * edge + .5) / (edge * edge), (grid.g + .5) / edge);
    vec2 q = vec2((grid.r + min(blue + 1., edge - 1.) * edge + .5) / (edge * edge), p.y);
    vec3 dst = mix(texture2D(atlas, p).rgb, texture2D(atlas, q).rgb, fract(grid.b));
    gl_FragColor = vec4(dst * gains * col.a, col.a);
}
)";
void textureParams(GLint filter)
{
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
} // namespace

std::unique_ptr<IccDisplayPass> IccDisplayPass::create(std::shared_ptr<EglContext> context,
                                                       const IccLut &lut, const base::Size &size)
{
    if (!context || lut.rgb.size() != IccLut::bytes)
        return {};
    ScopedEglCurrent current(*context);
    if (!current.valid())
        return {};
    auto pass = std::unique_ptr<IccDisplayPass>(new IccDisplayPass(std::move(context)));
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &pass->m_limit);
    if (pass->m_limit < IccLut::edge * IccLut::edge)
        return {};
    pass->m_program = GlProgram::create(vertex, fragment);
    if (!pass->m_program)
        return {};
    GLint previous = 0, alignment = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    glGenTextures(1, &pass->m_atlas);
    glBindTexture(GL_TEXTURE_2D, pass->m_atlas);
    textureParams(GL_LINEAR);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, IccLut::edge * IccLut::edge, IccLut::edge,
                 0, GL_RGB, GL_UNSIGNED_BYTE, lut.rgb.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
    const bool ok = glGetError() == GL_NO_ERROR && pass->ensureCopy(size, GL_RGB);
    glBindTexture(GL_TEXTURE_2D, GLuint(previous));
    if (!ok)
        return {};
    return pass;
}

IccDisplayPass::~IccDisplayPass()
{
    ScopedEglCurrent current(*m_context);
    if (!current.valid()) {
        CF_FATAL(cfRender) << "Cannot make EGL context current for display profile retirement";
    }
    glDeleteTextures(1, &m_copy);
    glDeleteTextures(1, &m_atlas);
    m_program.reset();
}

bool IccDisplayPass::ensureCopy(const base::Size &size, GLenum format)
{
    if (m_copy && m_size == size && m_format == format)
        return true;
    if (size.isEmpty() || size.width() > m_limit || size.height() > m_limit
        || int64_t(size.width()) * size.height() > 64 * 1024 * 1024)
        return false;
    if (!m_copy)
        glGenTextures(1, &m_copy);
    glBindTexture(GL_TEXTURE_2D, m_copy);
    textureParams(GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, format, size.width(), size.height(), 0,
                 format, GL_UNSIGNED_BYTE, nullptr);
    if (!m_copy || glGetError() != GL_NO_ERROR) {
        m_size = {};
        return false;
    }
    m_size = size;
    m_format = format;
    return true;
}

bool IccDisplayPass::draw(const base::Size &size, const ColorTransform &gains)
{
    glActiveTexture(GL_TEXTURE0);
    // RGB-only scanout buffers cannot be copied to an RGBA texture in ES2.
    GLint alphaBits = 0;
    glGetIntegerv(GL_ALPHA_BITS, &alphaBits);
    if (!ensureCopy(size, alphaBits ? GL_RGBA : GL_RGB))
        return false;
    glBindTexture(GL_TEXTURE_2D, m_copy);
    // Never sample a texture attached to the destination we are drawing into.
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, size.width(), size.height());
    if (glGetError() != GL_NO_ERROR) {
        glBindTexture(GL_TEXTURE_2D, 0);
        return false;
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_atlas);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glUseProgram(m_program);
    glUniform1i(m_program.uniform("scene"), 0);
    glUniform1i(m_program.uniform("atlas"), 1);
    glUniform1f(m_program.uniform("edge"), float(IccLut::edge));
    glUniform3f(m_program.uniform("gains"), gains.red, gains.green, gains.blue);
    static constexpr GLfloat positions[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glVertexAttribPointer(GlProgram::kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0, positions);
    glEnableVertexAttribArray(GlProgram::kPositionAttribute);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(GlProgram::kPositionAttribute);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    return glGetError() == GL_NO_ERROR;
}
} // namespace cutefish::render
