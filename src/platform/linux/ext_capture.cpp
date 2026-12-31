/**
 * @file src/platform/linux/ext_capture.cpp
 * @brief GPU capture of one Wayland output with ext-image-copy-capture-v1.
 */
// standard includes
#include <array>
#include <cstring>
#include <thread>
#include <vector>

// platform includes
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>

// generated protocol headers
#include <ext-image-capture-source-v1.h>
#include <ext-image-copy-capture-v1.h>
#include <linux-dmabuf-unstable-v1.h>

// local includes
#include "ext_capture.h"
#include "src/logging.h"
#include "wayland.h"

using namespace std::literals;

namespace wl {
  namespace {
    constexpr auto LOG_TAG = "[ext_capture] "sv;

    /// Upper limit of GPU buffers. Each image of the capture pool keeps one.
    constexpr std::size_t MAX_SLOTS = 16;

    struct output_t {
      wl_output *output {nullptr};
      std::uint32_t global {0};
      std::string name;
    };

    struct format_t {
      std::uint32_t fourcc;
      std::vector<std::uint64_t> modifiers;
    };

    struct slot_t {
      gbm_bo *bo {nullptr};
      wl_buffer *buffer {nullptr};
      int fd {-1};
      std::uint32_t pitch {0};
      std::uint32_t offset {0};
      std::uint64_t modifier {DRM_FORMAT_MOD_INVALID};
      /// The image that uses this buffer holds a copy of this pointer.
      std::shared_ptr<int> token;

      /// True when no image holds this buffer any more.
      bool is_unowned() const {
        return token.use_count() <= 1;
      }

      void destroy() {
        if (buffer) {
          wl_buffer_destroy(buffer);
          buffer = nullptr;
        }
        if (bo) {
          gbm_bo_destroy(bo);
          bo = nullptr;
        }
        if (fd >= 0) {
          close(fd);
          fd = -1;
        }
        token.reset();
      }
    };

