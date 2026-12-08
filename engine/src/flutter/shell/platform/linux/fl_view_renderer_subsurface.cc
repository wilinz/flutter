// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/platform/linux/fl_view_renderer_subsurface.h"

#include <epoxy/gl.h>
#include <gdk/gdkwayland.h>

#include "flutter/shell/platform/linux/fl_compositor_opengl.h"
#include "flutter/shell/platform/linux/fl_engine_private.h"
#include "flutter/shell/platform/linux/fl_framebuffer.h"
#include "flutter/shell/platform/linux/fl_opengl_manager.h"
#include "flutter/shell/platform/linux/fl_subsurface.h"
#include "flutter/shell/platform/linux/fl_subsurface_egl.h"
#include "flutter/shell/platform/linux/fl_task_runner.h"
#include "flutter/shell/platform/linux/fl_wayland_display.h"

// Maximum time to wait for a frame to be ready before giving up and rendering.
static constexpr gint64 kRenderTimeoutMicroseconds = 100000;  // 100ms

struct _FlViewRendererSubsurface {
  FlViewRenderer parent_instance;

  // Engine this widget is rendering.
  FlEngine* engine;

  // TRUE if the view size should be controlled by Flutter.
  gboolean sized_to_content;

  // Wayland subsurface the frame is rendered into.
  FlSubsurface* subsurface;

  // The surface the subsurface was created on, and its Wayland object ID. Not
  // owned by this object, they are only used to detect when GTK has replaced
  // the surface. Both are compared because GTK may allocate the replacement at
  // the same address.
  struct wl_surface* parent_surface;
  uint32_t parent_surface_id;

  // Manages the EGL context and surface used to present frames to the
  // subsurface.
  FlSubsurfaceEGL* egl;

  // Combines layers into a frame.
  FlCompositorOpenGL* compositor;

  // Framebuffer the current frame is composited into.
  FlFramebuffer* framebuffer;

  // Format [framebuffer] was created with (GL_RGBA, GL_BGRA_EXT or
  // GL_RGBA16F).
  GLint framebuffer_format;

  // Frames presented, counted only when FLUTTER_LINUX_SUBSURFACE_DEBUG is set.
  guint debug_frame;

  // Task runner used to wait for frames while resizing.
  FlTaskRunner* task_runner;

  // Ensure Flutter and GTK can access the frame stored in the compositor.
  GMutex frame_mutex;

  // TRUE while the subsurface is synchronized with the parent surface, which
  // is done from the widget being resized until GTK has next painted. See
  // begin_synchronized_resize().
  gboolean synchronized;

  // The frame clock being watched for the end of the synchronized resize, and
  // the handler connected to it. NULL and zero when not synchronized.
  GdkFrameClock* frame_clock;
  gulong after_paint_handler;

  // TRUE while extended range presentation is requested through flutter/hdr,
  // and the last known headroom in thousandths. Read on the raster thread.
  gint hdr_enabled;
  gint headroom_milli;
};

G_DEFINE_TYPE(FlViewRendererSubsurface,
              fl_view_renderer_subsurface,
              fl_view_renderer_get_type())

// Logs the pixel at (x, y) of [framebuffer] for FLUTTER_LINUX_SUBSURFACE_DEBUG,
// read in the framebuffer's preferred format, and its completeness.
static void debug_read_framebuffer(const char* what,
                                   GLuint framebuffer,
                                   GLint x,
                                   GLint y) {
  GLint saved_read_framebuffer_binding;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &saved_read_framebuffer_binding);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
  GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
  GLint format = GL_RGBA, type = GL_UNSIGNED_BYTE;
  glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &format);
  glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &type);
  guint8 bytes[16] = {};
  glReadPixels(x, y, 1, 1, format, type, bytes);
  GLenum error = glGetError();
  // Half float or float framebuffers are also read as floats, which every
  // float colour buffer supports, so the values are readable whatever the
  // implementation prefers.
  GLfloat floats[4] = {};
  if (type == GL_HALF_FLOAT || type == GL_FLOAT) {
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, floats);
    glGetError();
  }
  g_message(
      "subsurface: %s fbo %u status 0x%x pixel (%d,%d) format 0x%x type 0x%x "
      "= %02x%02x%02x%02x %02x%02x%02x%02x float %.3f %.3f %.3f %.3f%s",
      what, framebuffer, status, x, y, format, type, bytes[0], bytes[1],
      bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], floats[0],
      floats[1], floats[2], floats[3],
      error != GL_NO_ERROR ? " (read failed)" : "");
  glBindFramebuffer(GL_READ_FRAMEBUFFER, saved_read_framebuffer_binding);
}

