// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "video_output.h"

#include <algorithm>

// |Render| needs a frame that is neither published nor acquired by Flutter.
static_assert(ANGLESurfaceManager::kFrameCount >= 3);

// Limit the frame size to 1080p in software rendering.
// This is for performance reasons & to avoid allocating too much memory.
#define SW_RENDERING_MAX_WIDTH 1920
#define SW_RENDERING_MAX_HEIGHT 1080
#define SW_RENDERING_PIXEL_BUFFER_SIZE \
  (SW_RENDERING_MAX_WIDTH) * (SW_RENDERING_MAX_HEIGHT) * (4)

VideoOutput::VideoOutput(int64_t handle,
                         VideoOutputConfiguration configuration,
                         flutter::PluginRegistrarWindows* registrar,
                         ThreadPool* thread_pool_ref)
    : handle_(reinterpret_cast<mpv_handle*>(handle)),
      width_(configuration.width),
      height_(configuration.height),
      configuration_(configuration),
      registrar_(registrar),
      thread_pool_ref_(thread_pool_ref) {
  // The constructor must be invoked through the thread pool, because
  // |ANGLESurfaceManager| & libmpv render context creation can conflict with
  // the existing |Render| or |Resize| calls from another |VideoOutput|
  // instances (which will result in access violation).
  auto future = thread_pool_ref_->Post([&]() {
    mpv_set_option_string(handle_, "video-sync", "audio");
    mpv_set_option_string(handle_, "video-timing-offset", "0");
    // First try to initialize video playback with hardware acceleration &
    // |ANGLESurfaceManager|, use S/W API as fallback.
    auto is_hardware_acceleration_enabled = false;
    // Attempt to use H/W rendering.
    if (configuration.enable_hardware_acceleration) {
      try {
        // OpenGL context needs to be set before |mpv_render_context_create|.
        surface_manager_ = std::make_unique<ANGLESurfaceManager>(
            static_cast<int32_t>(width_.value_or(1)),
            static_cast<int32_t>(height_.value_or(1)));
        surface_manager_->MakeCurrent(true);
        mpv_opengl_init_params gl_init_params{
            [](auto, auto name) {
              return reinterpret_cast<void*>(eglGetProcAddress(name));
            },
            nullptr,
        };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        // Create render context.
        if (mpv_render_context_create(&render_context_, handle_, params) == 0) {
          Resize(width_.value_or(1), height_.value_or(1));
          mpv_render_context_set_update_callback(
              render_context_,
              [](void* context) {
                // Notify Flutter that a new frame is available. The actual
                // rendering will take place in the |Render| method, which will
                // be called by Flutter on the render thread.
                auto that = reinterpret_cast<VideoOutput*>(context);
                that->NotifyRender();
              },
              reinterpret_cast<void*>(this));
          // Set flag to true, indicating that H/W rendering is supported.
          is_hardware_acceleration_enabled = true;
          std::cout << "media_kit: VideoOutput: Using H/W rendering."
                    << std::endl;
        }
      } catch (...) {
        // Do nothing.
        // Likely received an |std::runtime_error| from |ANGLESurfaceManager|,
        // which indicates that H/W rendering is not supported.
      }
    }
    if (!is_hardware_acceleration_enabled) {
      surface_manager_.reset();
      std::cout << "media_kit: VideoOutput: Using S/W rendering." << std::endl;
      // Allocate a "large enough" buffer ahead of time.
      pixel_buffer_ =
          std::make_unique<uint8_t[]>(SW_RENDERING_PIXEL_BUFFER_SIZE);
      display_pixels_ =
          std::make_unique<uint8_t[]>(SW_RENDERING_PIXEL_BUFFER_SIZE);
      Resize(width_.value_or(1), height_.value_or(1));
      mpv_render_param params[] = {
          {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_SW},
          {MPV_RENDER_PARAM_INVALID, nullptr},
      };
      if (mpv_render_context_create(&render_context_, handle_, params) == 0) {
        mpv_render_context_set_update_callback(
            render_context_,
            [](void* context) {
              // Notify Flutter that a new frame is available. The actual
              // rendering will take place in the |Render| method, which will be
              // called by Flutter on the render thread.
              auto that = reinterpret_cast<VideoOutput*>(context);
              that->NotifyRender();
            },
            reinterpret_cast<void*>(this));
      }
    }
  });
  future.wait();
}

