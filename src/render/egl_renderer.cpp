// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_renderer.h"
#include "render/icc_display_pass.h"

#include <GLES3/gl3.h>
// Extension declarations require the core GL types first.
#include <GLES2/gl2ext.h>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <drm_fourcc.h>
#include <gbm.h>
#include <sys/stat.h>
#include <xf86drm.h>

#include "core/logging.h"
#include "render/gl_hdr_color.h"
#include "render_shaders.h"
#include <cassert>
#include "base/region.h"
#include "base/transform.h"

namespace cutefish::render {
namespace {

std::string managedFragment(const char *body, const char *extensions = "")
{
    return std::string(extensions) + "\n#define CUTEFISH_MANAGED_COLOR 1\nprecision highp float;\n"
            + shaders::rounded_clip + shaders::hdr_color + body + shaders::clipped_main;
}

bool hasTenBitFramebuffer()
{
    GLint red = 0, green = 0, blue = 0;
    glGetIntegerv(GL_RED_BITS, &red);
    glGetIntegerv(GL_GREEN_BITS, &green);
    glGetIntegerv(GL_BLUE_BITS, &blue);
    return red >= 10 && green >= 10 && blue >= 10;
}

// Probes can run while another draw or capture owns this context. EGL
// currentness alone does not preserve GL state. ES2 only has a shared FBO.
class ScopedProbeBindings {
public:
    explicit ScopedProbeBindings(const EglContext &context)
        : split(context.glVersion().starts_with("OpenGL ES 3"))
    {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &draw);
        if (split)
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    }
    ~ScopedProbeBindings()
    {
        glBindFramebuffer(GL_FRAMEBUFFER, draw);
        if (split)
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        glBindTexture(GL_TEXTURE_2D, texture);
    }
    ScopedProbeBindings(const ScopedProbeBindings &) = delete;
    ScopedProbeBindings &operator=(const ScopedProbeBindings &) = delete;
private:
    bool split;
    GLint draw = 0, read = 0, texture = 0;
};

} // namespace

EglRenderer::EglRenderer(std::shared_ptr<EglContext> context, gbm_device *device)
    : m_context(std::move(context))
    , m_fences(*m_context)
    , m_timer(*m_context)
    , m_importer(m_context, device)
    , m_upload(m_context)
    , m_pass(m_context)
    , m_device(device)
{
}

EglRenderer::~EglRenderer()
{
    if (!m_colorProgram && !m_textureProgram && !m_crossFadeProgram && !m_externalProgram
        && !m_backdrop && !m_dropShadow && !m_managedTextureProgram && !m_workingFramebuffer
        && !textureCacheSize())
        return;
    ScopedEglCurrent current(*m_context);
    if (!current.valid())
        CF_FATAL(cfRender) << "Cannot make EGL context current for renderer retirement";
    m_backdrop.reset();
    m_dropShadow.reset();
    m_pass.releaseResources();
    clearTextureCache();
    m_colorProgram.reset();
    m_textureProgram.reset();
    m_crossFadeProgram.reset();
    m_externalProgram.reset();
    m_managedTextureProgram.reset();
    m_managedYuvProgram.reset();
    m_managedExternalProgram.reset();
    m_managedCrossFadeProgram.reset();
    m_colorResolveProgram.reset();
    releaseWorkingFramebuffer();
}

std::unique_ptr<EglRenderer> EglRenderer::create(gbm_device *device, uint32_t format,
                                                  bool alternateFormats)
{
    auto context = EglContext::create(device, format, alternateFormats);
    if (!context)
        return nullptr;
    return std::unique_ptr<EglRenderer>(new EglRenderer(std::move(context), device));
}

std::unique_ptr<EglRenderTarget> EglRenderer::createTarget(gbm_surface *surface,
                                                          const base::Size &size, uint32_t format)
{
    const auto config = m_context->windowConfig(format);
    if (!config)
        return nullptr;
    auto target = EglRenderTarget::create(m_context->display(), config, surface, size);
    if (!target || !m_context->makeCurrent(target->eglSurface()))
        return nullptr;
    if (!m_colorProgram && !initPrograms()) {
        m_context->makeCurrent(m_lastTarget ? m_lastTarget->eglSurface() : EGL_NO_SURFACE);
        return nullptr;
    }
    m_lastTarget = target.get();
    eglSwapInterval(m_context->display(), 1);
    return target;
}

