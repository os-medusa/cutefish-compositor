// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "backend/drm/drm_device_api.h"
#include "backend/drm/drm_output.h"
#include "backend/drm/drm_properties.h"

using namespace cutefish::backend;

namespace {

// The property set a virtio_gpu primary plane exposes.
DrmPropertyMap makePlaneProperties()
{
    DrmPropertyMap map;
    uint32_t id = 100;
    for (const char* name : {"type", "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
                             "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"}) {
        map.insert(name, id, 0);
        ++id;
    }
    return map;
}

} // namespace

TEST(DrmPropertyMap, EmptyByDefault)
{
    const DrmPropertyMap map;
    EXPECT_TRUE(map.isEmpty());
    EXPECT_EQ(map.size(), 0);
    EXPECT_FALSE(map.contains("CRTC_ID"));
}

TEST(DrmPropertyMap, LooksUpIdsAndValues)
{
    DrmPropertyMap map;
    map.insert("MODE_ID", 31, 7);
    map.insert("ACTIVE", 32, 1);

    EXPECT_TRUE(map.contains("MODE_ID"));
    EXPECT_EQ(map.id("MODE_ID"), 31u);
    EXPECT_EQ(map.value("MODE_ID"), 7u);
    EXPECT_EQ(map.id("ACTIVE"), 32u);
    EXPECT_EQ(map.size(), 2);

    const auto property = map.find("ACTIVE");
    ASSERT_TRUE(property.has_value());
    EXPECT_EQ(property->id, 32u);
    EXPECT_EQ(property->value, 1u);
}

TEST(DrmPropertyMap, AbsentPropertyHasIdZero)
{
    DrmPropertyMap map;
    map.insert("ACTIVE", 32, 1);

    EXPECT_EQ(map.id("VRR_ENABLED"), 0u);
    EXPECT_EQ(map.value("VRR_ENABLED"), 0u);
    EXPECT_EQ(map.value("VRR_ENABLED", 42), 42u);
    EXPECT_FALSE(map.find("VRR_ENABLED").has_value());
}

TEST(DrmPropertyMap, LookupIsCaseSensitive)
{
    DrmPropertyMap map;
    map.insert("CRTC_ID", 5, 0);
    EXPECT_EQ(map.id("crtc_id"), 0u);
}

TEST(DrmPropertyMap, InsertReplaces)
{
    DrmPropertyMap map;
    map.insert("ACTIVE", 32, 0);
    map.insert("ACTIVE", 32, 1);
    EXPECT_EQ(map.size(), 1);
    EXPECT_EQ(map.value("ACTIVE"), 1u);
}

TEST(DrmPropertyMap, ReportsMissingRequiredProperties)
{
    DrmPropertyMap map;
    map.insert("MODE_ID", 31, 0);

    EXPECT_TRUE(map.missing({"MODE_ID"}).empty());
    EXPECT_EQ(map.missing(DrmOutput::requiredCrtcProperties()), std::vector<std::string> {"ACTIVE"});
}

TEST(DrmPropertyMap, AtomicPlaneRequirementsAreSatisfied)
{
    const DrmPropertyMap plane = makePlaneProperties();
    EXPECT_TRUE(plane.missing(DrmOutput::requiredPlaneProperties()).empty());
    EXPECT_EQ(plane.value("type"), 0u);

    DrmPropertyMap connector;
    connector.insert("CRTC_ID", 20, 0);
    EXPECT_TRUE(connector.missing(DrmOutput::requiredConnectorProperties()).empty());
}

TEST(DrmPropertyMap, MissingListsEveryAbsentName)
{
    const DrmPropertyMap empty;
    EXPECT_EQ(empty.missing(DrmOutput::requiredPlaneProperties()).size(),
              DrmOutput::requiredPlaneProperties().size());
}

