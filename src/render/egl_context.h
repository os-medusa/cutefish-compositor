// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <EGL/egl.h>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>

struct gbm_device;

namespace cutefish::render {

class EglRenderTarget;
class EglDisplay;

// Called on every render pass, so it does not allocate.
bool hasExtension(std::string_view list, std::string_view extension);

class EglContext
{
public:
    static std::shared_ptr<EglContext> create(gbm_device *device, uint32_t format,
                                              bool alternateFormats = false);
    static std::shared_ptr<EglContext> createSurfaceless(int alphaSize = 8);
    ~EglContext();
    EglContext(const EglContext &) = delete;
    EglContext &operator=(const EglContext &) = delete;
    bool makeCurrent(EGLSurface surface = EGL_NO_SURFACE);
    bool isCurrent() const;

    EGLDisplay display() const { return m_display; }

    EGLConfig config() const { return m_config; }

    // Zero selects the original visual. Changing visual is safe only with a
    // configless context, so textures and GL state remain in the same context.
    EGLConfig windowConfig(uint32_t format) const;

    bool supports(const char *extension) const;
    bool supportsGl(const char *extension) const;

    const std::string &renderer() const { return m_glesRenderer; }

    const std::string &glVersion() const { return m_glesVersion; }

private:
    EglContext() = default;
    bool initialize(EGLDisplay display, uint32_t format, int alphaSize,
                    bool alternateFormats = false);
    std::shared_ptr<EglDisplay> m_displayOwner;
    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLConfig m_config = nullptr;
    uint32_t m_windowFormat = 0;
    bool m_configless = false;
    mutable std::map<uint32_t, EGLConfig> m_windowConfigs;
    EGLContext m_context = EGL_NO_CONTEXT;
    std::unique_ptr<EglRenderTarget> m_retirementTarget;
    std::string m_extensions;
    std::string m_glExtensions;
    std::string m_eglVendor;
    std::string m_eglVersion;
    std::string m_glesRenderer;
    std::string m_glesVersion;
};

class ScopedEglCurrent
{
public:
    explicit ScopedEglCurrent(EglContext &context);
    ~ScopedEglCurrent();
    ScopedEglCurrent(const ScopedEglCurrent &) = delete;
    ScopedEglCurrent &operator=(const ScopedEglCurrent &) = delete;

    bool valid() const { return m_valid; }

private:
    EGLDisplay m_display;
    EGLContext m_context;
    EGLSurface m_draw;
    EGLSurface m_read;
    EglContext &m_owner;
    bool m_changed;
    bool m_valid;
};

} // namespace cutefish::render