bool EglRenderer::initPrograms(const char *fragmentOverride, const char *externalOverride,
                               const char *backdropOverride)
{
    auto color =
            GlProgram::create(shaders::color_vertex_shader,
                              (fragmentOverride ? std::string(fragmentOverride)
                                                : clippedFragment(shaders::color_fragment_shader))
                                      .c_str());
    auto texture = GlProgram::create(shaders::texture_vertex_shader,
                                     clippedFragment(shaders::texture_fragment_shader).c_str());
    auto crossFade = GlProgram::create(shaders::texture_vertex_shader,
                                       clippedFragment(shaders::crossfade_fragment_shader).c_str());
    if (!color || !texture || !crossFade)
        return false;
    auto external =
            GlProgram::create(shaders::texture_vertex_shader,
                              (externalOverride ? std::string(externalOverride)
                                                : clippedFragment(shaders::external_fragment_shader,
                                                                  shaders::external_extension))
                                      .c_str());
    if (!external)
        CF_WARNING(cfRender)
                << "GL_OES_EGL_image_external is unavailable; DMA-BUF buffers cannot be composited";
    // A driver that cannot build blur and glass still gets a desktop without
    // them.
    auto backdrop = std::make_unique<BackdropFilter>(m_context);
    if (backdrop->initialize(backdropOverride))
        m_backdrop = std::move(backdrop);
    else
        CF_WARNING(cfRender) << "Blur and glass shaders are unavailable; drawing without them";
    auto dropShadow = std::make_unique<DropShadow>();
    if (dropShadow->initialize())
        m_dropShadow = std::move(dropShadow);
    else
        CF_WARNING(cfRender) << "The shadow shader is unavailable; drawing without shadows";
    m_colorProgram = std::move(color);
    m_textureProgram = std::move(texture);
    m_crossFadeProgram = std::move(crossFade);
    m_externalProgram = std::move(external);
    // A deleted program's name can come back on a new one.
    m_clipUniforms.clear();
    m_colorUniform = m_colorProgram.uniform("uColor");
    resolveTextureUniforms(m_textureUniforms, m_textureProgram);
    resolveCrossFadeUniforms(m_crossFadeUniforms, m_crossFadeProgram);
    if (m_externalProgram)
        resolveTextureUniforms(m_externalUniforms, m_externalProgram);
    return true;
}

void EglRenderer::resolveCrossFadeUniforms(CrossFadeUniforms &uniforms, const GlProgram &program)
{
    uniforms = CrossFadeUniforms();
    uniforms.fromTexture = program.uniform("uFromTexture");
    uniforms.toTexture = program.uniform("uToTexture");
    uniforms.fromTransform = program.uniform("uFromTransform");
    uniforms.toTransform = program.uniform("uToTransform");
    uniforms.fromBounds = program.uniform("uFromBounds");
    uniforms.toBounds = program.uniform("uToBounds");
    uniforms.flags = program.uniform("uFlags");
    uniforms.blend = program.uniform("uBlend");
    uniforms.alpha = program.uniform("uAlpha");
    glUseProgram(program);
    glUniform1i(uniforms.fromTexture, 0);
    glUniform1i(uniforms.toTexture, 1);
}

void EglRenderer::resolveTextureUniforms(TextureUniforms &uniforms, const GlProgram &program)
{
    uniforms = TextureUniforms();
    uniforms.texture = program.uniform("uTexture");
    uniforms.alpha = program.uniform("uAlpha");
    uniforms.swizzle = program.uniform("uSwizzle");
    uniforms.hasAlpha = program.uniform("uHasAlpha");
    // The sampler always reads unit 0.
    glUseProgram(program);
    glUniform1i(uniforms.texture, 0);
}

bool EglRenderer::supportsManagedColor()
{
    if (m_managedSupported)
        return *m_managedSupported;
    if (m_lastTarget && !m_context->isCurrent()) {
        if (!m_context->makeCurrent(m_lastTarget->eglSurface()))
            return false;
        return initializeManagedColor();
    }
    ScopedEglCurrent current(*m_context);
    return current.valid() && initializeManagedColor();
}

bool EglRenderer::supportsHdrOutput(EglRenderTarget *target)
{
    if (!target || (m_current && m_current != target))
        return false;
    const EGLDisplay previousDisplay = eglGetCurrentDisplay();
    const EGLContext previousContext = eglGetCurrentContext();
    const EGLSurface previousDraw = eglGetCurrentSurface(EGL_DRAW);
    const EGLSurface previousRead = eglGetCurrentSurface(EGL_READ);
    if (!m_context->makeCurrent(target->eglSurface()))
        return false;
    const bool ready = [&] {
        ScopedProbeBindings bindings(*m_context);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return hasTenBitFramebuffer() && initializeManagedColor()
                && ensureWorkingFramebuffer(target->size());
    }();
    const EGLDisplay restoreDisplay = previousDisplay != EGL_NO_DISPLAY
            ? previousDisplay : m_context->display();
    const bool restored = eglMakeCurrent(restoreDisplay, previousDraw, previousRead, previousContext);
    return ready && restored;
}

