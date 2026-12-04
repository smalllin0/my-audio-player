#ifndef MY_AUDIO_TYPES_H
#define MY_AUDIO_TYPES_H

#include <cstdint>

/// @brief PCM 输出格式（sink 消费的格式）
struct PcmFormat {
    uint32_t sample_rate     = 0;
    uint8_t  bits_per_sample = 0;
    uint8_t  channels        = 0;
};

/// @brief PCM 格式相同操作符重载
inline bool operator==(const PcmFormat& a, const PcmFormat& b) {
    return a.sample_rate == b.sample_rate &&
           a.bits_per_sample == b.bits_per_sample &&
           a.channels == b.channels;
}
/// @brief PCM 格式不相同操作符重载
inline bool operator!=(const PcmFormat& a, const PcmFormat& b) { return !(a == b); }

/// @brief 输入流类型（容器 + 编码的概念）
enum class StreamType : uint8_t {
    kAuto    = 0,   // 由组件嗅探首包判定，其余需显式指定。
    kInvalid,       // 不支持
    kMp3,
    kAac,           // ADTS 裸流
    kWav,           // RIFF/WAVE（内部可为 PCM / IMA-ADPCM / G711）
    kFlac,
    kOgg,           // Ogg 封装（Vorbis / Opus / FLAC）
    kM4a,           // MP4 容器内的 AAC / ALAC / MP3（moov 须在 mdat 前）
    kTs,
    kAmrNb,
    kAmrWb,
    kG711A,
    kG711U,
    kPcm,           // 裸 PCM（采样率/声道须与输出一致）
    kAdpcm,
};

const char* StreamTypeName(StreamType type);

#endif  // MY_AUDIO_TYPES_H
