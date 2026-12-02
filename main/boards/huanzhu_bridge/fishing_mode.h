// 钓鱼模式（huanzhu_bridge 变体）
//
// 入口：由 bridge_app 的按键语义调用（绑在某个空闲拨轮方向上）。
// 行为：进入后循环读 PCM → FishingDetector → 命中时 human_delay 等待
//       [BRIDGE_REEL_MIN_MS, BRIDGE_REEL_MAX_MS] → 发收杆动作
//       （默认鼠标左键单击；BRIDGE_REEL_USE_MOUSE=0 时改发键盘键）。
//
// 与对话模式的互斥：钓鱼模式占用 mic（ADC）与音频上行，对话模式也用同一
// 通路。进入钓鱼时把对话状态机强制归 IDLE 并停止录音；退出后由 bridge_app
// 恢复正常语义。
#pragma once

#include <stdint.h>

namespace fishing {

// 模式状态
enum class Mode {
    kOff = 0,        // 未启用（正常对话语义）
    kOn,             // 挂机中：检测咬钩 → 拟人延迟 → 收杆
    kCalibrating,    // 标定中：打印扫频 TOP5，用户按提示填 TARGET_HZ
};

// 进入钓鱼模式。会停止对话状态机的录音/播放。
// 返回 false = BLE HID 启动失败（此时不要进入挂机，让用户看到日志）。
bool Enter(Mode mode);

// 退出钓鱼模式，恢复对话语义。
void Exit();

// 当前是否在钓鱼模式（On 或 Calibrating）。
bool Active();

// 主轮询：由 bridge_app 的主循环每帧调用（约 20~30ms 一次）。
// 在钓鱼模式下喂 PCM 给检测器；命中时执行拟人延迟 + 发空格。
void Poll();

// 收杆计数（用于屏幕显示）。
int HitCount();

// 强制清零计数（长按退出时用）。
void ResetCount();

// 立刻发一次收杆动作（鼠标左键 / 键盘键），不等咬钩、不加拟人延迟。
// 用途：先验证"点击到底有没有送进游戏"，不必等真咬钩。绑在钓鱼中长按上拨。
// 返回 false = 没连主机 / 协议模式不支持 / 主机拒绝报告。
bool TestAction();

// 挂机 <-> 标定 之间切换（绑在钓鱼中长按中间）。
// 标定模式只打印 [spectrum] 扫频、不发任何动作，用来定 BRIDGE_REEL_TARGET_HZ。
void ToggleCalibration();

// 收杆动作在"鼠标左键"和"键盘按键"之间切换（绑在钓鱼中短按上拨），
// 初始值来自 BRIDGE_REEL_USE_MOUSE。运行时切换，不用重新编译。
void ToggleAction();

// 让板子立刻代抛一竿（绑在钓鱼中短按下拨）。自动循环关闭时这就是"补抛"；
// 自动循环开启时也会重置超时计时。
void CastNow();

// 当前是否用鼠标左键收杆（否则是键盘 BRIDGE_REEL_KEY_CODE）。
bool UsingMouse();

}  // namespace fishing
