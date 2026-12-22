// Copyright 2026 The Cutefish developers.
// Use of this source code is governed by the BSD-style license in LICENSE.

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wp-color.h"
#include "xdg-shell.h"

namespace {

constexpr int Width = 768;
constexpr int HdrHeight = 288;
constexpr int SdrHeight = 144;
constexpr std::array<double, 8> SwatchNits {0, 0.1, 1, 10, 80, 203, 400, 1000};

double pq(double nits)
{
    // SMPTE ST 2084 inverse EOTF, normalized to 10,000 cd/m².
    constexpr double m1 = 2610.0 / 16384;
    constexpr double m2 = 2523.0 / 32;
    constexpr double c1 = 3424.0 / 4096;
    constexpr double c2 = 2413.0 / 128;
    constexpr double c3 = 2392.0 / 128;
    const double y = std::pow(std::clamp(nits, 0.0, 10000.0) / 10000, m1);
    return std::pow((c1 + c2 * y) / (1 + c3 * y), m2);
}

uint32_t quantize(double value, uint32_t max)
{
    return uint32_t(std::lround(std::clamp(value, 0.0, 1.0) * max));
}

uint32_t rgb(double r, double g, double b, bool xr30)
{
    const uint32_t max = xr30 ? 1023 : 255;
    const int bits = xr30 ? 10 : 8;
    return (xr30 ? 3u << 30 : 0xffu << 24) | quantize(r, max) << (2 * bits)
            | quantize(g, max) << bits | quantize(b, max);
}

bool selfTest()
{
    constexpr std::array<double, 5> nits {0, 1, 100, 1000, 10000};
    constexpr std::array<uint32_t, 5> expected {0, 153, 520, 769, 1023};
    for (size_t i = 0; i < nits.size(); ++i) {
        if (quantize(pq(nits[i]), 1023) != expected[i])
            return false;
    }
    if (rgb(1, 0, 0, true) != 0xfff00000 || rgb(0, 1, 0, true) != 0xc00ffc00
        || rgb(0, 0, 1, false) != 0xff0000ff)
        return false;
    return true;
}

uint32_t hdrPixel(int x, int y, bool xr30)
{
    const double fraction = double(x) / (Width - 1);
    if (y >= 224) {
        // BT.2020 primary/secondary patches, with active PQ channels at the
        // 203-nit reference level (not themselves 203-nit neutral greys).
        constexpr std::array<uint32_t, 8> masks {4, 2, 1, 6, 3, 5, 7, 0};
        const uint32_t mask = masks[size_t(x * 8 / Width)];
        const double value = pq(203);
        return rgb(mask & 4 ? value : 0, mask & 2 ? value : 0, mask & 1 ? value : 0, xr30);
    }
    double value = 0;
    if (y < 96)
        value = pq(SwatchNits[size_t(x * 8 / Width)]);
    else if (y >= 100 && y < 158)
        value = pq(10) * fraction; // PQ-code ramp, near black through 10 nits.
    else if (y >= 162 && y < 220)
        value = pq(1000) * fraction; // PQ-code ramp, black through 1000 nits.
    return rgb(value, value, value, xr30);
}

uint32_t sdrPixel(int x, int y)
{
    const int band = x * 8 / Width;
    if (y < 72) {
        const double level = double(band) / 7;
        return rgb(level, level, level, false); // known sRGB code levels, not nits
    }
    constexpr std::array<uint32_t, 8> masks {4, 2, 1, 6, 3, 5, 7, 0};
    const uint32_t mask = masks[size_t(band)];
    return rgb(bool(mask & 4), bool(mask & 2), bool(mask & 1), false);
}

struct Options {
    bool check = false;
    bool allow8Bit = false;
    bool pqOnly = false;
};

struct Probe {
    Options options;
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    wp_color_manager_v1 *color = nullptr;
    uint32_t colorGlobal = 0;
    bool colorDone = false;
    bool parametric = false;
    bool perceptual = false;
    bool bt2020 = false;
    bool srgbPrimaries = false;
    bool pqNamed = false;
    bool srgbNamed = false;
    bool xr30 = false;

    struct Description {
        wp_image_description_v1 *object = nullptr;
        const char *label;
        bool ready = false;
    };

