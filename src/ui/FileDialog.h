#pragma once
#include <optional>
#include <string>

// Native "open file" dialog. Blocks until the user picks a file or cancels,
// so call it from the UI thread. `extension` (without the dot, e.g. "cbf")
// limits the selectable files; the match ignores case.
//   macOS: NSOpenPanel.   Linux: zenity, falling back to kdialog.
// Returns the chosen absolute path, or nullopt on cancel / no dialog available.
namespace filedialog {

std::optional<std::string> openFile(const char* title, const char* extension);

} // namespace filedialog
