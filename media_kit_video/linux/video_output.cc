// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/video_output.h"
#include "include/media_kit_video/texture_gl.h"
#include "include/media_kit_video/texture_sw.h"

#include <stdarg.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>

struct _VideoOutput {
  GObject parent_instance;
  TextureGL* texture_gl;
  EGLDisplay egl_display; /* EGL display for mpv rendering (shared with flutter). */
  EGLContext egl_context; /* Isolated EGL context (non-shared). */
  EGLSurface egl_surface; /* Place holder surface for activating egl context */
  TextureSW* texture_sw;
  mpv_handle* handle;
  mpv_render_context* render_context;
  gint64 width;
  gint64 height;
  VideoOutputConfiguration configuration;
  TextureUpdateCallback texture_update_callback;
  gpointer texture_update_callback_context;
  FlTextureRegistrar* texture_registrar;
  gboolean destroyed;
};

G_DEFINE_TYPE(VideoOutput, video_output, G_TYPE_OBJECT)

// Texture registration runs on GTK's platform thread, where Flutter may
// have no current context. Use the same native display as Flutter's EGL
// manager. Flutter owns the display and handles initialization and shutdown.
static EGLDisplay get_egl_display(GdkDisplay* display) {
  if (eglGetCurrentDisplay() != EGL_NO_DISPLAY) {
    return eglGetCurrentDisplay();
  }
  auto get_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
      eglGetProcAddress("eglGetPlatformDisplayEXT"));
  if (!get_display) {
    return EGL_NO_DISPLAY;
  }
  if (GDK_IS_WAYLAND_DISPLAY(display)) {
    return get_display(EGL_PLATFORM_WAYLAND_EXT,
                       gdk_wayland_display_get_wl_display(display), nullptr);
  }
  if (GDK_IS_X11_DISPLAY(display)) {
    return get_display(EGL_PLATFORM_X11_EXT,
                       gdk_x11_display_get_xdisplay(display), nullptr);
  }
  return EGL_NO_DISPLAY;
}

// Always release the isolated context before moving it to another thread,
// including when the calling thread started with no EGL context.
class ScopedEglBinding {
 public:
  explicit ScopedEglBinding(EGLDisplay display) : display_(display) {
    // On X11, GTK can have a GLX context current. EGL reports no context
    // but eglMakeCurrent still fails with EGL_BAD_ACCESS until GLX releases it.
    if (context_ == EGL_NO_CONTEXT && gdk_gl_context_get_current()) {
      gdk_context_ = GDK_GL_CONTEXT(g_object_ref(gdk_gl_context_get_current()));
      gdk_gl_context_clear_current();
    }
  }

  ~ScopedEglBinding() {
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglBindAPI(api_);
    if (context_ != EGL_NO_CONTEXT) {
      eglMakeCurrent(previous_, draw_, read_, context_);
    } else if (gdk_context_) {
      gdk_gl_context_make_current(gdk_context_);
      g_object_unref(gdk_context_);
    }
  }

 private:
  GdkGLContext* gdk_context_ = nullptr;
  EGLDisplay display_;
  EGLenum api_ = eglQueryAPI();
  EGLDisplay previous_ = eglGetCurrentDisplay();
  EGLContext context_ = eglGetCurrentContext();
  EGLSurface draw_ = eglGetCurrentSurface(EGL_DRAW);
  EGLSurface read_ = eglGetCurrentSurface(EGL_READ);
};

static void video_output_dispose(GObject* object) {
  VideoOutput* self = VIDEO_OUTPUT(object);
  self->destroyed = TRUE;
  
  // Make sure that no more callbacks are invoked from mpv.
  if (self->render_context) {
    mpv_render_context_set_update_callback(self->render_context, NULL, NULL);
  }

  // H/W
  if (self->texture_gl) {
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_gl));
    
    {
      ScopedEglBinding binding(self->egl_display);
      eglBindAPI(EGL_OPENGL_ES_API);
      eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                     self->egl_context);
      mpv_render_context_free(self->render_context);
      self->render_context = nullptr;
      g_clear_object(&self->texture_gl);
    }
    eglDestroyContext(self->egl_display, self->egl_context);
    self->egl_context = EGL_NO_CONTEXT;
  }
  // S/W
  if (self->texture_sw) {
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_sw));
    g_object_unref(self->texture_sw);
    if (self->render_context != NULL) {
      mpv_render_context_free(self->render_context);
      self->render_context = NULL;
    }
  }
  
  G_OBJECT_CLASS(video_output_parent_class)->dispose(object);
}

static void video_output_class_init(VideoOutputClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = video_output_dispose;
}

