// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_DRM_PROPERTIES_H_
#define CUTEFISH_BACKEND_DRM_DRM_PROPERTIES_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <drm_mode.h>

namespace cutefish::backend {

struct AtomicRequest;

// Property ids are per-object and driver-assigned, so every atomic property has
// to be looked up by name before it can be set.
class DrmPropertyMap
{
public:
    struct Property {
        uint32_t id = 0;
        uint64_t value = 0;
        uint32_t flags = 0;
        std::optional<std::pair<uint64_t, uint64_t>> range;
        std::map<std::string, uint64_t> enums;
    };

    DrmPropertyMap() = default;

    // `objectType` is DRM_MODE_OBJECT_*; empty on failure.
    static DrmPropertyMap fromObject(int fd, uint32_t objectId, uint32_t objectType);

    void insert(const std::string& name, uint32_t id, uint64_t value);
    void insert(const std::string &name, Property property);

    bool contains(const std::string& name) const { return m_properties.contains(name); }
    std::optional<Property> find(const std::string& name) const;

    // Zero when the property is absent; zero is never a valid property id.
    uint32_t id(const std::string& name) const;
    uint64_t value(const std::string& name, uint64_t fallback = 0) const;

    std::vector<std::string> missing(const std::vector<std::string>& required) const;

    int size() const { return int(m_properties.size()); }
    bool isEmpty() const { return m_properties.empty(); }

private:
    std::unordered_map<std::string, Property> m_properties;
};

struct DrmHdrProperties {
    uint32_t metadataProperty = 0;
    uint32_t colorspaceProperty = 0;
    uint32_t maxBpcProperty = 0;
    uint64_t defaultColorspace = 0;
    uint64_t bt2020Colorspace = 0;
    uint64_t previousMaxBpc = 0;

    // Only mutable properties of the driver-defined types can be programmed.
    static std::optional<DrmHdrProperties> fromConnector(const DrmPropertyMap &properties);

    // A previous master can leave PQ metadata even on a connector that does
    // not expose all three properties needed to turn our RGB HDR path on.
    static bool needsSdrReset(const DrmPropertyMap &properties);
    static void clearForSdr(AtomicRequest &request, uint32_t connector,
                            const DrmPropertyMap &properties);

    // Zero metadata explicitly restores the SDR connector state.
    void addTo(AtomicRequest &request, uint32_t connector, uint32_t metadataBlob) const;
};

hdr_output_metadata makeHdr10Metadata(uint16_t masteringPeakNits);

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_PROPERTIES_H_
