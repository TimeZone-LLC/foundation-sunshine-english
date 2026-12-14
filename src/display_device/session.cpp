// standard includes
#include <boost/optional/optional_io.hpp>
#include <boost/process/v1.hpp>
#include <future>
#include <thread>
#include <unordered_set>
#include <utility>

// local includes
#include "bounded_call.h"
#include "parsed_config.h"
#include "session.h"
#include "src/globals.h"
#include "src/platform/common.h"
#include "src/platform/windows/display_device/session_listener.h"
#include "src/platform/windows/display_device/windows_utils.h"
#ifdef _WIN32
  #include "src/platform/windows/vulkan_hdr_bridge_session.h"
#endif
#include "src/rtsp.h"
#include "to_string.h"
#include "vdd_ioctl.h"
#include "vdd_utils.h"

namespace display_device {

  class session_t::StateRetryTimer {
  public:
    /**
     * @brief A constructor for the timer.
     * @param mutex A shared mutex for synchronization.
     * @warning Because we are keeping references to shared parameters, we MUST ensure they outlive this object!
     */
    StateRetryTimer(std::mutex &mutex, std::chrono::seconds timeout = std::chrono::seconds { 5 }):
        mutex { mutex }, timeout_duration { timeout }, timer_thread {
          std::thread { [this]() {
            std::unique_lock<std::mutex> lock { this->mutex };
            while (keep_alive) {
              can_wake_up = false;
              if (next_wake_up_time) {
                // We're going to sleep forever until manually woken up or the time elapses
                sleep_cv.wait_until(lock, *next_wake_up_time, [this]() { return can_wake_up; });
              }
              else {
                // We're going to sleep forever until manually woken up
                sleep_cv.wait(lock, [this]() { return can_wake_up; });
              }

              if (next_wake_up_time) {
                // Timer has just been started, or we have waited for the required amount of time.
                // We can check which case it is by comparing time points.

                const auto now { std::chrono::steady_clock::now() };
                if (now < *next_wake_up_time) {
                  // Thread has been woken up manually to synchronize the time points.
                  // We do nothing and just go back to waiting with a new time point.
                }
                else {
                  next_wake_up_time = boost::none;

                  // A retry may replace/cancel itself while reverting display state.
                  // Keep the currently executing callable alive until it returns.
                  const auto retry = this->retry_function;
                  const auto result { !retry || retry() };
                  if (!result) {
                    next_wake_up_time = now + this->timeout_duration;
                  }
                }
              }
              else {
                // Timer has been stopped.
                // We do nothing and just go back to waiting until notified (unless we are killing the thread).
              }
            }
          } }
        } {
    }

    /**
     * @brief A destructor for the timer that gracefully shuts down the thread.
     */
    ~StateRetryTimer() {
      {
        std::lock_guard lock { mutex };
        keep_alive = false;
        next_wake_up_time = boost::none;
        wake_up_thread();
      }

      timer_thread.join();
    }

    /**
     * @brief Start or stop the timer thread.
     * @param retry_function Function to be executed every X seconds.
     *                       If the function returns true, the loop is stopped.
     *                       If the function is of type nullptr_t, the loop is stopped.
     * @warning This method does NOT acquire the mutex! It is intended to be used from places
     *          where the mutex has already been locked.
     */
    void
    setup_timer(std::function<bool()> retry_function) {
      this->retry_function = std::move(retry_function);

      if (this->retry_function) {
        next_wake_up_time = std::chrono::steady_clock::now() + timeout_duration;
      }
      else {
        if (!next_wake_up_time) {
          return;
        }

        next_wake_up_time = boost::none;
      }

      wake_up_thread();
    }

  private:
    /**
     * @brief Manually wake up the thread.
     */
    void
    wake_up_thread() {
      can_wake_up = true;
      sleep_cv.notify_one();
    }

    std::mutex &mutex; /**< A reference to a shared mutex. */
    std::chrono::seconds timeout_duration { 5 }; /**< A retry time for the timer. */
    std::function<bool()> retry_function; /**< Function to be executed until it succeeds. */

    std::condition_variable sleep_cv; /**< Condition variable for waking up thread. */

    bool can_wake_up { false }; /**< Safeguard for the condition variable to prevent sporadic thread wake ups. */
    bool keep_alive { true }; /**< A kill switch for the thread when it has been woken up. */
    boost::optional<std::chrono::steady_clock::time_point> next_wake_up_time; /**< Next time point for thread to wake up. */
    /**< A timer thread. Declared last: it starts in the constructor and reads every member above, which are only constructed before it when it comes after them. */
    std::thread timer_thread;
  };

  session_t::deinit_t::~deinit_t() {
#ifdef _WIN32
    platf::vulkan_hdr_bridge::shutdown_cleanup();
#endif
    // 清理事件监听器
    SessionEventListener::deinit();
    
    // 兜底：退出时如果 VDD 仍存在且 vdd_keep_enabled=false，直接销毁
    // 使用 nolog 版本，因为析构时 boost::log 可能已被销毁
    if (!config::video.vdd_keep_enabled) {
      vdd_utils::destroy_vdd_monitor_nolog();
    }
  }

  session_t &
  session_t::get() {
    static session_t session;
    return session;
  }

  std::unique_ptr<session_t::deinit_t>
  session_t::init() {
#ifdef _WIN32
    // Remove a registration left behind by a terminated Sunshine process
    // before recovering display state or accepting a new stream.
    platf::vulkan_hdr_bridge::startup_cleanup();
#endif
    session_t::get().settings.set_filepath(platf::appdata() / "original_display_settings.json");
    
    // 初始化会话事件监听器（用于检测解锁事件）
    SessionEventListener::init();
    
    // The recovery reads the display stack (CCD), and DisplayConfigGetDeviceInfo can block for minutes in the graphics driver, with the web UI not yet
    // bound and no way to read the log. Start-up waits for the recovery a bounded time; a call that does not return runs on by itself and holds the
    // session lock, so a stream that starts later waits behind it instead of changing the display under a recovery that has not finished.
    constexpr std::chrono::seconds recovery_wait { 20 };
    if (!run_bounded([] { session_t::get().restore_state(); }, recovery_wait)) {
      BOOST_LOG(error) << "The display recovery did not finish within " << recovery_wait.count()
                       << " s (the display driver does not answer); the host starts without waiting for it";
    }
    return std::make_unique<deinit_t>();
  }

  void
  session_t::clear_vdd_state() {
    current_device_prep.reset();
    current_vdd_prep.reset();
    current_use_vdd.reset();
    pending_vdd_.reset();
    // 恢复原始的 output_name，避免下一个会话使用已销毁的 VDD 设备 ID
    if (!original_output_name.empty()) {
      config::video.output_name = original_output_name;
      original_output_name.clear();
      BOOST_LOG(debug) << "Restored the original output_name: " << config::video.output_name;
    }
  }

