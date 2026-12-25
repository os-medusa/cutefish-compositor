// Effective display transport and requested policy are intentionally separate.

#pragma once

#include <optional>
#include <string>

namespace cutefish::display {

enum class HdrStatus {
    Unsupported,
    Off,
    Requested,
    Active,
    Reverted,
    Failed,
};

// Evidence about the KMS route, not measured light from the panel. A
// software-blanked CRTC remains enabled. A missing event can leave an
// enabled CRTC with unconfirmed presentation.
enum class CrtcState { Unknown, Enabled, Disabled };
enum class PresentationRoute { Unknown, None, Blanked, Sdr, HdrPq };

struct OutputPresentationState {
    CrtcState crtc = CrtcState::Unknown;
    PresentationRoute route = PresentationRoute::Unknown;
    // Retained native PQ configuration, not a confirmation. Null when the
    // native output itself has been invalidated.
    std::optional<bool> configuredHdrTransport;
    bool operator==(const OutputPresentationState &) const = default;
};

[[nodiscard]] inline constexpr const char *crtcStateName(CrtcState state)
{
    switch (state) {
    case CrtcState::Enabled: return "enabled";
    case CrtcState::Disabled: return "disabled";
    default: return "unknown";
    }
}

[[nodiscard]] inline constexpr const char *presentationRouteName(PresentationRoute route)
{
    switch (route) {
    case PresentationRoute::None: return "none";
    case PresentationRoute::Blanked: return "blanked";
    case PresentationRoute::Sdr: return "sdr";
    case PresentationRoute::HdrPq: return "hdr-pq";
    default: return "unknown";
    }
}

struct HdrOutputState {
    bool supported = false;
    bool requested = false;
    bool active = false;
    HdrStatus status = HdrStatus::Unsupported;
    std::string detail;
    int referenceWhite = 203;
    int peakLuminance = 0;
    // Depth of the committed render framebuffer, NOT measured wire/link depth.
    int scanoutBitsPerChannel = 0;
    // Null on backends with no authoritative native route.
    std::optional<OutputPresentationState> presentation;

    // Headroom of the active PQ *render target*. The renderer may use an EDID
    // content-luminance hint or a fallback. Neither is a panel measurement.
    [[nodiscard]] std::optional<double> targetHeadroom() const
    {
        if (!active || referenceWhite <= 0 || peakLuminance < referenceWhite || peakLuminance > 10000)
            return std::nullopt;
        return double(peakLuminance) / referenceWhite;
    }
};

struct HdrRequestResult {
    bool accepted = false;
    HdrOutputState state;
};

} // namespace cutefish::display
