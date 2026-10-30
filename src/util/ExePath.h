#pragma once
#include <string>

// Absolute directory that holds the running executable (no trailing slash).
// Used so backups land next to the program, wherever it was launched from,
// instead of under whatever the current working directory happens to be.
// Falls back to "." if the OS path can't be resolved.
namespace exepath {
std::string dir();
}