  void
  session_t::cancel_pending_display_retry() {
    ++restore_generation_;
    pending_restore_ = false;
    SessionEventListener::clear_unlock_task();
    timer->setup_timer(nullptr);
  }

  void
  session_t::stop_timer_and_clear_vdd_state() {
    cancel_pending_display_retry();
    clear_vdd_state();
  }

  namespace {
    /**
     * @brief Get client identifier from session.
     * @details Prioritizes client certificate UUID (stored in env) over client_name as it is more stable.
     * @param session The launch session containing client information.
     * @return Client identifier string, or empty string if not available.
     */
    std::string
    get_client_id_from_session(const rtsp_stream::launch_session_t &session) {
      if (!session.client_cert_uuid.empty()) {
        return session.client_cert_uuid;
      }

      // 兼容尚未通过独立字段传递 client_cert_uuid、只写入启动环境的内部调用方。
      if (auto cert_uuid_it = session.env.find("SUNSHINE_CLIENT_CERT_UUID");
        cert_uuid_it != session.env.end()) {
        if (std::string cert_uuid = cert_uuid_it->to_string(); !cert_uuid.empty()) {
          return cert_uuid;
        }
      }

      if (!session.client_name.empty() && session.client_name != "unknown") {
        return session.client_name;
      }

      return {};
    }

    /**
     * @brief Wait for VDD device to be available (active or inactive).
     * @param device_zako Output parameter for the device ID.
     * @param max_attempts Maximum number of retry attempts.
     * @param initial_delay Initial delay between retries.
     * @param max_delay Maximum delay between retries.
     * @return true if device was found (active or inactive), false otherwise.
     */
    bool
    wait_for_vdd_device(std::string &device_zako, int max_attempts,
      std::chrono::milliseconds initial_delay,
      std::chrono::milliseconds max_delay) {
      return vdd_utils::retry_with_backoff(
        [&device_zako]() {
          device_zako = display_device::find_device_by_friendlyname(ZAKO_NAME);
          if (device_zako.empty()) {
            BOOST_LOG(debug) << "VDD device not found by friendly name";
            return false;
          }

          // Device found by friendly name - that's all we need
          // It can be activated later during display configuration
          BOOST_LOG(debug) << "VDD device found: " << device_zako;
          return true;
        },
        { .max_attempts = max_attempts,
          .initial_delay = initial_delay,
          .max_delay = max_delay,
          .context = "Waiting for VDD device availability" });
    }

    bool
    wait_for_vdd_device_departure(int max_attempts,
      std::chrono::milliseconds initial_delay,
      std::chrono::milliseconds max_delay) {
      return vdd_utils::retry_with_backoff(
        []() {
          return display_device::find_device_by_friendlyname(ZAKO_NAME).empty();
        },
        { .max_attempts = max_attempts,
          .initial_delay = initial_delay,
          .max_delay = max_delay,
          .context = "Waiting for VDD monitor departure" });
    }

    /**
     * @brief Attempt to recover VDD device with retries.
     * @param client_id Client identifier for the VDD monitor.
     * @param client_name Client name for getting physical size from config.
     * @param hdr_brightness hdr_brightness_t.
     * @param device_zako Output parameter for the device ID.
     * @return true if recovery succeeded, false otherwise.
     */
    bool
    try_recover_vdd_device(const std::string &client_id, const std::string &client_name, const vdd_utils::hdr_brightness_t &hdr_brightness, std::string &device_zako) {
      constexpr int max_retries = 3;
      const vdd_utils::physical_size_t physical_size = vdd_utils::get_client_physical_size(client_name);

      // 复用模式使用固定标识符，否则使用客户端ID
      const std::string vdd_identifier = config::video.vdd_reuse
        ? "shared_vdd"
        : client_id;

      for (int retry = 1; retry <= max_retries; ++retry) {
        BOOST_LOG(info) << "Starting VDD recovery attempt " << retry << "...";

        if (!vdd_utils::create_vdd_monitor(vdd_identifier, hdr_brightness, physical_size)) {
          BOOST_LOG(error) << "Failed to create the virtual display, attempt " << retry << "/" << max_retries;
          if (retry < max_retries) {
            std::this_thread::sleep_for(std::chrono::seconds(1 << retry));
          }
          continue;
        }

        if (wait_for_vdd_device(device_zako, 5, 233ms, 2000ms)) {
          BOOST_LOG(info) << "VDD device recovered successfully";
          return true;
        }

        BOOST_LOG(error) << "VDD device detection failed, retry " << retry << "/" << max_retries << "...";
        if (retry < max_retries) {
          std::this_thread::sleep_for(std::chrono::seconds(1 << retry));
        }
      }

      return false;
    }

    session_t::configure_result_t
    make_apply_configure_result(settings_t::apply_result_t apply_result) {
      using configure_result_e = session_t::configure_result_t::result_e;
      using apply_result_e = settings_t::apply_result_t::result_e;

      configure_result_e result { configure_result_e::success };
      std::string hint { "Try setting the display, resolution, refresh rate, HDR, and VDD options to Auto, then start the session again." };

      switch (apply_result.result) {
        case apply_result_e::success:
          result = configure_result_e::success;
          hint = {};
          break;
        case apply_result_e::topology_fail:
          result = configure_result_e::topology_fail;
          hint = "Check that the target display or virtual display is available, then set display/VDD options to Auto and try again.";
          break;
        case apply_result_e::primary_display_fail:
          result = configure_result_e::primary_display_fail;
          hint = "Set the target display to Auto or choose a connected display that Windows can make primary.";
          break;
        case apply_result_e::modes_fail:
          result = configure_result_e::modes_fail;
          hint = "Choose a resolution and refresh rate supported by the display, or set resolution and FPS to Auto.";
          break;
        case apply_result_e::hdr_states_fail:
          result = configure_result_e::hdr_states_fail;
          hint = "Disable HDR for this session or make sure the selected display supports the requested HDR mode.";
          break;
        case apply_result_e::color_profile_fail:
          result = configure_result_e::hdr_states_fail;
          hint = "Use the system color profile, or reinstall the selected ICC profile and try again.";
          break;
        case apply_result_e::file_save_fail:
          result = configure_result_e::file_save_fail;
          hint = "Check Sunshine's app data folder permissions and free disk space, then try again.";
          break;
        case apply_result_e::revert_fail:
          result = configure_result_e::revert_fail;
          hint = "Restore Windows display settings manually or reset Sunshine display persistence before retrying.";
          break;
      }

      return { result, apply_result.get_error_message(), hint };
    }

  }  // namespace

