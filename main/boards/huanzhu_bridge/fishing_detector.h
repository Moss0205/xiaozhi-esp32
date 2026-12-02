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
// 参考：WoW 咬钩提示音是短促高频"叮"，主频随音效版本不同（约 800~2500Hz），
// 所以必须先 SPECTRUM 标定 TARGET_HZ，不要照抄 1000。
#pragma once

#include <stdint.h>
#include <stddef.h>

struct FishingDetectorConfig {
    float sample_rate_hz;   // PCM 采样率，幻珠上行是 16000
    int   block_samples;    // 每次 detect() 传入的样本数，建议 256（=16ms）
    float target_hz;        // 标定出的咬钩主频
    float tone_floor;       // 绝对下限，防止极安静环境下本底为 0 导致乱触发
    float k_tone;           // 相对倍数：tone > k_tone * 本底tone 才算响
    float k_rms;            // 相对倍数：rms  > k_rms  * 本底rms 才算有声音
    int   hold_blocks;      // 需要连续超标的块数（上升沿确认），建议 2
    int   cooldown_ms;      // 触发后静默时间，建议 700
    int   scan_bands_hz;    // 标定模式扫频的步进，0=关闭扫频
};

struct FishingDetectorStats {
    float rms;              // 当前块总能量
    float tone;             // 当前块 target_hz 上的归一化幅度
    float tone_base;        // 学习到的安静本底 tone
    float rms_base;         // 学习到的安静本底 rms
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

private:
    float Goertzel(const int16_t* pcm, size_t n, float freq_hz) const;
    void  UpdateBaseline(float tone, float rms, bool triggered);

    FishingDetectorConfig cfg_;
    FishingDetectorStats  stats_;

    // Goertzel 的角频率系数缓存：target 固定时省一次 cosf
    float coeff_target_;
    // 冷却剩余毫秒（必须是成员：static 局部会让多实例共享状态）
    float cooldown_left_ms_;
};
