// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include "base/geometry.h"
#include "render/color_transform.h"
#include "render/egl_context.h"
#include "render/gl_program.h"
#include "render/icc_profile.h"

namespace cutefish::backend { class DrmOutputTestAccess; }

namespace cutefish::render {

// Optional final physical SDR scanout pass; never used for capture or as an
// intermediate scene color space. Resources live with this output profile.
class IccDisplayPass {
public:
    static std::unique_ptr<IccDisplayPass> create(std::shared_ptr<EglContext> context,
                                                 const IccLut &lut, const base::Size &size);
    ~IccDisplayPass();
    bool draw(const base::Size &size, const ColorTransform &encodedGains);
private:
    friend class cutefish::backend::DrmOutputTestAccess;
    explicit IccDisplayPass(std::shared_ptr<EglContext> context) : m_context(std::move(context)) {}
    bool ensureCopy(const base::Size &size, GLenum format);
    std::shared_ptr<EglContext> m_context;
    GlProgram m_program;
    GLuint m_atlas = 0, m_copy = 0;
    GLint m_limit = 0;
    GLenum m_format = 0;
    base::Size m_size;
};
}
