#include "my_audio_types.h"

const char* StreamTypeName(StreamType type)
{
    switch (type) {
        case StreamType::kAuto:    return "AUTO";
        case StreamType::kInvalid: return "INVALID";
        case StreamType::kMp3:     return "MP3";
        case StreamType::kAac:     return "AAC";
        case StreamType::kWav:     return "WAV";
        case StreamType::kFlac:    return "FLAC";
        case StreamType::kOgg:     return "OGG";
        case StreamType::kM4a:     return "M4A";
        case StreamType::kTs:      return "TS";
        case StreamType::kAmrNb:   return "AMR-NB";
        case StreamType::kAmrWb:   return "AMR-WB";
        case StreamType::kG711A:   return "G711A";
        case StreamType::kG711U:   return "G711U";
        case StreamType::kPcm:     return "PCM";
        case StreamType::kAdpcm:   return "ADPCM";
        default:                   return "?";
    }
}