  session_t::vdd_stage_result_e
  session_t::apply_vdd_display_stage(const parsed_config_t &config,
    const boost::optional<device_info_map_t> &pre_vdd_devices) {
    if (config.vdd_prep != parsed_config_t::vdd_prep_e::no_operation &&
        !vdd_utils::apply_vdd_prep(config.device_id, config.vdd_prep, pre_vdd_devices)) {
      return vdd_stage_result_e::topology_failed;
    }

    // 仅在 VDD 预期已经激活后检查 Windows 是否已发布目标模式。
    // 锁屏场景会在解锁后执行本阶段；SYSTEM+RDP 不进入本阶段。
    if (config.resolution && config.refresh_rate) {
      const display_mode_t requested_mode {*config.resolution, *config.refresh_rate};
      if (!vdd_utils::wait_for_mode_publication(config.device_id, requested_mode)) {
        BOOST_LOG(error) << "VDD monitor did not publish "
                         << to_string(*config.resolution) << "@" << to_string(*config.refresh_rate);
        return vdd_stage_result_e::modes_failed;
      }
    }

    // 在 settings_t 应用目标 HDR 状态前先重置新准备的显示器。
    // 此处失败不作为最终错误，实际 HDR 操作及结果仍以 settings_t 为准。
    if (config.change_hdr_state && !vdd_utils::set_hdr_state(false)) {
      BOOST_LOG(debug) << "First attempt to set the HDR state failed, waiting for the device to settle before retrying";
      std::this_thread::sleep_for(500ms);
      vdd_utils::set_hdr_state(false);
    }

    return vdd_stage_result_e::ready;
  }

