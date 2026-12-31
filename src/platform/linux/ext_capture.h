/**
 * @file src/platform/linux/ext_capture.h
 * @brief GPU capture of one Wayland output with ext-image-copy-capture-v1.
 */
#pragma once

// standard includes
#include <chrono>
#include <memory>
#include <string>

// local includes
#include "graphics.h"

namespace wl {
  /**
   * @brief Captures one output into dmabufs that this process owns.
   *
   * The compositor renders each frame into one of our buffers on its render
   * GPU. The buffer goes to the encoder as a dmabuf, so no frame data passes
   * through system memory.
   *
   * All calls must come from one thread.
   */
  class ext_capture_t {
  public:
    enum class status_e {
      ok,  ///< A new frame is in `sd`
      timeout,  ///< No frame arrived in time, or no buffer was free
      error,  ///< The capture is not usable any more; see the log
    };

    /**
     * @brief Open a capture session for the output with the given name.
     * @param output_name Compositor name of the output, for example DVI-I-1.
     * @return The capture, or nullptr when the compositor cannot do it. The reason is logged.
     */
    static std::unique_ptr<ext_capture_t> create(const std::string &output_name);

    virtual ~ext_capture_t() = default;

    /// Width of the frames that the compositor delivers now. 0 when unknown.
    virtual int width() const = 0;
    /// Height of the frames that the compositor delivers now. 0 when unknown.
    virtual int height() const = 0;

    /// Read compositor events for up to `timeout`, for example a size change.
    virtual bool dispatch(std::chrono::milliseconds timeout) = 0;

    /**
     * @brief Capture the next frame.
     * @param timeout How long to wait for the frame.
     * @param sd Receives the frame. The caller owns the file descriptors in it.
     * @param lease Ties one GPU buffer to the image that holds it. Pass the lease of the image back in
     *              (empty for a new image); the frame is rendered into the buffer of that lease. Drop
     *              the lease only when the image is destroyed.
     */
    virtual status_e capture(std::chrono::milliseconds timeout, egl::surface_descriptor_t &sd, std::shared_ptr<void> &lease) = 0;
  };

  /**
   * @brief Diagnostic: capture the named output for a few seconds and report the result.
   * @param output_name Compositor name of the output, for example DP-3.
   * @return 0 when frames arrived and the GPU import of a frame worked.
   */
  int ext_capture_selftest(const std::string &output_name);
}  // namespace wl
