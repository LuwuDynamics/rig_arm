#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "application.h"
#include "audio_service.h"
#include "ble_remote_control.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "event_reporter.h"
#include "esp32_camera.h"
#include "ik.h"
// #include "camera_web_server.h"  // TODO: Migrate camera web server if needed
// #include "lulu_ble.h"  // 暂时屏蔽，启用 BluFi 配网
#include "assets/lang_config.h"
#include "board_config.h"

#include "display/emote_display.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <wifi_manager.h>
#include <esp_log.h>
#include <cJSON.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <driver/spi_common.h>
#include <driver/uart.h>
#include <driver/gpio.h>
#include <nvs_flash.h>
#include <esp_flash.h>
#include <esp_random.h>

#include "esp_lcd_gc9a01.h"
#include "robot.h"
#include "robot_action.h"
#include "idle_motion.h"
#include "imu.h"

#define TAG "ARM"

// 长按重置 NVS 的时间阈值（毫秒）
static constexpr int kLongPressResetMs = 3000;
static constexpr int kLongPressShowEmotionMs = 1000;  // 长按1秒后显示表情

// 触摸传感器长按重置阈值：按住 10 秒 → 进入标定模式（进度圈每秒 1 段，共 10 段）
static constexpr bool kTouchButtonActiveHigh = false;
static constexpr int kTouchResetWarningMs = 2000;
static constexpr int kTouchLongPressResetMs = 10000;      // 长按满 10 秒触发重置
static constexpr int kTouchProgressSegments = 10;         // 进度圈段数（= 秒数）

// ARM 专属启动音效
extern const char arm_startup_ogg_start[] asm("_binary_arm_startup_ogg_start");
extern const char arm_startup_ogg_end[]   asm("_binary_arm_startup_ogg_end");
static const std::string_view ARM_STARTUP_SOUND {
    static_cast<const char*>(arm_startup_ogg_start),
    static_cast<size_t>(arm_startup_ogg_end - arm_startup_ogg_start)
};

class ArmBoard : public WifiBoard {
private:
    Button boot_button_;
    Button touch_button_;
    emote::EmoteDisplay* display_ = nullptr;  // AAF动画显示
    std::unique_ptr<Esp32Camera> camera_;
    TaskHandle_t robot_task_handle_ = nullptr;
    TaskHandle_t motor_rx_task_handle_ = nullptr;
    int64_t button_press_start_time_ = 0;  // boot按键按下时间戳
    esp_timer_handle_t long_press_timer_ = nullptr;  // boot按键长按检测定时器
    bool nvs_reset_emotion_shown_ = false;  // boot按键是否已显示 nvs_reset 表情
    enum class TouchAction { Ignore, Normal, ConfirmCalibration };
    TouchAction touch_action_ = TouchAction::Ignore;
    DeviceState touch_chat_state_ = kDeviceStateUnknown;
    bool touch_ignore_until_release_ = false;
    std::atomic<uint32_t> touch_press_id_{0};
    std::atomic<bool> touch_reset_pending_{false};
    std::atomic<bool> touch_nod_running_{false};
    TaskHandle_t touch_progress_task_ = nullptr;

    // 开机舵机自检结果：bit0~bit4 对应 ID 1~5
    bool servo_check_ok_ = true;       // 5 路齐全且无重复
    uint8_t servo_missing_mask_ = 0;   // 没回应的 ID
    uint8_t servo_dup_mask_ = 0;       // 回应次数异常（怀疑 ID 重复）的 ID

    void InitializeUart() {
        uart_config_t uart_cfg = {
            .baud_rate = 500000,
            .data_bits = UART_DATA_8_BITS,
            .parity = UART_PARITY_DISABLE,
            .stop_bits = UART_STOP_BITS_1,
            .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        };
        uart_driver_install(UART_NUM_2, 1024, 1024, 0, NULL, 0);
        uart_param_config(UART_NUM_2, &uart_cfg);
        uart_set_pin(UART_NUM_2, MOTOR_UART_TX_PIN, MOTOR_UART_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }

    void InitializeLaser() {
        // esp_rom_gpio_pad_select_gpio(LASER_GPIO);
        // gpio_reset_pin(LASER_GPIO);
        // gpio_config_t io_conf = {
        //     .pin_bit_mask = (1ULL << LASER_GPIO),
        //     .mode = GPIO_MODE_OUTPUT,
        //     .pull_up_en = GPIO_PULLUP_DISABLE,
        //     .pull_down_en = GPIO_PULLDOWN_DISABLE,
        //     .intr_type = GPIO_INTR_DISABLE,
        // };
        // gpio_config(&io_conf);
    }

    void InitializeBootButton() {
        esp_rom_gpio_pad_select_gpio(GPIO_NUM_0);
        gpio_reset_pin(GPIO_NUM_0);
        gpio_config_t io_conf = {
            .pin_bit_mask = (1ULL << GPIO_NUM_0),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&io_conf));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeLcdDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGI(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = 80 * 1000 * 1000;  // 80MHz SPI
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        ESP_LOGI(TAG, "Install GC9A01 LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
        // 使用默认GC9A01初始化，不使用自定义gc9107命令
        ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(panel_io, &panel_config, &panel));
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);  // 打开显示

        // 使用 EmoteDisplay 播放 AAF 动画
        display_ = new emote::EmoteDisplay(panel, panel_io, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        ESP_LOGI(TAG, "Using EmoteDisplay for AAF animations");
    }

    using CameraClock = std::chrono::steady_clock;

    static std::unique_ptr<Esp32Camera> ProbeCamera(CameraClock::time_point deadline) {
        camera_config_t camera_config = {
            .pin_pwdn = CAMERA_PIN_PWDN,
            .pin_reset = CAMERA_PIN_RESET,
            .pin_xclk = CAMERA_PIN_XCLK,
            .pin_sccb_sda = CAMERA_PIN_SIOD,
            .pin_sccb_scl = CAMERA_PIN_SIOC,
            .pin_d7 = CAMERA_PIN_D7,
            .pin_d6 = CAMERA_PIN_D6,
            .pin_d5 = CAMERA_PIN_D5,
            .pin_d4 = CAMERA_PIN_D4,
            .pin_d3 = CAMERA_PIN_D3,
            .pin_d2 = CAMERA_PIN_D2,
            .pin_d1 = CAMERA_PIN_D1,
            .pin_d0 = CAMERA_PIN_D0,
            .pin_vsync = CAMERA_PIN_VSYNC,
            .pin_href = CAMERA_PIN_HREF,
            .pin_pclk = CAMERA_PIN_PCLK,
            .xclk_freq_hz = XCLK_FREQ_HZ,
            .ledc_timer = LEDC_TIMER_0,
            .ledc_channel = LEDC_CHANNEL_0,
            .pixel_format = PIXFORMAT_RGB565,
            .frame_size = FRAMESIZE_240X240,
            .jpeg_quality = 12,
            .fb_count = 2,
            .fb_location = CAMERA_FB_IN_PSRAM,
            .grab_mode = CAMERA_GRAB_LATEST,  // 始终获取最新帧
            .sccb_i2c_port = 1,  // 摄像头用GPIO 4/5，IMU用GPIO 48/14，必须用不同端口
        };

        constexpr int kMaxAttempts = 3;
        constexpr int kRetryDelayMs = 300;
        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
            if (CameraClock::now() >= deadline) {
                return nullptr;
            }
            auto camera = std::make_unique<Esp32Camera>(camera_config);
            if (CameraClock::now() >= deadline) {
                return nullptr;
            }
            if (auto* sensor = esp_camera_sensor_get()) {
                sensor->set_hmirror(sensor, 1);
                sensor->set_vflip(sensor, 1);
                if (CameraClock::now() >= deadline) {
                    return nullptr;
                }
                if (attempt > 1) {
                    ESP_LOGW(TAG, "Camera recovered on attempt %d, sensor PID: 0x%x", attempt, sensor->id.PID);
                } else {
                    ESP_LOGI(TAG, "Camera initialized successfully, sensor PID: 0x%x", sensor->id.PID);
                }
                return camera;
            }
            if (attempt < kMaxAttempts) {
                ESP_LOGW(TAG, "Camera init attempt %d/%d failed, retrying in %d ms", attempt, kMaxAttempts, kRetryDelayMs);
                vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
            }
        }
        ESP_LOGW(TAG, "Camera initialization failed after %d attempts, camera tools will not be available", kMaxAttempts);
        return nullptr;
    }

