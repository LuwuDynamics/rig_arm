#ifndef EVENT_REPORTER_H
#define EVENT_REPORTER_H

#include <cstdint>
#include <map>
#include <mutex>
#include <string>

/**
 * 设备主动事件上报器（MCP notification 通道）
 *
 * 职责：冷却/防抖（主防线）、确保音频通道、拼装 params、经 McpServer 发送 notification。
 * 事件源（触摸 / IMU / 视觉识别 / 定时器等）统一调用 Report()，不感知协议细节：
 *
 *   EventReporter::GetInstance().Report("touch.head", "{\"message\":\"用户温柔地摸了摸你的头\"}");
 *
 * 事件约定（全自定义，服务端只做通用分发、零预置）：
 *   - 事件名：任意字符串（如 "imu.fall" / "battery.low"），无需服务端注册
 *   - 提示语：放 data 的 message 字段，设备端渲染好完整描述，服务端原样注入 LLM
 *   - 冷却：SetCooldown 配置毫秒级主防线（未配置默认 5s），随 params.cooldown_sec 下发供服务端兜底
 *   - 新增事件只改设备端（触发点 + SetCooldown），服务端零改动
 */
class EventReporter {
public:
    static EventReporter& GetInstance() {
        static EventReporter instance;
        return instance;
    }
    EventReporter(const EventReporter&) = delete;
    EventReporter& operator=(const EventReporter&) = delete;

    /**
     * 上报事件（线程安全，可从任意任务上下文调用；实际发送在主任务执行）
     * @param event     事件名，如 "touch.head"
     * @param data_json 事件数据 JSON 对象字符串，无数据传 "{}"
     */
    void Report(const std::string& event, const std::string& data_json = "{}");

    /**
     * 配置事件冷却窗口（毫秒），冷却内重复事件被本地丢弃
     * 未配置的事件使用 kDefaultCooldownMs；服务端另有冷却兜底
     */
    void SetCooldown(const std::string& event, uint32_t cooldown_ms);

private:
    EventReporter() = default;

    static constexpr uint32_t kDefaultCooldownMs = 5000;
    std::map<std::string, uint32_t> cooldown_ms_;
    std::map<std::string, int64_t> last_report_ms_;
    std::mutex mutex_;
};

#endif // EVENT_REPORTER_H