static void video_output_init(VideoOutput* self) {
  self->texture_gl = NULL;
  self->egl_display = EGL_NO_DISPLAY;
  self->egl_context = EGL_NO_CONTEXT;
  self->egl_surface = EGL_NO_SURFACE;
  self->texture_sw = NULL;
  self->handle = NULL;
  self->render_context = NULL;
  self->width = 0;
  self->height = 0;
  self->configuration = VideoOutputConfiguration{};
  self->texture_update_callback = NULL;
  self->texture_update_callback_context = NULL;
  self->texture_registrar = NULL;
  self->destroyed = FALSE;
}

static gboolean gl_failure(FlValue* info, const gchar* format, ...)
    G_GNUC_PRINTF(2, 3);

static gboolean gl_failure(FlValue* info, const gchar* format, ...) {
  va_list args;
  va_start(args, format);
  g_autofree gchar* reason = g_strdup_vprintf(format, args);
  va_end(args);
  g_printerr("media_kit: VideoOutput: %s\n", reason);
  fl_value_set_string_take(info, "fallbackReason", fl_value_new_string(reason));
  return FALSE;
}

static gboolean init_gl(VideoOutput* self, FlValue* info) {
  GdkDisplay* display = gdk_display_get_default();
  EGLDisplay egl_display = get_egl_display(display);
  if (egl_display == EGL_NO_DISPLAY) {
    return gl_failure(info, "No EGL display");
  }
  if (!eglQueryString(egl_display, EGL_VERSION)) {
    return gl_failure(info, "eglQueryString failed: 0x%x", eglGetError());
  }
  if (!epoxy_has_egl_extension(egl_display, "EGL_KHR_gl_texture_2D_image")) {
    return gl_failure(info, "EGL_KHR_gl_texture_2D_image unavailable");
  }

  ScopedEglBinding binding(egl_display);
  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    return gl_failure(info, "eglBindAPI failed: 0x%x", eglGetError());
  }
  // The mpv context is surfaceless and shares only an EGLImage with Flutter.
  // Its configuration need not match a window surface or the raster context.
  const EGLint attributes[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8, EGL_NONE};
  EGLConfig config = nullptr;
  EGLint count = 0;
  if (!eglChooseConfig(egl_display, attributes, &config, 1, &count) || !count) {
    return gl_failure(info, "No suitable EGL configuration");
  }

  const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLContext context = eglCreateContext(egl_display, config, EGL_NO_CONTEXT,
                                        context_attributes);
  if (context == EGL_NO_CONTEXT) {
    return gl_failure(info, "eglCreateContext failed: 0x%x", eglGetError());
  }
  if (!eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
    EGLint error = eglGetError();
    eglDestroyContext(egl_display, context);
    return gl_failure(info, "eglMakeCurrent failed: 0x%x", error);
  }
  if (!epoxy_has_gl_extension("GL_OES_EGL_image")) {
    eglDestroyContext(egl_display, context);
    return gl_failure(info, "GL_OES_EGL_image unavailable");
  }

  mpv_opengl_init_params gl_init_params{
      [](void*, const char* name) { return (void*)eglGetProcAddress(name); },
      nullptr,
  };
  mpv_render_param params[] = {
      {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
      {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params},
      {MPV_RENDER_PARAM_INVALID, nullptr},
      {MPV_RENDER_PARAM_INVALID, nullptr},
  };
  if (GDK_IS_WAYLAND_DISPLAY(display)) {
    params[2] = {MPV_RENDER_PARAM_WL_DISPLAY,
                 gdk_wayland_display_get_wl_display(display)};
  } else if (GDK_IS_X11_DISPLAY(display)) {
    params[2] = {MPV_RENDER_PARAM_X11_DISPLAY,
                 gdk_x11_display_get_xdisplay(display)};
  }

  mpv_render_context* render_context = nullptr;
  int result = mpv_render_context_create(&render_context, self->handle, params);
  if (result < 0) {
    eglDestroyContext(egl_display, context);
    return gl_failure(info, "mpv OpenGL initialization failed: %s",
                      mpv_error_string(result));
  }

  TextureGL* texture = texture_gl_new(self);
  if (!fl_texture_registrar_register_texture(self->texture_registrar,
                                             FL_TEXTURE(texture))) {
    g_object_unref(texture);
    mpv_render_context_free(render_context);
    eglDestroyContext(egl_display, context);
    return gl_failure(info, "Flutter GL texture registration failed");
  }
  fl_value_set_string_take(info, "renderer", fl_value_new_string("OpenGL ES (EGL)"));
  const auto* driver = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  if (driver) {
    fl_value_set_string_take(info, "driver", fl_value_new_string(driver));
  }
  self->egl_display = egl_display;
  self->egl_context = context;
  self->texture_gl = texture;
  self->render_context = render_context;
  mpv_render_context_set_update_callback(
      render_context,
      [](void* data) {
        VideoOutput* self = (VideoOutput*)data;
        if (!self->destroyed) {
          fl_texture_registrar_mark_texture_frame_available(
              self->texture_registrar, FL_TEXTURE(self->texture_gl));
        }
      },
      self);
  g_print("media_kit: VideoOutput: H/W rendering with isolated EGL context.\n");
  return TRUE;
}

