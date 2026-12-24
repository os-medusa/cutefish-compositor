// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_properties.h"

#include "backend/drm/drm_device_api.h"

#include <xf86drmMode.h>

#include <algorithm>

namespace cutefish::backend {

DrmPropertyMap DrmPropertyMap::fromObject(int fd, uint32_t objectId, uint32_t objectType)
{
    DrmPropertyMap map;

    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, objectId, objectType);
    if (!props)
        return map;

    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop)
            continue;
        Property details;
        details.id = prop->prop_id;
        details.value = props->prop_values[i];
        details.flags = prop->flags;
        if ((prop->flags & DRM_MODE_PROP_RANGE) && prop->count_values == 2)
            details.range.emplace(prop->values[0], prop->values[1]);
        if (prop->flags & DRM_MODE_PROP_ENUM) {
            for (int entry = 0; entry < prop->count_enums; ++entry)
                details.enums.emplace(prop->enums[entry].name, prop->enums[entry].value);
        }
        map.insert(prop->name, std::move(details));
        drmModeFreeProperty(prop);
    }

    drmModeFreeObjectProperties(props);
    return map;
}

void DrmPropertyMap::insert(const std::string& name, uint32_t id, uint64_t value)
{
    Property property;
    property.id = id;
    property.value = value;
    insert(name, std::move(property));
}

void DrmPropertyMap::insert(const std::string &name, Property property)
{
    m_properties.insert_or_assign(name, std::move(property));
}

std::optional<DrmPropertyMap::Property> DrmPropertyMap::find(const std::string& name) const
{
    const auto it = m_properties.find(name);
    if (it == m_properties.end())
        return std::nullopt;
    return it->second;
}

uint32_t DrmPropertyMap::id(const std::string& name) const
{
    const auto it = m_properties.find(name);
    return it == m_properties.end() ? 0 : it->second.id;
}

uint64_t DrmPropertyMap::value(const std::string& name, uint64_t fallback) const
{
    const auto it = m_properties.find(name);
    return it == m_properties.end() ? fallback : it->second.value;
}

std::vector<std::string> DrmPropertyMap::missing(const std::vector<std::string>& required) const
{
    std::vector<std::string> result;
    for (const std::string& name : required) {
        if (!m_properties.contains(name))
            result.push_back(name);
    }
    return result;
}

std::optional<DrmHdrProperties> DrmHdrProperties::fromConnector(const DrmPropertyMap &properties)
{
    const auto metadata = properties.find("HDR_OUTPUT_METADATA");
    const auto colorspace = properties.find("Colorspace");
    const auto bpc = properties.find("max bpc");
    const auto writable = [](const auto &property, uint32_t flag) {
        return property && property->id && (property->flags & flag)
                && !(property->flags & DRM_MODE_PROP_IMMUTABLE);
    };
    if (!writable(metadata, DRM_MODE_PROP_BLOB) || !writable(colorspace, DRM_MODE_PROP_ENUM)
        || !writable(bpc, DRM_MODE_PROP_RANGE) || !bpc->range
        || bpc->range->second < 10 || bpc->value < bpc->range->first
        || bpc->value > bpc->range->second)
        return std::nullopt;
    const auto defaults = colorspace->enums.find("Default");
    const auto bt2020 = colorspace->enums.find("BT2020_RGB");
    if (defaults == colorspace->enums.end() || bt2020 == colorspace->enums.end())
        return std::nullopt;
    return DrmHdrProperties {metadata->id, colorspace->id, bpc->id, defaults->second,
                             bt2020->second, bpc->value};
}

bool DrmHdrProperties::needsSdrReset(const DrmPropertyMap &properties)
{
    const auto metadata = properties.find("HDR_OUTPUT_METADATA");
    if (metadata && metadata->value && (metadata->flags & DRM_MODE_PROP_BLOB)
        && !(metadata->flags & DRM_MODE_PROP_IMMUTABLE))
        return true;
    const auto color = properties.find("Colorspace");
    if (!color || !(color->flags & DRM_MODE_PROP_ENUM) || (color->flags & DRM_MODE_PROP_IMMUTABLE)
        || !color->enums.contains("Default"))
        return false;
    // Inherited wide-gamut signaling would mislabel our untagged SDR framebuffer.
    for (const auto *name : {"BT2020_RGB", "BT2020_YCC", "BT2020_CYCC"}) {
        const auto entry = color->enums.find(name);
        if (entry != color->enums.end() && color->value == entry->second)
            return true;
    }
    return false;
}

void DrmHdrProperties::clearForSdr(AtomicRequest &request, uint32_t connector,
                                   const DrmPropertyMap &properties)
{
    const auto metadata = properties.find("HDR_OUTPUT_METADATA");
    if (metadata && (metadata->flags & DRM_MODE_PROP_BLOB)
        && !(metadata->flags & DRM_MODE_PROP_IMMUTABLE))
        request.add(connector, metadata->id, 0);
    const auto color = properties.find("Colorspace");
    if (color && (color->flags & DRM_MODE_PROP_ENUM) && !(color->flags & DRM_MODE_PROP_IMMUTABLE)) {
        if (const auto it = color->enums.find("Default"); it != color->enums.end())
            request.add(connector, color->id, it->second);
    }
    // No complete RGB HDR contract: we never altered this connector's bpc cap.
}

void DrmHdrProperties::addTo(AtomicRequest &request, uint32_t connector,
                             uint32_t metadataBlob) const
{
    request.add(connector, metadataProperty, metadataBlob);
    request.add(connector, colorspaceProperty, metadataBlob ? bt2020Colorspace : defaultColorspace);
    // max bpc is a cap. Atomic validation remains necessary for the selected
    // mode/link, and cannot tell userspace the actual transmitted bit depth.
    request.add(connector, maxBpcProperty, metadataBlob ? std::max(uint64_t(10), previousMaxBpc) : previousMaxBpc);
}

hdr_output_metadata makeHdr10Metadata(uint16_t masteringPeakNits)
{
    hdr_output_metadata result = {};
    // CTA static metadata Type 1, ST 2084. Chromaticities are in 1/50000 units.
    auto &info = result.hdmi_metadata_type1;
    info.eotf = 2;
    info.display_primaries[0] = {35400, 14600}; // BT.2020 red
    info.display_primaries[1] = {8500, 39850};  // green
    info.display_primaries[2] = {6550, 2300};   // blue
    info.white_point = {15635, 16450};         // D65
    info.max_display_mastering_luminance = masteringPeakNits;
    // The compositor does not have measured per-frame MaxCLL/MaxFALL.
    return result;
}

} // namespace cutefish::backend