// Get the size of the current frame in pixels. The size is zero if there is no
// frame yet. Must be called with the frame mutex held.
static void get_frame_size(FlViewRendererSubsurface* self,
                           size_t* width,
                           size_t* height) {
  if (self->framebuffer != nullptr) {
    *width = fl_framebuffer_get_width(self->framebuffer);
    *height = fl_framebuffer_get_height(self->framebuffer);
  } else {
    *width = 0;
    *height = 0;
  }
}

// Wait for a frame matching the given size to be presented, or until the
// timeout expires. This blocks the GTK thread so a window resize stays in step
// with the subsurface content. Must be called with the frame mutex held; the
// mutex is still held when this function returns.
static void wait_for_frame(FlViewRendererSubsurface* self,
                           size_t width,
                           size_t height) {
  gint64 expiry_time = g_get_monotonic_time() + kRenderTimeoutMicroseconds;
  while (true) {
    size_t frame_width, frame_height;
    get_frame_size(self, &frame_width, &frame_height);
    if (frame_width == width && frame_height == height) {
      break;
    }

    if (g_get_monotonic_time() > expiry_time) {
      g_warning(
          "Timed out waiting for subsurface frame of size %zdx%zd (have "
          "%zdx%zd)",
          width, height, frame_width, frame_height);
      break;
    }

    g_mutex_unlock(&self->frame_mutex);
    fl_task_runner_wait(self->task_runner, expiry_time);
    g_mutex_lock(&self->frame_mutex);
  }
}

// Gets the Wayland surface of the window this widget is inside, or nullptr if
// it doesn't have one.
static struct wl_surface* get_parent_surface(GtkWidget* widget) {
  GdkWindow* window = gtk_widget_get_window(gtk_widget_get_toplevel(widget));
  if (window == nullptr || !GDK_IS_WAYLAND_WINDOW(window)) {
    return nullptr;
  }
  return gdk_wayland_window_get_wl_surface(window);
}

// Gets the Wayland object ID of @surface, or zero if it doesn't exist.
static uint32_t get_surface_id(struct wl_surface* surface) {
  return surface == nullptr
             ? 0
             : wl_proxy_get_id(reinterpret_cast<struct wl_proxy*>(surface));
}

// Desynchronize the subsurface from the parent surface again, so frames are
// shown as soon as they are presented. Any frame held back while synchronized
// is shown now.
static void end_synchronized_resize(FlViewRendererSubsurface* self) {
  if (self->frame_clock != nullptr) {
    g_signal_handler_disconnect(self->frame_clock, self->after_paint_handler);
    self->after_paint_handler = 0;
    g_clear_object(&self->frame_clock);
  }

  if (self->synchronized && self->subsurface != nullptr) {
    fl_subsurface_set_desync(self->subsurface);
  }
  self->synchronized = FALSE;
}

// Called after GTK has painted and committed the parent surface, which also
// applied the frame held back by the subsurface being synchronized.
static void after_paint_cb(FlViewRendererSubsurface* self) {
  end_synchronized_resize(self);
}

// Synchronize the subsurface with the parent surface until GTK has next
// painted. The frame of the new size presented while synchronized is held back
// and applied when GTK commits the resized parent surface, so both change size
// in the same compositor update. The parent surface is only committed when GTK
// paints, so a redraw is queued to make sure that happens.
//
// Outside a resize the subsurface is desynchronized, so frames are shown as
// soon as the raster thread presents them and the GTK thread doesn't have to
// redraw the window for each one.
static void begin_synchronized_resize(FlViewRendererSubsurface* self) {
  // A view sized to its content keeps the subsurface synchronized, see
  // create_subsurface().
  if (self->subsurface == nullptr || self->synchronized ||
      self->sized_to_content) {
    return;
  }

  GtkWidget* widget = GTK_WIDGET(self);
  GdkFrameClock* frame_clock = gtk_widget_get_frame_clock(widget);
  if (frame_clock == nullptr) {
    return;
  }

  fl_subsurface_set_sync(self->subsurface);
  self->synchronized = TRUE;
  self->frame_clock = GDK_FRAME_CLOCK(g_object_ref(frame_clock));
  // GTK commits the parent surface from its own handler for this signal, so
  // connect after it to desynchronize once that commit has been made. GTK
  // skips the commit while the window is waiting for its initial configure
  // event, but the window isn't visible then so nothing is shown early.
  self->after_paint_handler = g_signal_connect_data(
      frame_clock, "after-paint", G_CALLBACK(after_paint_cb), self, nullptr,
      static_cast<GConnectFlags>(G_CONNECT_AFTER | G_CONNECT_SWAPPED));

  gtk_widget_queue_draw(widget);
}

