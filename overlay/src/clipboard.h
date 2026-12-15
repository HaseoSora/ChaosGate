#pragma once

// ImGui's clipboard, served from a worker thread: the render and window threads never open the Win32 clipboard.
namespace cg::clipboard {

// Sets the clipboard functions of the current ImGui context.
void Install();
// Once per frame on the render thread, with the ImGui lock held.
void Tick(bool typing);

} // namespace cg::clipboard
