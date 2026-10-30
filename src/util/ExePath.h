#pragma once
#include <string>

// Absolute directory that holds the running executable (no trailing slash).
// Used so backups land next to the program, wherever it was launched from,
// instead of under whatever the current working directory happens to be.
// Falls back to "." if the OS path can't be resolved.
namespace exepath {
std::string dir();

// Where backups and app state belong. Normally next to the program, but never
// inside a .app: deleting or replacing the app would take the undo files with it,
// and macOS may run a downloaded app from a read-only location.
std::string dataDir();
// dataDir()'s rule, given the program's folder and the user's home folder.
std::string dataDirFor(const std::string& exeDir, const std::string& home);
}
