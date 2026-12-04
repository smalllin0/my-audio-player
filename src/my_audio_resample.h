#ifndef MY_AUDIO_RESAMPLE_H
#define MY_AUDIO_RESAMPLE_H

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "my_audio_types.h"

/// @brief 定点线性插值重采样器
///
/// 只在「解码器原生格式 ≠ sink 固定格式」时介入，一次解决三件事：
///   - 采样率：按 src/dst 的比例线性插值，全程 Q32 定点，无浮点、无除法
///   - 声道：单→双复制、双→单取均值
///   - 位深：源位深折算到 int16 中间域，再写回 dst 位深
///
/// 位深模板按 Kconfig 裁剪（menuconfig → MyAudio 组件配置）：
///   - 16 bit 恒支持；
///   - 8/24/32 bit 分别由 MY_AUDIO_RS_BITS_8/24/32 控制，
///     未勾选的位深在 Configure() 里直接返回 ESP_ERR_NOT_SUPPORTED，
///     连对应的读写循环都不会出现在固件里。
///
/// 相位与「上一块的最后一帧」都跨调用保留，所以连续多次 Process() 拼出来
/// 是一条连续的波形。若每块各自从 0 相位重来，解码帧边界上会出现台阶，
/// 听感就是每个音频帧（MP3 约 26 ms）一次的周期性咔哒。
class AudioResampler {
public:
    /// @brief 该位深是否有被编进固件（16 恒为 true）
    static bool BitsSupported(uint8_t bits);

    /// @brief 配置源/目标格式
    /// @return ESP_ERR_INVALID_ARG 格式非法或两边相同；
    ///         ESP_ERR_NOT_SUPPORTED 位深未编入固件 / 声道 / 比例超出支持范围
    esp_err_t Configure(const PcmFormat& src, const PcmFormat& dst);

    /// @brief 复位相位。每段新流开始时调用，避免上一段的相位尾巴串进来
    void Reset();

    /// @brief 转换 in_len 字节的输入，最多需要多少字节输出缓冲
    size_t MaxOutBytes(size_t in_len) const;

    /// @brief 转换一块 PCM（须整帧）。out_cap 需 >= MaxOutBytes(in_len)
    /// @return 实际产出的字节数；0 表示这块太短、插值点落在下一块，
    ///         此时状态已保存，继续喂数据即可，不会丢样本
    size_t Process(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_cap);

private:
    PcmFormat src_{};         // 源格式
    PcmFormat dst_{};         // 目标格式（位深见 Kconfig）
    int64_t   step_{0};       // src_rate / dst_rate，Q32
    int64_t   pos_{0};        // 读位置，相对「本块第 0 帧」，Q32，可为负
    int16_t   prev_[2]{};     // 上一块的最后一帧（插值跨块要用），int16 中间域
    bool      has_prev_{false};
    bool      ready_{false};
};

#endif  // MY_AUDIO_RESAMPLE_H