  session_t::configure_result_t
  session_t::configure_display(const config::video_t &config,
    const rtsp_stream::launch_session_t &session,
    bool is_reconfigure) {
    std::lock_guard lock { mutex };
    const bool restore_was_pending = pending_restore_;
    cancel_pending_display_retry();

    // 恢复运行中的应用时可能换成另一个客户端。取消旧的延迟恢复任务，
    // 但在完成模式兼容性判断前保留当前 VDD；仅客户端身份变化不要求重建。
    if (!is_reconfigure) {
      if (const std::string new_client_id = get_client_id_from_session(session);
        !current_vdd_client_id.empty() && !new_client_id.empty() &&
        current_vdd_client_id != new_client_id) {
        BOOST_LOG(info) << "New client is resuming the app; preserving the current VDD while checking the requested mode";
        cancel_pending_display_retry();
      }
    }

    auto parsed_config = make_parsed_config(config, session, is_reconfigure);
    if (!parsed_config) {
      BOOST_LOG(error) << "Failed to parse configuration for the display device settings!";
      restore_state_impl(revert_reason_e::config_cleanup);
      return {
        configure_result_t::result_e::parse_fail,
        "Failed to parse display configuration.",
        "Set display, VDD, resolution, refresh rate, and HDR options to Auto or valid values, then try again."
      };
    }

    // Parsing is side-effect free. From this point on, parsed_config is the
    // single source of truth for whether this session needs VDD preparation.
    const bool rdp_session_active = display_device::w_utils::is_current_session_rdp();
    const bool is_rdp_blocking_vdd = !is_running_as_system_user && rdp_session_active;
    const bool use_vdd = parsed_config->use_vdd.value_or(false);
    const bool should_prepare_vdd = use_vdd && !is_rdp_blocking_vdd;
    const bool is_system_rdp_vdd_session = should_prepare_vdd && is_running_as_system_user && rdp_session_active;
    if (use_vdd && is_rdp_blocking_vdd) {
      BOOST_LOG(info) << "[Display] RDP environment: forcing the RDP virtual display, skipping VDD preparation";
    }

    // A capture preference alone must not require a VDD for a physical target.
    // Keep the hard prerequisite for sessions that actually prepare a VDD.
    if (should_prepare_vdd) {
      const auto vdd_status = vdd_utils::get_vdd_status();
      if (!vdd_status.is_usable()) {
        const bool missing = !vdd_status.installed;
        BOOST_LOG(error) << "VDD was requested, but the ZakoVDD adapter is " << (missing ? "not installed" : "not healthy");
        return {
          missing ? configure_result_t::result_e::vdd_not_installed : configure_result_t::result_e::vdd_unavailable,
          missing ? "The virtual display driver is not installed." : "The virtual display driver is installed but unavailable.",
          missing ?
            "Open Sunshine settings, install the virtual display driver, then try again." :
            "Open Sunshine settings, repair the virtual display driver or restart Windows if requested, then try again."
        };
      }
    }

    const bool vulkan_hdr_bridge_requested =
      should_prepare_vdd && !is_system_rdp_vdd_session &&
      display_prepared_for_hdr(config, session) && config.vdd_vulkan_hdr_bridge;
    const bool will_disable_physical_displays =
      should_prepare_vdd && !is_system_rdp_vdd_session &&
      parsed_config->vdd_prep == parsed_config_t::vdd_prep_e::display_off;

    // 在创建 VDD 可能使 Windows 自动激活显示器、Sunshine 应用目标布局之前保存拓扑。
    boost::optional<active_topology_t> pre_saved_initial_topology = pending_vdd_.initial_topology;
    if (should_prepare_vdd) {
      const bool vdd_already_exists = !display_device::find_device_by_friendlyname(ZAKO_NAME).empty();
      if (will_disable_physical_displays) {
        settings.capture_audio_sink();
      }

      if (restore_was_pending && settings.has_persistent_data()) {
        BOOST_LOG(info) << (vdd_already_exists ?
                              "A restore is still pending and the VDD is still present, keeping the existing initial topology" :
                              "A restore is still pending, keeping the existing initial topology");
        cancel_pending_display_retry();
      }
      else if (vdd_already_exists) {
        BOOST_LOG(debug) << "VDD already exists, skipping initial topology save (topology may be corrupted)";
      }
      else if (!is_system_rdp_vdd_session) {
        pending_vdd_.initial_topology = get_current_topology();
        pre_saved_initial_topology = pending_vdd_.initial_topology;
        BOOST_LOG(debug) << "Pre-saved initial topology before VDD creation: " << to_string(*pre_saved_initial_topology);
      }

      boost::optional<device_info_map_t> captured_pre_vdd_devices;
      const auto prepare_result = prepare_vdd(*parsed_config, session, captured_pre_vdd_devices);
      if (captured_pre_vdd_devices) {
        pending_vdd_.pre_vdd_devices = std::move(*captured_pre_vdd_devices);
      }

      if (prepare_result != vdd_stage_result_e::ready) {
        if (will_disable_physical_displays) {
          settings.release_audio_sink();
        }

        const bool modes_failed = prepare_result == vdd_stage_result_e::modes_failed;
        BOOST_LOG(error) << (modes_failed ?
                              "Failed to update the VDD mode list" :
                              "Failed to prepare the VDD device");
        restore_state_impl(revert_reason_e::config_cleanup);
        return {
          modes_failed ? configure_result_t::result_e::modes_fail : configure_result_t::result_e::vdd_create_failed,
          modes_failed ? "Sunshine could not configure the requested virtual display mode." : "Sunshine could not create the virtual display.",
          modes_failed ?
            "Choose a resolution and refresh rate supported by the virtual display, or set resolution and FPS to Auto." :
            "Repair the virtual display driver in Sunshine settings, then try again."
        };
      }

      // NVHTTP 的短间隔重试可能在 VDD 已创建后再次进入 configure_display。
      // 在 settings_t 持久化状态或会话完成清理前，始终保留第一次创建前的快照。
      pre_saved_initial_topology = pending_vdd_.initial_topology;
    }

    // 保存当前会话的配置模式（可能包含客户端的override）
    current_device_prep = parsed_config->device_prep;
    current_vdd_prep = parsed_config->vdd_prep;
    current_use_vdd = parsed_config->use_vdd;

    if (is_system_rdp_vdd_session) {
      // SYSTEM 服务可以在 RDP 会话中创建 VDD，但此时 Windows 无法提供
      // 可靠的交互式 CCD 拓扑。因此这里不修改拓扑和显示设置，最终由编码器探测
      // 确认 VDD 是否可捕获，避免在持有会话锁时等待一个不会改变处理结果的条件。
      BOOST_LOG(info) << "[Display] SYSTEM RDP session: VDD is ready; skipping topology and display-setting changes";
      pending_vdd_.reset();
      timer->setup_timer(nullptr);
      return {
        configure_result_t::result_e::success,
        {},
        {}
      };
    }

    const bool should_defer_display_settings = settings.is_changing_settings_going_to_fail();
    if (should_defer_display_settings) {
      timer->setup_timer([this, config_copy = *parsed_config, client_name = session.client_name,
                           client_cert_uuid = session.client_cert_uuid,
                           enable_hdr = session.enable_hdr,
                           hdr_target_source = session.hdr_target_source,
                           hdr_capabilities = session.hdr_capabilities,
                           pre_saved_initial_topology,
                           pre_vdd_devices = pending_vdd_.pre_vdd_devices,
                           should_prepare_vdd,
                           vulkan_hdr_bridge_requested]() {
        if (settings.is_changing_settings_going_to_fail()) {
          BOOST_LOG(warning) << "[Display Deferred Retry] CCD access is still unavailable; retrying later";
          return false;
        }

        // 延迟任务不能在会话准备或采集期间重建显示路径。NVHTTP 准备计数覆盖
        // configure_display 返回到 RTSP ticket 发布之间的窗口；ticket 和活跃
        // 会话计数覆盖后续握手及串流生命周期。之后才进入的请求会阻塞在本锁上。
        if (rtsp_stream::session_starting_or_active()) {
          BOOST_LOG(warning) << "[Display Deferred Retry] Active-session guard triggered; skipping display changes and deferring them to the next session start";
          return true;
        }

        if (should_prepare_vdd) {
          const auto vdd_stage_result = apply_vdd_display_stage(config_copy, pre_vdd_devices);
          if (vdd_stage_result == vdd_stage_result_e::modes_failed) {
            BOOST_LOG(warning) << "[Display Deferred Retry] The rebuilt VDD has not published the requested mode yet; retrying later";
            return false;
          }
          if (vdd_stage_result == vdd_stage_result_e::topology_failed) {
            BOOST_LOG(warning) << "[Display Deferred Retry] The VDD topology change is still unavailable; retrying without tearing down the active monitor";
            return false;
          }
        }

        auto retry_session = rtsp_stream::launch_session_t {};
        retry_session.client_name = client_name;
        retry_session.client_cert_uuid = client_cert_uuid;
        retry_session.enable_hdr = enable_hdr;
        retry_session.hdr_target_source = hdr_target_source;
        if (!client_cert_uuid.empty()) {
          retry_session.env["SUNSHINE_CLIENT_CERT_UUID"] = client_cert_uuid;
        }
        retry_session.hdr_capabilities = hdr_capabilities;
        if (!settings.apply_config(config_copy, retry_session, pre_saved_initial_topology)) {
          BOOST_LOG(warning) << "[Display Deferred Retry] Applying display settings failed; stopping retries while allowing the stream to continue";
          // WARNING! After call to the method below, this lambda function is no longer valid!
          // DO NOT access anything from the capture list!
          restore_state_impl(revert_reason_e::config_cleanup);
          return true;
        }
#ifdef _WIN32
        else if (vulkan_hdr_bridge_requested) {
          if (!platf::vulkan_hdr_bridge::enable_for_vdd_hdr_session()) {
            BOOST_LOG(warning) << "Vulkan HDR bridge validation or registration failed; continuing without the workaround";
          }
        }
        else {
          platf::vulkan_hdr_bridge::disable();
        }
#endif
        BOOST_LOG(info) << "[Display Deferred Retry] Display settings applied successfully";
        pending_vdd_.reset();
        return true;
      });

      BOOST_LOG(warning) << "[Display Deferred Retry] CCD access is unavailable; allowing the stream to start and scheduling a display-settings retry";
      return {
        configure_result_t::result_e::deferred_retry,
        "Display settings cannot be changed yet; Sunshine will retry while the stream starts.",
        "Unlock the desktop, make sure Windows display settings are available, and Sunshine will retry automatically."
      };
    }

    // 延迟任务尚未执行时可能收到新的重配置。本次调用已经接管立即应用，
    // 因此必须取消旧回调，避免它随后使用过期配置再次修改显示状态。
    cancel_pending_display_retry();

    if (should_prepare_vdd) {
      const auto vdd_stage_result = apply_vdd_display_stage(*parsed_config, pending_vdd_.pre_vdd_devices);
      if (vdd_stage_result == vdd_stage_result_e::topology_failed) {
        restore_state_impl(revert_reason_e::config_cleanup);
        return {
          configure_result_t::result_e::topology_fail,
          "Sunshine could not apply the requested virtual display topology.",
          "Unlock the desktop, make sure Windows display settings are available, and try again."
        };
      }
      if (vdd_stage_result == vdd_stage_result_e::modes_failed) {
        BOOST_LOG(warning) << "VDD mode publication failed; cleaning up the prepared VDD state";
        restore_state_impl(revert_reason_e::config_cleanup);
        return {
          configure_result_t::result_e::modes_fail,
          "The virtual display did not publish the requested mode.",
          "Choose a resolution and refresh rate supported by the virtual display, or set resolution and FPS to Auto."
        };
      }
    }

    const auto apply_result = settings.apply_config(*parsed_config, session, pre_saved_initial_topology);
    if (apply_result) {
      timer->setup_timer(nullptr);
      pending_vdd_.reset();
#ifdef _WIN32
      if (vulkan_hdr_bridge_requested) {
        if (!platf::vulkan_hdr_bridge::enable_for_vdd_hdr_session()) {
          BOOST_LOG(warning) << "Vulkan HDR bridge validation or registration failed; continuing without the workaround";
        }
      }
      else {
        platf::vulkan_hdr_bridge::disable();
      }
#endif
      return make_apply_configure_result(apply_result);
    }

    auto configure_result = make_apply_configure_result(apply_result);
    if (apply_result.result == settings_t::apply_result_t::result_e::modes_fail ||
        apply_result.result == settings_t::apply_result_t::result_e::hdr_states_fail) {
      configure_result.cleanup_on_failure = true;
      BOOST_LOG(warning) << "Display mode/HDR configuration failed; deferring cleanup so startup can probe the current display state";
      return configure_result;
    }

    restore_state_impl(revert_reason_e::config_cleanup);
    return configure_result;
  }