bool EglRenderer::initializeManagedColor()
{
    if (m_managedSupported)
        return *m_managedSupported;
    m_managedSupported = false;
    if (!m_context->glVersion().starts_with("OpenGL ES 3")
        || (!m_context->supportsGl("GL_EXT_color_buffer_float")
            && !m_context->supportsGl("GL_EXT_color_buffer_half_float"))
        || fragmentPrecisionDefines().empty()
        || (!m_colorProgram && !initPrograms()))
        return false;

    if (!ensureWorkingFramebuffer({1, 1}))
        return false;

    auto texture = GlProgram::create(shaders::texture_vertex_shader,
                                     managedFragment(shaders::texture_fragment_shader).c_str());
    auto crossFade = GlProgram::create(shaders::texture_vertex_shader,
                                       managedFragment(shaders::crossfade_fragment_shader).c_str());
    auto external = m_externalProgram
            ? GlProgram::create(shaders::texture_vertex_shader,
                                managedFragment(shaders::external_fragment_shader, shaders::external_extension).c_str())
            : GlProgram();
    const std::string resolveFragment = std::string("precision highp float;\n")
            + shaders::hdr_color + shaders::hdr_resolve_fragment_shader;
    auto resolve = GlProgram::create(shaders::texture_vertex_shader, resolveFragment.c_str());
    if (!texture || !crossFade || !resolve || (m_externalProgram && !external))
        return false;
    m_managedTextureProgram = std::move(texture);
    m_managedCrossFadeProgram = std::move(crossFade);
    m_managedExternalProgram = std::move(external);
    m_colorResolveProgram = std::move(resolve);
    m_pass.setColorResolveProgram(&m_colorResolveProgram);

    const auto layerUniforms = [this](TextureUniforms &uniforms, const GlProgram &program) {
        resolveTextureUniforms(uniforms, program);
        uniforms.description = program.uniform("uColorDescription");
        uniforms.size = program.uniform("uTextureSize");
        uniforms.white = program.uniform("uReferenceWhite");
        uniforms.destinationPeak = program.uniform("uDestinationPeak");
        uniforms.encodeSdr = program.uniform("uEncodeSdr");
    };
    layerUniforms(m_managedTextureUniforms, m_managedTextureProgram);
    if (m_managedExternalProgram)
        layerUniforms(m_managedExternalUniforms, m_managedExternalProgram);
    auto &blend = m_managedCrossFadeUniforms;
    resolveCrossFadeUniforms(blend, m_managedCrossFadeProgram);
    blend.fromDescription = m_managedCrossFadeProgram.uniform("uFromDescription");
    blend.toDescription = m_managedCrossFadeProgram.uniform("uToDescription");
    blend.sizes = m_managedCrossFadeProgram.uniform("uLayerSizes");
    blend.white = m_managedCrossFadeProgram.uniform("uReferenceWhite");
    blend.destinationPeak = m_managedCrossFadeProgram.uniform("uDestinationPeak");
    blend.encodeSdr = m_managedCrossFadeProgram.uniform("uEncodeSdr");
    m_managedSupported = true;
    return true;
}

bool EglRenderer::ensureYuvProgram()
{
    if (m_yuvProgramAttempted)
        return bool(m_managedYuvProgram);
    m_yuvProgramAttempted = true;
    if (!initializeManagedColor())
        return false;
    GLint exponentRange[2]{},precision=0;
    glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER,GL_HIGH_FLOAT,exponentRange,&precision);
    // Normalized 16-bit words must round-trip exactly before unpacking
    // P010. Don't qualify a shader implementation with weaker precision.
    if (precision<23)
        return false;
    auto program=GlProgram::create(shaders::texture_vertex_shader,
                        managedFragment(shaders::yuv420_normalized_fragment_shader).c_str());
    if (!program)
        return false;
    m_managedYuvProgram=std::move(program);
    auto &u=m_yuvUniforms;
    resolveTextureUniforms(u.layer,m_managedYuvProgram);
    u.layer.description=m_managedYuvProgram.uniform("uColorDescription");
    u.layer.size=m_managedYuvProgram.uniform("uTextureSize");
    u.layer.white=m_managedYuvProgram.uniform("uReferenceWhite");
    u.layer.destinationPeak=m_managedYuvProgram.uniform("uDestinationPeak");
    u.layer.encodeSdr=m_managedYuvProgram.uniform("uEncodeSdr");
    u.chroma=m_managedYuvProgram.uniform("uChroma");
    u.chromaSize=m_managedYuvProgram.uniform("uChromaSize");
    u.krKb=m_managedYuvProgram.uniform("uKrKb");
    u.siting=m_managedYuvProgram.uniform("uChromaSiting");
    u.words=m_managedYuvProgram.uniform("uRawWords");
    u.limited=m_managedYuvProgram.uniform("uLimitedRange");
    return true;
}