    /// Open the render node of the DRM device with device number `dev`.
    int open_render_node(dev_t dev) {
      std::array<drmDevice *, 16> devices {};
      int count = drmGetDevices2(0, devices.data(), (int) devices.size());
      int fd = -1;
      for (int i = 0; i < count && fd < 0; ++i) {
        bool match = false;
        for (int node = 0; node < DRM_NODE_MAX; ++node) {
          struct stat st {};
          if ((devices[i]->available_nodes & (1 << node)) && stat(devices[i]->nodes[node], &st) == 0 && st.st_rdev == dev) {
            match = true;
          }
        }
        if (match && (devices[i]->available_nodes & (1 << DRM_NODE_RENDER))) {
          fd = open(devices[i]->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
        }
      }
      if (count > 0) {
        drmFreeDevices(devices.data(), count);
      }
      return fd;
    }

    class ext_capture_impl_t: public ext_capture_t {
    public:
      ~ext_capture_impl_t() override {
        destroy_slots();
        if (frame) {
          ext_image_copy_capture_frame_v1_destroy(frame);
        }
        if (session) {
          ext_image_copy_capture_session_v1_destroy(session);
        }
        if (source) {
          ext_image_capture_source_v1_destroy(source);
        }
        if (gbm) {
          gbm_device_destroy(gbm);
        }
        if (drm_fd >= 0) {
          close(drm_fd);
        }
        for (auto &out : outputs) {
          wl_output_destroy(out.output);
        }
        if (copy_manager) {
          ext_image_copy_capture_manager_v1_destroy(copy_manager);
        }
        if (source_manager) {
          ext_output_image_capture_source_manager_v1_destroy(source_manager);
        }
        if (dmabuf) {
          zwp_linux_dmabuf_v1_destroy(dmabuf);
        }
        if (registry) {
          wl_registry_destroy(registry);
        }
      }

      bool init(const std::string &output_name) {
        if (display.init()) {
          return false;
        }

        registry = wl_display_get_registry(display.get());
        wl_registry_add_listener(registry, &registry_listener, this);
        display.roundtrip();  // globals
        display.roundtrip();  // output names

        if (!copy_manager || !source_manager || !dmabuf) {
          BOOST_LOG(info) << LOG_TAG << "The compositor has no ext-image-copy-capture-v1 or linux-dmabuf"sv;
          return false;
        }

        // A head that was attached a moment ago can still be on its way to us.
        wl_output *target = nullptr;
        for (int attempt = 0; attempt < 15 && !target; ++attempt) {
          if (attempt > 0) {
            display.dispatch(100ms);
            display.roundtrip();
          }
          for (auto &out : outputs) {
            if (out.name == output_name) {
              target = out.output;
            }
          }
        }
        if (!target) {
          BOOST_LOG(info) << LOG_TAG << "Output ["sv << output_name << "] is not known to the compositor"sv;
          return false;
        }

        source = ext_output_image_capture_source_manager_v1_create_source(source_manager, target);
        session = ext_image_copy_capture_manager_v1_create_session(
          copy_manager,
          source,
          EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS
        );
        ext_image_copy_capture_session_v1_add_listener(session, &session_listener, this);
        display.roundtrip();

        if (stopped || !constraints_done) {
          BOOST_LOG(info) << LOG_TAG << "The compositor gave no capture constraints for ["sv << output_name << ']';
          return false;
        }

        if (!pick_format()) {
          BOOST_LOG(info) << LOG_TAG << "The compositor offers no dmabuf format for ["sv << output_name
                          << "] (formats: "sv << formats.size() << ", device known: "sv << have_device << ')';
          return false;
        }

        drm_fd = open_render_node(device);
        if (drm_fd < 0) {
          BOOST_LOG(warning) << LOG_TAG << "Couldn't open the render node of the compositor's GPU: "sv << strerror(errno);
          return false;
        }
        gbm = gbm_create_device(drm_fd);
        if (!gbm) {
          BOOST_LOG(warning) << LOG_TAG << "Couldn't create a GBM device"sv;
          return false;
        }

        return true;
      }

      int width() const override {
        return buffer_width;
      }

      int height() const override {
        return buffer_height;
      }

      bool dispatch(std::chrono::milliseconds timeout) override {
        return display.dispatch(timeout);
      }

      status_e capture(std::chrono::milliseconds timeout, egl::surface_descriptor_t &sd, std::shared_ptr<void> &lease) override {
        if (stopped || wl_display_get_error(display.get())) {
          BOOST_LOG(warning) << LOG_TAG << "The compositor stopped the capture session"sv;
          return status_e::error;
        }

        // The compositor changed the size or the formats: the buffers are stale.
        if (constraints_changed) {
          constraints_changed = false;
          destroy_slots();
          if (!pick_format()) {
            BOOST_LOG(warning) << LOG_TAG << "The compositor withdrew its dmabuf formats"sv;
            return status_e::error;
          }
        }
        if (buffer_width <= 0 || buffer_height <= 0) {
          return status_e::timeout;
        }
        // An image keeps its buffer for as long as the buffer is valid.
        slot_t *slot = nullptr;
        for (auto &candidate : slots) {
          if (lease && candidate.token == lease) {
            slot = &candidate;
          }
        }
        if (!slot) {
          lease.reset();
          for (auto &candidate : slots) {
            if (candidate.is_unowned()) {
              slot = &candidate;
              break;
            }
          }
          if (!slot) {
            BOOST_LOG(warning) << LOG_TAG << "All "sv << MAX_SLOTS << " GPU buffers are in use"sv;
            return status_e::error;
          }
          if (!slot->bo && !create_slot(*slot)) {
            return status_e::error;
          }
          slot->token = std::make_shared<int>(0);
        }

        frame_state = frame_state_e::pending;
        frame = ext_image_copy_capture_session_v1_create_frame(session);
        ext_image_copy_capture_frame_v1_add_listener(frame, &frame_listener, this);
        ext_image_copy_capture_frame_v1_attach_buffer(frame, slot->buffer);
        // The buffers rotate, so this one does not hold the previous frame.
        ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, buffer_width, buffer_height);
        ext_image_copy_capture_frame_v1_capture(frame);

        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (frame_state == frame_state_e::pending) {
          auto now = std::chrono::steady_clock::now();
          if (now >= deadline) {
            break;
          }
          display.dispatch(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) + 1ms);
          if (wl_display_get_error(display.get())) {
            BOOST_LOG(warning) << LOG_TAG << "Lost the connection to the compositor"sv;
            return status_e::error;
          }
        }

        auto state = frame_state;
        ext_image_copy_capture_frame_v1_destroy(frame);
        frame = nullptr;
        wl_display_flush(display.get());

        switch (state) {
          case frame_state_e::ready:
            break;
          case frame_state_e::pending:
            return status_e::timeout;
          case frame_state_e::retry:
            // New buffer constraints are on the way; the next call uses them.
            return status_e::timeout;
          case frame_state_e::failed:
            BOOST_LOG(warning) << LOG_TAG << "The compositor failed the capture frame"sv;
            return status_e::error;
        }

        sd = {};
        std::fill_n(sd.fds, 4, -1);
        sd.width = buffer_width;
        sd.height = buffer_height;
        sd.fourcc = fourcc;
        sd.modifier = slot->modifier;
        sd.pitches[0] = slot->pitch;
        sd.offsets[0] = slot->offset;
        sd.fds[0] = fcntl(slot->fd, F_DUPFD_CLOEXEC, 0);
        if (sd.fds[0] < 0) {
          BOOST_LOG(warning) << LOG_TAG << "Couldn't duplicate the frame descriptor: "sv << strerror(errno);
          return status_e::error;
        }

        lease = slot->token;
        return status_e::ok;
      }

