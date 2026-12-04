// my-audio 内部接口：不对外暴露，把 esp_audio_codec 关在一个 .cc 里。
//
// 换解码器（比如改用 esp_extractor + esp_audio_dec，或只留 PCM 直通）时，
// 只需要重新实现 AudioDecoder 并替换 CreateAudioDecoder()，播放器逻辑不动。
#ifndef MY_AUDIO_INTERNAL_H
#define MY_AUDIO_INTERNAL_H

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "my_audio_types.h"

/// @brief 解码结果
enum class DecodeResult : uint8_t {
    kFrame,             // 数据成功解出了一帧 PCM
    kNeedInput,         // 数据不足，还需要继续 Feed
    kOutputTooSmall,    // 输出缓冲不足，needed 中为需要的字节数
    kError,             // 错误
};

/// @brief 音频解码器抽像接口
class AudioDecoder {
public:
    virtual ~AudioDecoder() = default;

    virtual esp_err_t Open(StreamType type) = 0;

    /// @brief 复位解析器与解码器状态，供下一段同格式码流复用。
    ///
    /// 连续播放多个文件时，重建解码器要重新分配内部缓冲（MP3 约 28 KB），
    /// 而流边界上只差一个复位。注意复位不会改变已打开的类型：换格式
    /// （比如 MP3 换 WAV）仍然必须 Close + Open。
    virtual esp_err_t Reset() = 0;


    /// @brief 处理一次解码
    /// @param consumed  解析器消费掉的输入字节数（可能小于 in_len）
    /// @param out_len   实际产出的 PCM 字节数，为 0 表示还要更多输入
    /// @param needed    kOutputTooSmall 时给出所需输出缓冲大小
    virtual DecodeResult Process(const uint8_t* in, size_t in_len, bool eos,
                                 size_t& consumed, uint8_t* out, size_t out_cap,
                                 size_t& out_len, size_t& needed) = 0;

    /// 解码信息。需对首帧进行探测后才可用。
    /// @note 只取 PCM 格式，未返回码率
    virtual esp_err_t GetInfo(PcmFormat& fmt) = 0;

    virtual const char* Name() const = 0;

    /// @brief 释放底层资源
    /// @note 实现方的析构函数**必须**调用它：播放器只负责 delete，
    ///       不保证在 delete 前显式调用 Close()（避免重复关闭）。
    virtual void Close() = 0;
};

/// @brief 创建默认解码器
AudioDecoder* CreateAudioDecoder();

/// @brief 检查该流类型在当前固件里是否可用
/// 依赖编译期配置（menuconfig 里勾了哪些解码器），是纯查询，任何时刻都能调。
bool IsStreamTypeSupported(StreamType type);

/// @brief 按首包魔数判定流类型。
/// @note　len 建议 >= 16；无法判定时返回 StreamType::kInvalid
StreamType DetectStreamType(const uint8_t* data, size_t len);

#endif  // MY_AUDIO_INTERNAL_H