// Move the subsurface to match the position of the widget in the toplevel.
static void update_subsurface_position(FlViewRendererSubsurface* self) {
  if (self->subsurface == nullptr) {
    return;
  }
  GtkWidget* widget = GTK_WIDGET(self);
  GtkWidget* toplevel = gtk_widget_get_toplevel(widget);
  gint x, y;
  gtk_widget_translate_coordinates(widget, toplevel, 0, 0, &x, &y);
  fl_subsurface_set_position(self->subsurface, x, y);
}

// Make a subsurface on @parent_surface and an EGL context that presents frames
// to it. Must be called with the frame mutex held, as the raster thread
// presents to these objects.
static void create_subsurface(FlViewRendererSubsurface* self,
                              struct wl_surface* parent_surface) {
  GtkWidget* widget = GTK_WIDGET(self);

  FlWaylandDisplay* wayland_display =
      fl_wayland_display_get_for_display(gtk_widget_get_display(widget));
  if (wayland_display == nullptr) {
    return;
  }

  self->subsurface =
      fl_wayland_display_create_subsurface(wayland_display, parent_surface);
  update_subsurface_position(self);

  // A new subsurface is synchronized with its parent, which holds back every
  // frame until the parent (GTK) surface is redrawn and committed. A view sized
  // to its content relies on that, as it resizes the window to fit each frame
  // and redraws the window for each one, see frame_presented_cb(). Otherwise
  // desynchronize it so frames are shown as soon as they are committed, which
  // leaves the GTK thread idle while Flutter is animating.
  if (self->sized_to_content) {
    fl_subsurface_set_sync(self->subsurface);
  } else {
    fl_subsurface_set_desync(self->subsurface);
  }

  GtkAllocation allocation;
  gtk_widget_get_allocation(widget, &allocation);
  self->egl = fl_subsurface_egl_new(
      fl_engine_get_opengl_manager(self->engine), self->subsurface,
      allocation.width, allocation.height, gtk_widget_get_scale_factor(widget));
}

// GTK destroys the window's Wayland surface when it is hidden and makes a new
// one if it is shown again. The subsurface belongs to the old surface, so it is
// never shown again and using it is a protocol error. Detect this and move to
// the new surface.
static void update_parent_surface(FlViewRendererSubsurface* self) {
  // Nothing to do before the widget is realized or after it is unrealized.
  if (self->compositor == nullptr) {
    return;
  }

  struct wl_surface* parent_surface = get_parent_surface(GTK_WIDGET(self));
  uint32_t parent_surface_id = get_surface_id(parent_surface);
  if (parent_surface == self->parent_surface &&
      parent_surface_id == self->parent_surface_id) {
    return;
  }

  // Drop the old subsurface. The surface it was on may already be destroyed,
  // in which case there is nothing to replace it with until the window is
  // shown again.
  end_synchronized_resize(self);
  g_mutex_lock(&self->frame_mutex);
  g_clear_object(&self->egl);
  g_clear_object(&self->subsurface);
  self->parent_surface = parent_surface;
  self->parent_surface_id = parent_surface_id;
  if (parent_surface != nullptr) {
    create_subsurface(self, parent_surface);
  }
  g_mutex_unlock(&self->frame_mutex);

  if (parent_surface == nullptr) {
    return;
  }

  // The new subsurface has nothing in it, so ask for the frame to be rendered
  // again.
  fl_engine_schedule_frame(self->engine);
}

