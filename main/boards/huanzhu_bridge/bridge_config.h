// 桥接版板端配置 —— 幻珠 HuanZhu_360_360 V01
//
// 本文件 = a549b58（#15 时钟修复版，板上现用固件）的 bridge_config.h
//         + 信息屏改动（2026-11-18）。只改了按键语义注释、新增 3 秒重启阈值
//         和 /esp/info 超时；其余与 a549b58 完全一致。
//
// ⚠️ 注意：main 分支在 a549b58 之后已被 dsh 改过（状态栏 4 页 + beichenapi
//    /v1/usage + wttr.in 天气，见 README 的“与 main 分支的冲突”一节）。
//    本文件以 a549b58 为基线，不含 dsh 的改动；合入 main 前必须先解决冲突，
//    由 chen 决定用哪套设计。
//
// 本文件只放「一处可改的配置表」：引脚、按键映射、桥接服务地址、行为阈值。
// fork 里已经验证过的硬件事实（屏 188 条初始化、ADC 麦、圆屏字幕修正）不在这里
// 重写 —— 集成时把 fork 的 huanzhu_board.cc / huanzhu_display.{h,cc} /
// huanzhu_audio_codec.{h,cc} 原样保留，只换掉应用层（见 README_BRIDGE_BOARD.md）。
#ifndef _BRIDGE_CONFIG_H_
#define _BRIDGE_CONFIG_H_

#include <driver/gpio.h>

#include <driver/spi_master.h>
#include <hal/adc_types.h>

// 构建参数注入点：CI 在 main/boards/huanzhu_bridge/ 下生成 bridge_token_override.h
// （内容形如 #define BRIDGE_TOKEN "xxx"），文件不进 git，本地编译用默认值。
#if __has_include("bridge_token_override.h")
#include "bridge_token_override.h"
#endif

// ---------------- 屏 / 音频引脚（原理图确认，与 fork config.h 一致） ----------------
#define LCD_SPI_HOST    SPI2_HOST
#define LCD_PIN_SCLK    GPIO_NUM_12
#define LCD_PIN_MOSI    GPIO_NUM_13
#define LCD_PIN_CS      GPIO_NUM_10
#define LCD_PIN_DC      GPIO_NUM_15
#define LCD_PIN_RST     GPIO_NUM_14
#define LCD_PIN_BL      GPIO_NUM_8
#define LCD_WIDTH       360
#define LCD_HEIGHT      360
#define AUDIO_INPUT_SAMPLE_RATE  16000   // 麦：ADC 采样，桥接听写要求正好是 16k
#define AUDIO_OUTPUT_SAMPLE_RATE 24000   // 喇叭：桥接合成音频就是 24k，无需转采样
#define AUDIO_I2S_SPK_GPIO_DOUT  GPIO_NUM_17
#define AUDIO_I2S_SPK_GPIO_BCLK  GPIO_NUM_18
#define AUDIO_I2S_SPK_GPIO_LRCK  GPIO_NUM_21
#define AUDIO_SPK_SD_GPIO        GPIO_NUM_16  // 只由 codec 认领，board 不要再配一次
#define AUDIO_MIC_ADC_UNIT         ADC_UNIT_1
#define AUDIO_MIC_ADC_CHANNEL      ADC_CHANNEL_5
#define AUDIO_MIC_ADC_GPIO       GPIO_NUM_6   // ADC1_CH5，ZTS6216 模拟麦
#define AUDIO_MIC_GAIN           24

// ---------------- 按键：GPIO 号是原理图证明的，方向映射是待复测的假设 ----------------
// 原理图（QS-301-AGS5P）：KEY3→GPIO3、KEY2→GPIO4、KEY1→GPIO5，三路都低有效、
// 静止时 3.3V。原理图证明不了「物理方向对应哪一路」，下面这张映射表是假设，
// 以 2026-11-04 dsh 的实测说法为初值（上=GPIO3、按=GPIO4、下=GPIO5），
// 但 dsh 的下拨结论已被原厂行为证伪，所以复测前不要把它当真理。
// 复测方法见 KEY_RETEST.md；若复测发现上下拨反了，只换下面两行，别动语义代码。
#define KEY_UP_GPIO     GPIO_NUM_3   // 假设：上拨
#define KEY_PRESS_GPIO  GPIO_NUM_4   // 按中间（这一路 dsh 实测可靠，争议最小）
#define KEY_DOWN_GPIO   GPIO_NUM_5   // 假设：下拨（dsh 曾称恒低，原厂行为证明三路都好用）