bool EglRenderer::ensureWorkingFramebuffer(const base::Size &size)
{
    if (m_workingFramebuffer && size == m_workingSize)
        return true;
    const auto cached = std::find_if(m_spareWorkingFrames.begin(), m_spareWorkingFrames.end(),
            [&size](const auto &f) { return f.size == size; });
    if (cached != m_spareWorkingFrames.end()) {
        std::swap(m_workingSize, cached->size);
        std::swap(m_workingTexture, cached->texture);
        std::swap(m_workingFramebuffer, cached->framebuffer);
        std::rotate(m_spareWorkingFrames.begin(), cached, std::next(cached));
        trimWorkingBuffers();
        return true;
    }
    if (size.isEmpty())
        return false;
    GLint limit = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    if (size.width() > limit || size.height() > limit)
        return false;

    GLuint texture = 0, framebuffer = 0;
    ScopedProbeBindings bindings(*m_context);
    GLint oldUnpackBuffer = 0;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &oldUnpackBuffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, size.width(), size.height(), 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    const bool complete = texture && framebuffer && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE
            && glGetError() == GL_NO_ERROR;
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, oldUnpackBuffer);
    if (!complete) {
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &texture);
        return false;
    }
    if (m_workingFramebuffer)
        m_spareWorkingFrames.insert(m_spareWorkingFrames.begin(),
                                    {m_workingSize, m_workingTexture, m_workingFramebuffer});
    m_workingTexture = texture;
    m_workingFramebuffer = framebuffer;
    m_workingSize = size;
    trimWorkingBuffers();
    return true;
}

void EglRenderer::trimWorkingBuffers()
{
    // Preserve the previous two-output guarantee. Keep additional spares only
    // while the entire spare set fits in 128 MiB (RGBA16F = 8 bytes/pixel).
    uint64_t bytes = 0;
    size_t keep = 0;
    for (const auto &f : m_spareWorkingFrames) {
        bytes += uint64_t(f.size.width()) * f.size.height() * 8;
        if (keep && (bytes > 128ull * 1024 * 1024 || keep >= 3))
            break;
        ++keep;
    }
    while (m_spareWorkingFrames.size() > keep) {
        auto &f = m_spareWorkingFrames.back();
        glDeleteFramebuffers(1, &f.framebuffer);
        glDeleteTextures(1, &f.texture);
        m_spareWorkingFrames.pop_back();
    }
}

void EglRenderer::releaseWorkingFramebuffer()
{
    if (m_workingFramebuffer)
        glDeleteFramebuffers(1, &m_workingFramebuffer);
    if (m_workingTexture)
        glDeleteTextures(1, &m_workingTexture);
    m_workingFramebuffer = m_workingTexture = 0;
    m_workingSize = {};
    for (auto &f : m_spareWorkingFrames) {
        glDeleteFramebuffers(1, &f.framebuffer);
        glDeleteTextures(1, &f.texture);
    }
    m_spareWorkingFrames.clear();
}

EglRenderer::ClipUniforms &EglRenderer::clipUniforms(const GlProgram &program)
{
    for (ClipUniforms &entry : m_clipUniforms) {
        if (entry.program == program)
            return entry;
    }
    ClipUniforms entry;
    entry.program = program;
    entry.count = program.uniform("uClipCount");
    entry.clips = program.uniform("uClips");
    entry.clipRadii = program.uniform("uClipRadii");
    entry.viewportRect = program.uniform("uViewportRect");
    entry.outputTransform = program.uniform("uOutputTransform");
    entry.outlineBounds = program.uniform("uOutlineBounds");
    entry.outlineRadius = program.uniform("uOutlineRadius");
    entry.outlineWidth = program.uniform("uOutlineWidth");
    entry.continuousCorners = program.uniform("uContinuousCorners");
    m_clipUniforms.push_back(entry);
    return m_clipUniforms.back();
}

bool EglRenderer::makeCurrent(EglRenderTarget *target)
{
    if (!target || !m_context->makeCurrent(target->eglSurface()))
        return false;
    m_lastTarget = target;
    return true;
}

bool EglRenderer::makeContextCurrent()
{
    if (m_current)
        return true;
    if (m_lastTarget)
        return makeCurrent(m_lastTarget);
    // Uploads go surfaceless between a modeset retiring the target and the next
    // frame.
    return m_context->makeCurrent();
}

void EglRenderer::releaseTarget(EglRenderTarget *target)
{
    if (!target || target != m_lastTarget)
        return;
    if (!makeCurrent(target))
        CF_FATAL(cfRender) << "Cannot make EGL context current for output texture retirement";
    if (m_backdrop)
        m_backdrop->resetTextures();
    clearTextureCache();
    m_current = nullptr;
    m_lastTarget = nullptr;
    // Left current, the EGLSurface and its GBM buffers would outlive
    // gbm_surface_destroy.
    m_context->makeCurrent();
}

