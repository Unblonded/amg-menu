#include "ui/FileDialog.h"
#import <AppKit/AppKit.h>

namespace filedialog {

std::optional<std::string> openFile(const char* title, const char* extension) {
    @autoreleasepool {
        NSOpenPanel* panel = [NSOpenPanel openPanel];
        panel.title                   = [NSString stringWithUTF8String:title];
        panel.canChooseFiles          = YES;
        panel.canChooseDirectories    = NO;
        panel.allowsMultipleSelection = NO;
        if (extension && *extension) {
            NSString* ext = [NSString stringWithUTF8String:extension];
            // allowedFileTypes is deprecated in favour of UTTypes, but a .cbf has
            // no registered UTType, and this still works on every macOS version.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            panel.allowedFileTypes = @[ext.lowercaseString, ext.uppercaseString];
#pragma clang diagnostic pop
        }
        NSWindow* key = [NSApp keyWindow];
        NSModalResponse r = [panel runModal];
        [key makeKeyAndOrderFront:nil];   // hand focus back to the app window
        if (r != NSModalResponseOK || panel.URLs.count == 0) return std::nullopt;
        const char* path = panel.URLs.firstObject.fileSystemRepresentation;
        if (!path) return std::nullopt;
        return std::string(path);
    }
}

} // namespace filedialog
