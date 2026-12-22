// Helpers for the experimental HDR commands of cutefish-displayctl.

#pragma once

#include <cstdio>
#include <string>
#include <vector>

#include "base/dbus.h"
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

} // namespace cutefish::tools