  bool
  session_t::create_vdd_monitor(const std::string &client_name) {
    const vdd_utils::physical_size_t physical_size = vdd_utils::get_client_physical_size(client_name);
    // 复用模式使用固定标识符，否则使用客户端名称
    const std::string vdd_identifier = config::video.vdd_reuse
      ? "shared_vdd"
      : client_name;
    return vdd_utils::create_vdd_monitor(vdd_identifier, vdd_utils::hdr_brightness_t { 1000.0f, 0.001f, 1000.0f }, physical_size);
  }

  bool
  session_t::create_vdd_monitor_noninteractive() {
    return vdd_utils::create_vdd_monitor_noninteractive();
  }

  bool
  session_t::destroy_vdd_monitor() {
    current_vdd_client_id.clear();
    current_vdd_hdr_brightness.reset();
    return vdd_utils::destroy_vdd_monitor();
  }

  bool
  session_t::is_display_on() {
    return vdd_utils::is_display_on();
  }

  bool
  session_t::toggle_display_power() {
    return vdd_utils::toggle_display_power();
  }

  session_t::vdd_mode_update_e
  session_t::update_vdd_resolution(const parsed_config_t &config,
    const vdd_utils::VddSettings &vdd_settings,
    const std::string &vdd_device_id) {
    if (!config.resolution || !config.refresh_rate) {
      BOOST_LOG(debug) << "VDD session mode update skipped: resolution or refresh rate is not set";
      return vdd_mode_update_e::failed;
    }

    const auto new_setting = to_string(*config.resolution) + "@" + to_string(*config.refresh_rate);

    const auto setmodes_result = vdd_utils::set_vdd_session_mode(config, vdd_settings);
    switch (setmodes_result) {
      case vdd_utils::set_vdd_result::ok: {
        BOOST_LOG(info) << "VDD session mode list updated (not written to XML): " << new_setting;
        const display_mode_t requested_mode {*config.resolution, *config.refresh_rate};
        const bool mode_advertised =
          !vdd_device_id.empty() && vdd_utils::is_mode_advertised(vdd_device_id, requested_mode);
        if (vdd_device_id.empty() || mode_advertised) {
          // A monitor created below will publish both monitor and target mode
          // lists from the new in-memory settings. An existing monitor can
          // switch live when Windows already exposes the requested mode.
          if (!vdd_device_id.empty()) {
            BOOST_LOG(debug) << "VDD monitor already advertises " << new_setting << "; live mode switch is safe";
          }
          return vdd_mode_update_e::ready;
        }

        // IddCxMonitorUpdateModes2 refreshes target modes, but a live console
        // monitor can retain its old monitor-description modes. Recreate only
        // this monitor so Windows republishes the complete intersection and
        // builds a correctly sized swapchain producer.
        BOOST_LOG(info) << "VDD monitor does not advertise " << new_setting
                        << "; recreating the monitor through IOCTL";
        return vdd_mode_update_e::recreate_monitor;
      }
      case vdd_utils::set_vdd_result::failed:
        BOOST_LOG(error) << "VDD SETMODES IOCTL failed for " << new_setting;
        return vdd_mode_update_e::failed;
      case vdd_utils::set_vdd_result::invalid_config:
        BOOST_LOG(error) << "VDD session mode is invalid: " << new_setting;
        return vdd_mode_update_e::failed;
      case vdd_utils::set_vdd_result::interface_missing:
        BOOST_LOG(error) << "VDD SETMODES IOCTL is unavailable; install a current ZakoVDD build";
        return vdd_mode_update_e::failed;
    }

    return vdd_mode_update_e::failed;
  }