// Handle a presented frame on the GTK thread. The frame was shown by the
// subsurface when it was presented, so the widget doesn't need redrawing,
// unless the view is sized to its content.
static gboolean frame_presented_cb(gpointer user_data) {
  g_autoptr(FlViewRendererSubsurface) self =
      FL_VIEW_RENDERER_SUBSURFACE(user_data);

  if (self->compositor == nullptr) {
    return G_SOURCE_REMOVE;
  }

  fl_view_renderer_notify_frame(FL_VIEW_RENDERER(self));

  if (self->sized_to_content) {
    size_t frame_width, frame_height;
    g_mutex_lock(&self->frame_mutex);
    get_frame_size(self, &frame_width, &frame_height);
    g_mutex_unlock(&self->frame_mutex);
    if (fl_view_renderer_resize_to_frame(FL_VIEW_RENDERER(self), frame_width,
                                         frame_height)) {
      return G_SOURCE_REMOVE;
    }

    // The subsurface is synchronized, so the frame is shown when the window
    // is next committed; redraw it to make that happen.
    gtk_widget_queue_draw(GTK_WIDGET(self));
  }

  return G_SOURCE_REMOVE;
}

// Implements GtkWidget::realize.
static void fl_view_renderer_subsurface_realize(GtkWidget* widget) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(widget);

  GTK_WIDGET_CLASS(fl_view_renderer_subsurface_parent_class)->realize(widget);

  GdkDisplay* gdk_display = gtk_widget_get_display(widget);
  if (!GDK_IS_WAYLAND_DISPLAY(gdk_display)) {
    g_warning("FlViewRendererSubsurface requires a Wayland display");
    return;
  }

  // The subsurface's EGL context shares resources with the engine, so the
  // engine's frame texture is accessed directly without using EGLImage.
  self->task_runner =
      FL_TASK_RUNNER(g_object_ref(fl_engine_get_task_runner(self->engine)));
  self->compositor =
      fl_compositor_opengl_new(fl_engine_get_opengl_manager(self->engine));

  // Create a subsurface on the toplevel's surface. This asks for a frame, as
  // any rendered before this point were dropped.
  update_parent_surface(self);
}

// Implements GtkWidget::unrealize.
static void fl_view_renderer_subsurface_unrealize(GtkWidget* widget) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(widget);

  end_synchronized_resize(self);

  // Hold frame_mutex while releasing these objects so the raster thread cannot
  // be using them in present_layers concurrently. The unref may run their
  // destructors, so the calling code (here) owns the locking rather than the
  // objects themselves.
  g_mutex_lock(&self->frame_mutex);
  g_clear_object(&self->compositor);

  // The EGL context and surface are released here; the EGL display is owned by
  // the engine and is left untouched by FlSubsurfaceEGL.
  g_clear_object(&self->egl);
  g_clear_object(&self->subsurface);
  self->parent_surface = nullptr;
  self->parent_surface_id = 0;
  g_mutex_unlock(&self->frame_mutex);

  GTK_WIDGET_CLASS(fl_view_renderer_subsurface_parent_class)->unrealize(widget);
}

// Implements GtkWidget::map.
static void fl_view_renderer_subsurface_map(GtkWidget* widget) {
  GTK_WIDGET_CLASS(fl_view_renderer_subsurface_parent_class)->map(widget);

  update_parent_surface(FL_VIEW_RENDERER_SUBSURFACE(widget));
}

// Implements GtkWidget::draw.
static gboolean fl_view_renderer_subsurface_draw(GtkWidget* widget,
                                                 cairo_t* cr) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(widget);

  // Flutter content is shown directly by the subsurface; only paint the
  // background behind it. The composited frame is blitted to the subsurface in
  // present_layers, not here.
  fl_view_renderer_paint_background(FL_VIEW_RENDERER(self), cr);

  return TRUE;
}

// Implements GtkWidget::size_allocate.
static void fl_view_renderer_subsurface_size_allocate(
    GtkWidget* widget,
    GtkAllocation* allocation) {
  GTK_WIDGET_CLASS(fl_view_renderer_subsurface_parent_class)
      ->size_allocate(widget, allocation);

  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(widget);

  update_parent_surface(self);
  update_subsurface_position(self);

  // Keep the frame of the new size back until GTK has committed the resized
  // parent surface. This has to be requested before the new window metrics
  // reach the engine (FlView sends them from its size-allocate handler, which
  // runs after this), so the frame it renders in response is held back.
  begin_synchronized_resize(self);

  // Hold frame_mutex while resizing, as the raster thread uses the sizes this
  // updates when it presents a frame.
  g_mutex_lock(&self->frame_mutex);
  if (self->egl != nullptr) {
    gint scale_factor = gtk_widget_get_scale_factor(widget);
    fl_subsurface_egl_resize(self->egl, allocation->width * scale_factor,
                             allocation->height * scale_factor);
  }
  g_mutex_unlock(&self->frame_mutex);
}