VideoOutput* video_output_new(FlTextureRegistrar* texture_registrar,
                              FlView* view,
                              gint64 handle,
                              VideoOutputConfiguration configuration,
                              FlValue* renderer_info) {
  VideoOutput* self = VIDEO_OUTPUT(g_object_new(video_output_get_type(), NULL));
  self->texture_registrar = texture_registrar;
  self->handle = (mpv_handle*)handle;
  self->width = configuration.width;
  self->height = configuration.height;
  self->configuration = configuration;
#ifndef MPV_RENDER_API_TYPE_SW
  // MPV_RENDER_API_TYPE_SW must be available for S/W rendering.
  if (!self->configuration.enable_hardware_acceleration) {
    g_printerr("media_kit: VideoOutput: S/W rendering is not supported.\n");
  }
  self->configuration.enable_hardware_acceleration = TRUE;
#endif
  mpv_set_option_string(self->handle, "video-sync", "audio");
  // Causes frame drops with `pulse` audio output. (SlotSun/dart_simple_live#42)
  // mpv_set_option_string(self->handle, "video-timing-offset", "0");
  if (self->configuration.enable_hardware_acceleration &&
      init_gl(self, renderer_info)) {
    return self;
  }
#ifdef MPV_RENDER_API_TYPE_SW
  {
    g_printerr("media_kit: VideoOutput: S/W rendering.\n");
    self->texture_sw = texture_sw_new();
    video_output_set_size(self, configuration.width, configuration.height);
    if (fl_texture_registrar_register_texture(texture_registrar,
                                              FL_TEXTURE(self->texture_sw))) {
      mpv_render_param params[] = {
          {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
          {MPV_RENDER_PARAM_INVALID, (void*)0},
      };
      if (mpv_render_context_create(&self->render_context, self->handle,
                                    params) == 0) {
        mpv_render_context_set_update_callback(
            self->render_context,
            [](void* data) {
              gdk_threads_add_idle(
                  [](gpointer data) -> gboolean {
                    VideoOutput* self = (VideoOutput*)data;
                    if (self->destroyed) {
                      return FALSE;
                    }
                    gint64 width = video_output_get_width(self);
                    gint64 height = video_output_get_height(self);
                    if (width > 0 && height > 0) {
                      gint32 size[]{(gint32)width, (gint32)height};
                      gint32 pitch = 4 * (gint32)width;
                      mpv_render_param params[]{
                          {MPV_RENDER_PARAM_SW_SIZE, size},
                          {MPV_RENDER_PARAM_SW_FORMAT, (void*)"rgb0"},
                          {MPV_RENDER_PARAM_SW_STRIDE, &pitch},
                          {MPV_RENDER_PARAM_SW_POINTER,
                           texture_sw_get_write_buffer(self->texture_sw)},
                          {MPV_RENDER_PARAM_INVALID, (void*)0},
                      };
                      if (mpv_render_context_render(self->render_context,
                                                    params) < 0) {
                        return FALSE;
                      }
                      if (texture_sw_publish_frame(self->texture_sw, width,
                                                   height) &&
                          self->texture_update_callback != NULL) {
                        self->texture_update_callback(
                            video_output_get_texture_id(self), width, height,
                            self->texture_update_callback_context);
                      }
                      fl_texture_registrar_mark_texture_frame_available(
                          self->texture_registrar,
                          FL_TEXTURE(self->texture_sw));
                    }
                    return FALSE;
                  },
                  data);
            },
            self);
      }
    }
  }
#endif
  fl_value_set_string_take(renderer_info, "renderer", fl_value_new_string(
      self->render_context ? "software" : "unavailable"));
  return self;
}

void video_output_set_texture_update_callback(
    VideoOutput* self,
    TextureUpdateCallback texture_update_callback,
    gpointer texture_update_callback_context) {
  self->texture_update_callback = texture_update_callback;
  self->texture_update_callback_context = texture_update_callback_context;
  // Notify initial dimensions as (1, 1) if |width| & |height| are 0 i.e.
  // texture & video frame size is based on playing file's resolution. This
  // will make sure that `Texture` widget on Flutter's widget tree is actually
  // mounted & |fl_texture_registrar_mark_texture_frame_available| actually
  // invokes the |TextureGL| or |TextureSW| callbacks. Otherwise it will be a
  // never ending deadlock where no video frames are ever rendered.
  gint64 texture_id = video_output_get_texture_id(self);
  if (self->width == 0 || self->height == 0) {
    self->texture_update_callback(texture_id, 1, 1,
                                  self->texture_update_callback_context);
  } else {
    self->texture_update_callback(texture_id, self->width, self->height,
                                  self->texture_update_callback_context);
  }
}

void video_output_set_size(VideoOutput* self, gint64 width, gint64 height) {
  // Ideally, a mutex should be used here & |video_output_get_width| +
  // |video_output_get_height|. However, that is throwing everything into a
  // deadlock. Flutter itself seems to have some synchronization mechanism in
  // rendering & platform channels AFAIK.

  // H/W
  if (self->texture_gl) {
    self->width = width;
    self->height = height;
  }
  // S/W
  if (self->texture_sw) {
    self->width = CLAMP(width, 0, SW_RENDERING_MAX_WIDTH);
    self->height = CLAMP(height, 0, SW_RENDERING_MAX_HEIGHT);
  }
}

mpv_render_context* video_output_get_render_context(VideoOutput* self) {
  return self->render_context;
}

EGLDisplay video_output_get_egl_display(VideoOutput* self) {
  return self->egl_display;
}

EGLContext video_output_get_egl_context(VideoOutput* self) {
  return self->egl_context;
}

EGLSurface video_output_get_egl_surface(VideoOutput* self) {
  return self->egl_surface;
}

gint64 video_output_get_width(VideoOutput* self) {
  // Fixed width.
  if (self->width) {
    return self->width;
  }

  // Video resolution dependent width.
  gint64 width = 0;
  gint64 height = 0;

  mpv_node params{};
  mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE, &params);

  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0) {
          dw = value.u.int64;
        }
        if (strcmp(key, "dh") == 0) {
          dh = value.u.int64;
        }
        if (strcmp(key, "rotate") == 0) {
          rotate = value.u.int64;
        }
      }
    }
    mpv_free_node_contents(&params);
  }

  width = rotate == 0 || rotate == 180 ? dw : dh;
  height = rotate == 0 || rotate == 180 ? dh : dw;

  if (self->texture_sw != NULL) {
    // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
    // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect ratio.
    if (width >= SW_RENDERING_MAX_WIDTH) {
      return SW_RENDERING_MAX_WIDTH;
    }
    if (height >= SW_RENDERING_MAX_HEIGHT) {
      return width / height * SW_RENDERING_MAX_HEIGHT;
    }
  }

  return width;
}