// 最终按键语义（2026-11-18 重分配；BRIDGE_PLAN.md 旧的「中间开关对话」段落已作废；
// 中间键语义 2026-11-18 先改为信息屏切屏，同日又改为“听/想”切换，见下方）：
//   上拨短按  = 下一个屏（聊天/时钟 → 我的用量 → mengapi 用量 → 天气 → 回聊天，循环；只在 IDLE）
//   下拨短按  = 上一个屏（反向循环；只在 IDLE）
//   上拨长按  = 音量 +10
//   下拨长按  = 音量 -10
//   中间短按  = “听/想”切换：空闲时开始听（开始录音）；录音中再按 = 结束录音、上传并进入“想”
//   （2026-11-18“在听”卡住修复：录音中按中键是“按下即停”，不等松开；
//   否则按住超 800ms 会被当成长按进配网，录音停不掉。录音中按中键无论按多久
//   （<3 秒）都只停录音、不进配网；配网只能在空闲时按中键长按进。）
//   中间长按  = 进入 WiFi 配网（0.8s 后松开；保留做 fallback，换 WiFi 时还能用；
//   只在非录音时有效，录音中按中键只停录音）
//   中间按住 3 秒 = 重启（逃生口，不用松开，3 秒到即重启）
// 注意：中间长按的配网是在松开时触发（0.8s~3s 之间松开）；若一直按到 3 秒，
// 触发的是重启，不会再进配网。上下拨长按仍是按住 0.8s 立即触发音量。
// 对话中（录音/上传/等回/播放）上/下拨短按忽略；中键短按只在空闲和录音时有效，
// 上传/等回/播放中按中键忽略（播放中不再打断重录，等回时不再取消）。
#define KEY_LONG_PRESS_MS   800   // 按住 >=800ms 算长按，否则算短按
#ifndef KEY_RESTART_HOLD_MS
#define KEY_RESTART_HOLD_MS 3000  // 中间按住 >=3000ms = 重启（信息屏改动新增；
// 与 main 分支 dsh 用的同名常量一致，便于合入）
#endif
#define KEY_DEBOUNCE_MS     20    // 消抖
#define KEY_POLL_MS         10    // 按键轮询间隔

// 复测模式：置 1 时，任何拨轮动作只打印三路 GPIO 原始电平，不触发任何语义，
// 专门用来做 KEY_RETEST.md 的方向复测。复测完改回 0 才能正常用。
#ifndef BRIDGE_KEY_LOG_ONLY
#define BRIDGE_KEY_LOG_ONLY 0   // 复测版：构建时 -DBRIDGE_KEY_LOG_ONLY=1 覆盖（见 KEY_RETEST.md）
#endif

// ---------------- 桥接服务（单位 Mac mini 上的 bridge_v2.py） ----------------
// HOST：Mac mini 在单位局域网里的 IP（2026-11-07 测得 192.168.1.198）。
// 板子在单位和 Mac 同一个局域网，用这个 IP 直连。Tailscale 设备名 mac-mini
// 板端 DNS 解析不到，不要再改回去。注意这是 DHCP 地址，变了要同步改这里，
// 长期办法是给 Mac 做 DHCP 保留。
#ifndef BRIDGE_HOST
#define BRIDGE_HOST "192.168.1.198"
#endif
#ifndef BRIDGE_PORT
#define BRIDGE_PORT 8765
#endif
// TOKEN：编译时从构建参数传入，不要把真实 token 提交到公开仓库。
// 例如：idf.py build -DBRIDGE_TOKEN='"你的token"'，或在 sdkconfig 里定义。
#ifndef BRIDGE_TOKEN
#define BRIDGE_TOKEN "change-me"
#endif

// ---------------- 行为阈值 ----------------
#define BRIDGE_RECORD_MAX_S    30    // 单次录音上限 30 秒（听写上限 60 秒，留余量）
#define BRIDGE_RECORD_TIMEOUT_MS 30000  // 录音墙钟超时（2026-11-18“在听”卡住修复）：
                                      // 从开始录音起算，即使麦克风没给数据（got 不涨，
                                      // 采样数上限永远到不了），30 秒后也强制结束上传，
                                      // 绝不在“聆听中”卡死。与 BRIDGE_RECORD_MAX_S 一致。
#define BRIDGE_POLL_INTERVAL_MS 1000 // 等回复时每 1 秒轮询一次 /esp/reply
#define BRIDGE_HTTP_TIMEOUT_MS  15000 // 单次 HTTP 超时
#define BRIDGE_VOLUME_DEFAULT  80    // 播放音量初值 0-100（软件增益，不动 codec）
#define BRIDGE_VOLUME_STEP     10