    void InitializeCamera() {
        if (esp_camera_sensor_get() != nullptr) {
            ESP_LOGW(TAG, "Camera sensor already initialized");
            return;
        }

        // A single synchronous SCCB probe can outlast the entire startup budget.
        const auto deadline = CameraClock::now() + std::chrono::seconds(10);
        using CameraTask = std::packaged_task<std::unique_ptr<Esp32Camera>()>;
        auto* task = new CameraTask([deadline] { return ProbeCamera(deadline); });
        auto result = task->get_future();
        if (xTaskCreate([](void* arg) {
                auto* task = static_cast<CameraTask*>(arg);
                (*task)();
                delete task;
                vTaskDelete(nullptr);
            }, "camera_probe", 8192, task, tskIDLE_PRIORITY + 1, nullptr) != pdPASS) {
            delete task;
            ESP_LOGW(TAG, "Cannot start camera probe, continuing startup");
            return;
        }

        // Only the boot task publishes the camera. A late result is released by the worker.
        if (result.wait_until(deadline) == std::future_status::ready) {
            camera_ = result.get();
            if (camera_ || CameraClock::now() < deadline) {
                return;
            }
        }
        ESP_LOGW(TAG, "Camera initialization timed out after 10 s, continuing startup");
    }

    void SetAngle(float a1, float a2, float a3, float a4, float a5, int t) {
        control_mode = 1;
        angle1 = a1;
        angle2 = a2;
        angle3 = a3;
        angle4 = a4;
        angle5 = a5;
        if (t > 0) {
            vTaskDelay(pdMS_TO_TICKS(t));
        }
    }

    // ---- 触摸长按进度圈：10 段，每秒点亮一段 ----

    void ShowTouchProgress(int step, int total) {
        if (display_ != nullptr) {
            display_->ShowProgressRing(step, total);
        }
    }

    static bool CanResetFromTouch() {
        return calibrate_mode == 0 &&
               Application::GetInstance().GetDeviceState() != kDeviceStateUpgrading;
    }

    bool IsTouchHeld(uint32_t press_id) const {
        return touch_press_id_ == press_id && !touch_reset_pending_ &&
               gpio_get_level(TOUCH_BUTTON_GPIO) == kTouchButtonActiveHigh &&
               CanResetFromTouch();
    }

    void ResetFromTouch() {
        touch_reset_pending_ = true;
        ESP_LOGW(TAG, "Touch long press %d ms reached, entering calibration mode", kTouchLongPressResetMs);
        vTaskDelay(pdMS_TO_TICKS(200));
        ShowTouchProgress(0, 0);
        if (!CanResetFromTouch()) {
            touch_reset_pending_ = false;
            return;
        }

        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS());
        vTaskDelay(pdMS_TO_TICKS(500));
        if (CanResetFromTouch()) {
            // 清除 WiFi 配置
            nvs_flash_erase();
            nvs_flash_init();
            // 擦除标定数据，重启后自动进入标定模式
            esp_flash_erase_region(NULL, FLASH_ZERO_POS_ADDR, 4096);
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
        touch_reset_pending_ = false;
    }

