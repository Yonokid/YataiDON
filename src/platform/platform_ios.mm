#include "platform.h"
#include "platform_ios.h"
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <spdlog/spdlog.h>
#include <filesystem>
#include <stdexcept>

// Only code that calls Objective-C APIs lives here; see platform_ios.cpp.
// Do not include gfx.h: Foundation's MacTypes.h defines a conflicting Rect.

@interface YDFrameDriver : NSObject {
@public
    void (*run_frame)();
}
- (void)tick:(CADisplayLink*)link;
@end

@implementation YDFrameDriver
- (void)tick:(CADisplayLink*)link {
    run_frame();
}
@end

bool ios_start_frame_loop(void (*run_frame)()) {
    static YDFrameDriver* driver = nil;
    if (driver) {
        return false;
    }
    driver = [YDFrameDriver new];
    driver->run_frame = run_frame;
    // The run loop retains the link, and the link its target.
    CADisplayLink* link = [CADisplayLink displayLinkWithTarget:driver selector:@selector(tick:)];
    // SDL's animation link sets only the deprecated preferredFramesPerSecond, which ProMotion
    // phones hold at 60 Hz; a frame rate range is honoured up to the screen's maximum.
    float max_fps = static_cast<float>(UIScreen.mainScreen.maximumFramesPerSecond);
    link.preferredFrameRateRange = CAFrameRateRangeMake(max_fps, max_fps, max_fps);
    // Common modes keep frames coming while UIKit tracks a touch.
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    spdlog::info("iOS: frame loop at {} Hz", max_fps);
    return true;
}

void ios_request_audio_buffer() {
    @autoreleasepool {
        NSError* error = nil;
        if (![[AVAudioSession sharedInstance] setPreferredIOBufferDuration:0.005 error:&error]) {
            spdlog::warn("iOS latency: buffer preference rejected: {}", error.localizedDescription.UTF8String);
        }
    }
}

std::filesystem::path platform_get_working_directory() {
    namespace fs = std::filesystem;
    @autoreleasepool {
        NSURL* documents = [[[NSFileManager defaultManager]
            URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask] firstObject];
        if (!documents) throw std::runtime_error("Cannot locate iOS Documents directory");
        fs::path destination(documents.fileSystemRepresentation);
        fs::path resources([NSBundle mainBundle].resourcePath.fileSystemRepresentation);
        resources /= "GameData";
        fs::create_directories(destination);

        // Keep the existing relative-path asset loaders and all writable files
        // together. Copy only missing files so upgrades preserve user content.
        std::error_code ec;
        if (!fs::is_directory(resources, ec)) {
            spdlog::warn("iOS: bundled GameData missing or not a directory: {}", resources.string());
        } else {
            for (const auto& entry : fs::recursive_directory_iterator(resources, ec)) {
                // The iterator already yields paths rooted at resources. Avoid
                // canonicalizing both paths (and querying every ancestor) per file.
                fs::path relative = entry.path().lexically_relative(resources);
                fs::path target = destination / relative;
                if (entry.is_directory(ec)) {
                    fs::create_directories(target, ec);
                } else if (entry.is_regular_file(ec)) {
                    // Parent directories were visited before their children.
                    // Shaders ship with the executable and must match its version.
                    bool shader = *relative.begin() == "shader";
                    if (shader || !fs::exists(target, ec)) {
                        fs::path partial = target;
                        partial += ".part";
                        fs::copy_file(entry.path(), partial, fs::copy_options::overwrite_existing, ec);
                        if (!ec) {
                            fs::rename(partial, target, ec);
                        }
                        if (ec) {
                            spdlog::warn("iOS: failed to copy {}: {}", entry.path().string(), ec.message());
                            fs::remove(partial, ec);
                            ec.clear();
                        }
                    }
                }
            }
        }
        fs::create_directories(destination / "Songs");
        return destination;
    }
}
