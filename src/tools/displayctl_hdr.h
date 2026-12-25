// Helpers for the experimental HDR commands of cutefish-displayctl.

#pragma once

#include <charconv>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "base/dbus.h"
#include "base/json.h"
#include "ipc/display_dbus_types.h"

namespace cutefish::tools {

inline int displayHdrCommand(const base::dbus::Proxy &service, const std::vector<std::string> &args)
{
    const auto print = [](const display::ipc::HdrState &state) {
        std::printf("%s: %s (supported=%s requested=%s active=%s)", state.id.c_str(),
                    state.status.c_str(), state.supported ? "yes" : "no",
                    state.requested ? "yes" : "no", state.active ? "yes" : "no");
        if (!state.detail.empty())
            std::printf(" - %s", state.detail.c_str());
        std::puts("");
    };
    const auto badReply = [](const base::dbus::Reply &reply) {
        const auto error = reply.error();
        std::fprintf(stderr, "%s\n", reply.isError()
                             ? (error.name + ": " + error.message).c_str()
                             : "The display service returned invalid HDR state");
        return 1;
    };
    if (args.size() == 1) {
        const auto reply = service.call("GetHdrState");
        std::vector<display::ipc::HdrState> outputs;
        if (!reply.read(outputs))
            return badReply(reply);
        for (const auto &output : outputs)
            print(output);
        if (outputs.empty())
            std::puts("No physical displays reported");
        return 0;
    }
    if (args.size() != 3 || args[1].empty() || (args[2] != "on" && args[2] != "off")) {
        std::fprintf(stderr, "Usage: cutefish-displayctl hdr [PHYSICAL_DISPLAY_ID on|off]\n");
        return 2;
    }
    const bool enabled = args[2] == "on";
    const auto reply = service.call("SetHdrEnabled", args[1], enabled);
    bool accepted = false;
    display::ipc::HdrState output;
    if (!reply.read(accepted, output) || output.id != args[1])
        return badReply(reply);
    print(output);
    return accepted ? 0 : 1;
}


inline std::optional<base::json::Value> readColorState(const base::dbus::Proxy &service)
{
    auto reply = service.call("GetOutputColorState");
    auto doc = base::json::Value::parse(reply.value<std::string>().value_or(""));
    if (!doc || (*doc)["version"].toDouble() != 1 || !(*doc)["outputs"].isArray()) {
        std::fprintf(stderr, "%s\n",
            reply.isError() ? reply.error().message.c_str() : "Invalid output color state");
        return {};
    }
    return doc;
}
template <class T> bool colorNumber(const std::string &text, T &n)
{
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    return ec == std::errc {} && end == text.data() + text.size();
}
inline int displayColorDetails(const base::dbus::Proxy &service, const std::string &id, bool json)
{
    auto doc = readColorState(service);
    if (!doc)
        return 1;
    using base::json::Value;
    Value rows = Value::Array();
    for (const auto &r : (*doc)["outputs"].toArray()) {
        if (!id.empty() && id != r["id"].toString())
            continue;
        rows.append(r);
        if (!json) {
            std::printf("%s: %s (supported=%s requested=%s active=%s); %s; SDR white %d cd/m²",
                r["id"].toString().c_str(), r["status"].toString().c_str(),
                r["supported"].toBool() ? "yes" : "no", r["requested"].toBool() ? "yes" : "no",
                r["active"].toBool() ? "yes" : "no", r["outputEncoding"].toString().c_str(),
                int(r["referenceWhite"].toInt()));
            if (r["configuredHdrTransport"].isBool())
                std::printf("; configured transport %s", r["configuredHdrTransport"].toBool() ? "HDR" : "SDR");
            if (r["crtcState"].isString() && r["presentationRoute"].isString())
                std::printf("; CRTC %s; presentation %s", r["crtcState"].toString().c_str(),
                            r["presentationRoute"].toString().c_str());
            if (r["scanoutBitsPerChannel"].isNumber())
                std::printf("; scanout %d bits/channel", int(r["scanoutBitsPerChannel"].toInt()));
            if (r["effectiveReferenceWhite"].isNumber())
                std::printf("; effective white %d cd/m²", int(r["effectiveReferenceWhite"].toInt()));
            if (r["targetPeakLuminance"].isNumber())
                std::printf("; HDR target peak %d cd/m²", int(r["targetPeakLuminance"].toInt()));
            if (r["targetHeadroom"].isNumber())
                std::printf("; HDR target headroom %.2fx", r["targetHeadroom"].toDouble());
            if (!r["reason"].toString().empty())
                std::printf(" - %s", r["reason"].toString().c_str());
            std::puts("");
        }
    }
    if (!id.empty() && !rows.size()) {
        std::fprintf(stderr, "No such physical output\n");
        return 1;
    }
    if (json) {
        doc->insert("outputs", std::move(rows));
        std::puts(doc->serialize().c_str());
    }
    return 0;
}
inline std::optional<base::dbus::Reply> previewColor(
    const base::dbus::Proxy &service, const std::vector<std::string> &args)
{
    if ((args.size() != 4 && args.size() != 5)
        || (args[3] != "on" && args[3] != "off" && args[3] != "keep")
        || (args[3] == "keep" && args.size() != 5)) {
        std::fprintf(stderr, "Usage: hdr preview ID on|off|keep [WHITE_NITS]\n");
        return {};
    }
    auto doc = readColorState(service);
    if (!doc)
        return {};
    for (const auto &row : (*doc)["outputs"].toArray()) {
        if (row["id"].toString() != args[2])
            continue;
        const bool hdr = args[3] == "keep" ? row["requested"].toBool() : args[3] == "on";
        int32_t white = int32_t(row["referenceWhite"].toInt());
        if ((args.size() == 5 && !colorNumber(args[4], white)) || white < 80 || white > 400) {
            std::fprintf(stderr, "Reference white must be 80–400 cd/m²\n");
            return {};
        }
        uint64_t gen = 0, rev = 0;
        if (!colorNumber((*doc)["generation"].toString(), gen)
            || !colorNumber((*doc)["revision"].toString(), rev))
            return {};
        return service.call(
            "PreviewOutputColor", (*doc)["instance"].toString(), gen, rev, args[2], hdr, white);
    }
    std::fprintf(stderr, "No such physical output\n");
    return {};
}
}