    private:
      enum class frame_state_e {
        pending,
        ready,
        retry,
        failed,
      };

      /// Choose an 8-bit RGB dmabuf format. Opaque formats come first: the
      /// encoder has no use for an alpha channel.
      bool pick_format() {
        if (!have_device) {
          return false;
        }
        for (auto wanted : {DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888}) {
          for (auto &format : formats) {
            if (format.fourcc == wanted) {
              fourcc = format.fourcc;
              modifiers = format.modifiers;
              return true;
            }
          }
        }
        return false;
      }

      bool create_slot(slot_t &slot) {
        // Without explicit modifiers the driver picks the layout.
        std::vector<std::uint64_t> explicit_modifiers;
        for (auto modifier : modifiers) {
          if (modifier != DRM_FORMAT_MOD_INVALID) {
            explicit_modifiers.push_back(modifier);
          }
        }

        if (!explicit_modifiers.empty()) {
          slot.bo = gbm_bo_create_with_modifiers2(gbm, buffer_width, buffer_height, fourcc, explicit_modifiers.data(), explicit_modifiers.size(), GBM_BO_USE_RENDERING);
        }
        if (!slot.bo) {
          slot.bo = gbm_bo_create(gbm, buffer_width, buffer_height, fourcc, GBM_BO_USE_RENDERING);
        }
        if (!slot.bo) {
          BOOST_LOG(warning) << LOG_TAG << "Couldn't allocate a "sv << buffer_width << 'x' << buffer_height << " GPU buffer"sv;
          return false;
        }
        if (gbm_bo_get_plane_count(slot.bo) != 1) {
          BOOST_LOG(warning) << LOG_TAG << "The GPU buffer has more than one plane"sv;
          slot.destroy();
          return false;
        }

        slot.fd = gbm_bo_get_fd(slot.bo);
        slot.pitch = gbm_bo_get_stride_for_plane(slot.bo, 0);
        slot.offset = gbm_bo_get_offset(slot.bo, 0);
        slot.modifier = gbm_bo_get_modifier(slot.bo);
        if (slot.fd < 0) {
          BOOST_LOG(warning) << LOG_TAG << "Couldn't export the GPU buffer"sv;
          slot.destroy();
          return false;
        }

        auto params = zwp_linux_dmabuf_v1_create_params(dmabuf);
        zwp_linux_buffer_params_v1_add(params, slot.fd, 0, slot.offset, slot.pitch, slot.modifier >> 32, slot.modifier & 0xffffffff);
        slot.buffer = zwp_linux_buffer_params_v1_create_immed(params, buffer_width, buffer_height, fourcc, 0);
        zwp_linux_buffer_params_v1_destroy(params);

        // A buffer that the compositor cannot import is a protocol error.
        display.roundtrip();
        if (wl_display_get_error(display.get())) {
          BOOST_LOG(warning) << LOG_TAG << "The compositor refused the GPU buffer"sv;
          return false;
        }

        BOOST_LOG(info) << LOG_TAG << "Allocated a "sv << buffer_width << 'x' << buffer_height
                        << " GPU buffer, format "sv << std::string_view {(const char *) &fourcc, 4}
                        << ", modifier 0x"sv << util::hex(slot.modifier).to_string_view();
        return true;
      }

      void destroy_slots() {
        for (auto &slot : slots) {
          slot.destroy();
        }
      }