    void TouchProgressTask(uint32_t press_id) {
        const int64_t start_ms = esp_timer_get_time() / 1000;
        int last_step = -1;
        bool warning_queued = false;

        while (touch_press_id_ == press_id && CanResetFromTouch()) {
            const int64_t elapsed_ms = esp_timer_get_time() / 1000 - start_ms;
            if (elapsed_ms >= 500) {
                const int step = std::min(static_cast<int>(elapsed_ms / 1000), kTouchProgressSegments);
                if (step != last_step) {
                    ShowTouchProgress(step, kTouchProgressSegments);
                    last_step = step;
                }
            }
            if (elapsed_ms >= kTouchLongPressResetMs) {
                if (IsTouchHeld(press_id)) {
                    ResetFromTouch();
                    return;
                }
                break;
            }
            if (!warning_queued && elapsed_ms >= kTouchResetWarningMs) {
                warning_queued = true;
                Application::GetInstance().Schedule([this, press_id]() {
                    if (!IsTouchHeld(press_id)) {
                        return;
                    }
                    auto& app = Application::GetInstance();
                    app.GetAudioService().ResetDecoder();
                    const auto warning = Lang::GetLanguage() == Lang::Code::en_US
                        ? Lang::Sounds::OGG_ARM_TOUCH_RESET_EN()
                        : Lang::Sounds::OGG_ARM_TOUCH_RESET_ZH();
                    app.PlaySound(warning);
                });
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        if (last_step >= 0) {
            ShowTouchProgress(0, 0);
        }
    }

    void StartTouchNod() {
        if (touch_nod_running_.exchange(true)) {
            return;
        }
        if (xTaskCreate([](void* arg) {
                auto* board = static_cast<ArmBoard*>(arg);
                node();
                board->touch_nod_running_ = false;
                vTaskDelete(nullptr);
            }, "touch_nod", 4096, this, 4, nullptr) != pdPASS) {
            node();
            touch_nod_running_ = false;
        }
    }

    void InitializeButtons() {
        // 创建长按检测定时器
        esp_timer_create_args_t timer_args = {
            .callback = [](void* arg) {
                auto board = static_cast<ArmBoard*>(arg);
                // 检查按键是否仍被按住
                if (board->button_press_start_time_ > 0) {
                    ESP_LOGI(TAG, "Long press detected (>1s), showing nvs_reset emotion");
                    if (board->display_) {
                        board->display_->SetEmotion("nvs_reset");
                    }
                    board->nvs_reset_emotion_shown_ = true;
                }
            },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "long_press_timer",
        };
        esp_timer_create(&timer_args, &long_press_timer_);

        // 记录按键按下时间，并启动定时器
        boot_button_.OnPressDown([this]() {
            // 标定模式下不处理长按
            if (calibrate_mode == 1) {
                return;
            }
            button_press_start_time_ = esp_timer_get_time() / 1000;  // 转换为毫秒
            nvs_reset_emotion_shown_ = false;
            ESP_LOGI(TAG, "Button pressed down");
            // 启动1秒定时器，检测长按
            esp_timer_start_once(long_press_timer_, kLongPressShowEmotionMs * 1000);
        });

        // 检查长按时间
        boot_button_.OnPressUp([this]() {
            // 停止定时器
            esp_timer_stop(long_press_timer_);
            
            if (button_press_start_time_ > 0) {
                int64_t press_duration = (esp_timer_get_time() / 1000) - button_press_start_time_;
                ESP_LOGI(TAG, "Button released, press duration: %lld ms", (long long)press_duration);
                
                if (press_duration >= kLongPressResetMs) {
                    ESP_LOGW(TAG, "Long press detected (>3s), resetting NVS...");
                    // 播放提示音（如果可用）
                    auto& app = Application::GetInstance();
                    app.PlaySound(Lang::Sounds::OGG_SUCCESS());
                    vTaskDelay(pdMS_TO_TICKS(500));
                    
                    // 清除 NVS
                    esp_err_t ret = nvs_flash_erase();
                    if (ret == ESP_OK) {
                        ESP_LOGI(TAG, "NVS erased successfully");
                    } else {
                        ESP_LOGE(TAG, "Failed to erase NVS: %s", esp_err_to_name(ret));
                    }
                    nvs_flash_init();
                    
                    // 重启设备
                    ESP_LOGI(TAG, "Restarting device in 1 second...");
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    esp_restart();
                } else if (nvs_reset_emotion_shown_) {
                    // 未达到重置时间，但已显示了表情，恢复正常表情
                    ESP_LOGI(TAG, "Long press cancelled, restoring emotion");
                    if (display_) {
                        display_->SetEmotion("neutral");
                    }
                }
                button_press_start_time_ = 0;
                nvs_reset_emotion_shown_ = false;
            }
        });

        // 保持原有的单击功能
        boot_button_.OnClick([this]() {
            // 标定模式下不处理单击
            if (calibrate_mode == 1) {
                return;
            }
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting && !WifiManager::GetInstance().IsConnected()) {
                EnterWifiConfigMode();
            }
            app.ToggleChatState();
        });

        // 长按跨重启时，先松开触摸，再用新的单击确认标定。
        touch_ignore_until_release_ = gpio_get_level(TOUCH_BUTTON_GPIO) == kTouchButtonActiveHigh;
        if (xTaskCreate([](void* arg) {
                auto* board = static_cast<ArmBoard*>(arg);
                for (;;) {
                    uint32_t press_id;
                    if (xTaskNotifyWait(0, UINT32_MAX, &press_id, portMAX_DELAY) == pdTRUE) {
                        board->TouchProgressTask(press_id);
                    }
                }
            }, "touch_progress", 6144, this, 4, &touch_progress_task_) != pdPASS) {
            ESP_LOGE(TAG, "Cannot create touch progress task");
        }

        touch_button_.OnPressDown([this]() {
            touch_action_ = TouchAction::Ignore;
            if (touch_ignore_until_release_ || touch_reset_pending_) {
                return;
            }
            if (calibrate_mode == 1) {
                touch_action_ = TouchAction::ConfirmCalibration;
                return;
            }
            if (!CanResetFromTouch()) {
                return;
            }
            touch_action_ = TouchAction::Normal;
            touch_chat_state_ = Application::GetInstance().GetChatTouchState();
            if (touch_progress_task_) {
                xTaskNotify(touch_progress_task_, ++touch_press_id_, eSetValueWithOverwrite);
            }
        });

        touch_button_.OnPressUp([this]() {
            touch_ignore_until_release_ = false;
            ++touch_press_id_;
        });

        // 待机轻触时，点头和开启聆听并行，聆听动画由应用状态驱动。
        touch_button_.OnClick([this]() {
            if (touch_action_ == TouchAction::ConfirmCalibration) {
                if (calibrate_mode == 1) {
                    ESP_LOGI(TAG, "Touch click: exit calibration mode");
                    Calibrate(0);
                }
                return;
            }
            if (touch_action_ != TouchAction::Normal || touch_reset_pending_ || !CanResetFromTouch()) {
                return;
            }
            auto& app = Application::GetInstance();
            const auto state = touch_chat_state_;
            if (state == kDeviceStateIdle || state == kDeviceStateListening || state == kDeviceStateSpeaking) {
                app.HandleChatTouch(state);
                if (state == kDeviceStateIdle) {
                    StartTouchNod();
                }
                return;
            }
            if (touch_nod_running_) {
                return;
            }

            ESP_LOGI(TAG, "Touch click: startup sound + silly + node");
            app.PlaySound(ARM_STARTUP_SOUND);
            std::string prev_emotion = display_ ? display_->GetEmotion() : std::string("neutral");
            if (display_) {
                display_->SetEmotion("silly");
            }
            node();
            if (display_ && display_->GetEmotion() == "silly") {
                const char* restore = prev_emotion.empty() ? "neutral" : prev_emotion.c_str();
                ESP_LOGI(TAG, "Touch click: restore emotion to %s", restore);
                display_->SetEmotion(restore);
            }
        });

        // Touch 传感器 —— 双击：快速摇头（pitch/roll bias 正弦摆动 1s）
        touch_button_.OnMultipleClick([this]() {
            if (touch_action_ != TouchAction::Normal || touch_reset_pending_ || touch_nod_running_ ||
                !CanResetFromTouch() || teach_state != TEACH_IDLE) {
                return;
            }
            ESP_LOGI(TAG, "Touch double-click: wiggle");
            touch_wiggle_trigger();
        }, 2);
    }

    void Calibrate(int mode) {
        if(mode==1 && calibrate_mode==0){
            //printf("Enter calibration mode\n");
            calibrate_mode = 1;
            // 缓慢走到中位（从当前位置插值，约 3 秒），避免 5 个舵机同时猛甩
            MoveServosToMidSmoothly(3000);
            EnableAllMotor(0);
            AnnounceCalibrationGuide(display_);
        }
        if(mode==0 && calibrate_mode==1){
            WriteZeroPos();
            EnableAllMotor(1);
            calibrate_mode = 0;
            if (display_) {
                display_->SetEmotion("neutral");
            }
        }
    }

    enum class GpioMode {
        Off = 0,
        On = 1,
        Toggle = 2
    };

    void ControlLaser(GpioMode mode) {
        // switch (mode) {
        //     case GpioMode::Off:
        //         gpio_set_level(LASER_GPIO, 0);
        //         break;
        //     case GpioMode::On:
        //         gpio_set_level(LASER_GPIO, 1);
        //         break;
        //     case GpioMode::Toggle:
        //         gpio_set_level(LASER_GPIO, 0);
        //         ESP_LOGI(TAG, "Switch lighting modes");
        //         gpio_set_level(LASER_GPIO, 1);
        //         break;
        // }
    }

    // ---------- 开机舵机自检（5 路 SCS009，ID 必须 1~5） ----------
    // 做法：对每个 ID 发若干次「读状态」，统计每路成功回帧的次数：
    //   0 次        → 没接 / 没供电 / ID 不对（缺失）
    //   明显多于请求次数 → 有两颗舵机是同一个 ID（重复）
    void CheckServoConnection() {
        const int rounds = 4;
        for (int i = 0; i < MOTOR_NUM; i++) {
            motor_reply_count[i] = 0;
        }

        for (int r = 0; r < rounds; r++) {
            for (int id = 1; id <= MOTOR_NUM; id++) {
                ReadMotorState((uint8_t)id);
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            // motor_rx() 内部按 5 tick 轮询，调两次足够把这一轮应答收完
            motor_rx();
            motor_rx();
        }

        servo_missing_mask_ = 0;
        servo_dup_mask_ = 0;
        for (int i = 0; i < MOTOR_NUM; i++) {
            if (motor_reply_count[i] == 0) {
                servo_missing_mask_ |= (uint8_t)(1u << i);
            } else if (motor_reply_count[i] > rounds) {
                servo_dup_mask_ |= (uint8_t)(1u << i);
            }
        }
        servo_check_ok_ = (servo_missing_mask_ == 0 && servo_dup_mask_ == 0);

        if (servo_check_ok_) {
            ESP_LOGI(TAG, "Servo self-check OK: replies=[%d %d %d %d %d]",
                     motor_reply_count[0], motor_reply_count[1], motor_reply_count[2],
                     motor_reply_count[3], motor_reply_count[4]);
        } else {
            ESP_LOGE(TAG, "Servo self-check FAILED: replies=[%d %d %d %d %d] missing=0x%02X dup=0x%02X",
                     motor_reply_count[0], motor_reply_count[1], motor_reply_count[2],
                     motor_reply_count[3], motor_reply_count[4],
                     servo_missing_mask_, servo_dup_mask_);
        }
    }

    // ---------- 定时提醒（self.timer.set_reminder，到点向云端上报 timer.reminder 事件） ----------
    // 设备端本地计时，到点通过 MCP notification 通知服务端，由云端 LLM 说出提醒内容。
    struct ReminderArg {
        esp_timer_handle_t timer;
        std::string message;
    };

    void ScheduleReminder(int seconds, const std::string& message) {
        // 每个提醒一条独立 esp_timer，触发后自动销毁（当前版本不支持取消）
        auto* arg = new ReminderArg{nullptr, message};
        esp_timer_create_args_t args = {};
        args.callback = &ArmBoard::ReminderTimerCallback;
        args.arg = arg;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "reminder";
        esp_timer_handle_t timer = nullptr;
        if (esp_timer_create(&args, &timer) != ESP_OK || timer == nullptr) {
            delete arg;
            ESP_LOGE(TAG, "Failed to create reminder timer");
            return;
        }
        arg->timer = timer;
        esp_timer_start_once(timer, (uint64_t)seconds * 1000000ULL);
    }

    static void ReminderTimerCallback(void* arg) {
        ReminderArg* reminder = static_cast<ReminderArg*>(arg);
        esp_timer_handle_t timer = reminder->timer;
        std::string message = reminder->message;
        delete reminder;
        esp_timer_delete(timer);

        // 用 WARN 级别，方便在默认 WARN 日志等级下也能从串口看到
        ESP_LOGW(TAG, "Reminder fired: %s", message.c_str());

        // 提示语在设备端拼好（data.message 就是完整描述），服务端只做通用分发
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "message",
                                ("你之前设置的提醒到点了，提醒内容是：" + message).c_str());
        char* data_str = cJSON_PrintUnformatted(data);
        cJSON_Delete(data);
        if (data_str != nullptr) {
            EventReporter::GetInstance().Report("timer.reminder", data_str);
            cJSON_free(data_str);
        }
    }

    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();


        mcp_server.AddTool("self.dog.calibrate",
            "标定机器狗,1为进入标定,0为退出/完成标定",
            PropertyList({
                Property("mode", kPropertyTypeInteger, 0, 1),
            }), [this](const PropertyList& properties) -> ReturnValue {
                int mode = properties["mode"].value<int>();
                ESP_LOGI(TAG, "Calibrate called with mode=%d", mode);
                Calibrate(mode);
                return true;
            });

        // ============================================================
        // 示教模式 MCP 工具（仅语音触发；触摸按键不再进入/退出示教）
        // ============================================================

        mcp_server.AddTool("self.arm.teach_start",
            "进入示教模式（也叫教学模式、模仿模式、手把手教学模式）。仅可通过语音调用。"
            "机械臂先回到站立姿态，然后舵机放松，用户可手把手拖动机器人教它动作。"
            "录制间隔100ms，最长15秒，超时自动结束并回到初始构型（不会自动回放）。"
            "结束后需再调用 teach_play 才能复现轨迹。"
            "适用于用户说'示教模式''教学模式''模仿模式''手把手教''进入示教'等场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                if (teach_state != TEACH_IDLE) {
                    return std::string("示教模式未处于空闲状态，当前状态: ") + std::to_string(teach_state);
                }
                if (calibrate_mode == 1) {
                    return std::string("标定模式中，无法进入示教模式");
                }
                ESP_LOGI(TAG, "MCP: teach_start");
                teach_enter();
                Application::GetInstance().PlaySound(ARM_STARTUP_SOUND);
                if (display_) display_->SetEmotion("confident");
                return std::string("已进入示教模式，舵机已放松，请拖动机器人手臂教它动作。"
                                   "最长15秒。完成后说'结束示教'；需要表演时再说'复现示教'或'演示刚才的动作'。");
            });

        mcp_server.AddTool("self.arm.teach_stop",
            "结束示教录制。机械臂回到初始站立构型，保存本次轨迹但不自动回放。"
            "适用于用户说'结束示教''退出示教''录完了''教完了'等场景。"
            "若要复现动作，需再调用 teach_play。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                if (teach_state != TEACH_RECORDING) {
                    return std::string("当前不在录制状态，无法退出示教");
                }
                ESP_LOGI(TAG, "MCP: teach_stop");
                teach_exit();
                Application::GetInstance().PlaySound(ARM_STARTUP_SOUND);
                if (display_) display_->SetEmotion("neutral");
                return std::string("已结束示教，机械臂回到初始构型，轨迹已保存但未回放。"
                                   "可以说'复现示教'或'演示刚才的动作'来播放。");
            });

        mcp_server.AddTool("self.arm.teach_play",
            "复现/回放本次上电后示教录制的轨迹（可重复调用）。"
            "适用于用户说'复现示教''演示刚才的动作''再做一遍''播放示教'等场景。"
            "重要：若本次上电后尚未成功完成过示教录制，返回 -1，并提示需要先示教。"
            "轨迹在内存中保留，可多次回放；重新 teach_start 会覆盖旧轨迹。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                ESP_LOGI(TAG, "MCP: teach_play");
                int ret = teach_play();
                if (ret < 0) {
                    if (!teach_has_recording) {
                        return -1;  // 上电后未经示教
                    }
                    return std::string("示教忙或无法回放，当前状态: ") + std::to_string(teach_state);
                }
                if (display_) display_->SetEmotion("happy");
                return std::string("开始复现示教轨迹");
            });

        mcp_server.AddTool("self.arm.teach_cancel",
            "取消示教模式并丢弃已录制的动作，恢复正常控制。"
            "适用于用户说'取消示教''不要了''放弃示教'等场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                if (teach_state == TEACH_IDLE && !teach_has_recording) {
                    return std::string("当前未处于示教模式，也没有可丢弃的轨迹");
                }
                ESP_LOGI(TAG, "MCP: teach_cancel");
                teach_cancel();
                if (display_) display_->SetEmotion("neutral");
                return std::string("示教模式已取消，录制的动作已丢弃");
            });

        mcp_server.AddTool("self.arm.teach_status",
            "查询示教模式当前状态，以及本次上电是否已有可回放的示教轨迹。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                char buf[128];
                switch (teach_state) {
                    case TEACH_IDLE:
                        snprintf(buf, sizeof(buf), "示教空闲，轨迹可用=%d，帧数=%lu",
                                 teach_has_recording ? 1 : 0, teach_frame_count);
                        return std::string(buf);
                    case TEACH_ENTERING:
                        return std::string("正在进入示教模式（回到站立姿态）…");
                    case TEACH_RECORDING:
                        snprintf(buf, sizeof(buf), "示教录制中，已录制 %lu 帧（最长150帧/15秒）",
                                 teach_frame_count);
                        return std::string(buf);
                    case TEACH_EXITING:
                        return std::string("正在退出示教模式（回到初始构型，不回放）…");
                    case TEACH_REPLAYING:
                        return std::string("正在复现示教轨迹…");
                    default:
                        return std::string("未知状态");
                }
            });

        // ============================================================
        // 测试：模拟触摸双击摇头
        // ============================================================
        // mcp_server.AddTool("self.arm.test_touch_wiggle",
        //     "【测试工具】模拟触摸传感器双击，触发与双击触摸相同的快速摇头接口（touch_wiggle_trigger）。"
        //     "会在 pitch 或 roll 上叠加 5~15°、2~4Hz 的正弦摆动，持续约 1 秒，随后有 1 秒冷却。"
        //     "适用于调试触摸双击反应，或用户说'测试双击''测试摇头''摸一下头'等。",
        //     PropertyList(),
        //     [this](const PropertyList& properties) -> ReturnValue {
        //         ESP_LOGI(TAG, "MCP: test_touch_wiggle");
        //         if (calibrate_mode == 1) {
        //             return std::string("标定模式中，无法触发");
        //         }
        //         if (teach_state != TEACH_IDLE) {
        //             return std::string("示教进行中，无法触发");
        //         }
        //         touch_wiggle_trigger();
        //         return std::string("已触发触摸双击摇头接口（1s 摆动 + 1s 冷却）");
        //     });

        // ============================================================
        // 空闲微动开关
        // ============================================================
        mcp_server.AddTool("self.arm.idle_motion",
            "控制机械臂空闲微动。空闲时（没有动作任务时）机械臂会以第一自由度(底座左右旋转)"
            "和第五自由度(腕部上下)微微晃动，模拟呼吸般的自然姿态。"
            "enable=1 打开微动，enable=0 关闭微动(默认)，关闭后机械臂完全静止。"
            "用户说'别晃了''停下来''不要动'等应关闭，说'动起来''恢复微动'等应打开。",
            PropertyList({
                Property("enable", kPropertyTypeInteger, 0, 1),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int enable = properties["enable"].value<int>();
                idle_motion_set_enable(enable != 0);
                if (enable) {
                    return std::string("空闲微动已打开，机械臂会在空闲时微微晃动");
                } else {
                    return std::string("空闲微动已关闭，机械臂保持静止");
                }
            });

        mcp_server.AddTool("self.arm.stretch",
            "让机械臂执行伸懒腰动作。机械臂会先前倾伸展身体和手臂，保持伸展姿态时左右微微摇摆，"
            "然后缓慢收回回到正常站立姿态。适用于用户说'伸个懒腰''活动一下'等场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = Stretch_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.apology",
            "让机械臂执行谢罪道歉动作。机械臂会先微微前倾（浅弯准备），然后深深鞠躬到最低点，"
            "保持深躬姿态约1.5秒表达歉意，最后缓缓起身回到正常站立姿态。"
            "整体的动作姿态极低，适用于用户说'道个歉''对不起''谢罪'等需要表达歉意的场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = Apology_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.shy",
            "让机械臂执行害羞动作。机械臂会先缓慢缩身，然后快速做出脸红反应（尾部急速抬起），"
            "接着左右微微扭动表现不好意思，最后越害羞越往下沉到最深处并长时间保持。"
            "整体的动作姿态极度害羞可爱，适用于用户说'害羞了''不好意思''难为情'等场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = Shy_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.coquetry",
            "让机械臂执行撒娇动作。机械臂会先微微侧身，然后手腕反复大幅左右摇摆，"
            "配合身体微侧，表现得娇俏可爱。最后振幅逐渐减小到停止。"
            "整体的动作姿态俏皮可爱，适用于用户说'撒个娇''卖萌''撒娇一下'等场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = Coquetry_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.bow",
            "让机械臂执行鞠躬动作。机械臂先起立挺直身体，短暂停顿后第三关节（肘部）"
            "大幅旋转约九十度做出深鞠躬，最后回到站立姿态。"
            "整体动作端庄郑重，适用于用户说'鞠个躬''行礼''谢谢'等礼貌场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = Bow_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.feign_death",
            "让机械臂执行装死动作。机械臂会先突然弹起到高位，短暂停顿假装还活着，"
            "然后全身关节慢慢瘫软下沉——肩部下坠、肘部松弛，最终彻底不动保持装死姿态。"
            "适用于用户说'装死''挂了''死掉了'等场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = FeignDeath_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.wag_tail",
            "让机械臂执行摇尾巴动作。机械臂会先压低身体，然后底座（第一关节）"
            "大幅度左右摇摆，像小狗摇尾巴一样，振幅逐渐减弱最后停在中心。"
            "适用于用户说'摇尾巴''开心''摇一摇'等表达高兴的场景。",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                Action_ID = WagTail_ID;
                actionLoop_FLAG = 0;
                return true;
            });

        mcp_server.AddTool("self.arm.node",
            "在和用户聊天时，让机械臂上下点头，表示肯定、同意或打招呼",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                node();
                return true;
            });

        mcp_server.AddTool("self.arm.shake",
            "在和用户聊天时，让机械臂左右摇头，表示否定、不同意或拒绝",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                shake();
                return true;
            });

        mcp_server.AddTool("self.arm.x",
            "机械臂头部前后移动，单位为厘米，正为向前，负为向后",
            PropertyList({
                Property("x", kPropertyTypeInteger, -3, 3),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int x = properties["x"].value<int>();
                arm_x = arm_x + x/100.0;
                if(arm_x >0.08){
                    arm_x = 0.08;
                }else if(arm_x <-0.08){
                    arm_x = -0.08;
                }
                return true;
            });

        mcp_server.AddTool("self.arm.y",
            "机械臂头部左右移动，单位为厘米，正为向左，负为向右",
            PropertyList({
                Property("y", kPropertyTypeInteger, -2, 2),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int y = properties["y"].value<int>();
                arm_y = arm_y + y/100.0;
                if(arm_y >0.05){
                    arm_y = 0.05;
                }else if(arm_y <-0.05){
                    arm_y = -0.05;
                }
                return true;
            });

        mcp_server.AddTool("self.arm.z",
            "机械臂头部上下移动，单位为厘米，正为向上，负为向下",
            PropertyList({
                Property("z", kPropertyTypeInteger, -5, 5),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int z = properties["z"].value<int>();
                arm_z = arm_z + z/100.0;
                if(arm_z >0.23){
                    arm_z = 0.23;
                }else if(arm_z <0.15){
                    arm_z = 0.15;
                }
                return true;
            });

        mcp_server.AddTool("self.arm.yaw",
            "机械臂头部左右旋转，单位为度，正为向左，负为向右",
            PropertyList({
                Property("yaw", kPropertyTypeInteger, -60   , 60),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int temp_yaw = properties["yaw"].value<int>();
                arm_yaw = arm_yaw + temp_yaw/180.0*PI;
                if(arm_yaw >90.0/180.0*PI){
                    arm_yaw = 90.0/180.0*PI;
                }else if(arm_yaw <-90.0/180.0*PI){
                    arm_yaw = -90.0/180.0*PI;
                }
                return true;
            });

        mcp_server.AddTool("self.arm.pitch",
            "机械臂头部上下旋转，单位为度，正为向下，负为向上",
            PropertyList({
                Property("pitch", kPropertyTypeInteger, -30, 30),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int temp_pitch = properties["pitch"].value<int>();
                arm_pitch = arm_pitch + temp_pitch/180.0*PI;
                if(arm_pitch >60.0/180.0*PI){
                    arm_pitch = 60.0/180.0*PI;
                }else if(arm_pitch <-60.0/180.0*PI){
                    arm_pitch = -60.0/180.0*PI;
                }
                return true;
            });

        mcp_server.AddTool("self.arm.roll",
            "机械臂头部左右歪头，单位为度，正为向左歪头，负为向右歪头，表示疑问或思考",
            PropertyList({
                Property("roll", kPropertyTypeInteger, -30, 30),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int temp_roll = properties["roll"].value<int>();
                arm_roll = arm_roll + temp_roll/180.0*PI;
                if(arm_roll >60.0/180.0*PI){
                    arm_roll = 60.0/180.0*PI;
                }else if(arm_roll <-60.0/180.0*PI){
                    arm_roll = -60.0/180.0*PI;
                }
                return true;
            });

        mcp_server.AddTool("self.laser.control",
            "激光剑控制: 0=关闭, 1=打开, 2=切换激光剑模式",
            PropertyList({
                Property("mode", kPropertyTypeInteger, 0, 2),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int modeValue = properties["mode"].value<int>();
                if (modeValue < 0 || modeValue > 2) {
                    ESP_LOGE(TAG, "Invalid mode value: %d", modeValue);
                    return false;
                }
                ControlLaser(static_cast<GpioMode>(modeValue));
                return true;
            });

       

        // BLE 遥控模式
        mcp_server.AddTool("self.ble.remote_control",
            "开启/关闭蓝牙遥控模式。开启后可用小程序或 APP 遥控机器狗（蓝牙名称与配网时相同）。"
            "enable=1 开启遥控模式, enable=0 关闭遥控模式",
            PropertyList({
                Property("enable", kPropertyTypeInteger, 0, 1),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int enable = properties["enable"].value<int>();
                if (enable) {
                    if (!ble_remote_is_running()) {
                        ESP_LOGI(TAG, "Starting BLE remote control mode");
                        // 显示遥控模式表情
                        if (display_) {
                            display_->SetEmotion("remote_mode");
                        }
                        Application::GetInstance().PlaySound(Lang::Sounds::OGG_ENTER_REMOTE());
                        
                        bool success = ble_remote_init();
                        if (success) {
                            ESP_LOGI(TAG, "BLE remote control started");
                            return std::string("蓝牙遥控模式已开启，请用小程序或 APP 连接");
                        } else {
                            ESP_LOGE(TAG, "Failed to start BLE remote control");
                            return std::string("蓝牙遥控模式启动失败");
                        }
                    }
                    return std::string("蓝牙遥控模式已经开启");
                } else {
                    if (ble_remote_is_running()) {
                        ble_remote_deinit();
                        ESP_LOGI(TAG, "BLE remote control stopped");
                        // 恢复表情并播放退出语音
                        if (display_) {
                            display_->SetEmotion("neutral");
                        }
                        Application::GetInstance().PlaySound(Lang::Sounds::OGG_EXIT_REMOTE());
                    }
                    return std::string("蓝牙遥控模式已关闭");
                }
            });

        // 定时提醒：本地计时，到点上报 timer.reminder 事件，由服务端触发拟人提醒播报
        mcp_server.AddTool("self.timer.set_reminder",
            "设置定时提醒。当用户说'X分钟/秒后提醒我做某事'时使用。到达时间后设备会自动触发提醒事件，届时由你播报提醒内容",
            PropertyList({
                Property("seconds", kPropertyTypeInteger, 1, 86400),
                Property("message", kPropertyTypeString),
            }), [this](const PropertyList& properties) -> ReturnValue {
                int seconds = properties["seconds"].value<int>();
                std::string message = properties["message"].value<std::string>();
                ScheduleReminder(seconds, message);
                ESP_LOGI(TAG, "Reminder set: %d seconds, message: %s", seconds, message.c_str());
                return std::string("好的，") + std::to_string(seconds) + "秒后提醒你：" + message;
            });
    }

public:
    ArmBoard() : boot_button_(BOOT_BUTTON_GPIO), touch_button_(TOUCH_BUTTON_GPIO, kTouchButtonActiveHigh) {
        InitializeSpi();
        InitializeLcdDisplay();
        InitializeButtons();
        InitializeTools();
        
        InitializeCamera();
        
        InitializeUart();
        // 开机舵机自检：5 路 ID 必须 1~5 各回一帧（缺失 / 重复都会在 CheckCalibration 里语音提示）
        CheckServoConnection();
        InitializeLaser();
        gpio_set_level(LASER_GPIO, 1);  // 启动时点亮激光，初始化完成后关闭
        
        InitZeroPos();

        // 立即读取一次电池电压，避免等待 60 秒才有电量数据
        ReadServoVoltage(1);
        
        EnableStallDetection(true);
        
        InitializeBootButton();
        
        // IMU 初始化
        imu_init();
        rig_arm_ik_init(&arm_ik, 0.05);
        idle_motion_init();

        // 设备主动事件上报：冷却窗口配置（定时提醒不需要冷却，其余事件留作扩展）
        EventReporter::GetInstance().SetCooldown("timer.reminder", 0);
        // 机器人控制任务
        xTaskCreatePinnedToCore([](void* arg) {
            (void)arg;
            while (true) {
                robot_control();
                vTaskDelay(pdMS_TO_TICKS(ROBOT_TASK_INTERVAL_MS));
            }
            vTaskDelete(NULL);
        }, "robot_task", 4096, this, 5, &robot_task_handle_, 0);

        xTaskCreatePinnedToCore([](void* arg) {
            (void)arg;
            while (true) {
                motor_rx();
                imu_read_once();
                vTaskDelay(pdMS_TO_TICKS(MOTOR_RX_TASK_INTERVAL_MS));
            }
            vTaskDelete(NULL);
        }, "motor_rx_task", 4096, this, 5, &motor_rx_task_handle_, 1);
        ESP_LOGI(TAG, "Robot control tasks created");
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT,
            AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
            return &backlight;
        }
        return nullptr;
    }

    virtual Camera* GetCamera() override {
        return camera_.get();
    }

    virtual std::string GetDeviceStatusJson() override {
        std::string base_json = WifiBoard::GetDeviceStatusJson();
        cJSON* root = cJSON_Parse(base_json.c_str());
        if (!root) {
            return base_json;
        }

        imu_read_once();

        cJSON* imu = cJSON_CreateObject();
        cJSON_AddBoolToObject(imu, "initialized", imu_is_initialized());
        cJSON_AddNumberToObject(imu, "roll", roll);
        cJSON_AddNumberToObject(imu, "pitch", pitch);
        cJSON_AddNumberToObject(imu, "yaw", yaw);
        cJSON_AddItemToObject(root, "imu", imu);

        char* json_str = cJSON_PrintUnformatted(root);
        std::string result(json_str);
        cJSON_free(json_str);
        cJSON_Delete(root);

        return result;
    }

    virtual void OnStartup() override {
        // 开机站立后执行伸懒腰动作 + launch 表情 + ARM 专属启动音效
        display_->SetEmotion("launch");
        Application::GetInstance().PlaySound(ARM_STARTUP_SOUND);
        ESP_LOGI(TAG, "Boot animation: stretch + launch + arm_startup");
    }

    virtual void OnInitializationComplete() override {
        gpio_set_level(LASER_GPIO, 0);  // 初始化完成，关闭激光
        ESP_LOGI(TAG, "Initialization complete, laser off");
    }

    void SetLaser(bool on) override {
        gpio_set_level(LASER_GPIO, on ? 1 : 0);
    }

    bool GetLaser() override {
        return gpio_get_level(LASER_GPIO) == 1;
    }

    virtual void OnWifiConfigStart() override {
        ESP_LOGI(TAG, "WiFi config start, reset to stand then keep sit");
    }

    virtual void OnWifiConfigEnd() override {
        // 配网结束，从坐姿起身并播放成功语音
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_WIFI_SUCCESS());
        ESP_LOGI(TAG, "WiFi config end, sit reset (stand up) and play success audio");
    }

    virtual void CheckCalibration(Display* display, AudioService& audio) override {
        // 舵机自检没过：先语音提示检查接线（此处音频服务已就绪）
        if (!servo_check_ok_) {
            ESP_LOGE(TAG, "Servo self-check failed (missing=0x%02X dup=0x%02X), prompting user",
                     servo_missing_mask_, servo_dup_mask_);
            // 只播语音，不显示屏幕文字（按需求）
            audio.PlaySound(Lang::Sounds::OGG_SERVO_CHECK());
            vTaskDelay(pdMS_TO_TICKS(3500));   // 提示音约 3.1s，等它播完再继续
        }

        // 检查是否需要标定
        if (calibrate_mode != 1) {
            ESP_LOGI(TAG, "Device already calibrated, skipping calibration");
            return;
        }
        
        ESP_LOGW(TAG, "Device needs calibration, entering calibration mode");
        
        AnnounceCalibrationGuide(display);
        
        // 阻塞等待标定完成（用户三击按键退出标定模式）
        ESP_LOGI(TAG, "Waiting for calibration... (touch to exit)");
        while (calibrate_mode == 1) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        
        ESP_LOGI(TAG, "Calibration completed!");
        
        // 标定完成，启用舵机
        for (int i = 0; i < MOTOR_NUM; i++) {
            motor[i].Load = 1;
        }
        
        // 播放退出标定语音
        audio.PlaySound(Lang::Sounds::OGG_CALIBRATION_EXIT());

        vTaskDelay(pdMS_TO_TICKS(1000));  // 等待语音播放
    }

    // 从舵机 ID=1 的 PRESENT_VOLTAGE 寄存器读取电池电压
    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        float voltage = servo_voltage;
        if (voltage < 0.1f) return false;  // 尚未读取到有效电压
        
        // 2S 锂电池: 6.6V(~0%) ~ 8.4V(100%)
        if (voltage >= 8.4f)
            level = 100;
        else if (voltage <= 6.6f)
            level = 0;
        else
            level = (int)((voltage - 6.6f) / (8.4f - 6.6f) * 100.0f);
        
        charging = false;
        discharging = true;
        return true;
    }

    virtual std::string GetBoardDescription() override {
        return "一个五自由度机械臂形态机器人，搭载圆形 240x240 LCD 屏幕、ESP32-S3 MCU、8MB PSRAM、"
               "5路智能舵机、IMU 姿态传感器、GC0308 摄像头，支持光剑控制。"
               "2S 锂电池供电(6.6V-8.4V)，通过舵机 ID=1 读取电压监测电量。";
    }

    // ARM 使用专属启动音效（arm_startup.ogg）
    virtual std::string_view GetSuccessSound() override {
        return ARM_STARTUP_SOUND;
    }
};

DECLARE_BOARD(ArmBoard);