    Description hdr {nullptr, "BT.2020 + PQ"};
    Description sdr {nullptr, "sRGB"};
    wl_surface *surface = nullptr;
    wl_surface *sdrSurface = nullptr;
    xdg_surface *xdgSurface = nullptr;
    wp_color_management_surface_v1 *colorSurface = nullptr;
    wp_color_management_surface_v1 *sdrColor = nullptr;
    wl_buffer *hdrBuffer = nullptr;
    wl_buffer *sdrBuffer = nullptr;
    bool running = true;
    bool successful = true;
    bool mapped = false;

    ~Probe()
    {
        if (display)
            wl_display_disconnect(display);
    }

    static void global(void *data, wl_registry *reg, uint32_t name, const char *interface, uint32_t)
    {
        auto &p = *static_cast<Probe *>(data);
        const std::string_view id(interface);
        if (id == wl_compositor_interface.name && !p.compositor) {
            p.compositor = static_cast<wl_compositor *>(wl_registry_bind(reg, name, &wl_compositor_interface, 1));
        } else if (id == wl_subcompositor_interface.name && !p.subcompositor) {
            p.subcompositor = static_cast<wl_subcompositor *>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
        } else if (id == wl_shm_interface.name && !p.shm) {
            p.shm = static_cast<wl_shm *>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
            static const wl_shm_listener listener {
                .format = [](void *ctx, wl_shm *, uint32_t format) {
                    if (format == WL_SHM_FORMAT_XRGB2101010)
                        static_cast<Probe *>(ctx)->xr30 = true;
                },
            };
            wl_shm_add_listener(p.shm, &listener, data);
        } else if (id == xdg_wm_base_interface.name && !p.shell) {
            p.shell = static_cast<xdg_wm_base *>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
            static const xdg_wm_base_listener listener {
                .ping = [](void *, xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
            };
            xdg_wm_base_add_listener(p.shell, &listener, data);
        } else if (id == wp_color_manager_v1_interface.name && !p.color) {
            p.colorGlobal = name;
            p.color = static_cast<wp_color_manager_v1 *>(wl_registry_bind(reg, name, &wp_color_manager_v1_interface, 1));
            static const wp_color_manager_v1_listener listener {
                .supported_intent = [](void *ctx, wp_color_manager_v1 *, uint32_t value) {
                    if (value == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL)
                        static_cast<Probe *>(ctx)->perceptual = true;
                },
                .supported_feature = [](void *ctx, wp_color_manager_v1 *, uint32_t value) {
                    if (value == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC)
                        static_cast<Probe *>(ctx)->parametric = true;
                },
                .supported_tf_named = [](void *ctx, wp_color_manager_v1 *, uint32_t value) {
                    auto &probe = *static_cast<Probe *>(ctx);
                    probe.pqNamed |= value == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
                    probe.srgbNamed |= value == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB;
                },
                .supported_primaries_named = [](void *ctx, wp_color_manager_v1 *, uint32_t value) {
                    auto &probe = *static_cast<Probe *>(ctx);
                    probe.bt2020 |= value == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020;
                    probe.srgbPrimaries |= value == WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
                },
                .done = [](void *ctx, wp_color_manager_v1 *) { static_cast<Probe *>(ctx)->colorDone = true; },
            };
            wp_color_manager_v1_add_listener(p.color, &listener, data);
        }
    }

    static void globalRemove(void *data, wl_registry *, uint32_t name)
    {
        auto &p = *static_cast<Probe *>(data);
        if (name == p.colorGlobal) {
            std::fprintf(stderr, "Compositor withdrew color-management; stopping the probe.\n");
            p.running = p.successful = false;
        }
    }

    bool connect()
    {
        display = wl_display_connect(nullptr);
        if (!display) {
            std::perror("Cannot connect to the Wayland display");
            return false;
        }
        registry = wl_display_get_registry(display);
        static const wl_registry_listener listener {.global = global, .global_remove = globalRemove};
        wl_registry_add_listener(registry, &listener, this);
        if (!roundtrip() || !roundtrip() || !running)
            return false;
        std::printf("wp_color_manager_v1=%s parametric=%d perceptual=%d BT.2020=%d PQ=%d sRGB=%d XR30-SHM=%d\n",
                    colorDone ? "1" : "unavailable", parametric, perceptual, bt2020, pqNamed,
                    srgbPrimaries && srgbNamed, xr30);
        if (!colorDone || !parametric || !perceptual || !bt2020 || !pqNamed
            || (!options.pqOnly && !(srgbPrimaries && srgbNamed))) {
            std::fprintf(stderr, "Required color-management capabilities are missing. No untagged HDR buffers were sent.\n");
            return false;
        }
        if (!shm || (!options.check && (!compositor || !shell || (!options.pqOnly && !subcompositor)))) {
            std::fprintf(stderr, "Required Wayland rendering globals are missing.\n");
            return false;
        }
        requestDescription(hdr, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
                           WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
        if (!options.pqOnly)
            requestDescription(sdr, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
        if (!roundtrip() || !running)
            return false;
        if (!hdr.ready || (!options.pqOnly && !sdr.ready)) {
            std::fprintf(stderr, "Compositor did not confirm the requested image descriptions.\n");
            return false;
        }
        if (!xr30 && !options.allow8Bit && !options.check) {
            std::fprintf(stderr, "No XR30 SHM support. Use --allow-8bit for a limited PQ smoke test, not 10-bit verification.\n");
            return false;
        }
        return true;
    }

    void requestDescription(Description &description, uint32_t primaries, uint32_t transfer)
    {
        auto *params = wp_color_manager_v1_create_parametric_creator(color);
        wp_image_description_creator_params_v1_set_primaries_named(params, primaries);
        wp_image_description_creator_params_v1_set_tf_named(params, transfer);
        description.object = wp_image_description_creator_params_v1_create(params);
        static const wp_image_description_v1_listener listener {
            .failed = [](void *ctx, wp_image_description_v1 *, uint32_t reason, const char *message) {
                std::fprintf(stderr, "%s description failed (%u): %s\n",
                             static_cast<Description *>(ctx)->label, reason, message);
            },
            .ready = [](void *ctx, wp_image_description_v1 *, uint32_t) {
                static_cast<Description *>(ctx)->ready = true;
            },
        };
        wp_image_description_v1_add_listener(description.object, &listener, &description);
    }

    bool roundtrip()
    {
        if (wl_display_roundtrip(display) >= 0)
            return true;
        showWaylandError();
        return false;
    }

    void showWaylandError() const
    {
        if (wl_display_get_error(display) == EPROTO) {
            const wl_interface *interface = nullptr;
            uint32_t id = 0;
            const uint32_t code = wl_display_get_protocol_error(display, &interface, &id);
            std::fprintf(stderr, "Wayland protocol error %s@%u: %u\n",
                         interface ? interface->name : "unknown", id, code);
        } else {
            std::fprintf(stderr, "Wayland connection ended: %s\n",
                         std::strerror(wl_display_get_error(display)));
        }
    }

    wl_buffer *createBuffer(bool forHdr)
    {
        const int height = forHdr ? HdrHeight + (options.pqOnly ? 0 : SdrHeight) : SdrHeight;
        const uint32_t format = forHdr && xr30 ? WL_SHM_FORMAT_XRGB2101010 : WL_SHM_FORMAT_XRGB8888;
        const int size = Width * height * 4;
        const int fd = memfd_create("cutefish-hdr-probe", MFD_CLOEXEC);
        if (fd < 0) {
            std::perror("memfd_create");
            return nullptr;
        }
        if (ftruncate(fd, size) < 0) {
            std::perror("ftruncate");
            close(fd);
            return nullptr;
        }
        void *mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapping == MAP_FAILED) {
            std::perror("mmap");
            close(fd);
            return nullptr;
        }
        auto *pixels = static_cast<uint32_t *>(mapping);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < Width; ++x) {
                pixels[y * Width + x] = forHdr
                        ? (y < HdrHeight ? hdrPixel(x, y, xr30) : rgb(0, 0, 0, xr30))
                        : sdrPixel(x, y);
            }
        }
        munmap(mapping, size);
        wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
        close(fd);
        auto *buffer = wl_shm_pool_create_buffer(pool, 0, Width, height, Width * 4, format);
        wl_shm_pool_destroy(pool);
        return buffer;
    }