gint64 video_output_get_height(VideoOutput* self) {
  // Fixed height.
  if (self->width) {
    return self->height;
  }

  // Video resolution dependent height.
  gint64 width = 0;
  gint64 height = 0;

  mpv_node params{};
  mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE, &params);

  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0) {
          dw = value.u.int64;
        }
        if (strcmp(key, "dh") == 0) {
          dh = value.u.int64;
        }
        if (strcmp(key, "rotate") == 0) {
          rotate = value.u.int64;
        }
      }
    }
    mpv_free_node_contents(&params);
  }

  width = rotate == 0 || rotate == 180 ? dw : dh;
  height = rotate == 0 || rotate == 180 ? dh : dw;

  if (self->texture_sw != NULL) {
    // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
    // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect ratio.
    if (height >= SW_RENDERING_MAX_HEIGHT) {
      return SW_RENDERING_MAX_HEIGHT;
    }
    if (width >= SW_RENDERING_MAX_WIDTH) {
      return height / width * SW_RENDERING_MAX_WIDTH;
    }
  }

  return height;
}

gint64 video_output_get_texture_id(VideoOutput* self) {
  // H/W
  if (self->texture_gl) {
    return (gint64)self->texture_gl;
  }
  // S/W
  if (self->texture_sw) {
    return (gint64)self->texture_sw;
  }
  g_assert_not_reached();
  return -1;
}

void video_output_notify_texture_update(VideoOutput* self) {
  gint64 id = video_output_get_texture_id(self);
  gint64 width = video_output_get_width(self);
  gint64 height = video_output_get_height(self);
  gpointer context = self->texture_update_callback_context;
  if (self->texture_update_callback != NULL) {
    self->texture_update_callback(id, width, height, context);
  }
}
