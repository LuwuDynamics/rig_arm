#include "event_reporter.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>

#include "application.h"
#include "device_state_machine.h"
#include "mcp_server.h"

#define TAG "EventReporter"

void EventReporter::SetCooldown(const std::string& event, uint32_t cooldown_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    cooldown_ms_[event] = cooldown_ms;
}

void EventReporter::Report(const std::string& event, const std::string& data_json) {
    uint32_t cooldown_ms;
    // 冷却/防抖检查（设备端主防线；服务端以 params.cooldown_sec 兑底）
    {
        std::lock_guard<std::mutex> lock(mutex_);
        int64_t now_ms = esp_timer_get_time() / 1000;
        auto cd_it = cooldown_ms_.find(event);
        cooldown_ms = (cd_it != cooldown_ms_.end()) ? cd_it->second : kDefaultCooldownMs;
        auto last_it = last_report_ms_.find(event);
        if (last_it != last_report_ms_.end() && now_ms - last_it->second < (int64_t)cooldown_ms) {
            ESP_LOGI(TAG, "Event %s in cooldown (%lld ms since last), dropped",
                     event.c_str(), now_ms - last_it->second);
            return;
        }
        last_report_ms_[event] = now_ms;
    }

    // 切到主任务执行：开通道握手需等服务端 hello（正常 ~1s，服务器无响应时最坏 10s 超时），且协议对象要求在主任务操作
    Application::GetInstance().Schedule([event, data_json, cooldown_ms]() {
        auto& app = Application::GetInstance();

        // 事件期待语音响应：确保音频通道已建立
        // （MQTT 信令通道常开随时可发；UDP 音频通道按需 hello 握手建立）
        if (!app.IsAudioChannelOpened()) {
            ESP_LOGI(TAG, "Audio channel closed, opening for event %s ...", event.c_str());
            if (!app.OpenAudioChannelBlocking()) {
                ESP_LOGE(TAG, "Failed to open audio channel, event %s aborted", event.c_str());
                return;
            }
        }

        // 拼装 notification params: {"event":..., "data":{...}, "cooldown_sec":..., "device_state":..., "ts":...}
        // cooldown_sec 供服务端冷却兑底（秒）；事件名/提示语(data.message)/冷却全部由设备端自定义，服务端零预置
        cJSON* params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "event", event.c_str());
        cJSON_AddNumberToObject(params, "cooldown_sec", cooldown_ms / 1000.0);
        cJSON* data = cJSON_Parse(data_json.c_str());
        cJSON_AddItemToObject(params, "data", data != nullptr ? data : cJSON_CreateObject());
        cJSON_AddStringToObject(params, "device_state",
                                DeviceStateMachine::GetStateName(app.GetDeviceState()));
        cJSON_AddNumberToObject(params, "ts", (double)(esp_timer_get_time() / 1000));

        char* params_str = cJSON_PrintUnformatted(params);
        cJSON_Delete(params);
        if (params_str == nullptr) {
            ESP_LOGE(TAG, "Failed to serialize params for event %s", event.c_str());
            return;
        }

        McpServer::GetInstance().SendEventNotification(params_str);
        cJSON_free(params_str);
    });
}