  session_t::vdd_stage_result_e
  session_t::prepare_vdd(parsed_config_t &config, const rtsp_stream::launch_session_t &session, boost::optional<device_info_map_t> &pre_vdd_devices) {
    pre_vdd_devices.reset();

    const std::string current_client_id = get_client_id_from_session(session);
    const vdd_utils::hdr_brightness_t hdr_brightness {
      session.hdr_capabilities.max_nits,
      session.hdr_capabilities.min_nits,
      session.hdr_capabilities.max_full_frame_nits
    };
    BOOST_LOG(info) << "VDD HDR luminance source: " << hdr::to_string(session.hdr_target_source)
                    << " [max=" << hdr_brightness.max_nits
                    << ", min=" << hdr_brightness.min_nits
                    << ", max-full-frame=" << hdr_brightness.max_full_nits << "]";
    const vdd_utils::physical_size_t physical_size = vdd_utils::get_client_physical_size(session.client_name);

    if (config::video.capture == "vdd") {
      bool hardware_cursor_changed = false;
      if (vdd_utils::ensure_hardware_cursor_enabled_for_capture(&hardware_cursor_changed)) {
        if (hardware_cursor_changed) {
          BOOST_LOG(info) << "VDD hardware cursor export enabled; waiting for one-time driver reload";
          std::this_thread::sleep_for(1200ms);
        }
      }
      else {
        BOOST_LOG(warning) << "Failed to enable VDD hardware cursor export; cursor overlay and local synchronization may be unavailable";
      }
    }

    auto device_zako = display_device::find_device_by_friendlyname(ZAKO_NAME);

    std::string rebuild_old_vdd_id;
    const bool client_changed = !current_vdd_client_id.empty() &&
                                !current_client_id.empty() &&
                                current_vdd_client_id != current_client_id;
    const bool hdr_capabilities_changed = !current_vdd_hdr_brightness ||
                                          !current_vdd_hdr_brightness->nearly_equal(hdr_brightness);

    // An existing VDD must be rebuilt when its advertised HDR capabilities no
    // longer match this session. A shared VDD may otherwise be reused across
    // clients when the effective capabilities are identical.
    if (!device_zako.empty() && (client_changed || hdr_capabilities_changed)) {
      const bool reuse_vdd = config::video.vdd_reuse;

      if (reuse_vdd && !hdr_capabilities_changed) {
        BOOST_LOG(info) << "Shared VDD mode, reusing the existing VDD (client: " << current_vdd_client_id << " -> " << current_client_id << ")";
        current_vdd_client_id = current_client_id;
      }
      else {
        BOOST_LOG(info) << "Rebuilding VDD to refresh session identity or HDR luminance capabilities"
                        << " (client: " << current_vdd_client_id << " -> " << current_client_id
                        << ", HDR capabilities changed: " << hdr_capabilities_changed << ")";
        const auto old_vdd_id = device_zako;
        destroy_vdd_monitor();
        device_zako.clear();
        rebuild_old_vdd_id = old_vdd_id;

        if (!config::video.vdd_keep_enabled) {
          BOOST_LOG(debug) << "Removing the VDD from the initial topology: " << old_vdd_id;
          settings.remove_vdd_from_initial_topology(old_vdd_id);
        }

        std::this_thread::sleep_for(500ms);
      }
    }

    std::string mode_rebuild_old_vdd_id;
    // Update VDD resolution configuration
    if (auto vdd_settings = vdd_utils::prepare_vdd_settings(config);
      config.resolution && config.refresh_rate) {
      const auto mode_update = update_vdd_resolution(config, vdd_settings, device_zako);
      if (mode_update == vdd_mode_update_e::failed) {
        return vdd_stage_result_e::modes_failed;
      }

      if (mode_update == vdd_mode_update_e::recreate_monitor) {
        mode_rebuild_old_vdd_id = device_zako;
        if (!vdd_utils::destroy_vdd_monitor()) {
          BOOST_LOG(error) << "Failed to destroy the VDD monitor for an IOCTL mode-list rebuild";
          return vdd_stage_result_e::create_failed;
        }
        if (!wait_for_vdd_device_departure(5, 100ms, 1000ms)) {
          // The driver has already removed its monitor object synchronously.
          // Continue with recreation so a delayed Windows device-interface
          // update cannot leave a headless host without a recovery attempt.
          BOOST_LOG(warning) << "VDD monitor departure is not visible yet; continuing the IOCTL rebuild";
        }
        device_zako.clear();
      }
    }

    // Create VDD device if not present
    if (device_zako.empty()) {
      // 在创建 VDD 之前捕获物理显示器快照
      // 此时无 VDD 存在（新建 or 重建后已销毁），物理屏应处于正常状态
      pre_vdd_devices = display_device::enum_available_devices();
      BOOST_LOG(info) << "Saved the pre-VDD device list: " << display_device::to_string(*pre_vdd_devices);

      BOOST_LOG(info) << "Creating the virtual display...";
      // 共享模式使用固定标识符；独立模式则使用当前客户端标识符创建显示器。
      const std::string vdd_identifier = config::video.vdd_reuse ? "shared_vdd" : current_client_id;
      if (!vdd_utils::create_vdd_monitor(vdd_identifier, hdr_brightness, physical_size)) {
        BOOST_LOG(error) << "VDD monitor creation command failed";
        return vdd_stage_result_e::create_failed;
      }
      std::this_thread::sleep_for(200ms);
    }

    // Wait for device to be ready
    if (!wait_for_vdd_device(device_zako, 5, 200ms, 1000ms)) {
      // 优先走 IOCTL DESTROY/CREATE 干净路径：driver 内部会调
      // IddCxMonitorDeparture，PnP 数据库里不会留 phantom monitor。
      // 历史上这里曾用 vdd_utils::disable_enable_vdd()，等同于 DevManView
      // /disable_enable 强拔 adapter，会留 CM_PROB_PHANTOM monitor，下一次
      // CREATEMONITOR 用新 GUID 会与 phantom 同 HardwareId 冲突，监视器永远attach 不上。
      BOOST_LOG(error) << "VDD device initialization failed, attempting recovery via IOCTL DESTROY+CREATE";
      vdd_utils::destroy_vdd_monitor();
      std::this_thread::sleep_for(500ms);

      if (!try_recover_vdd_device(current_client_id, session.client_name, hdr_brightness, device_zako)) {
        BOOST_LOG(error) << "VDD device initialization ultimately failed";

        // last-resort：只有 IOCTL 通路彻底死掉才动 adapter，因为
        // disable_enable_vdd() 必然会留 phantom monitor（清理需要 SetupAPI
        // 工具函数，留作后续 PR）。
        if (!vdd_ioctl::ping()) {
          BOOST_LOG(warning) << "VDD IOCTL ping failed, the driver may be dead; falling back to a last-resort adapter disable/enable (note: this leaves a phantom monitor)";
          vdd_utils::disable_enable_vdd();
        }
        else {
          BOOST_LOG(warning) << "VDD IOCTL is still responsive, skipping disable/enable to avoid creating a phantom monitor";
        }
        return vdd_stage_result_e::create_failed;
      }
    }

    if (device_zako.empty()) {
      return vdd_stage_result_e::create_failed;
    }

    if (!mode_rebuild_old_vdd_id.empty() && mode_rebuild_old_vdd_id != device_zako) {
      BOOST_LOG(info) << "Replacing VDD ID after mode-list rebuild: "
                      << mode_rebuild_old_vdd_id << " -> " << device_zako;
      settings.replace_vdd_id(mode_rebuild_old_vdd_id, device_zako);
    }

    if (!rebuild_old_vdd_id.empty() && rebuild_old_vdd_id != device_zako) {
      BOOST_LOG(info) << "Replacing VDD ID after client or HDR capability rebuild: "
                      << rebuild_old_vdd_id << " -> " << device_zako;
      settings.replace_vdd_id(rebuild_old_vdd_id, device_zako);
    }

    if (original_output_name.empty()) {
      original_output_name = config::video.output_name;
      BOOST_LOG(debug) << "Saved the original output_name: " << original_output_name;
    }

    // Update configuration and state
    config.device_id = device_zako;
    config::video.output_name = device_zako;
    current_vdd_client_id = current_client_id;
    current_vdd_hdr_brightness = hdr_brightness;
    BOOST_LOG(info) << "Successfully configured VDD device: " << device_zako;

    return vdd_stage_result_e::ready;
  }

  void
  session_t::restore_state() {
    std::lock_guard lock { mutex };
    restore_state_impl();
  }

  void
  session_t::reset_persistence() {
    std::lock_guard lock { mutex };
    settings.reset_persistence();
    stop_timer_and_clear_vdd_state();
    current_vdd_client_id.clear();
  }

