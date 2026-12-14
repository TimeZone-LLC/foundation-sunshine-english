/**
 * @file src/input.h
 * @brief Declarations for gamepad, keyboard, and mouse input handling.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "platform/common.h"
#include "thread_safe.h"

namespace input {
  struct input_t;

  void
  print(void *input);
  void
  reset(std::shared_ptr<input_t> &input);
  void
  passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data);

  [[nodiscard]] std::unique_ptr<platf::deinit_t>
  init();

  bool
  probe_gamepads();

  std::shared_ptr<input_t>
  alloc(safe::mail_t mail, std::uint64_t session_id, std::string client_gamepad);

  /**
   * @brief 检查当前会话是否已成功分配 DualSense。
   * @param input 会话输入上下文。
   * @return 至少一个 DualSense 手柄分配成功时返回 true。
   */
  bool
  has_ds5_gamepad(const std::shared_ptr<input_t> &input);

  /**
   * @brief 检查当前会话的 DualSense 音频触觉是否仍可用。
   * @param input 会话输入上下文。
   * @return 已协商音频触觉且未降级或断线时返回 true。
   */
  bool
  has_ds5_audio_haptics(const std::shared_ptr<input_t> &input);

  struct touch_port_t: public platf::touch_port_t {
    int env_width, env_height;

    // Physical size of the selected display in desktop pixels. UIA and caret
    // rectangles are reported in this coordinate frame, so remote text context
    // capture geometry must use these extents, not width/height (stream
    // resolution) or env_* (whole virtual desktop).
    int display_width, display_height;

    // Origin of the selected display in global screen coordinates. The base
    // offset_x/offset_y remain the virtual-desktop origin used for injection.
    int display_global_offset_x, display_global_offset_y;

    // Offset x and y coordinates of the client
    float client_offsetX, client_offsetY;

    float scalar_inv;

    explicit
    operator bool() const {
      return width != 0 && height != 0 && env_width != 0 && env_height != 0 &&
             display_width != 0 && display_height != 0;
    }
  };

  /**
   * @brief Scale the ellipse axes according to the provided size.
   * @param val The major and minor axis pair.
   * @param rotation The rotation value from the touch/pen event.
   * @param scalar The scalar cartesian coordinate pair.
   * @return The major and minor axis pair.
   */
  std::pair<float, float>
  scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar);

#ifdef SUNSHINE_TESTS
  namespace testing {
    struct keyboard_event_t {
      std::uint16_t key_code;
      bool release;
      std::uint8_t flags;
      bool extended = false;
    };

    std::shared_ptr<input_t>
    make_input();

    /**
     * @brief Redirect queued-input scheduling to a test callback.
     * @param sink Callback receiving the retained stream, or empty to restore the worker pool.
     */
    void
    set_input_task_sink(std::function<void(std::shared_ptr<input_t>)> sink);

    /**
     * @brief Process a bounded queued-input batch on the calling thread.
     * @param input Retained stream input state.
     */
    void
    process_queued_messages(std::shared_ptr<input_t> input);

    /**
     * @brief Return the number of packets waiting in a stream input queue.
     */
    std::size_t
    queued_input_packet_count(const std::shared_ptr<input_t> &input);

    /**
     * @brief Validate raw protocol input bytes for a unit test.
     */
    bool
    is_valid_input_packet(std::span<const std::uint8_t> packet);

    void
    set_keyboard_sink(std::function<void(const keyboard_event_t &)> sink);

    void
    send_keyboard_packet(std::shared_ptr<input_t> &input, std::uint16_t key_code,
                         std::uint8_t modifiers, std::uint8_t flags, bool release);

    void
    release_held_keys();

    void
    reset_keyboard_state();
  }  // namespace testing
#endif
}  // namespace input