void EglRenderer::waitFence(const SyncFence &fence)
{
    m_fences.wait(fence, m_current != nullptr, kFenceWaitMs);
}

SyncFence EglRenderer::createReleaseFence()
{
    return m_fences.release(m_current != nullptr);
}

GpuTimer::Mark EglRenderer::markDrawn()
{
    return m_current ? m_timer.mark() : GpuTimer::Mark();
}

std::optional<GpuTimer::Time> EglRenderer::drawnAt(const GpuTimer::Mark &mark)
{
    if (!mark.isValid() || !makeContextCurrent())
        return std::nullopt;
    return m_timer.reached(mark);
}

std::unique_ptr<Texture> EglRenderer::createTexture(const base::Size &size, const uint8_t *pixels,
                                                    int stride, PixelFormat format)
{
    if (!makeContextCurrent())
        return nullptr;
    return m_upload.create(size, pixels, stride, format);
}

bool EglRenderer::updateTexture(Texture *texture, const uint8_t *pixels, int stride,
                                PixelFormat format)
{
    if (!makeContextCurrent())
        return false;
    return m_upload.update(texture, pixels, stride, format);
}

bool EglRenderer::updateTexture(Texture *texture, const uint8_t *pixels, int stride,
                                PixelFormat format, const base::Region &damage)
{
    if (!makeContextCurrent())
        return false;
    return m_upload.update(texture, pixels, stride, format, damage);
}

std::shared_ptr<Texture> EglRenderer::importDmaBuf(const DmaBufAttributes &attributes)
{
    if (!makeContextCurrent() || !m_externalProgram)
        return nullptr;
    return m_importer.import(attributes);
}

std::shared_ptr<Texture> EglRenderer::importRawYuv420(const DmaBufAttributes &attributes)
{
    if (!makeContextCurrent() || !ensureYuvProgram())
        return {};
    return m_importer.importRawYuv420(attributes);
}

std::unique_ptr<Texture> EglRenderer::captureTransitionTexture(EglRenderTarget *output,
                                                             OutputRenderContext context,
                                                             const std::function<void()> &paint)
{
    if (m_current || !output || context.logicalViewport.isEmpty())
        return {};
    ScopedEglCurrent current(*m_context);
    if (!current.valid() || !initializeManagedColor())
        return {};
    // Keep the scene unrotated: ScreenTransitionNode and DeskSwitchNode position
    // the image later. Omit letterbox margins, not scene content.
    auto size = context.nativeContentRect.isEmpty() ? output->size() : context.nativeContentRect.size();
    if (context.transform % 2)
        size = {size.height(), size.width()};
    context.nativeTargetSize = size;
    context.nativeContentRect = base::Rect(size);
    context.transform = 0;
    context.colorMode = OutputColorMode::Sdr;
    context.hdrNightLightStrength = 0.f; // Viewing adjustments must not reach an independent capture.
    context.presentationLuminance = {};
    context.hasHdrContent = true;

    // Only a geometry anchor for scene draw methods; the pass binds its own
    // FP16 FBO before clearing or painting and resolves into a new sRGB texture.
    ScopedValue frame(m_current);
    ScopedValue failed(m_frameFailed);
    ScopedValue clips(m_roundedClips);
    m_current = output;
    m_frameFailed = false;
    m_roundedClips.clear();
    auto image = m_pass.snapshot(*this, context, size, paint);
    return m_frameFailed ? nullptr : std::move(image);
}

ui::Bitmap EglRenderer::captureFrame(const std::function<void()> &paint)
{
    if (!m_current || m_pass.viewport().isEmpty())
        return {};
    return m_pass.capture(*this, m_current->size(), paint);
}

ui::Bitmap EglRenderer::captureImage(const OutputRenderContext &context, const base::Size &size,
                                     const std::function<void()> &paint)
{
    if (!m_current)
        return {};
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    return m_pass.captureImage(*this, context, size, paint);
}

std::shared_ptr<PendingImage> EglRenderer::captureFrameLater(const std::function<void()> &paint)
{
    if (!m_current || m_pass.viewport().isEmpty())
        return nullptr;
    return m_pass.readBack(*this, outputContext(), m_current->size(), paint);
}

std::shared_ptr<PendingImage> EglRenderer::captureImageLater(const OutputRenderContext &context,
                                                             const base::Size &size,
                                                             const std::function<void()> &paint)
{
    if (!m_current)
        return nullptr;
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    return m_pass.readBack(*this, context, size, paint);
}