// Runs after the size_allocate default handler and, crucially, after FlView has
// sent the new window metrics to the engine (connected with
// g_signal_connect_after). By this point the engine is already producing a
// frame of the new size, so block the GTK thread until that frame has been
// presented to the subsurface. This keeps the subsurface in step with the
// toplevel window while resizing.
static void fl_view_renderer_subsurface_size_allocate_after(
    GtkWidget* widget,
    GdkRectangle* allocation,
    gpointer user_data) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(widget);

  // Nothing to synchronize against before the subsurface exists, or when
  // Flutter controls the size (the frame drives the window size in that case).
  if (self->egl == nullptr || self->sized_to_content) {
    return;
  }

  gint scale_factor = gtk_widget_get_scale_factor(widget);
  size_t width = allocation->width * scale_factor;
  size_t height = allocation->height * scale_factor;

  g_mutex_lock(&self->frame_mutex);
  wait_for_frame(self, width, height);
  g_mutex_unlock(&self->frame_mutex);
}

// Implements FlViewRenderer::present_layers.
static void fl_view_renderer_subsurface_present_layers(
    FlViewRenderer* renderer,
    const FlutterLayer** layers,
    size_t layers_count) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(renderer);

  g_mutex_lock(&self->frame_mutex);

  // Frames may be presented before the widget is realized, or after it has been
  // unrealized; ignore them. Checked under frame_mutex so unrealize cannot
  // release these objects while a frame is being presented.
  if (self->compositor == nullptr || self->egl == nullptr) {
    g_mutex_unlock(&self->frame_mutex);
    return;
  }

  size_t width, height;
  if (layers_count > 0) {
    width = layers[0]->size.width;
    height = layers[0]->size.height;
  } else if (self->framebuffer != nullptr) {
    // A frame with nothing to rasterize, e.g. everything painted was fully
    // transparent, has no layers and so no size. Keep the current size and
    // present the frame, which is cleared when the layers are composited
    // below, so the previous frame is not left on screen.
    width = fl_framebuffer_get_width(self->framebuffer);
    height = fl_framebuffer_get_height(self->framebuffer);
  } else {
    // Nothing has been rendered yet, so there is nothing to clear. The GTK
    // thread is still notified below so the window is shown.
    width = 0;
    height = 0;
  }

  if (width > 0 && height > 0) {
    // Recreate the framebuffer if the frame size or format has changed. The
    // format changes when the view starts or stops presenting extended range:
    // the first frames are rendered before the window surface exists, in eight
    // bits, and later ones in half float. Layers can't be blitted between fixed
    // point and float formats, so keeping the old framebuffer would leave the
    // frame empty. A frame without layers keeps the current format. The
    // subsurface's EGL context shares resources with the engine, so the frame
    // texture is read directly and doesn't need to be shareable or copied via
    // CPU memory.
    GLint general_format =
        layers_count > 0
            ? fl_compositor_opengl_get_frame_format(layers, layers_count)
            : self->framebuffer_format;
    if (self->framebuffer == nullptr ||
        fl_framebuffer_get_width(self->framebuffer) != width ||
        fl_framebuffer_get_height(self->framebuffer) != height ||
        self->framebuffer_format != general_format) {
      g_clear_object(&self->framebuffer);
      self->framebuffer =
          fl_framebuffer_new(general_format, width, height, FALSE);
      self->framebuffer_format = general_format;
    }

    gboolean debug = FALSE;
    if (g_getenv("FLUTTER_LINUX_SUBSURFACE_DEBUG") != nullptr) {
      self->debug_frame++;
      debug = self->debug_frame <= 3 || self->debug_frame == 60 ||
              self->debug_frame == 240;
    }
    if (debug) {
      while (glGetError() != GL_NO_ERROR) {
      }
      g_message("subsurface: frame %u, %zu layers, %zux%zu, format 0x%x",
                self->debug_frame, layers_count, width, height, general_format);
      for (size_t i = 0; i < layers_count; i++) {
        const FlutterLayer* layer = layers[i];
        if (layer == nullptr ||
            layer->type != kFlutterLayerContentTypeBackingStore ||
            layer->backing_store == nullptr ||
            layer->backing_store->type != kFlutterBackingStoreTypeOpenGL) {
          g_message("subsurface: layer %zu is not an OpenGL backing store", i);
          continue;
        }
        const FlutterOpenGLFramebuffer* fb =
            &layer->backing_store->open_gl.framebuffer;
        debug_read_framebuffer("layer", fb->name, layer->size.width / 2,
                               layer->size.height / 2);
        g_message("subsurface: layer %zu target 0x%x at %.0f,%.0f", i,
                  fb->target, layer->offset.x, layer->offset.y);
      }
    }

    // Bind the target framebuffer so the compositor draws into it.
    GLint saved_draw_framebuffer_binding;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &saved_draw_framebuffer_binding);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                      fl_framebuffer_get_id(self->framebuffer));

    fl_compositor_opengl_composite_layers(self->compositor, layers,
                                          layers_count);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, saved_draw_framebuffer_binding);

    if (debug) {
      GLenum error = glGetError();
      if (error != GL_NO_ERROR) {
        g_message("subsurface: GL error 0x%x after compositing", error);
      }
      debug_read_framebuffer("composited frame",
                             fl_framebuffer_get_id(self->framebuffer),
                             width / 2, height / 2);
    }
  }

  // The frame is presented below using the subsurface's own OpenGL context.
  // Sharing a texture between contexts requires the rendering to have completed
  // before the other context uses it - making a context current only flushes
  // the previous one, which guarantees the commands have been submitted, not
  // that they have finished.
  g_autoptr(FlGLFence) fence = nullptr;
  if (fl_compositor_opengl_can_fence(self->compositor)) {
    fence = fl_gl_fence_new(fl_engine_get_opengl_manager(self->engine));
  } else {
    // No fences on this driver, wait for the rendering here instead.
    glFinish();
  }

  // Present the composited frame directly to the subsurface using its own EGL
  // context. This reads the engine's frame texture directly, as the subsurface
  // context shares resources with the engine.
  if (width > 0 && height > 0) {
    // Half float frames hold values above SDR white, which are only shown
    // while extended range presentation is enabled. Impeller renders them
    // gamma-encoded, Skia linear.
    FlSubsurfaceFrameEncoding encoding = FL_SUBSURFACE_FRAME_ENCODING_SRGB;
    if (self->framebuffer_format == GL_RGBA16F) {
      encoding = fl_engine_get_enable_impeller(self->engine)
                     ? FL_SUBSURFACE_FRAME_ENCODING_EXTENDED_SRGB
                     : FL_SUBSURFACE_FRAME_ENCODING_LINEAR;
    }
    double headroom = g_atomic_int_get(&self->hdr_enabled)
                          ? g_atomic_int_get(&self->headroom_milli) / 1000.0
                          : 1.0;
    fl_subsurface_egl_present(self->egl,
                              fl_framebuffer_get_texture_id(self->framebuffer),
                              width, height, encoding, headroom, fence);
  }

  g_mutex_unlock(&self->frame_mutex);

  // Wake up the GTK thread if it is blocked in size_allocate waiting for this
  // frame.
  fl_task_runner_stop_wait(self->task_runner);

  // Notify the GTK thread so it can emit the first frame and resize the view.
  g_idle_add(frame_presented_cb, g_object_ref(self));
}