  bool
  session_t::refresh_displays() {
    std::lock_guard lock { mutex };

    const auto devices { display_device::enum_available_devices() };
    if (devices.empty()) {
      BOOST_LOG(error) << "refresh_displays: no display devices are connected, there is nothing to enable";
      return false;
    }

    // Built from the live device list on purpose. This is the user's manual escape hatch, so it
    // must not go through the persisted "initial" topology - that is exactly the value that is
    // suspected to be stale or wrong when somebody reaches for this method.
    active_topology_t extended_topology;
    extended_topology.reserve(devices.size());
    for (const auto &[device_id, device_info] : devices) {
      extended_topology.push_back({ device_id });
    }

    BOOST_LOG(info) << "refresh_displays: enabling all " << devices.size()
                    << " connected display(s) as an extended desktop: " << to_string(extended_topology);

    if (!is_topology_valid(extended_topology)) {
      BOOST_LOG(error) << "refresh_displays: Windows rejected the all-displays topology as invalid, leaving the desktop untouched";
      return false;
    }

    if (is_topology_the_same(get_current_topology(), extended_topology)) {
      BOOST_LOG(info) << "refresh_displays: the desktop already spans every connected display, no topology change needed";
    }
    else if (!set_topology(extended_topology)) {
      BOOST_LOG(error) << "refresh_displays: failed to enable every connected display";
    }

    // Verify against what the OS actually ended up with rather than trusting the call above.
    const auto applied_topology { get_current_topology() };
    std::unordered_set<std::string> active_ids;
    for (const auto &group : applied_topology) {
      active_ids.insert(group.begin(), group.end());
    }

    bool all_active { true };
    for (const auto &[device_id, device_info] : devices) {
      if (!active_ids.contains(device_id)) {
        BOOST_LOG(warning) << "refresh_displays: display " << device_id
                           << " (" << device_info.friendly_name << ") is still not part of the desktop";
        all_active = false;
      }
    }

    // Drop the saved state either way: it is the stale reduced topology that a later restore
    // would otherwise re-apply, undoing what the user just asked for.
    if (settings.has_persistent_data()) {
      BOOST_LOG(info) << "refresh_displays: discarding the saved original display settings so a later restore cannot re-apply them";
    }
    settings.reset_persistence();
    stop_timer_and_clear_vdd_state();
    current_vdd_client_id.clear();

    BOOST_LOG(info) << "refresh_displays: finished, the desktop "
                    << (all_active ? "now spans every connected display" : "does NOT span every connected display");
    return all_active;
  }

  void
  session_t::restore_state_impl(revert_reason_e reason) {
    // Cancel deferred application before starting restoration. Otherwise a timer
    // can disable monitors again after the client has already disconnected.
    cancel_pending_display_retry();
#ifdef _WIN32
    // Stop exposing the implicit layer before changing HDR state or removing
    // the VDD. The layer itself is pass-through, but registration must remain
    // scoped to the stream that requested HDR on a Zako display.
    platf::vulkan_hdr_bridge::disable();
#endif
    // 统一的VDD清理逻辑（在恢复拓扑之前执行，不需要CCD API，锁屏时也可以执行）
    const auto vdd_id = display_device::find_device_by_friendlyname(ZAKO_NAME);

    // 常驻模式：只影响 VDD 是否销毁，不影响拓扑恢复
    const bool is_keep_enabled = config::video.vdd_keep_enabled;

    // 如果没有会话配置过（current_use_vdd 为 nullopt），说明：
    // 1. 程序刚启动进行崩溃恢复（init() 调用）
    // 2. 或者上一次会话已经正常结束且清理了状态
    // 此时不需要恢复拓扑（没有拓扑被修改过），只需要清理可能残留的 VDD
    if (!current_use_vdd.has_value()) {
      // current_use_vdd only lives in memory, so it is ALWAYS empty on a fresh process and can
      // never tell us whether a restore is owed. The durable evidence is the persistence file:
      // if it is still on disk, a previous run modified the display state and never reverted it
      // (crash, kill, power loss, sleep, service restart), and that revert has to happen now.
      // has_persistent_data() alone is useless here: the in-memory copy is only populated by
      // apply_config/revert_settings, so on a fresh process it is always empty and the leftover
      // file was never even consulted. revert_settings() loads it from disk on demand.
      const bool leftover_state_owed = settings.has_persistent_data() || settings.has_persistent_data_on_disk();
      BOOST_LOG(info) << "No in-memory session config (current_use_vdd=nullopt); leftover persisted display state: "
                      << (leftover_state_owed ? "yes, a restore is owed" : "no, nothing to restore");

      if (!vdd_id.empty() && !is_keep_enabled) {
        if (leftover_state_owed) {
          BOOST_LOG(info) << "Not in persistent mode, destroying the leftover VDD";
        }
        else {
          BOOST_LOG(info) << "Detected an unexpectedly leftover VDD (no persistent_data), cleaning it up";
        }
        destroy_vdd_monitor();
        std::this_thread::sleep_for(1000ms);
      }

      if (leftover_state_owed) {
        // Use the same revert path as the end-of-session restore so the topology, the display
        // modes, the HDR states and the primary display all come back - not just the topology.
        BOOST_LOG(info) << "Restoring the display state left behind by a previous Sunshine run";
        finalize_settings_revert(reason);
      }

      // 无头主机自动创建检查
      if (reason == revert_reason_e::stream_ended && config::video.vdd_headless_create_enabled) {
        auto devices = display_device::enum_available_devices();
        if (devices.empty()) {
          BOOST_LOG(info) << "Headless host detected: no display devices found, creating the virtual display automatically";
          create_vdd_monitor("");
          constexpr int max_attempts = 5;
          constexpr auto wait_time = std::chrono::milliseconds(233);
          for (int i = 0; i < max_attempts && !is_display_on(); ++i) {
            std::this_thread::sleep_for(wait_time);
          }
        }
      }

      if (!leftover_state_owed) {
        // Nothing was owed, so nothing can be pending - this is the genuine
        // "clean shutdown, nothing to restore" case.
        stop_timer_and_clear_vdd_state();
      }
      return;
    }

    // 以下逻辑仅在有会话配置时执行（current_use_vdd 有值）
    const bool is_vdd_mode = *current_use_vdd;

    // 获取当前有效的配置模式
    // VDD模式：从统一值映射到 vdd_prep
    // 普通模式：从统一值映射到 device_prep
    const auto display_prep = current_device_prep.value_or(
      static_cast<parsed_config_t::device_prep_e>(config::video.display_device_prep)
    );
    const auto vdd_prep = current_vdd_prep.value_or(
      parsed_config_t::to_vdd_prep(display_prep)
    );
    const auto device_prep = is_vdd_mode
      ? display_prep
      : parsed_config_t::to_physical_device_prep(display_prep);
    
    // 判断是否是无操作模式（会话配置了 no_operation，意味着拓扑从未被修改过）
    // VDD模式看 vdd_prep，普通模式看 device_prep
    const bool is_no_operation = is_vdd_mode 
      ? (vdd_prep == parsed_config_t::vdd_prep_e::no_operation)
      : (device_prep == parsed_config_t::device_prep_e::no_operation);

    // 检查 apply_config 是否曾成功执行（persistent_data 是否存在）
    const bool has_persistent = settings.has_persistent_data();

    BOOST_LOG(info) << "restore_state_impl decision inputs:"
                    << " is_vdd_mode=" << is_vdd_mode
                    << " vdd_prep=" << static_cast<int>(vdd_prep)
                    << " device_prep=" << static_cast<int>(device_prep)
                    << " is_no_operation=" << is_no_operation
                    << " has_persistent=" << has_persistent;

    // 立即执行完整 restore
    // VDD 销毁逻辑
    if (!vdd_id.empty()) {
      bool should_destroy = false;
      
      // 判断1：常驻模式 - 保留VDD
      if (is_keep_enabled) {
        BOOST_LOG(info) << "Persistent mode, keeping the VDD";
      }
      // 判断2：非常驻模式 - 销毁VDD（无论是否是无操作模式）
      else if (has_persistent) {
        BOOST_LOG(info) << "Not in persistent mode, destroying the VDD";
        should_destroy = true;
      }
      // 判断3：无persistent_data - apply_config 从未执行成功（如锁屏中退出串流）
      else {
        BOOST_LOG(info) << "apply_config never ran (no persistent_data), destroying the VDD and skipping topology restore";
        should_destroy = true;
      }

      // Headless host protection: only active when headless mode (vdd_headless_create_enabled) is on.
      // If teardown would leave the host headless (VDD is the only display), skip it to avoid a
      // pointless destroy and recreate cycle (device ID changes invalidate persistent_data).
      if (should_destroy && config::video.vdd_headless_create_enabled) {
        auto devices = display_device::enum_available_devices();
        bool only_vdd = (devices.size() == 1 && devices.count(vdd_id));
        if (only_vdd || devices.empty()) {
          BOOST_LOG(info) << "Headless host detected: the VDD is the only display device, skipping teardown";
          should_destroy = false;
        }
      }

      if (should_destroy) {
        destroy_vdd_monitor();
        std::this_thread::sleep_for(1000ms);
      }
    }

    // 如果 apply_config 从未执行成功，拓扑从未被修改过，不需要恢复
    if (!has_persistent) {
      BOOST_LOG(info) << "apply_config never completed successfully, skipping topology restore";
      settings.release_audio_sink();
      stop_timer_and_clear_vdd_state();
      return;
    }

    finalize_settings_revert(reason);
  }