      // Registry
      void global(wl_registry *reg, std::uint32_t id, const char *interface, std::uint32_t version) {
        if (!std::strcmp(interface, wl_output_interface.name) && version >= 4) {
          auto output = (wl_output *) wl_registry_bind(reg, id, &wl_output_interface, 4);
          outputs.push_back({output, id, {}});
          wl_output_add_listener(output, &output_listener, this);
        } else if (!std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) && version >= 3) {
          dmabuf = (zwp_linux_dmabuf_v1 *) wl_registry_bind(reg, id, &zwp_linux_dmabuf_v1_interface, 3);
        } else if (!std::strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name)) {
          source_manager = (ext_output_image_capture_source_manager_v1 *) wl_registry_bind(reg, id, &ext_output_image_capture_source_manager_v1_interface, 1);
        } else if (!std::strcmp(interface, ext_image_copy_capture_manager_v1_interface.name)) {
          copy_manager = (ext_image_copy_capture_manager_v1 *) wl_registry_bind(reg, id, &ext_image_copy_capture_manager_v1_interface, 1);
        }
      }

      void global_remove(wl_registry *, std::uint32_t) {}

      static void on_global(void *data, wl_registry *reg, std::uint32_t id, const char *interface, std::uint32_t version) {
        static_cast<ext_capture_impl_t *>(data)->global(reg, id, interface, version);
      }

      static void on_global_remove(void *, wl_registry *, std::uint32_t) {}

      // wl_output: only the name is of interest
      static void on_output_name(void *data, wl_output *output, const char *name) {
        for (auto &out : static_cast<ext_capture_impl_t *>(data)->outputs) {
          if (out.output == output) {
            out.name = name;
          }
        }
      }

      // Session constraints
      void begin_constraints() {
        if (constraints_done) {
          constraints_done = false;
          formats.clear();
          have_device = false;
        }
      }

      static void on_buffer_size(void *data, ext_image_copy_capture_session_v1 *, std::uint32_t w, std::uint32_t h) {
        auto self = static_cast<ext_capture_impl_t *>(data);
        self->begin_constraints();
        self->buffer_width = (int) w;
        self->buffer_height = (int) h;
      }

      static void on_shm_format(void *data, ext_image_copy_capture_session_v1 *, std::uint32_t) {
        static_cast<ext_capture_impl_t *>(data)->begin_constraints();
      }

      static void on_dmabuf_device(void *data, ext_image_copy_capture_session_v1 *, wl_array *device) {
        auto self = static_cast<ext_capture_impl_t *>(data);
        self->begin_constraints();
        if (device->size == sizeof(dev_t)) {
          std::memcpy(&self->device, device->data, sizeof(dev_t));
          self->have_device = true;
        }
      }

      static void on_dmabuf_format(void *data, ext_image_copy_capture_session_v1 *, std::uint32_t format, wl_array *modifiers) {
        auto self = static_cast<ext_capture_impl_t *>(data);
        self->begin_constraints();
        format_t entry {format, {}};
        entry.modifiers.resize(modifiers->size / sizeof(std::uint64_t));
        std::memcpy(entry.modifiers.data(), modifiers->data, entry.modifiers.size() * sizeof(std::uint64_t));
        self->formats.push_back(std::move(entry));
      }

      static void on_done(void *data, ext_image_copy_capture_session_v1 *) {
        auto self = static_cast<ext_capture_impl_t *>(data);
        self->constraints_done = true;
        self->constraints_changed = true;
      }

      static void on_stopped(void *data, ext_image_copy_capture_session_v1 *) {
        static_cast<ext_capture_impl_t *>(data)->stopped = true;
      }

      // Frame
      static void on_frame_ready(void *data, ext_image_copy_capture_frame_v1 *) {
        static_cast<ext_capture_impl_t *>(data)->frame_state = frame_state_e::ready;
      }

      static void on_frame_failed(void *data, ext_image_copy_capture_frame_v1 *, std::uint32_t reason) {
        auto self = static_cast<ext_capture_impl_t *>(data);
        if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
          self->frame_state = frame_state_e::retry;
        } else {
          if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) {
            self->stopped = true;
          }
          self->frame_state = frame_state_e::failed;
        }
      }

      static constexpr wl_registry_listener registry_listener {
        .global = on_global,
        .global_remove = on_global_remove,
      };

      static constexpr wl_output_listener output_listener {
        .geometry = [](void *, wl_output *, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t, const char *, const char *, std::int32_t) {},
        .mode = [](void *, wl_output *, std::uint32_t, std::int32_t, std::int32_t, std::int32_t) {},
        .done = [](void *, wl_output *) {},
        .scale = [](void *, wl_output *, std::int32_t) {},
        .name = on_output_name,
        .description = [](void *, wl_output *, const char *) {},
      };

      static constexpr ext_image_copy_capture_session_v1_listener session_listener {
        .buffer_size = on_buffer_size,
        .shm_format = on_shm_format,
        .dmabuf_device = on_dmabuf_device,
        .dmabuf_format = on_dmabuf_format,
        .done = on_done,
        .stopped = on_stopped,
      };

      static constexpr ext_image_copy_capture_frame_v1_listener frame_listener {
        .transform = [](void *, ext_image_copy_capture_frame_v1 *, std::uint32_t) {},
        .damage = [](void *, ext_image_copy_capture_frame_v1 *, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
        .presentation_time = [](void *, ext_image_copy_capture_frame_v1 *, std::uint32_t, std::uint32_t, std::uint32_t) {},
        .ready = on_frame_ready,
        .failed = on_frame_failed,
      };

      display_t display;
      wl_registry *registry {nullptr};
      zwp_linux_dmabuf_v1 *dmabuf {nullptr};
      ext_output_image_capture_source_manager_v1 *source_manager {nullptr};
      ext_image_copy_capture_manager_v1 *copy_manager {nullptr};
      std::vector<output_t> outputs;

      ext_image_capture_source_v1 *source {nullptr};
      ext_image_copy_capture_session_v1 *session {nullptr};
      ext_image_copy_capture_frame_v1 *frame {nullptr};
      frame_state_e frame_state {frame_state_e::pending};

      // Constraints from the compositor
      bool constraints_done {false};
      bool constraints_changed {false};
      bool stopped {false};
      bool have_device {false};
      dev_t device {};
      int buffer_width {0};
      int buffer_height {0};
      std::vector<format_t> formats;

      // Our buffers
      std::uint32_t fourcc {0};
      std::vector<std::uint64_t> modifiers;
      int drm_fd {-1};
      gbm_device *gbm {nullptr};
      std::array<slot_t, MAX_SLOTS> slots;
    };
  }  // namespace

  int ext_capture_selftest(const std::string &output_name) {
    auto capture = ext_capture_t::create(output_name);
    if (!capture) {
      BOOST_LOG(error) << LOG_TAG << "Self-test: no GPU capture for ["sv << output_name << ']';
      return 1;
    }

    // Import one frame the same way as the encoder device does.
    auto render_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    bool loaders_ok = render_fd >= 0 && gbm::init() == 0 && gladLoaderLoadEGL(EGL_NO_DISPLAY) && eglGetPlatformDisplay;
    gbm::gbm_t import_gbm {loaders_ok ? gbm::create_device(render_fd) : nullptr};
    auto egl_display = import_gbm ? egl::make_display(import_gbm.get()) : egl::display_t {};
    auto egl_ctx = egl_display ? egl::make_ctx(egl_display.get()) : std::nullopt;

    int frames = 0;
    int timeouts = 0;
    bool imported = false;
    std::array<std::shared_ptr<void>, 3> leases;
    auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 3s) {
      egl::surface_descriptor_t sd {};
      std::fill_n(sd.fds, 4, -1);
      auto status = capture->capture(500ms, sd, leases[(frames + timeouts) % leases.size()]);
      if (status == ext_capture_t::status_e::error) {
        BOOST_LOG(error) << LOG_TAG << "Self-test: capture error after "sv << frames << " frames"sv;
        return 1;
      }
      if (status == ext_capture_t::status_e::timeout) {
        ++timeouts;
        continue;
      }
      if (!imported && egl_ctx) {
        imported = egl::import_source(egl_display.get(), sd).has_value();
      }
      close(sd.fds[0]);
      ++frames;
      std::this_thread::sleep_for(16ms);  // pace like a 60 fps stream
    }
    if (render_fd >= 0) {
      close(render_fd);
    }

    BOOST_LOG(info) << LOG_TAG << "Self-test ["sv << output_name << "]: "sv << capture->width() << 'x' << capture->height()
                    << ", "sv << frames << " frames in 3 s, "sv << timeouts << " timeouts, EGL import "sv
                    << (imported ? "ok"sv : "FAILED"sv);
    return frames > 0 && imported ? 0 : 1;
  }

  std::unique_ptr<ext_capture_t> ext_capture_t::create(const std::string &output_name) {
    auto capture = std::make_unique<ext_capture_impl_t>();
    if (!capture->init(output_name)) {
      return nullptr;
    }
    return capture;
  }
}  // namespace wl