TEST(DrmPropertyMap, HdrUsesEnumeratedColorspaceAndRestoresSdr)
{
    DrmPropertyMap map;
    map.insert("HDR_OUTPUT_METADATA", {40, 0, DRM_MODE_PROP_BLOB, {}, {}});
    map.insert("Colorspace", {41, 3, DRM_MODE_PROP_ENUM, {}, {{"Default", 3}, {"BT2020_RGB", 17}}});
    map.insert("max bpc", {42, 8, DRM_MODE_PROP_RANGE, std::pair{6u, 12u}, {}});
    const auto props = DrmHdrProperties::fromConnector(map);
    ASSERT_TRUE(props);

    AtomicRequest hdr;
    props->addTo(hdr, 6, 100);
    ASSERT_EQ(hdr.properties.size(), 3u);
    EXPECT_EQ(hdr.properties[0].propertyId, 40u);
    EXPECT_EQ(hdr.properties[0].value, 100u);
    EXPECT_EQ(hdr.properties[1].value, 17u);
    EXPECT_EQ(hdr.properties[2].value, 10u);

    AtomicRequest sdr;
    props->addTo(sdr, 6, 0);
    ASSERT_EQ(sdr.properties.size(), 3u);
    EXPECT_EQ(sdr.properties[0].value, 0u);
    EXPECT_EQ(sdr.properties[1].value, 3u);
    EXPECT_EQ(sdr.properties[2].value, 8u);

    map.insert("max bpc", {42, 8, DRM_MODE_PROP_RANGE, std::pair{6u, 8u}, {}});
    EXPECT_FALSE(DrmHdrProperties::fromConnector(map));
    map.insert("max bpc", {42, 8, DRM_MODE_PROP_RANGE | DRM_MODE_PROP_IMMUTABLE,
                           std::pair{6u, 12u}, {}});
    EXPECT_FALSE(DrmHdrProperties::fromConnector(map));
}

TEST(DrmPropertyMap, HdrMetadataSignalsPqAndOutputMasteringPrimaries)
{
    const auto metadata = makeHdr10Metadata(800);
    EXPECT_EQ(metadata.metadata_type, 0u);
    const auto &info = metadata.hdmi_metadata_type1;
    EXPECT_EQ(info.metadata_type, 0u);
    EXPECT_EQ(info.eotf, 2u);
    EXPECT_EQ(info.display_primaries[0].x, 35400u);
    EXPECT_EQ(info.display_primaries[1].y, 39850u);
    EXPECT_EQ(info.white_point.x, 15635u);
    EXPECT_EQ(info.max_display_mastering_luminance, 800u);
    EXPECT_EQ(info.max_cll, 0u);
}

TEST(DrmPropertyMap, KeepsHigherTransportCapsAndCanRestorePartialInheritedSignaling)
{
    DrmPropertyMap map;
    map.insert("HDR_OUTPUT_METADATA", {40, 77, DRM_MODE_PROP_BLOB, {}, {}});
    map.insert("Colorspace", {41, 17, DRM_MODE_PROP_ENUM, {}, {{"Default", 3}, {"BT2020_RGB", 17}}});
    EXPECT_FALSE(DrmHdrProperties::fromConnector(map));
    EXPECT_TRUE(DrmHdrProperties::needsSdrReset(map));
    AtomicRequest reset;
    DrmHdrProperties::clearForSdr(reset, 9, map);
    ASSERT_EQ(reset.properties.size(), 2u);
    EXPECT_EQ(reset.properties[0].value, 0u);
    EXPECT_EQ(reset.properties[1].value, 3u);

    map.insert("max bpc", {42, 12, DRM_MODE_PROP_RANGE, std::pair{12u, 12u}, {}});
    const auto props = DrmHdrProperties::fromConnector(map);
    ASSERT_TRUE(props);
    AtomicRequest hdr;
    props->addTo(hdr, 9, 99);
    EXPECT_EQ(hdr.properties.at(2).value, 12u); // cap, not a measurement of the link
    AtomicRequest sdr;
    props->addTo(sdr, 9, 0);
    EXPECT_EQ(sdr.properties.at(2).value, 12u);

    map.insert("HDR_OUTPUT_METADATA", {40, 77, DRM_MODE_PROP_BLOB | DRM_MODE_PROP_IMMUTABLE, {}, {}});
    map.insert("Colorspace", {41, 17, DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE, {}, {{"Default", 3}}});
    EXPECT_FALSE(DrmHdrProperties::needsSdrReset(map));
    AtomicRequest immutable;
    DrmHdrProperties::clearForSdr(immutable, 9, map);
    EXPECT_TRUE(immutable.properties.empty());
}
