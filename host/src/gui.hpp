#pragma once

namespace twinscreen {

// Desktop control panel (Dear ImGui on D3D11): starts/stops the server, handles the tablet over
// USB (adb tunnel, launch and install the app), the virtual monitor and the quality settings.
int run_gui();

} // namespace twinscreen
