#include "ui/FileDialog.h"
#include "util/Log.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

// Non-macOS builds. The commands are fixed strings (title and extension come
// from this program, never from user input), so nothing is shell-injected.
namespace filedialog {

#if defined(_WIN32)
std::optional<std::string> openFile(const char*, const char*) {
    Log::instance().warn("File dialog not implemented on Windows; type the path instead.");
    return std::nullopt;
}
#else
static std::optional<std::string> run(const std::string& cmd) {
    FILE* p = ::popen(cmd.c_str(), "r");
    if (!p) return std::nullopt;
    std::string out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), p)) out += buf;
    int rc = ::pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    if (rc != 0 || out.empty()) return std::nullopt;
    return out;
}

std::optional<std::string> openFile(const char* title, const char* extension) {
    std::string ext = extension ? extension : "", up = ext;
    for (auto& c : up) c = (char)std::toupper((unsigned char)c);
    std::string zenity = std::string("zenity --file-selection --title='") + title + "'";
    if (!ext.empty()) zenity += " --file-filter='*." + ext + " *." + up + "'";
    zenity += " 2>/dev/null";
    if (::system("command -v zenity >/dev/null 2>&1") == 0) return run(zenity);
    if (::system("command -v kdialog >/dev/null 2>&1") == 0)
        return run("kdialog --getopenfilename . '*." + ext + " *." + up + "' 2>/dev/null");
    Log::instance().warn("No file dialog found (install zenity or kdialog); type the path instead.");
    return std::nullopt;
}
#endif

} // namespace filedialog
