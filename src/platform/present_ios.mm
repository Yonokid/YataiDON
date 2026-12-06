// Frame loop and presentation on iOS. CAEAGLLayer is held to 60 Hz on ProMotion phones
// (the first draw touching its renderbuffer blocks until the next 60 Hz vsync), so the game
// renders into an IOSurface shared with Metal and a CAMetalLayer shows it at the display rate.
// Do not include gfx.h: Foundation's MacTypes.h defines a conflicting Rect.
#define GLES_SILENCE_DEPRECATION
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/glext.h>
#import <OpenGLES/ES3/gl.h>
#import <QuartzCore/QuartzCore.h>
#include <SDL3/SDL.h>
#import <UIKit/UIKit.h>
#include <spdlog/spdlog.h>

#include "platform.h"
#include "platform_ios.h"

namespace {
    // One slot is shown, one queued, one rendered into.
    constexpr int kSlotCount = 3;

    struct Slot {
        CVPixelBufferRef pixels = nullptr;
        CVOpenGLESTextureRef gl_texture = nullptr;
        CVMetalTextureRef metal_texture = nullptr;
        GLuint framebuffer = 0;
    };

    struct Presenter {
        EAGLContext* context = nil;
        id<MTLDevice> device = nil;
        id<MTLCommandQueue> queue = nil;
        CAMetalLayer* layer = nil;
        CVOpenGLESTextureCacheRef gl_cache = nullptr;
        CVMetalTextureCacheRef metal_cache = nullptr;
        GLuint depth_stencil = 0;
        Slot slots[kSlotCount];
        int current = 0;
        int width = 0;
        int height = 0;
        bool failed = false;
    };

    Presenter presenter;
    void (*frame_callback)() = nullptr;

    void release_slots() {
        for (Slot& slot : presenter.slots) {
            if (slot.framebuffer) {
                glDeleteFramebuffers(1, &slot.framebuffer);
            }
            if (slot.gl_texture) {
                CFRelease(slot.gl_texture);
            }
            if (slot.metal_texture) {
                CFRelease(slot.metal_texture);
            }
            if (slot.pixels) {
                CVPixelBufferRelease(slot.pixels);
            }
            slot = Slot{};
        }
        if (presenter.depth_stencil) {
            glDeleteRenderbuffers(1, &presenter.depth_stencil);
            presenter.depth_stencil = 0;
        }
        presenter.width = presenter.height = 0;
    }

    bool create_slots(int width, int height) {
        release_slots();
        glGenRenderbuffers(1, &presenter.depth_stencil);
        glBindRenderbuffer(GL_RENDERBUFFER, presenter.depth_stencil);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);

        NSDictionary* attributes = @{
            (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
            (__bridge NSString*)kCVPixelBufferOpenGLESCompatibilityKey : @YES,
            (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
        };
        for (Slot& slot : presenter.slots) {
            if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_32BGRA,
                                    (__bridge CFDictionaryRef)attributes, &slot.pixels) != kCVReturnSuccess) {
                return false;
            }
            if (CVOpenGLESTextureCacheCreateTextureFromImage(
                    kCFAllocatorDefault, presenter.gl_cache, slot.pixels, nullptr, GL_TEXTURE_2D, GL_RGBA, width,
                    height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, 0, &slot.gl_texture) != kCVReturnSuccess) {
                return false;
            }
            if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, presenter.metal_cache, slot.pixels,
                                                          nullptr, MTLPixelFormatBGRA8Unorm, width, height, 0,
                                                          &slot.metal_texture) != kCVReturnSuccess) {
                return false;
            }
            GLuint texture = CVOpenGLESTextureGetName(slot.gl_texture);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glGenFramebuffers(1, &slot.framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, slot.framebuffer);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                      presenter.depth_stencil);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                return false;
            }
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        presenter.width = width;
        presenter.height = height;
        presenter.current = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, presenter.slots[0].framebuffer);
        return true;
    }

    UIView* find_gl_view(UIView* view) {
        if ([view.layer isKindOfClass:[CAEAGLLayer class]]) {
            return view;
        }
        for (UIView* child in view.subviews) {
            if (UIView* found = find_gl_view(child)) {
                return found;
            }
        }
        return nil;
    }

    void disable_presenter(const char* reason) {
        spdlog::warn("iOS: Metal presentation unavailable ({}); using the OpenGL ES layer", reason);
        release_slots();
        [presenter.layer removeFromSuperlayer];
        presenter.layer = nil;
        presenter.failed = true;
    }

    // The GL view is resized on rotation and when the window is first laid out.
    bool ensure_presenter(SDL_Window* window) {
        if (presenter.failed) {
            return false;
        }
        int width = 0;
        int height = 0;
        SDL_GetWindowSizeInPixels(window, &width, &height);
        if (width <= 0 || height <= 0) {
            return false;
        }
        if (!presenter.layer) {
            UIWindow* ui_window = (__bridge UIWindow*)SDL_GetPointerProperty(
                SDL_GetWindowProperties(window), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
            UIView* gl_view = find_gl_view(ui_window.rootViewController.view);
            presenter.device = MTLCreateSystemDefaultDevice();
            if (!gl_view || !presenter.device || !presenter.context) {
                disable_presenter("no GL view or Metal device");
                return false;
            }
            presenter.queue = [presenter.device newCommandQueue];
            if (CVOpenGLESTextureCacheCreate(kCFAllocatorDefault, nullptr, presenter.context, nullptr,
                                             &presenter.gl_cache) != kCVReturnSuccess ||
                CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, presenter.device, nullptr,
                                          &presenter.metal_cache) != kCVReturnSuccess) {
                disable_presenter("texture cache creation failed");
                return false;
            }
            CAMetalLayer* layer = [CAMetalLayer layer];
            layer.device = presenter.device;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = NO; // the frame is blitted in
            layer.opaque = YES;
            layer.contentsScale = gl_view.layer.contentsScale;
            // GL rows run bottom-up in the IOSurface.
            layer.affineTransform = CGAffineTransformMakeScale(1, -1);
            [gl_view.layer addSublayer:layer];
            presenter.layer = layer;
        }
        if (width != presenter.width || height != presenter.height) {
            if (!create_slots(width, height)) {
                disable_presenter("IOSurface framebuffer creation failed");
                return false;
            }
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            // frame is undefined on a transformed layer.
            CGRect bounds = presenter.layer.superlayer.bounds;
            presenter.layer.bounds = bounds;
            presenter.layer.position = CGPointMake(CGRectGetMidX(bounds), CGRectGetMidY(bounds));
            presenter.layer.drawableSize = CGSizeMake(width, height);
            [CATransaction commit];
        }
        return true;
    }

    void restore_context() {
        // Video playback or system UI can leave another EAGLContext current.
        if (presenter.context && [EAGLContext currentContext] != presenter.context) {
            [EAGLContext setCurrentContext:presenter.context];
        }
    }
} // namespace