VideoOutput::~VideoOutput() {
  destroyed_ = true;
  auto promise = std::promise<void>();
  if (texture_id_) {
    registrar_->texture_registrar()->UnregisterTexture(
        texture_id_, [&, texture_id = texture_id_]() {
          // Add one more task into the thread pool queue & exit the destructor
          // only when it gets executed. This will ensure that all the tasks
          // posted to the thread pool i.e. render or resize before this are
          // executed (and won't reference the dead object anymore), most
          // notably |CheckAndResize| & |Render|.
          auto future = thread_pool_ref_->Post([&, id = texture_id]() {
            std::cout << "media_kit: VideoOutput: Free Texture: " << id
                      << std::endl;
            std::cout << "VideoOutput::~VideoOutput: "
                      << reinterpret_cast<int64_t>(handle_) << std::endl;
            std::lock_guard<std::mutex> lock(textures_mutex_);
            texture_variant_.reset();
            // H/W
            acquired_texture_.Reset();
            published_texture_.Reset();
            // Free (call destructor) |ANGLESurfaceManager| through the thread
            // pool. This will ensure synchronized EGL or ANGLE usage & won't
            // conflict with |Render| or |CheckAndResize| of other
            // |VideoOutput|s.
            surface_manager_.reset(nullptr);
            promise.set_value();
          });
        });
  }

  promise.get_future().wait();
  texture_id_ = 0;

  thread_pool_ref_->Post([render_context = render_context_]() {
    mpv_render_context_free(render_context);
  });
}

void VideoOutput::NotifyRender() {
  if (destroyed_) {
    return;
  }
  thread_pool_ref_->Post(std::bind(&VideoOutput::CheckAndResize, this));
  thread_pool_ref_->Post(std::bind(&VideoOutput::Render, this));
}

void VideoOutput::Render() {
  if (texture_id_) {
    // H/W
    if (surface_manager_ != nullptr) {
      int status = 0;
      surface_manager_->Draw([&]() {
        mpv_opengl_fbo fbo{
            0,
            surface_manager_->width(),
            surface_manager_->height(),
            0,
        };
        mpv_render_param params[]{
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        status = mpv_render_context_render(render_context_, params);
      });
      if (status < 0) return;
      // Flutter's GPU can still be sampling the published frame or the one it
      // acquired before that, so copy into a frame that is neither. Only this
      // worker changes the published frame, and the raster thread only ever
      // acquires the published one, so the choice stays free after unlocking.
      int frame = 0;
      {
        std::lock_guard<std::mutex> lock(textures_mutex_);
        while (surface_manager_->texture(frame) == published_texture_.Get() ||
               surface_manager_->texture(frame) == acquired_texture_.Get()) {
          ++frame;
        }
      }
      if (!surface_manager_->CopyFrame(frame)) return;
      std::lock_guard<std::mutex> lock(textures_mutex_);
      published_texture_ = surface_manager_->texture(frame);
      published_surface_.struct_size = sizeof(published_surface_);
      published_surface_.handle = surface_manager_->handle(frame);
      published_surface_.width = published_surface_.visible_width =
          surface_manager_->width();
      published_surface_.height = published_surface_.visible_height =
          surface_manager_->height();
      published_surface_.format = kFlutterDesktopPixelFormatBGRA8888;
    }
    // S/W
    if (pixel_buffer_ != nullptr) {
      int32_t size[]{software_width_, software_height_};
      size_t pitch = 4 * static_cast<size_t>(software_width_);
      mpv_render_param params[]{
          {MPV_RENDER_PARAM_SW_SIZE, size},
          {MPV_RENDER_PARAM_SW_FORMAT, "rgb0"},
          {MPV_RENDER_PARAM_SW_STRIDE, &pitch},
          {MPV_RENDER_PARAM_SW_POINTER, pixel_buffer_.get()},
          {MPV_RENDER_PARAM_INVALID, nullptr},
      };
      if (mpv_render_context_render(render_context_, params) < 0) return;
      // libmpv leaves the fourth byte of rgb0 unspecified. Flutter uploads
      // RGBA, so ordinary video must supply opaque alpha explicitly.
      const size_t bytes = pitch * software_height_;
      for (size_t i = 3; i < bytes; i += 4) pixel_buffer_[i] = 255;
      std::unique_lock<std::mutex> lock(textures_mutex_);
      pixels_released_.wait(lock, [this] { return pixel_readers_ == 0; });
      pixel_buffer_.swap(display_pixels_);
      display_buffer_.buffer = display_pixels_.get();
      display_buffer_.width = software_width_;
      display_buffer_.height = software_height_;
    }
    try {
      // Notify Flutter that a new frame is available.
      registrar_->texture_registrar()->MarkTextureFrameAvailable(texture_id_);
    } catch (...) {
      // Prevent any redundant exceptions if the texture is unregistered etc.
    }
  }
}

void VideoOutput::SetTextureUpdateCallback(
    std::function<void(int64_t, int64_t, int64_t)> callback) {
  thread_pool_ref_
      ->Post([this, callback = std::move(callback)] {
        texture_update_callback_ = callback;
        texture_update_callback_(texture_id_, width(), height());
      })
      .get();
}

void VideoOutput::SetSize(std::optional<int64_t> width,
                          std::optional<int64_t> height) {
  thread_pool_ref_->Post([&, width, height]() {
    width_ = width;
    height_ = height;
    // A paused player may never issue another frame request. Redraw its
    // current frame into the new texture on the same render worker.
    if (CheckAndResize()) {
      Render();
    }
  });
}

bool VideoOutput::CheckAndResize() {
  if (width_ && height_) return Resize(*width_, *height_);

  mpv_node params{};
  if (mpv_get_property(handle_, "video-out-params", MPV_FORMAT_NODE, &params) <
      0) {
    return false;
  }
  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP) {
    for (int i = 0; i < params.u.list->num; ++i) {
      const auto& value = params.u.list->values[i];
      if (value.format != MPV_FORMAT_INT64) continue;
      const char* key = params.u.list->keys[i];
      if (strcmp(key, "dw") == 0) dw = value.u.int64;
      if (strcmp(key, "dh") == 0) dh = value.u.int64;
      if (strcmp(key, "rotate") == 0) rotate = value.u.int64;
    }
  }
  mpv_free_node_contents(&params);
  if (rotate == 90 || rotate == 270) std::swap(dw, dh);
  return Resize(width_.value_or(dw), height_.value_or(dh));
}

