# RIG-Arm 官方固件定制说明（v3.8.1.20261027 + 7 处修改 + 1 个缺陷修复）

在 **LuwuDynamics/rig_omni**（master，板级版本 `main/boards/arm/version.txt` 原为 3.8.0，现为 **3.8.1.20261027**）基础上定制，
用 **ESP-IDF v5.5.3** 编译，已烧录到机械臂（COM226）并实机验证。

## 1. 改动总览

| # | 需求 / 问题 | 实现 | 主要文件 |
|---|---|---|---|
| 1 | 默认关闭微动模式 | Kconfig `ARM_IDLE_MOTION_DEFAULT_ON`（**默认 n**） | `main/Kconfig.projbuild`、`main/boards/arm/idle_motion.cc` |
| 2 | 联网语音提示「WiFi已连接」 | 重新合成 `wifi_connected.ogg`（默认女声），`NetworkEvent::Connected` 播放 | `main/application.cc`、`main/assets/locales/*/wifi_connected.ogg` |
| 3 | 2 分钟无对话自动退出对话模式 | Kconfig `CONVERSATION_IDLE_TIMEOUT_S`（**120**），每秒检查对话活动时间戳 | `main/application.cc/.h`、`main/Kconfig.projbuild` |
| 4 | 长按触摸 **10 秒**进入标定模式：屏幕进度条改为 **一圈 10 格、每秒点亮 1 格** | 新增软件绘制的分段环形进度 + 独立图像图层（双缓冲）上屏；阈值 8 s → **10 s**，满 10 格即刻执行 | `main/display/progress_ring.*`（新增）、`display.h`、`emote_display.*`、`main/boards/arm/arm_board.cc` |
| 5 | **定时提醒（可和云端通信）** | 移植参考包里的 `EventReporter` + MCP 通知：本地 esp_timer 计时，到点向服务端发 `notifications/event`，由云端 LLM 播报 | `main/event_reporter.*`（新增）、`mcp_server.*`、`application.*`、`arm_board.cc` |
| 6 | 进入标定模式时 5 个舵机**缓动**归中（原来一次性甩到中位，冲击大） | 先读反馈拿当前位置，再每 20 ms 一帧线性插值，约 **3 秒**匀速走到中位；速度参数 0/500 → 200（SCS 协议里 0 = 全速） | `main/boards/arm/robot.cc/.h`、`arm_board.cc` |
| 7 | **开机舵机自检**：5 路 ID 1~5 缺一路或 ID 重复时，语音提示「请检查舵机是否正确连接」 | 逐 ID 读状态并统计回帧数：0 帧=缺失、明显多于请求数=ID 重复；异常时屏幕通知 + 播放新增语音 | `main/boards/arm/arm_board.cc`、`motor.h/.cc`、`main/assets/locales/*/servo_check.ogg`（新增） |
| 8 | （顺带修复）偶发开机崩溃 `assert failed: xPortCheckValidTCBMem` | 唤醒词静态任务 TCB 从 PSRAM 对象成员改为 **静态成员（内部 RAM）** | `main/audio/wake_words/afe_wake_word.h/.cc` |
| 9 | 单击触摸做点头（silly 表情）后，表情**恢复成点头前的样子** | `EmoteDisplay` 记住 `current_emotion_` 并提供 `GetEmotion()`；单击时先存旧表情，`node()`（约 2 s 阻塞）结束后再恢复（若期间被别的状态改过则不覆盖） | `main/display/emote_display.*`、`main/boards/arm/arm_board.cc` |
| 10 | **切换表情时不再闪一下黑屏** | 给 `gfx_anim_set_src()` 打补丁：原来先 `gfx_obj_invalidate()` 再释放旧帧，此时新帧还没解码，重绘会先用背景色（纯黑 `0x000000`）填满整屏；改成**先解码新动画第 0 帧，再统一失效重绘** | `managed_components/espressif2022__esp_emote_gfx/src/widget/gfx_anim.c`（组件补丁） |

汇总补丁：`D:\arm\out\rig_omni_arm_mods.patch`（29 个文件，含二进制语音，已验证 `git apply` 可完整重放）。

### 1.1 微动（idle motion）默认关闭