// ---------------- 信息屏（2026-11-18） ----------------
// 板子只在切到信息屏时问桥接要一次数据（/esp/info），不轮询。
// 桥接侧缓存：天气 45 分钟、mengapi 额度 5 分钟（见 bridge-info-endpoint.md）。
// 板端不直接调任何外部接口，只调桥接的 /esp/info。
// 注意：BRIDGE_INFO_HTTP_TIMEOUT_MS 目前未被 bridge_client.cc 使用——
// a549b58 的 bridge_client.cc 用的是工程自带的 Http 抽象（CreateHttp），
// 超时由它内部控制，没有 per-request 超时参数。本常量保留作参考，
// 若将来换回 esp_http_client 再启用。
#define BRIDGE_INFO_HTTP_TIMEOUT_MS 10000  // 预留：GET /esp/info 单次超时（毫秒）

// ---------------- 表情 + 自动睡眠 + 字幕停留（2026-11-09） ----------------
// 表情：bridge_app 在状态变化时调 bridge_hal_set_emotion()，名字必须与
// assets 分区 index.json 的 emoji_collection 一致（精简包 5 个大脸：
// delicious、silly、funny、sleepy、confused；待机 sleepy、录音 funny、
// 等回复 confused、播放 silly）。
// 自动睡眠：IDLE 下无按键超过下面分钟数就关背光（GPIO8），任意按键唤醒；
// 只关屏不断 WiFi（真深睡会断桥），0 = 不启用。
#define BRIDGE_IDLE_SLEEP_MINUTES 5
// 字幕停留：回复播完后，字幕保留下面分钟数再消失（回"你好MOSS"）；
// 新对话开始会直接替换它。0 = 不停留（播完立刻回"你好MOSS"，旧行为）。
#define BRIDGE_SUBTITLE_HOLD_MINUTES 3

// ---------------- 钓鱼模式（咬钩自动收杆） ----------------
// 检测频率：
//   0        = 多频段自动模式（默认，免标定）
//              同时盯 700/900/1200/1600/2000/2600Hz 六个频段，各自跟踪本底，
//              任意一个相对突起 + 总能量抬起就触发。覆盖 WoW 各版本咬钩音主频。
//              WoW 咬钩音随音效版本约 800~2500Hz，这个集合能盖住。
//   具体数字 = 单频点模式。先按下面"标定"跑一次，把 [spectrum] 里最强的那个填进来
//              （例如 1500）。单频点最不容易误触，适合周围有音乐/说话的环境。
// 标定方法：BRIDGE_REEL_CALIBRATE=1 构建，或钓鱼中长按中间切到标定模式，
//           抛竿后看串口 [spectrum] 的 TOP5，记下咬钩那一刻最强的频点。
#ifndef BRIDGE_REEL_TARGET_HZ
#define BRIDGE_REEL_TARGET_HZ 0
#endif
// 触发冷却：命中一次后的静默期，防止一声叮咚连放
#ifndef BRIDGE_REEL_COOLDOWN_MS
#define BRIDGE_REEL_COOLDOWN_MS 700
#endif
// ---- 拟人收杆延迟区间（重点参数，改这里就够了） ----
// 语义：从"检测到咬钩音"到"发出空格"之间插一段随机等待。
// 依据：人对手/鼠标的简单听觉反应时 200~300ms，带判断（听见 → 确认 → 按）
//       普遍 350~900ms，直方图单峰右拖（长尾在慢侧）。
// 默认 [350, 900]ms，峰值偏快侧，另有 10% 概率追加 200~500ms 长尾。
//
// ★ 上限别贪大：咬钩后有"鱼跑掉"的收杆窗口，长尾+主体最多 1400ms，
//   留足余量。想更保守就把 MAX 调到 700、长尾概率调到 0.04。
//   下限别低于 300（太整齐反而是特征）。
#ifndef BRIDGE_REEL_MIN_MS
#define BRIDGE_REEL_MIN_MS 350
#endif
#ifndef BRIDGE_REEL_MAX_MS
#define BRIDGE_REEL_MAX_MS 900
#endif
#ifndef BRIDGE_REEL_LONG_TAIL_MAX
#define BRIDGE_REEL_LONG_TAIL_MAX 500
#endif
#ifndef BRIDGE_REEL_LONG_TAIL_PROB
#define BRIDGE_REEL_LONG_TAIL_PROB 0.10f
#endif