// Implements FlViewRenderer::is_extended_range.
static gboolean fl_view_renderer_subsurface_is_extended_range(
    FlViewRenderer* renderer) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(renderer);

  g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->frame_mutex);
  return self->egl != nullptr && fl_subsurface_egl_is_extended_range(self->egl);
}

static void fl_view_renderer_subsurface_dispose(GObject* object) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(object);

  end_synchronized_resize(self);
  g_clear_object(&self->engine);
  g_clear_object(&self->task_runner);
  g_mutex_clear(&self->frame_mutex);

  G_OBJECT_CLASS(fl_view_renderer_subsurface_parent_class)->dispose(object);
}

static void fl_view_renderer_subsurface_finalize(GObject* object) {
  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(object);

  // The compositor is released here rather than in dispose() so it outlives a
  // forced dispose (e.g. gtk_widget_destroy()) and is only freed once the last
  // reference is dropped. This keeps it alive for the raster thread, which
  // holds a strong reference on the view (and thus this renderer) while
  // presenting.
  g_clear_object(&self->compositor);
  g_clear_object(&self->framebuffer);

  G_OBJECT_CLASS(fl_view_renderer_subsurface_parent_class)->finalize(object);
}

static void fl_view_renderer_subsurface_class_init(
    FlViewRendererSubsurfaceClass* klass) {
  GObjectClass* object_class = G_OBJECT_CLASS(klass);
  object_class->dispose = fl_view_renderer_subsurface_dispose;
  object_class->finalize = fl_view_renderer_subsurface_finalize;

  GtkWidgetClass* widget_class = GTK_WIDGET_CLASS(klass);
  widget_class->realize = fl_view_renderer_subsurface_realize;
  widget_class->unrealize = fl_view_renderer_subsurface_unrealize;
  widget_class->map = fl_view_renderer_subsurface_map;
  widget_class->draw = fl_view_renderer_subsurface_draw;
  widget_class->size_allocate = fl_view_renderer_subsurface_size_allocate;

  FlViewRendererClass* renderer_class = FL_VIEW_RENDERER_CLASS(klass);
  renderer_class->present_layers = fl_view_renderer_subsurface_present_layers;
  renderer_class->is_extended_range =
      fl_view_renderer_subsurface_is_extended_range;
}

