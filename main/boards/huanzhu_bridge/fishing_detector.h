// 咬钩音检测器 —— 纯 DSP，不依赖任何板级/IDF 接口，可单独跑单元测试。
// 输入：16kHz 单声道 int16 PCM（来自 ADC 通路）；输出：是否检测到咬钩音。
//
// 与 WorkBuddy 那版（fish-bite-autoreel）的三点差别：
//   1. 阈值用「相对本底」而不是绝对值。绝对 TONE_THRESHOLD 会随游戏音量、
//      系统采样率漂移；这里长期跟踪 tone/rms 的安静本底，触发条件写成
//      tone > max(tone_floor, K_TONE * tone_base) —— 音量开一半也照样能用。
//   2. 要求「上升沿」+ 持续若干块。单块超标不算，避免咔哒声/爆音误触。
//   3. 冷却期内不重复触发，且记录触发次数供 UI 显示。
//
// 参考：WoW 咬钩提示音是短促高频"叮/扑通"，主频随音效版本不同（约 800~2500Hz）。
// 两个工作模式：
//   target_hz > 0  → 单频点模式：只盯这一个频点，最省 CPU、最不容易误触，
//                    但要先用标定模式（kCalibrating 打印 [spectrum]）把频率填准。
//   target_hz <= 0 → 多频段自动模式（默认）：同时盯 6 个频段（700/900/1200/1600/2000/2600Hz），
//                    每个频段各自跟踪本底，任意一个突起就触发。免标定，
//                    代价是误触概率略高（音乐里正好有这几个频率时会响）。
// 误触太多 → 把 BRIDGE_REEL_TARGET_HZ 填成标定出来的具体频率，回到单频点模式。
#pragma once

#include <stdint.h>
#include <stddef.h>

// 多频段自动模式最多几个频段
#define FISHING_MAX_BANDS 6

struct FishingDetectorConfig {
    float sample_rate_hz;   // PCM 采样率，幻珠上行是 16000
    int   block_samples;    // 每次 detect() 传入的样本数，建议 256（=16ms）
    float target_hz;        // 咬钩主频；<=0 = 多频段自动模式
    float tone_floor;       // 绝对下限，防止极安静环境下本底为 0 导致乱触发
    float rms_floor;        // 总能量绝对下限，防止零样本噪声里的单点毛刺激活频段
    float k_tone;           // 相对倍数：tone > k_tone * 本底tone 才算响
    float k_rms;            // 相对倍数：rms  > k_rms  * 本底rms 才算有声音
    int   hold_blocks;      // 需要连续超标的块数（上升沿确认），建议 2
    int   cooldown_ms;      // 触发后静默时间，建议 700
    int   scan_bands_hz;    // 标定模式扫频的步进，0=关闭扫频
};

struct FishingDetectorStats {
    float rms;              // 当前块总能量
    float tone;             // 当前块命中的最大频段幅度
    float tone_base;        // 该频段的安静本底
    float rms_base;         // 学习到的安静本底 rms
    float hot_hz;           // 当前块突起最明显的频点（日志用）
    int   hits;             // 累计触发次数
    int   consecutive;      // 当前连续超标块数
    bool  armed;            // 是否在冷却中
};

class FishingDetector {
public:
    FishingDetector();

    void Configure(const FishingDetectorConfig& cfg);
    const FishingDetectorConfig& config() const { return cfg_; }

    // 喂一块 PCM（长度应为 cfg_.block_samples，不足也没问题，按实际长度算）。
    // 返回 true = 本块判定为咬钩（已含上升沿确认与冷却）。
    bool Detect(const int16_t* pcm, size_t count);

    // 标定模式：对当前块扫 200~4000Hz，把前 N 个最强频点写进 out_hz/out_mag
    // （数组容量由调用方保证，本函数最多填 5 个）。返回实际填了几个。
    int  SpectrumTop(const int16_t* pcm, size_t count, float* out_hz, float* out_mag, int max_out);

    // 环境突变（切音源、改音量）时调用，让本底重新收敛。
    void ResetBaseline();

    const FishingDetectorStats& stats() const { return stats_; }

    // 当前生效的频点数量与频点（自动模式下是 6 个，单频点模式下是 1 个）。
    int   band_count() const { return n_bands_; }
    float band_hz(int i) const { return (i >= 0 && i < n_bands_) ? band_hz_[i] : 0.0f; }

private:
    float Goertzel(const int16_t* pcm, size_t n, float freq_hz) const;
    // 用缓存系数算某一频段的幅度（Detect 的热路径）
    float BandTone(const int16_t* pcm, size_t n, int band) const;
    void  UpdateBaseline(float rms, bool triggered);

    FishingDetectorConfig cfg_;
    FishingDetectorStats  stats_;

    // Goertzel 的角频率系数缓存：省掉每块一次 cosf
    float coeff_target_;

    int   n_bands_;
    float band_hz_[FISHING_MAX_BANDS];
    float band_coeff_[FISHING_MAX_BANDS];
    float band_base_[FISHING_MAX_BANDS];
    float band_tone_[FISHING_MAX_BANDS];

    // 冷却剩余毫秒（必须是成员：static 局部会让多实例共享状态）
    float cooldown_left_ms_;
};
