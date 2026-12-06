#pragma once
// raylib uses Khronos include paths; Apple's SDK exposes these via a framework.
#include <OpenGLES/ES3/gl.h>
#include <SDL3/SDL_video.h>

// UIKit renders into an app-owned framebuffer, not framebuffer zero: the Metal-shared
// IOSurface of the frame being drawn, or SDL's view framebuffer without Metal (see
// src/platform/present_ios.mm). raylib returns to zero after render-texture
// allocation/drawing/readback; translate those binds so they restore the window surface.
#ifdef __cplusplus
extern "C" {
#endif
GLuint yataidon_ios_window_framebuffer(void);
#ifdef __cplusplus
}
#endif
static inline void yataidon_glBindFramebuffer(GLenum target, GLuint framebuffer) {
    glBindFramebuffer(target, framebuffer == 0 ? yataidon_ios_window_framebuffer() : framebuffer);
}
#define glBindFramebuffer yataidon_glBindFramebuffer

// SDL's UIKit swap operation also expects its view renderbuffer to stay bound.
// raylib unbinds renderbuffers after allocating depth attachments for 3D scenes.
static inline void yataidon_glBindRenderbuffer(GLenum target, GLuint renderbuffer) {
    if (renderbuffer == 0) {
        SDL_Window* window = SDL_GL_GetCurrentWindow();
        if (window) {
            renderbuffer = (GLuint)SDL_GetNumberProperty(SDL_GetWindowProperties(window),
                                                         SDL_PROP_WINDOW_UIKIT_OPENGL_RENDERBUFFER_NUMBER, 0);
        }
    }
    glBindRenderbuffer(target, renderbuffer);
}
#define glBindRenderbuffer yataidon_glBindRenderbuffer
