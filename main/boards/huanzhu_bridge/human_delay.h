// 拟人延迟器 —— 让"咬钩 → 收杆"之间的等待落在可配置的随机区间里。
//
// 为什么需要：固件从检测到咬钩到发空格是毫秒级（0.01~0.1s 量级），
// 而人类从"看到/听到上鱼提示"到按收杆键，简单反应时 200~300ms，
// 带决策（看见鱼 → 决定按）普遍 500~1200ms，且有长尾。
// 如果每次都是固定 0.05s 收杆，行为特征（ stimulus→response 恒定间隔）
// 在服务器日志里就是一条水平线 —— 恒定模式比慢更扎眼。
//
// 设计：
//   1. 每次触发从 [min_ms, max_ms] 均匀抽一个值（不连续重复用同一值）；
//   2. 区间内做"两头偏低、中间偏多"的三角分布加权（比均匀更像人类分布，
//      人类反应时直方图是单峰的，不是平的）；
//   3. 连续两次抽出的差值强制 ≥ MIN_GAP_BETWEEN_MS，避免出现
//      "999ms, 1000ms, 999ms" 这种机械感的小抖动；
//   4. 长尾：小概率（P_LONG_TAIL）追加一段额外延迟，模拟"走神/手滑"，
//      长尾让直方图右拖，是真人数据最常见的形状；
//   5. 抖动分两段：先睡主体，再睡剩余，中间再微抖一次（分两步的随机
//      睡眠比一步到位更难被前后关联）。
//
// 所有参数在 bridge_config.h 配置（BRIDGE_REEL_*），都有安全默认值。
#pragma once

#include <stdint.h>

namespace fishing {

struct HumanDelayConfig {
    int min_ms;              // 区间下限（含）。默认 400
    int max_ms;              // 区间上限（含）。默认 1600
    int long_tail_extra_max; // 长尾最大追加量。默认 900（0 = 关闭长尾）
    float long_tail_prob;    // 触发长尾的概率 0~1。默认 0.12
};

// 返回 true = 配置合法。不合法时把字段夹回安全范围。
bool ValidateDelayConfig(HumanDelayConfig& cfg);

// 抽一次延迟并阻塞等待。内部自动分两段睡，中间重新微抖。
// 在钓鱼模式触发收杆时调用。
void WaitHumanLike(const HumanDelayConfig& cfg);

// 只抽不睡 —— 想在屏幕上先显示"等待 xxx ms"再睡时用。
int  SampleDelay(const HumanDelayConfig& cfg);

// 睡一个已抽好的值（两段式 + 抖动）。与 SampleDelay 配对使用：
// 先 SampleDelay 拿到显示值，再 WaitSampled 睡同一个值，
// 保证"屏幕显示的毫秒数 == 实际睡的毫秒数"。
void WaitSampled(int total_ms);

// 重置内部状态（上次抽样值、RNG 种子）。切模式/重启时调用一次。
void ResetDelayState();

}  // namespace fishing