static void fl_view_renderer_subsurface_init(FlViewRendererSubsurface* self) {
  g_mutex_init(&self->frame_mutex);
  self->headroom_milli = 1000;

  // Connected after the default handler so this runs once FlView has sent the
  // new window metrics to the engine, allowing the frame of the new size to be
  // waited for.
  g_signal_connect_after(
      self, "size-allocate",
      G_CALLBACK(fl_view_renderer_subsurface_size_allocate_after), nullptr);
}

FlViewRendererSubsurface* fl_view_renderer_subsurface_new(
    FlEngine* engine,
    gboolean sized_to_content) {
  g_return_val_if_fail(FL_IS_ENGINE(engine), nullptr);

  FlViewRendererSubsurface* self = FL_VIEW_RENDERER_SUBSURFACE(
      g_object_new(fl_view_renderer_subsurface_get_type(), nullptr));
  self->engine = FL_ENGINE(g_object_ref(engine));
  self->sized_to_content = sized_to_content;
  return self;
}

void fl_view_renderer_subsurface_get_hdr_capabilities(
    FlViewRendererSubsurface* self,
    gboolean* surface,
    gboolean* enabled,
    double* headroom) {
  g_return_if_fail(FL_IS_VIEW_RENDERER_SUBSURFACE(self));

  g_autoptr(FlSubsurface) subsurface = nullptr;
  gboolean extended_range = FALSE;
  {
    g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&self->frame_mutex);
    if (self->subsurface != nullptr) {
      subsurface = FL_SUBSURFACE(g_object_ref(self->subsurface));
    }
    extended_range =
        self->egl != nullptr && fl_subsurface_egl_is_extended_range(self->egl);
  }

  // Queried outside frame_mutex so the raster thread isn't held up waiting
  // for the compositor.
  double value = 1.0;
  if (extended_range && subsurface != nullptr) {
    value = fl_subsurface_get_headroom(subsurface);
  }
  g_atomic_int_set(&self->headroom_milli, static_cast<gint>(value * 1000));

  *surface = extended_range;
  *enabled = g_atomic_int_get(&self->hdr_enabled);
  *headroom = value;
}

void fl_view_renderer_subsurface_set_hdr_enabled(FlViewRendererSubsurface* self,
                                                 gboolean enabled) {
  g_return_if_fail(FL_IS_VIEW_RENDERER_SUBSURFACE(self));

  if (g_atomic_int_get(&self->hdr_enabled) == enabled) {
    return;
  }
  g_atomic_int_set(&self->hdr_enabled, enabled);
  // The new image description is applied with the next frame.
  fl_engine_schedule_frame(self->engine);
}
