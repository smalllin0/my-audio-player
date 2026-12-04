#ifndef MY_AUDIO_SINK_H
#define MY_AUDIO_SINK_H

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "my_audio_types.h"


/// @brief 音频输出接口
/// @note 用户只需关心如何把这段 PCM 按采样率送出。
/// 播放器保证：同一份配置下 sink 的格式是**固定**的，整个生命周期只 Open 一次
/// （异常退化时才会 Close + Open 换一次）。不提供「中途重配」接口——
/// 硬件换格式就是关掉重开，要不要保尾音由实现自己在 Close 里决定。
class AudioSink {
public:
    virtual ~AudioSink() = default;

    /// @brief 按指定的 PCM 格式打开硬件
    virtual esp_err_t Open(const PcmFormat& fmt) = 0;

    /// @brief 暂停输出
    virtual esp_err_t Pause() = 0;

    /// @brief 恢复输出
    virtual esp_err_t Resume() = 0;

    /// @brief 非阻塞写入数据
    /// @return 实际写入数据长度
    virtual size_t Write(const void* data, size_t len) = 0;

    /// @brief 播放完音频再返回
    /// @param timeout_ms 最长等待，0 = 按 sink 自身估算
    virtual esp_err_t Drain(uint32_t timeout_ms = 0);

    /// @brief 关闭硬件
    virtual esp_err_t Close() = 0;
};

inline esp_err_t AudioSink::Drain(uint32_t /* timeout_ms */) {
    return ESP_OK;
}

/// @brief I2S 标准模式输出配置
/// @note 引脚填 GPIO 编号，-1 表示不使用。
struct I2sSinkConfig {
    int      port          = 0;     // I2S 端口号（I2S_NUM_0 / I2S_NUM_1）
    int      pin_bclk      = 4;     // BCK / SCLK
    int      pin_ws        = 5;     // WS / LRCK
    int      pin_dout      = 6;     // DATA 输出
    int      pin_mclk      = -1;    // MCLK，多数功放不需要
    uint32_t dma_desc_num  = 6;     // DMA 描述符数量
    uint32_t dma_frame_num = 240;   // 每个描述符的帧数
};

/// @brief I2S 直接输出
/// @note 适用于内置 DAC 的功放：MAX98357A / PCM5102 / NS4168 等。
class I2sSink : public AudioSink {
public:
    explicit I2sSink(const I2sSinkConfig& cfg = I2sSinkConfig());
    ~I2sSink() override;

    I2sSink(const I2sSink&)            = delete;
    I2sSink& operator=(const I2sSink&) = delete;

    esp_err_t Open(const PcmFormat& fmt) override;
    esp_err_t Pause() override;
    esp_err_t Resume() override;
    size_t    Write(const void* data, size_t len) override;
    esp_err_t Drain(uint32_t timeout_ms = 0) override;
    esp_err_t Close() override;

    bool opened() const;

private:
    struct Impl;
    Impl* impl_;
};

#endif  // MY_AUDIO_SINK_H
