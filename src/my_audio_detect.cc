#include "my_audio_internal.h"

#include <cstring>

namespace {

bool StartsWith(const uint8_t* d, size_t n, const char* magic, size_t magic_len)
{
    return n >= magic_len && memcmp(d, magic, magic_len) == 0;
}

}  // namespace

/// @brief 自动检测音频流类型
StreamType DetectStreamType(const uint8_t* data, size_t len)
{
    if (!data || len < 4) return StreamType::kInvalid;

    if (len >= 12 && StartsWith(data, len, "RIFF", 4) && memcmp(data + 8, "WAVE", 4) == 0) {
        return StreamType::kWav;
    }
    if (StartsWith(data, len, "fLaC", 4))       return StreamType::kFlac;
    if (StartsWith(data, len, "OggS", 4))       return StreamType::kOgg;
    if (StartsWith(data, len, "#!AMR-WB", 8))   return StreamType::kAmrWb;
    if (StartsWith(data, len, "#!AMR\n", 6))    return StreamType::kAmrNb;
    if (StartsWith(data, len, "ID3", 3))        return StreamType::kMp3;
    // MP4/M4A: 前 4 字节是 box 长度，第 4~7 字节是 'ftyp'
    if (len >= 12 && memcmp(data + 4, "ftyp", 4) == 0) return StreamType::kM4a;

    // ADTS: sync 12bit 全 1，且 layer 两位为 00
    if (len >= 2 && data[0] == 0xFF && (data[1] & 0xF6) == 0xF0) return StreamType::kAac;
    // MP3: 帧同步 11bit 全 1
    if (len >= 2 && data[0] == 0xFF && (data[1] & 0xE0) == 0xE0) return StreamType::kMp3;

    // TS: 每 188 字节一个 0x47
    if (data[0] == 0x47 && (len < 189 || data[188] == 0x47)) return StreamType::kTs;

    // 认不出就是认不出，交给调用方报错；不猜 MP3（猜错会拖到解码阶段才暴露）
    return StreamType::kInvalid;
}