bool EglRenderer::captureToDmaBuf(const OutputRenderContext &context, const base::Size &size,
                                  const DmaBufAttributes &attributes,
                                  const std::function<void()> &paint)
{
    if (!m_current || attributes.size != size)
        return false;
    const auto &formats = captureDmaBufFormats();
    const auto format = formats.find(attributes.format);
    if (format == formats.end()
        || std::find(format->second.begin(), format->second.end(), attributes.modifier)
                == format->second.end())
        return false;
    EGLImageKHR image = m_importer.createImage(attributes);
    if (image == EGL_NO_IMAGE_KHR)
        return false;
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    const bool ok = m_pass.captureToImage(*this, context, size, image, paint);
    auto destroyImage =
            reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    if (destroyImage)
        destroyImage(m_context->display(), image);
    return ok;
}

bool EglRenderer::copyOutputFrame(const base::Size &size)
{
    if (!m_current || !capturing || m_managedFrame || size != m_current->size()
        || !m_context->glVersion().starts_with("OpenGL ES 3"))
        return false;
    GLint destination = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &destination);
    if (static_cast<unsigned int>(destination) == m_frameFramebuffer)
        return false;
    const bool scissored = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    // Both are bottom-up, so the rows land as a paint would have put them.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_frameFramebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination);
    glBlitFramebuffer(0, 0, size.width(), size.height(), 0, 0, size.width(), size.height(),
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, destination);
    if (scissored)
        glEnable(GL_SCISSOR_TEST);
    return glGetError() == GL_NO_ERROR;
}

// One probe per format with a linear layout, so a client never learns of a
// format the frame path would refuse.
const DmaBufFormats &EglRenderer::captureDmaBufFormats() const
{
    if (m_captureFormats)
        return *m_captureFormats;
    m_captureFormats.emplace();
    if (!m_device)
        return *m_captureFormats;
    ScopedEglCurrent current(*m_context);
    auto imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!current.valid() || !imageTargetTexture)
        return *m_captureFormats;
    ScopedProbeBindings bindings(*m_context);

    const int fd = gbm_device_get_fd(m_device);
    struct stat deviceStat = {};
    if (char *node = drmGetRenderDeviceNameFromFd(fd)) {
        if (stat(node, &deviceStat) == 0)
            m_captureDevice = deviceStat.st_rdev;
        free(node);
    }
    if (!m_captureDevice)
        m_captureDevice = m_importer.mainDevice();

    const auto renderable = [&](gbm_bo *bo, uint32_t format, uint64_t modifier) {
        DmaBufAttributes attributes;
        attributes.size = base::Size(16, 16);
        attributes.format = format;
        attributes.modifier = modifier;
        DmaBufPlane plane;
        plane.fd = ScopedFd(gbm_bo_get_fd(bo));
        plane.stride = gbm_bo_get_stride(bo);
        attributes.planes.push_back(std::move(plane));
        if (attributes.planes.front().fd.get() < 0)
            return false;
        EGLImageKHR image = m_importer.createImage(attributes);
        if (image == EGL_NO_IMAGE_KHR)
            return false;
        GLuint name = 0, framebuffer = 0;
        glGenTextures(1, &name);
        glBindTexture(GL_TEXTURE_2D, name);
        imageTargetTexture(GL_TEXTURE_2D, image);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, name, 0);
        const bool ok = glGetError() == GL_NO_ERROR
                && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &name);
        auto destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
        if (destroyImage)
            destroyImage(m_context->display(), image);
        return ok;
    };

    for (const uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}) {
        std::vector<uint64_t> modifiers;
        // Clients that name modifiers never offer INVALID, so an explicit
        // LINEAR is needed.
        const uint64_t linear = DRM_FORMAT_MOD_LINEAR;
        if (gbm_bo *bo = gbm_bo_create_with_modifiers2(m_device, 16, 16, format, &linear, 1,
                                                       GBM_BO_USE_RENDERING)) {
            if (gbm_bo_get_modifier(bo) == DRM_FORMAT_MOD_LINEAR
                && renderable(bo, format, DRM_FORMAT_MOD_LINEAR))
                modifiers.push_back(DRM_FORMAT_MOD_LINEAR);
            gbm_bo_destroy(bo);
        }
        // Some GBM backends, virgl among them, only allocate through the flag
        // and report INVALID.
        if (gbm_bo *bo = gbm_bo_create(m_device, 16, 16, format,
                                       GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR)) {
            const uint64_t modifier = gbm_bo_get_modifier(bo);
            if (std::find(modifiers.begin(), modifiers.end(), modifier) == modifiers.end()
                && renderable(bo, format, modifier))
                modifiers.push_back(modifier);
            gbm_bo_destroy(bo);
        }
        if (!modifiers.empty())
            m_captureFormats->emplace(format, std::move(modifiers));
    }
    CF_INFO(cfRender).printf("Captures can render into %zu DMA-BUF formats",
           m_captureFormats->size());
    return *m_captureFormats;
}