// ---- 自动抛竿（全挂机循环） ----
// 1 = 收杆后自动抛下一竿（默认）。抛竿动作见下面的 BRIDGE_REEL_CAST_USE_MOUSE。
// 0 = 只自动收杆，每竿自己抛；钓鱼中【短按下拨】可让板子代抛一竿。
#ifndef BRIDGE_REEL_AUTO_CAST
#define BRIDGE_REEL_AUTO_CAST 1
#endif
// ---- 抛竿动作：鼠标左键 还是 键盘按键 ----
// 1 = 鼠标左键单击（默认）。魔兽里装了钓鱼插件、把左键绑成抛竿快捷键时走这条：
//     点水面就能抛竿。光标停在哪儿就点哪儿（幻珠不移动光标），
//     抛竿前确认光标在水面上，别停在技能条/UI 上。
// 0 = 键盘按键（用下面的 BRIDGE_REEL_CAST_KEY）。没装插件时走这条：
//     游戏侧要求把"钓鱼"技能拖到动作条格位（默认 1 号格 = 数字 1）。
#ifndef BRIDGE_REEL_CAST_USE_MOUSE
#define BRIDGE_REEL_CAST_USE_MOUSE 1
#endif
// 抛竿用的键（HID Usage，仅 CAST_USE_MOUSE=0 时用）：0x1E = 数字 1，0x1F = 2，0x14 = Q。
// 游戏里把钓鱼技能放在哪个动作条格位，这里就填对应的键。
#ifndef BRIDGE_REEL_CAST_KEY
#define BRIDGE_REEL_CAST_KEY 0x1E   // 键盘 1
#endif
#ifndef BRIDGE_REEL_CAST_HOLD_MS
#define BRIDGE_REEL_CAST_HOLD_MS 60
#endif
// 进钓鱼模式后多少 ms 抛第一竿（给你切回游戏窗口留时间）
#ifndef BRIDGE_REEL_FIRST_CAST_MS
#define BRIDGE_REEL_FIRST_CAST_MS 4000
#endif
// 收杆 → 下一竿之间的拟人间隔（同一套三角分布+长尾逻辑）
#ifndef BRIDGE_REEL_RECAST_MIN_MS
#define BRIDGE_REEL_RECAST_MIN_MS 1200
#endif
#ifndef BRIDGE_REEL_RECAST_MAX_MS
#define BRIDGE_REEL_RECAST_MAX_MS 3500
#endif
// 抛竿后没听到咬钩音多久强制重抛。WoW 单次钓鱼最长约 30s（跑鱼后浮标消失），
// 35s = 30s + 余量。AUTO_CAST=0 时只打日志提醒、不代抛。
#ifndef BRIDGE_REEL_CAST_TIMEOUT_MS
#define BRIDGE_REEL_CAST_TIMEOUT_MS 35000
#endif

// ---- 标定模式开关 ----
// 1 = 下拨长按进入"标定模式"：只扫频、每 5 秒打一行 [spectrum] TOP5，不发任何动作。
//     用它把 BRIDGE_REEL_TARGET_HZ 填准，填完改回 0 重新构建。
#ifndef BRIDGE_REEL_CALIBRATE
#define BRIDGE_REEL_CALIBRATE 0
#endif

// ---- 收杆动作：鼠标左键 还是 键盘按键 ----
// 1 = 鼠标左键单击（默认）。钓鱼是"左键抛竿、左键收杆"的玩法就走这条：
//     WoW 收杆本质是对浮标做一次左键交互，键盘按键根本按不到。
//     挂机前把光标停在浮标上；幻珠不会移动光标，光标在哪儿就点哪儿。
// 0 = 键盘按键（用下面的 BRIDGE_REEL_KEY_CODE），适合把"与目标互动"绑到键位的人。
#ifndef BRIDGE_REEL_USE_MOUSE
#define BRIDGE_REEL_USE_MOUSE 1
#endif
// 鼠标按下的保持时长。40ms 足够被 WoW 识别；太短（<15ms）客户端可能丢点击。
#ifndef BRIDGE_REEL_CLICK_HOLD_MS
#define BRIDGE_REEL_CLICK_HOLD_MS 40
#endif

// ---- 键盘收杆键（BRIDGE_REEL_USE_MOUSE = 0 时才用）----
// HID Usage ID（不是 ASCII）：空格 = 0x2C，F = 0x09，E = 0x08，1 = 0x1E，2 = 0x1F。
// 游戏里把"与目标互动 / 拾取"绑到这个键就行；改这边等于换键，不用动代码。
#ifndef BRIDGE_REEL_KEY_CODE
#define BRIDGE_REEL_KEY_CODE 0x2C   // Space
#endif
// 按下保持时长：60ms 足够被客户端识别，太短有丢键风险。
#ifndef BRIDGE_REEL_KEY_HOLD_MS
#define BRIDGE_REEL_KEY_HOLD_MS 60
#endif

#endif  // _BRIDGE_CONFIG_H_