@interface YDFrameDriver : NSObject
- (void)tick:(CADisplayLink*)link;
@end

@implementation YDFrameDriver
- (void)tick:(CADisplayLink*)link {
    restore_context();
    if (SDL_Window* window = SDL_GL_GetCurrentWindow()) {
        if (ensure_presenter(window)) {
            glBindFramebuffer(GL_FRAMEBUFFER, presenter.slots[presenter.current].framebuffer);
        }
    }
    frame_callback();
}
@end

namespace {
    YDFrameDriver* driver = nil;
    CADisplayLink* display_link = nil;
} // namespace

extern "C" GLuint yataidon_ios_window_framebuffer(void) {
    if (presenter.width > 0) {
        return presenter.slots[presenter.current].framebuffer;
    }
    SDL_Window* window = SDL_GL_GetCurrentWindow();
    if (!window) {
        return 0;
    }
    return (GLuint)SDL_GetNumberProperty(SDL_GetWindowProperties(window),
                                         SDL_PROP_WINDOW_UIKIT_OPENGL_FRAMEBUFFER_NUMBER, 0);
}

bool ios_start_frame_loop(void (*run_frame)()) {
    frame_callback = run_frame;
    presenter.context = (__bridge EAGLContext*)SDL_GL_GetCurrentContext();
    driver = [YDFrameDriver new];
    display_link = [CADisplayLink displayLinkWithTarget:driver selector:@selector(tick:)];
    // SDL's own link only sets the deprecated preferredFramesPerSecond, which ProMotion
    // phones treat as a hint and hold at 60 Hz.
    float max_fps = static_cast<float>(UIScreen.mainScreen.maximumFramesPerSecond);
    display_link.preferredFrameRateRange = CAFrameRateRangeMake(max_fps, max_fps, max_fps);
    // Common modes keep frames coming while UIKit tracks a touch.
    [display_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    spdlog::info("iOS: frame loop at {} Hz", max_fps);
    return true;
}

bool platform_present_frame() {
    if (presenter.width == 0) {
        return false;
    }
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [presenter.layer nextDrawable];
        if (!drawable) {
            return true; // drop this frame rather than fall back to the 60 Hz GL swap
        }
        // Metal must not read the IOSurface before GL has finished writing it.
        GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100'000'000);
        glDeleteSync(fence);

        Slot& slot = presenter.slots[presenter.current];
        id<MTLCommandBuffer> commands = [presenter.queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:CVMetalTextureGetTexture(slot.metal_texture) toTexture:drawable.texture];
        [blit endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];
    }
    presenter.current = (presenter.current + 1) % kSlotCount;
    glBindFramebuffer(GL_FRAMEBUFFER, presenter.slots[presenter.current].framebuffer);
    return true;
}