    bool show()
    {
        if constexpr (std::endian::native != std::endian::little) {
            std::fprintf(stderr, "This diagnostic's SHM patterns require little-endian words.\n");
            return false;
        }
        const int height = HdrHeight + (options.pqOnly ? 0 : SdrHeight);
        hdrBuffer = createBuffer(true);
        if (!options.pqOnly)
            sdrBuffer = createBuffer(false);
        if (!hdrBuffer || (!options.pqOnly && !sdrBuffer))
            return false;
        surface = wl_compositor_create_surface(compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(shell, surface);
        xdg_toplevel *top = xdg_surface_get_toplevel(xdgSurface);
        static const xdg_surface_listener xdgListener {
            .configure = [](void *ctx, xdg_surface *role, uint32_t serial) {
                auto &p = *static_cast<Probe *>(ctx);
                xdg_surface_ack_configure(role, serial);
                if (!p.mapped)
                    p.attach();
                wl_surface_commit(p.surface);
            },
        };
        xdg_surface_add_listener(xdgSurface, &xdgListener, this);
        static const xdg_toplevel_listener topListener {
            .configure = [](void *, xdg_toplevel *, int32_t, int32_t, wl_array *) {},
            .close = [](void *ctx, xdg_toplevel *) { static_cast<Probe *>(ctx)->running = false; },
            .configure_bounds = nullptr, .wm_capabilities = nullptr,
        };
        xdg_toplevel_add_listener(top, &topListener, this);
        xdg_toplevel_set_app_id(top, "org.cutefish.HdrProbe");
        xdg_toplevel_set_title(top, xr30 ? "HDR probe: 10-bit PQ source" : "HDR probe: 8-bit PQ source");
        xdg_toplevel_set_min_size(top, Width, height);
        xdg_toplevel_set_max_size(top, Width, height);
        xdg_surface_set_window_geometry(xdgSurface, 0, 0, Width, height);
        colorSurface = wp_color_manager_v1_get_surface(color, surface);
        if (!options.pqOnly) {
            sdrSurface = wl_compositor_create_surface(compositor);
            auto *sub = wl_subcompositor_get_subsurface(subcompositor, sdrSurface, surface);
            wl_subsurface_set_position(sub, 0, HdrHeight);
            sdrColor = wp_color_manager_v1_get_surface(color, sdrSurface);
        }
        std::printf("PQ source: %s. SDR reference: %s.\n",
                    xr30 ? "10-bit XR30" : "8-bit XRGB8888 (diagnostic fallback)",
                    options.pqOnly ? "off" : "on, tagged sRGB");
        std::printf("HDR rows: 0 / 0.1 / 1 / 10 / 80 / 203 / 400 / 1000 nit greys, then 0-10 and 0-1000 nit PQ-code ramps, then BT.2020 colors.\n");
        std::printf("This only verifies source encoding and protocol negotiation. Check the monitor for physical HDR signaling.\n");
        std::fflush(stdout);
        wl_surface_commit(surface);
        while (running) {
            if (wl_display_dispatch(display) < 0) {
                showWaylandError();
                return false;
            }
        }
        return successful;
    }

    void attach()
    {
        wp_color_management_surface_v1_set_image_description(
                colorSurface, hdr.object, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
        if (sdrSurface) {
            wp_color_management_surface_v1_set_image_description(
                    sdrColor, sdr.object, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
            wl_surface_attach(sdrSurface, sdrBuffer, 0, 0);
            wl_surface_damage(sdrSurface, 0, 0, Width, SdrHeight);
            wl_surface_commit(sdrSurface);
        }
        wl_surface_attach(surface, hdrBuffer, 0, 0);
        wl_surface_damage(surface, 0, 0, Width, HdrHeight + (sdrSurface ? SdrHeight : 0));
        mapped = true;
    }
};

} // namespace

int main(int argc, char **argv)
{
    Probe probe;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--allow-8bit")
            probe.options.allow8Bit = true;
        else if (arg == "--check")
            probe.options.check = true;
        else if (arg == "--pq-only")
            probe.options.pqOnly = true;
        else if (arg == "--self-test") {
            const bool ok = selfTest();
            std::puts(ok ? "PQ reference codes and pixel packing passed." : "PQ self-test failed.");
            return ok ? 0 : 1;
        } else {
            std::fprintf(arg == "--help" ? stdout : stderr,
                         "Usage: hdr-probe [--check] [--allow-8bit] [--pq-only] [--self-test]\n");
            return arg == "--help" ? 0 : 2;
        }
    }
    if (!probe.connect())
        return 1;
    if (probe.options.check) {
        std::puts("Requested image descriptions are ready. No buffers or windows created.");
        return 0;
    }
    return probe.show() ? 0 : 1;
}