```cpp
#if defined(CONFIG_ARM_IDLE_MOTION_DEFAULT_ON) && CONFIG_ARM_IDLE_MOTION_DEFAULT_ON
    enabled = true;
#else
    enabled = false;   // 默认关闭微动模式
#endif
```

menuconfig 路径：`RIG-Omni` → `RIG-Arm: enable idle micro-motion at boot`（默认关）。
运行时仍可用 MCP 工具 `self.arm.idle_motion` 开关。

### 1.2 联网语音提示「WiFi已连接」

- 文本「WiFi已连接」，**系统默认中文女声**（`SelectVoiceByHints(Female, …zh-CN)` → `Microsoft Huihui Desktop`），语速 +2；
- 编码与官方其它 ogg 一致：**Opus / 16 kHz / 单声道 / 10 ms 帧 / preskip 312**，1.66 s（4745 B）；
  英文 `WiFi connected` 1.65 s（4350 B）；
- 构建期 `tools/gen_lang.py` 生成 `Lang::Sounds::OGG_WIFI_CONNECTED()`；
- 播放点：`NetworkEvent::Connected` 分支（`main/application.cc`），Kconfig `ARM_WIFI_CONNECTED_VOICE`（默认 y）可关。

> 备注：曾试过一版「与官方 `wificonfig.ogg` 同音色」的合成（Edge TTS `zh-CN-XiaoxiaoNeural`，
> 电平归一化到官方的 −19.3 dBFS / 峰值 0.9，格式 16 kHz Opus 10 ms 帧）。
> 试听后按用户要求**保持原版**，该版本文件留在 `D:\arm\work\audio\final\`，
> 需要切换时把它覆盖到 `main/assets/locales/*/` 并重新生成 assets 镜像即可。

### 1.3 2 分钟无对话自动退出对话模式

- 新增 `MarkConversationActivity()` / `CheckConversationIdleTimeout()`，主循环每 1 秒（`MAIN_EVENT_CLOCK_TICK`）检查；
- **对话活动**包括：状态切换、唤醒词、单击 BOOT、开始聆听、VAD 检测到人声、服务器 `stt`/`tts`、服务器音频包；
- 状态处于 `Connecting / Listening / Speaking` 且空闲 ≥ `CONFIG_CONVERSATION_IDLE_TIMEOUT_S`（默认 120 s）时：
  `AbortSpeaking()`（若在说话）→ `CloseAudioChannel()` → `SetDeviceState(Idle)`；
- 时间戳用 **32 位毫秒**，跨任务读写是单次原子操作，避免 64 位撕裂值误触发；
- menuconfig 可调，`0` = 永不超时。

### 1.4 长按触摸 10 秒的 10 格环形进度

**原来**：按住 3 秒显示 `nvs_reset` 动画（8 帧 @5 fps ≈ 1.6 s），8 秒阈值才真正重置 ——
动画和 8~10 秒的按压时间完全对不上。

**现在**：

- 阈值改为 **10 秒**（`kTouchLongPressResetMs = 10000`）；
- 按住 **0.5 秒**后出现进度圈（避免单击闪一下），中央数字从 **10** 开始倒计时；
- **每秒点亮一格**，10 格刚好 10 秒；第 10 格点亮后停 200 ms → 播成功音效 → 清 NVS + 清标定 → 重启 → 进入标定模式；
- 提前松手：立即隐藏进度圈、恢复 `neutral` 表情，不做任何重置；
- 绘制方式：`progress_ring.cc` 纯软件渲染 240×240 RGB565（环带外的像素直接跳过，只有环带内的约 1.2 万像素需要 `atan2f`，单帧约 10~20 ms）；
- 显示方式（踩过两个坑之后的最终方案）：
  1. **独立的图像图层**：`emote_create_obj_by_type(handle, "image", "progress_ring")`，跟表情动画各画各的。
     不能用现成的 `camera_preview` 图层——`SetPreviewRgb565` 每次都会先隐藏再显示，会闪出底下的默认表情；
  2. **双缓冲**：GFX 渲染任务可能在读上一帧，如果就地改写同一块 PSRAM，会读到画到一半的数据（表现为彩色碎块/跳闪）。
     现在画到另一块，再在 `emote_lock` 里切换 `gfx_img_set_src` 的源指针；
  3. 更新时**不做 hide/show**：`gfx_img_set_src` 内部已经 `gfx_obj_invalidate`，直接重绘即可。
- 配色：未点亮段接近纯黑（`rgb565(10,12,16)`），不会显示成灰色「色块」；已点亮段由青绿渐变到红（提示这是重置操作），
  中央 3×5 点阵数字，剩余 ≤3 秒变红。

为什么不用现成的 EAF 动画：本工程没有 EAF 编码器，而 `esp_emote_gfx` 只提供 anim/img/label/qrcode，
没有弧形/矩形图元；用「运行时画一张图 → 独立图像图层」这条路可以做到像素级对齐，也方便以后改成任意段数。

### 1.5 定时提醒（设备本地计时 + 云端播报）

功能来自 `C:\Users\11\Desktop\RIG-Omni.zip` 里的 `EventReporter` + `self.timer.set_reminder` 那套（原版在 `boards/puppy/puppy_board.cc`），
本次移植到 Arm 并接进当前工程。

**链路**

```
用户说「小陆同学，10 秒后提醒我喝水」
        │ 云端 LLM 理解意图，调用 MCP 工具
        ▼
self.timer.set_reminder(seconds=10, message="喝水")     ← arm_board.cc 注册
        │ ScheduleReminder()：为每条提醒创建一个 esp_timer（start_once）
        ▼
10 秒后 ReminderTimerCallback()
        │ 拼 data = {"message":"你之前设置的提醒到点了，提醒内容是：喝水"}
        ▼
EventReporter::Report("timer.reminder", data)
        │ 冷却判断 → Application::Schedule() 切到主任务
        │ 若音频通道未开 → OpenAudioChannelBlocking() 先握手
        ▼
McpServer::SendEventNotification(params)
        │ {"jsonrpc":"2.0","method":"notifications/event","params":{...}}
        ▼
服务端收到事件 → LLM 生成回复 → TTS 播报「你之前设置的提醒到点了…」
```

**移植内容**

| 文件 | 改动 |
|---|---|
| `main/event_reporter.h/.cc`（新增） | 设备主动事件上报：事件名任意、`data.message` 是渲染好的完整提示语、`SetCooldown()` 配冷却（默认 5 s，`timer.reminder` 配 0）、带设备状态与时间戳 |
| `main/mcp_server.h/.cc` | 新增 `SendEventNotification()`：与 response 共用 envelope，只是无 `id`、带 `method`（MCP notification） |
| `main/application.h/.cc` | 新增 `IsAudioChannelOpened()` / `OpenAudioChannelBlocking()`，上报事件前确保音频通道已建立 |
| `main/boards/arm/arm_board.cc` | `ReminderArg` + `ScheduleReminder()` + `ReminderTimerCallback()`；注册 MCP 工具 `self.timer.set_reminder`（`seconds` 1~86400、`message` 字符串）；构造函数里 `SetCooldown("timer.reminder", 0)` |
| `main/CMakeLists.txt` | 把 `event_reporter.cc` 加进 SOURCES |

**扩展新事件（服务端零改动）**：只要在事件源里调
`EventReporter::GetInstance().Report("xxx", "{\"message\":\"...\"}")`，并用 `SetCooldown("xxx", ms)` 配好冷却即可。
参考包里还演示了 `imu.fall`（摔倒 30 s 冷却）、`touch.head`（摸头 3 s）、`vision.person`（有人出现 60 s）三种事件，本次只移植了定时提醒。

> 说明：`timer.reminder` 这条日志用 `ESP_LOGW` 打，所以默认 WARN 日志级别下串口也能看到 `Reminder fired: ...`。

### 1.6 进入标定模式时缓动归中

**问题**：进入标定模式时，三个入口都是直接下发中位（512）：
- `InitZeroPos()`（未标定 / 长按触摸重置后重启，走这条路）：`SetMotorPos(mid, 0)` —— SCS 协议里 **速度 0 = 全速**，5 个舵机同时猛甩到中位；
- 三击 BOOT 进入标定：`SetMotorPos(mid, 500)` ×10；
- MCP `self.dog.calibrate` / 触摸退出时的 `Calibrate(1)`：`SetMotorPos(mid, 500)` ×5。

**改法**：新增 `MoveServosToMidSmoothly(duration_ms)`（`robot.cc`），三处统一调用：

1. 先发几轮读状态，拿到各路舵机的**当前位置**（最多 8 轮 × 20 ms；读不到就退化为直接低速走）；
2. 从当前位置到 512 做**线性插值**，每 20 ms 下发一帧，总时长 **3 秒**（150 帧，每帧 2~3 个计数）；
3. 速度参数用 **200**（低速，且不能是 0）；
4. 最后保持中位并轮询反馈，直到 5 路都在 512±15 以内（最多 1.5 s），保证真的到位，然后才 `EnableAllMotor(0)` 断扭矩。

顺带的好处：插值下发把启动电流摊平，避免 5 个舵机同时猛动造成的电压跌落。

日志（WARN 级，默认可见）：

```
W Slow move to mid (3000 ms): start=[312 470 603 288 512] fb_ready=1
W Mid move done (in place): fb=[512 511 513 512 512]
```

**进入标定模式时的引导（只播语音，中英双语）**

四个入口（开机未标定 / 长按触摸 10 秒重启 / 三击 BOOT / MCP `self.dog.calibrate`）统一调用
`AnnounceCalibrationGuide()`（`robot.cc`）：

- 语音：新增 `calibration_guide.ogg`，中文「请按屏幕提示摆成直立姿势，触碰触摸传感器完成标定」
  （21.3 KB，约 6.0 s），英文 "Pose the arm upright as shown on the screen, then touch the sensor to finish calibration"
  （17.3 KB，约 5.0 s），同样是 Opus / 16 kHz / 单声道 / 10 ms 帧 / 32 kbps；
- **不再播放原来的 `calibration_enter.ogg`**（只保留这条新的引导语）；
- **屏幕上不显示任何提示文字**（按需求：提示音不占屏）；
- **进出标定不再切换表情**（原来会 `SetEmotion("calibration")` / 退出时切 `neutral`）。
  原因：`emote` 切 EAF 时会先清空当前动画，而背景色是纯黑（`CONFIG_EMOTE_DEF_BG_COLOR=0x000000`），
  切换瞬间会闪一下黑屏；保持原表情后过渡自然，四个入口 + 两个退出路径都已去掉表情切换；
- 语言跟随 `Lang::GetLanguage()`，与 `self.set_language` 联动。

### 1.7 开机舵机自检（缺失 / ID 重复 → 语音提示）

机械臂固定 5 个 SCS009，ID 必须 1~5。开机时（板级构造函数里，`InitializeUart()` 之后、
`InitZeroPos()` 之前）做一次自检：

1. 对 ID 1~5 各发 **4 轮**「读状态」请求，`motor_reply_count[]` 统计每路成功回帧的次数；
2. 判定：
   - **0 帧** → 该路没接 / 没供电 / ID 不对（缺失，`servo_missing_mask_`）；
   - **帧数 > 请求轮数** → 两颗舵机同一个 ID（重复，`servo_dup_mask_`）；
3. 异常时 `CheckCalibration()`（音频服务已就绪）里：
   - 播放新增语音 `servo_check.ogg`（中文「请检查舵机是否正确连接」，3.1 s；英文 "Please check the servo connections"）；
   - 屏幕不显示文字；
   - 串口打 `E Servo self-check FAILED: replies=[...] missing=0xXX dup=0xXX`（bit0~4 对应 ID1~5）。

> 附注：`Display::ShowNotification()` 本身修过一个 bug（原来走 `EMOTE_MGR_EVT_IDLE`，
> 而 `emote_handle_idle_event()` 第一行就是 `(void)message;`，文字被丢弃）。
> 现在改成 `EMOTE_MGR_EVT_SYS` + 定时自动收起，toast 标签放大到 220×30。
> 这个修复保留着，供 WiFi 配网提示等其它场景使用；本固件的两条提示音（舵机自检、标定引导）不调用它。

正常时只打一条 INFO：`Servo self-check OK: replies=[4 4 4 4 4]`。

> 说明：共享总线上两颗同 ID 舵机可能同时应答而撞帧，撞帧时可能表现为「缺失」而不是「重复」——
> 两种情况的提示语是同一句，用户按提示检查接线即可。另外若 5 路全无反馈，
> `MoveServosToMidSmoothly()` 会跳过 3 秒插值（没有可动的舵机），避免白白拖慢开机。

### 1.8 切换表情不再闪黑屏（组件补丁）

表情引擎的刷新是「每次重绘先把整块缓冲填成背景色，再画各图层」，背景色是纯黑
（`CONFIG_EMOTE_DEF_BG_COLOR=0x000000`），而 EAF 帧是不透明画面。问题出在 `gfx_anim_set_src()`：

```c
gfx_anim_stop(obj);
gfx_obj_invalidate(obj);     // ← 此刻旧帧还没释放、新帧还没解码
... 释放旧帧 ...
... 设置新的 file_desc ...
gfx_obj_invalidate(obj);
```

第一次 `invalidate` 触发重绘时动画对象里没有可用帧 → 整屏被背景色填满 → 闪一下黑屏。

**补丁**（`managed_components/espressif2022__esp_emote_gfx/src/widget/gfx_anim.c`）：

- 去掉第一次 `gfx_obj_invalidate()`（保留旧画面继续显示）；
- 设置好新 `file_desc` / `current_frame` 之后，先调 `gfx_anim_prepare_frame(obj)` **解码第 0 帧**；
- 再用一次 `gfx_obj_invalidate()` 触发重绘 —— 此时已经有内容，不会再闪黑。

> 注意：这是**托管组件**（managed_components）里的文件，`idf.py reconfigure` 首次拉取组件后才会出现；
> 打补丁要在组件已存在之后应用（或手工改这一处）。改动只影响动画切换，不改变播放逻辑。

### 1.9 顺带修复：偶发开机崩溃

新固件开机时偶发：

```
assert failed: xTaskCreateStaticPinnedToCore freertos_tasks_c_additions.h:300 (xPortCheckValidTCBMem(pxTaskBuffer))
Backtrace: ... AfeWakeWord::Initialize ... AudioService::EnableWakeWordDetection ...
```

原因：`AfeWakeWord::detection_task_tcb_` 原来是**普通成员**，而 `AfeWakeWord` 由 `std::make_unique` 创建，
对象大于 2 KB 时会被放到 PSRAM（`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048`）；
FreeRTOS 规定静态任务的 **TCB 必须在内部 RAM**，于是 `xTaskCreateStatic` 断言失败并重启。
对象落在哪块内存取决于开机时的堆布局，所以表现为偶发。

修复：把 TCB 改成**静态成员**（放 `.bss`，内部 RAM）。同文件里 `wake_word_encode_task_buffer_`
本来就是用 `MALLOC_CAP_INTERNAL` 分配的，说明原作者知道这个约束，只是这一处漏了。

## 2. 编译

环境：ESP-IDF **v5.5.3**（`D:\arm\esp\esp-idf-v5.5.3`）、工具链 `D:\arm\.espressif`、
Python `D:\arm\tools\py312`。一键脚本：`D:\arm\rig_build.bat`。

```powershell
D:\arm\rig_build.bat set-target esp32s3     # 首次：拉取 64 个托管组件
D:\arm\rig_build.bat reconfigure            # 改了 Kconfig / CMakeLists 后必须重新配置
D:\arm\rig_build.bat build                  # 编译
D:\arm\rig_build.bat -p COM226 app-flash    # 只烧应用（资源没变时用这个，更快）
D:\arm\rig_build.bat -p COM226 flash        # 全量烧录（含 4.7 MB assets）
```

三个容易踩的坑：

1. **板型**：`sdkconfig.defaults.esp32s3` 默认 `CONFIG_BOARD_TYPE_PUPPY=y`，必须在 `sdkconfig` 里改成
   `CONFIG_BOARD_TYPE_ARM=y`（同时取消 PUPPY），否则编出来是机器狗固件（`rig-puppy`）。
2. **资源打包依赖**：`tools/spiffs_assets/spiffs_assets_gen.py` 需要 `numpy` 和 `Pillow`：
   ```powershell
   D:\arm\.espressif\python_env\idf5.5_py3.12_env\Scripts\python.exe -m pip install numpy pillow -i https://pypi.tuna.tsinghua.edu.cn/simple
   ```
3. **Kconfig 新增项**：改 `Kconfig.projbuild` 后光 `build` 不会更新 `sdkconfig`，要跑一次 `reconfigure`。

产物：

| 文件 | 大小 | 烧录位置 |
|---|---|---|
| `build/rig-arm.bin` | 3 017 472 B (2.88 MB) | 0x20000（ota_0，4 MB 分区，剩 27%） |
| `build/board_assets.bin` | 4 935 459 B (4.7 MB) | 0x800000（assets 8 MB 分区） |
| `build/bootloader/bootloader.bin` | 0x3f80 | 0x0 |
| `build/partition_table/partition-table.bin` | — | 0x8000 |
| `build/ota_data_initial.bin` | 8192 B | 0xD000（指向 ota_0） |

## 3. 烧录时保住舵机标定

官方分区表 `partitions/16m.csv` 的 `assets` 分区是 `0x800000 + 8 MB`，而固件把 5 路舵机零点写在
**0xFFF000**（正好落在 assets 分区尾部）。本次 `board_assets.bin` 只有 4.7 MB（写到 0xCB2002），
**没有覆盖到 0xFFF000**，标定完整保留。烧录前后 esptool 读回校验：

```
before: (509, 511, 516, 516, 511)
after : (509, 511, 516, 516, 511)
```

备份/恢复命令：

```powershell
esptool.py --chip esp32s3 -p COM226 read_flash  0xFFF000 0x1000 zeros_backup.bin
esptool.py --chip esp32s3 -p COM226 write_flash 0xFFF000 zeros_backup.bin
```

## 4. 实机验证

| 项目 | 结果 |
|---|---|
| 启动 | 连续 3 次重启均无 assert、无 panic；`zeropos` 5 路读回正常、`Device calibrated` |
| 微动 | 静止待机不微动（现场确认） |
| 联网语音 | 听到「WiFi已连接」 |
| 2 分钟超时 | 现场确认进入对话后不说话 2 分钟自动退回待命；临时改 20 s 验证约 20 s 退出，改回 120 s 重烧 |
| 10 格进度环 | 现场确认：按住约 0.5 s 出现 10 格环 + 数字 10，每秒点亮 1 格，松手消失、表情恢复 |
| 定时提醒 | 现场确认：说「10 秒后提醒我喝水」→ 设备回「好的，10秒后提醒你：喝水」→ 10 秒后云端播报「你之前设置的提醒到点了…」；整条链路（MCP 工具 → 本地 esp_timer → EventReporter → 云端语音）打通 |
| 缓动归中 | 现场确认：三击 BOOT 进标定模式，5 个舵机用约 3 秒缓慢走到中位（不再是猛甩） |
| 舵机自检 | 现场确认：拔掉一路舵机线后开机，屏幕提示 + 语音播报「请检查舵机是否正确连接」；插回后开机无报警 |
| 标定数据 | 未丢失（509/511/516/516/511） |

> 串口日志级别是 WARN（官方默认），`ESP_LOGI` 被编译掉；进度环每格的 INFO 日志看不到属正常。
> 想看详细日志把 menuconfig 的 Log level 改成 Info。

## 5. 版本与 OTA 提醒

- 板级版本号已改为 **`3.8.1.20261027`**（`main/boards/arm/version.txt`，3.8.1 + 编译日期 2026-10-27）。
  固件里的 `esp_app_desc_t.version` 实测就是该字符串。
- 这个版本号同时能**挡住云端自动升级**：客户端 `Ota::IsNewVersionAvailable()` 按 `.` 分段转 int 逐段比较，
  我们的版本比服务器上的 `3.8.0` / `3.8.1` 都多一段数值（20261027），所以判定为「当前已是最新」，
  不会被 OTA 覆盖；只有服务器发布 `3.8.2` 以上才会继续升级。
  > 注意不要写成 `3.8.1-20261027`：`std::stoi("1-20261027")` 只解析出 `1`，日期段会被丢弃，等于没改版本。
- 恢复原厂固件：用 [tools.xgorobot.com](https://tools.xgorobot.com) 在线烧录刷回。
  > 官方工具是**整片重刷**（bootloader + 默认三分区表 factory@0x10000），刷完必须再跑一次
  > `D:\arm\rig_build.bat -p COM226 flash` 全量烧录，否则我们的 app 在 0x20000 上根本不会被启动（会无限重启）；
  > 同时 0xFFF000 的舵机标定会被擦掉，需要重新标定或从备份写回。
- 回退本次修改：仓库根目录 `git apply -R D:\arm\out\rig_omni_arm_mods.patch`。

