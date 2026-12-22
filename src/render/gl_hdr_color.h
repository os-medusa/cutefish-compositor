// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>

#include "render/color_transform.h"
#include "render/gl_program.h"
#include "render/hdr_color.h"
#include "render/output_render_context.h"

namespace cutefish::render {

inline bool requiresColorManagement(const OutputRenderContext &context)
{
    return context.hasHdrContent || context.colorMode == OutputColorMode::HdrPq;
}

inline float workingReferenceWhite(const OutputRenderContext &context)
{
    if (context.colorMode != OutputColorMode::HdrPq)
        return 1.0f;
    return std::clamp(context.referenceWhite, 1.0f, context.peakLuminance) / 100.0f;
}

// The destination is already bound. The texture contains bottom-up linear
// light, so the scanout/readback transform preserves its orientation.
inline bool resolveWorkingColor(const GlProgram &program, GLuint texture, const base::Size &size,
                                const OutputRenderContext &context, const ColorTransform &gains = {})
{
    if (!program || !texture || size.isEmpty())
        return false;
    static constexpr GLfloat positions[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    static constexpr GLfloat coordinates[] = {0, 0, 1, 0, 0, 1, 1, 1};
    const bool pq = context.colorMode == OutputColorMode::HdrPq;
    const float peak = pq ? context.peakLuminance / 100.0f : 1.0f;
    const float knee = std::min(peak, std::max(workingReferenceWhite(context), 0.75f * peak));
    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glUseProgram(program);
    glUniform1i(program.uniform("uTexture"), 0);
    glUniform1f(program.uniform("uPqOutput"), pq ? 1.0f : 0.0f);
    glUniform1f(program.uniform("uPeak"), peak);
    glUniform1f(program.uniform("uKnee"), knee);
    glUniform3f(program.uniform("uOutputGains"), gains.red, gains.green, gains.blue);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glVertexAttribPointer(GlProgram::kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0, positions);
    glVertexAttribPointer(GlProgram::kTexCoordAttribute, 2, GL_FLOAT, GL_FALSE, 0, coordinates);
    glEnableVertexAttribArray(GlProgram::kPositionAttribute);
    glEnableVertexAttribArray(GlProgram::kTexCoordAttribute);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(GlProgram::kPositionAttribute);
    glDisableVertexAttribArray(GlProgram::kTexCoordAttribute);
    glBindTexture(GL_TEXTURE_2D, 0);
    return glGetError() == GL_NO_ERROR;
}

} // namespace cutefish::render
