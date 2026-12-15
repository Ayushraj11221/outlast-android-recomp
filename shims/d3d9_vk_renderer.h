// Immediate-mode Vulkan renderer for the D3D9 draw stream.
//
// install() registers hooks on the draw recorder. Every Draw*/Clear is turned into
// Vulkan commands on the game's render thread; present() submits the frame and shows the
// last rendered target on screen. If anything required is missing (dynamic rendering,
// push descriptors) or fails, the renderer disables itself and the old clear-colour
// present path keeps working.
#pragma once

namespace outlast::vkr {

void install() noexcept;   // hook the recorder (call once, early)
bool present() noexcept;   // true when the renderer presented this frame
bool active() noexcept;    // renderer initialised and not disabled

}  // namespace outlast::vkr