dev_t EglRenderer::captureDmaBufDevice() const
{
    captureDmaBufFormats();
    return m_captureDevice;
}

ui::Bitmap EglRenderer::renderToImage(const base::Size &size, const std::function<void()> &paint)
{
    if (!m_current)
        return {};
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    return m_pass.renderToImage(*this, size, paint);
}

bool EglRenderer::renderToTexture(std::unique_ptr<Texture> &texture, const base::Rect &bounds,
                                  const std::function<void()> &paint)
{
    return renderToTexture(texture, bounds, base::Rect(), paint);
}

bool EglRenderer::renderToTexture(std::unique_ptr<Texture> &texture, const base::Rect &bounds,
                                  const base::Rect &repaint, const std::function<void()> &paint)
{
    if (!m_current)
        return false;
    return m_pass.render(*this, texture, bounds, paint, repaint);
}

std::unique_ptr<Texture> EglRenderer::renderShadow(const base::Size &size,
                                                   const std::vector<ShadowLobe> &lobes,
                                                   const std::function<void()> &paintCaster)
{
    if (!m_current || !m_dropShadow)
        return nullptr;
    // A clip of the node being painted would cut into the caster.
    ScopedValue clips(m_roundedClips);
    m_roundedClips.clear();
    const double scale = rasterScale();
    setRasterScale(1);
    auto texture = m_dropShadow->render(*this, size, lobes, paintCaster);
    setRasterScale(scale);
    return texture;
}

void EglRenderer::enableTrilinearFiltering(Texture *texture)
{
    if (m_current)
        m_pass.generateMipmaps(texture);
}

void EglRenderer::limitMipmapLevel(Texture *texture, int level)
{
    if (m_current)
        m_pass.limitMipmapLevel(texture, level);
}

void EglRenderer::prepareDamage(const base::Region &damage, const std::vector<base::Rect> &samples)
{
    if (!m_current || capturing || m_current->damagePrepared())
        return;
    applyRepaint(m_current->prepareDamage(damage, samples, outputContext()));
}

bool EglRenderer::repaints(const base::Rect &logical) const
{
    if (!m_current || capturing || !m_repaint)
        return true;
    return m_repaint->intersects(physicalDamage(logical, outputContext(), m_current->size()));
}

bool EglRenderer::canStageIcc(const base::Size &size) const
{
    if (!iccCompilerAvailable() || size.isEmpty() || size.area() > 64LL * 1024 * 1024)
        return false;
    ScopedEglCurrent current(*m_context);
    if (!current.valid())
        return false;
    GLint limit = 0, range[2]{}, precision = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &precision);
    return precision >= 16 && limit >= IccLut::edge * IccLut::edge
            && size.width() <= limit && size.height() <= limit;
}

std::unique_ptr<IccDisplayPass> EglRenderer::createIccPass(const IccLut &lut, const base::Size &size)
{
    return IccDisplayPass::create(m_context, lut, size);
}

bool EglRenderer::endFrame()
{
    bool unused = false;
    return endDisplayFrame(nullptr, {}, unused);
}

bool EglRenderer::endDisplayFrame(IccDisplayPass *profile, const ColorTransform &gains, bool &iccFailed)
{
    iccFailed = false;
    if (!m_current)
        return false;
    if (m_frameFailed) {
        cancelFrame();
        return false;
    }
    if (m_managedFrame) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_frameFramebuffer);
        m_managedFrame = false;
        if (!resolveWorkingColor(m_colorResolveProgram, m_workingTexture, m_current->size(),
                                 outputContext(), m_managedTint, m_repaint ? &*m_repaint : nullptr)) {
            cancelFrame();
            return false;
        }
    }
    if (profile && (outputContext().colorMode != OutputColorMode::Sdr
                    || !profile->draw(m_current->size(), gains))) {
        iccFailed = true;
        cancelFrame();
        return false;
    }
    const bool ok = m_current->swap(m_swapState);
    ++m_framesEnded;
    if (m_backdrop) {
        m_backdrop->frameEnded();
        if (m_backdrop->mayHoldUnshown())
            scheduleBackdropRelease();
    }
    glDisable(GL_SCISSOR_TEST);
    m_repaint.reset();
    paintClip.reset();
    m_current = nullptr;
    return ok;
}

void EglRenderer::scheduleBackdropRelease()
{
    if (!m_backdropRelease) {
        m_backdropRelease = std::make_unique<base::Timer>();
        m_backdropRelease->setSingleShot(true);
        m_backdropRelease->onTimeout = [this] {
            releaseUnshownBackdrops();
        };
    }
    if (m_backdropRelease->isActive())
        return;
    m_framesAtRelease = m_framesEnded;
    m_backdropRelease->start(m_backdropReleaseDelay);
}

