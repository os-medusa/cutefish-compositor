# Experimental HDR output controls

Start the compositor with the environment variable CUTEFISH_EXPERIMENTAL_HDR=1.
This enables the experimental color-management path if renderer and protocol checks pass;
it does not switch any monitor to HDR. From that session (or a terminal with access to its
session bus), run:

    cutefish-displayctl list
    cutefish-displayctl hdr
    cutefish-displayctl hdr PHYSICAL_DISPLAY_ID on
    cutefish-displayctl hdr PHYSICAL_DISPLAY_ID off

Use a physical display ID from the first or second command. To enable the output transport,
use one connected native HDR10-capable DRM monitor with an initialized, unlocked desktop and
Night Light off. A nested session, virtual output, unsupported render or scanout device, and
mirrored or multi-display setups do not get HDR transport. Connector and renderer capability
checks do not guarantee that a specific mode and cable will work.

The HDR status distinguishes support from the actual mode. An accepted request is not by
itself confirmation. A status of active means Cutefish committed the DRM HDR transport; it
does not verify the monitor's picture. Check the monitor's information panel. A status of
reverted means the requested transport did not stay active; read the reason in the same row.
If the screen is unreadable but DRM reports active, use another terminal with access to the
session bus to run the off command, or restart the compositor without the experimental
variable. Prepare a recovery terminal before testing a single physical output.

Requests last only for the current running session and are not written to display
preferences. A layout or power change, lock, or output reprobe returns this experimental
transport to SDR when it can safely do so; it will not turn itself back on. Verified frame
submission failures also trigger a return to SDR. Night Light updates made while HDR is
active are held until SDR returns.

GetHdrState and SetHdrEnabled on org.cutefish.DisplayConfig1 are additive; the existing
GetState signature and SDR configuration calls are unchanged.