  void
  session_t::finalize_settings_revert(revert_reason_e reason) {
    // 添加诊断日志
    const bool settings_will_fail = settings.is_changing_settings_going_to_fail();
    BOOST_LOG(info) << "Checking if reverting settings will fail: " << settings_will_fail;

    // VDD生命周期已在上面的逻辑中决定（销毁或保留），通知revert_settings不要再处理VDD销毁
    const bool vdd_already_handled = true;

    if (!settings_will_fail && settings.revert_settings(reason, vdd_already_handled)) {
      BOOST_LOG(info) << "Display settings were restored";
      stop_timer_and_clear_vdd_state();
    }
    else {
      // 无法立即恢复，添加任务到解锁队列
      BOOST_LOG(warning) << "Unable to restore the display settings right now";

      // 设置待恢复标志
      pending_restore_ = true;
      start_polling_restore(reason);
      const auto generation = restore_generation_;

      // 添加恢复任务（自动处理锁屏检查和立即执行）
      // SessionEventListener dispatches this task on the next session unlock, console
      // connect, logon, resume from suspend, display change or monitor device change, so a
      // restore that cannot run now (locked console, sleeping machine) is retried instead of
      // being lost.
      SessionEventListener::add_unlock_task([this, reason, generation]() {
        // Keep the check and the display write atomic with respect to reconnects.
        std::lock_guard lock { mutex };
        if (!pending_restore_ || generation != restore_generation_) {
          return;
        }

        if (settings.is_changing_settings_going_to_fail()) {
          return;
        }

        // 执行恢复
        auto result = settings.revert_settings(reason, true);
        BOOST_LOG(info) << "Display settings restore " << (result ? "succeeded" : "failed");

        if (result) {
          stop_timer_and_clear_vdd_state();
        }
      });
    }
  }

  void
  session_t::start_polling_restore(revert_reason_e reason) {
    polling_retry_count_.store(0, boost::memory_order_relaxed);  // 重置计数器

    // `locked_polls` only counts the polls that were skipped because of a locked session,
    // so that the log below can be throttled without touching the real retry budget.
    timer->setup_timer([this, reason, locked_polls = 0]() mutable {
      // 检查是否还需要恢复
      if (!pending_restore_) {
        BOOST_LOG(debug) << "Restore was cancelled, skipping";
        return true;
      }

      // A locked console session refuses every display change by design
      // (see settings_t::is_changing_settings_going_to_fail), so spending the retry budget
      // on it would abandon the restore while the host still sits on the streaming
      // topology - in VDD mode possibly with every physical monitor disabled. Keep the
      // restore armed and keep polling instead; the very next poll after
      // WTS_SESSION_UNLOCK (or a console connect / resume) will go through.
      if (w_utils::is_user_session_locked()) {
        if ((locked_polls % 12) == 0) {
          BOOST_LOG(info) << "Session is locked, keeping the pending display restore armed";
        }
        ++locked_polls;
        return false;
      }
      locked_polls = 0;

      if (settings.is_changing_settings_going_to_fail()) {
        const int current_count = polling_retry_count_.fetch_add(1, boost::memory_order_relaxed) + 1;
        if (current_count == 1 || current_count % 12 == 0) {
          BOOST_LOG(warning) << "Waiting for Windows display access; the display restore remains pending";
        }
        return false;
      }

      // VDD生命周期已由restore_state_impl决定，跳过revert_settings中的VDD销毁
      auto result = settings.revert_settings(reason, true);
      if (!result) {
        const int current_count = polling_retry_count_.fetch_add(1, boost::memory_order_relaxed) + 1;
        if (current_count == 1 || current_count % 12 == 0) {
          BOOST_LOG(warning) << "Display restoration failed; retaining the saved state and retrying";
        }
        return false;
      }
      BOOST_LOG(info) << "Display settings were restored by the retry timer";
      pending_restore_ = false;
      clear_vdd_state();
      return true;
    });
  }

  session_t::session_t():
      timer { std::make_unique<StateRetryTimer>(mutex) } {
  }
}  // namespace display_device