void EglRenderer::releaseUnshownBackdrops()
{
    if (!m_backdrop || !m_backdrop->mayHoldUnshown())
        return;
    // Frames drawn meanwhile restart the delay.
    if (m_current || m_framesEnded != m_framesAtRelease) {
        m_framesAtRelease = m_framesEnded;
        m_backdropRelease->start(m_backdropReleaseDelay);
        return;
    }
    ScopedEglCurrent current(*m_context);
    if (current.valid())
        m_backdrop->releaseUnshown();
}

void EglRenderer::invalidateFrame()
{
    if (m_current)
        m_current->invalidate();
}

void EglRenderer::tintFrame(const ColorTransform &transform)
{
    if (!m_current || transform.isIdentity())
        return;
    if (m_managedFrame) {
        // SDR night light is a final encoded transform, not an input grade.
        if (outputContext().colorMode == OutputColorMode::Sdr)
            m_managedTint = transform;
        return;
    }
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    glViewport(0, 0, m_current->size().width(), m_current->size().height());
    glDisable(GL_SCISSOR_TEST);
    static constexpr float vertices[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glUseProgram(m_colorProgram);
    applyRoundedClip(m_colorProgram);
    glUniform4f(m_colorUniform, transform.red, transform.green, transform.blue, 1);
    glVertexAttribPointer(GlProgram::kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(GlProgram::kPositionAttribute);
    glEnable(GL_BLEND);
    // The destination times the gains, its alpha kept.
    glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_ZERO, GL_ONE);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisableVertexAttribArray(GlProgram::kPositionAttribute);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (m_repaint)
        applyRepaint(*m_repaint);
}

void EglRenderer::cancelFrame()
{
    if (m_managedFrame)
        glBindFramebuffer(GL_FRAMEBUFFER, m_frameFramebuffer);
    m_managedFrame = false;
    glDisable(GL_SCISSOR_TEST);
    m_repaint.reset();
    paintClip.reset();
    if (m_current)
        m_current->invalidate();
    m_current = nullptr;
}

void EglRenderer::setOutputContext(OutputRenderContext context)
{
    Renderer::setOutputContext(std::move(context));
    if (m_current && !beginFrame(m_current))
        m_frameFailed = true;
}

bool EglRenderer::beginFrame(RenderTarget *target)
{
    auto *eglTarget = static_cast<EglRenderTarget *>(target);
    if (m_managedFrame) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_frameFramebuffer);
        m_managedFrame = false;
    }
    if (!makeCurrent(eglTarget))
        return false;

    m_current = eglTarget;
    const base::Rect content = outputContext().nativeContentRect.isEmpty()
            ? base::Rect(base::Point(), eglTarget->size())
            : outputContext().nativeContentRect;
    m_current->beginFrame();
    GLint framebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    m_frameFramebuffer = static_cast<unsigned int>(framebuffer);
    m_frameFailed = false;
    m_managedTint = {};
    const bool managed = colorManaged();
    if (outputContext().colorMode == OutputColorMode::HdrPq) {
        const auto &context = outputContext();
        if (!std::isfinite(context.peakLuminance) || !std::isfinite(context.referenceWhite)
            || context.peakLuminance < 1 || context.peakLuminance > 10000
            || context.referenceWhite < 1 || context.referenceWhite > context.peakLuminance
            || !hasTenBitFramebuffer()) {
            cancelFrame();
            return false;
        }
    }
    if (managed) {
        if (!initializeManagedColor() || !ensureWorkingFramebuffer(eglTarget->size())) {
            cancelFrame();
            return false;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, m_workingFramebuffer);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        m_managedFrame = true;
    }
    // EGL damage history belongs to the physical target. The scratch texture
    // was cleared above; never resolve its unpainted pixels over an aged buffer.
    // prepareDamage covers backdrop samples and falls back to full on age 0.
    m_pass.setGeometry(content.size(), outputContext().logicalViewport.topLeft());
    glViewport(content.x(), eglTarget->size().height() - content.y() - content.height(),
               content.width(), content.height());
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    m_repaint.reset();
    paintClip.reset();
    return true;
}

void EglRenderer::applyRepaint(const base::Rect &repaint)
{
    m_repaint = repaint;
    paintClip = logicalRepaint(repaint, outputContext(), m_current->size());
    glEnable(GL_SCISSOR_TEST);
    glScissor(repaint.x(), m_current->size().height() - repaint.y() - repaint.height(),
              repaint.width(), repaint.height());
}

} // namespace cutefish::render