bool VideoOutput::Resize(int64_t required_width, int64_t required_height) {
  if (required_width < 1 || required_height < 1) {
    if (texture_id_) return false;
    required_width = required_height = 1;
  }
  if (pixel_buffer_) {
    const double scale = std::min<double>(
        {1.0, SW_RENDERING_MAX_WIDTH / static_cast<double>(required_width),
         SW_RENDERING_MAX_HEIGHT / static_cast<double>(required_height)});
    required_width =
        std::max<int64_t>(1, static_cast<int64_t>(required_width * scale));
    required_height =
        std::max<int64_t>(1, static_cast<int64_t>(required_height * scale));
  }
  if (texture_id_ && width() == required_width && height() == required_height) {
    return false;
  }
  std::cout << required_width << " " << required_height << std::endl;
  if (surface_manager_ != nullptr) {
    surface_manager_->SetSize(static_cast<int32_t>(required_width),
                              static_cast<int32_t>(required_height));
    // Flutter reimports a GPU surface when its shared handle changes. Keep
    // the texture ID stable so the current widget can draw throughout resize.
    if (!texture_id_) {
      texture_variant_ =
          std::make_unique<flutter::TextureVariant>(flutter::GpuSurfaceTexture(
              kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle,
              [this](auto, auto) {
                std::lock_guard<std::mutex> lock(textures_mutex_);
                // Keep the previous handle and dimensions available while
                // the worker renders, resizes, or waits on the GPU.
                acquired_texture_ = published_texture_;
                acquired_surface_ = published_surface_;
                return acquired_texture_ ? &acquired_surface_ : nullptr;
              }));
      texture_id_ =
          registrar_->texture_registrar()->RegisterTexture(texture_variant_.get());
    }
    texture_update_callback_(texture_id_, required_width, required_height);
    return true;
  }
  software_width_ = static_cast<int32_t>(required_width);
  software_height_ = static_cast<int32_t>(required_height);
  if (!texture_id_) {
    display_buffer_.release_context = this;
    display_buffer_.release_callback = [](void* context) {
      auto self = static_cast<VideoOutput*>(context);
      std::lock_guard<std::mutex> lock(self->textures_mutex_);
      if (--self->pixel_readers_ == 0) self->pixels_released_.notify_one();
    };
    texture_variant_ = std::make_unique<flutter::TextureVariant>(
        flutter::PixelBufferTexture([this](auto, auto)
            -> const FlutterDesktopPixelBuffer* {
          std::lock_guard<std::mutex> lock(textures_mutex_);
          if (!display_buffer_.buffer) return nullptr;
          ++pixel_readers_;
          return &display_buffer_;
        }));
    texture_id_ =
        registrar_->texture_registrar()->RegisterTexture(texture_variant_.get());
  }
  texture_update_callback_(texture_id_, required_width, required_height);
  return true;
}
