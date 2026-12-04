// 解码器适配层：将 esp_audio_simple_dec 包成 AudioDecoder。
#include "my_audio_internal.h"

#include <cstring>
#include <new>

#include "esp_audio_simple_dec.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_audio_types.h"
#include "esp_log.h"


namespace {

constexpr const char* TAG = "MyAudioDec";

/// @brief 一次性把组件内置的解码器与容器解析器注册进运行时注册表
/// @note esp_audio_codec 2.x 不会自动注册，库里 check_audio_type 查的是运行时表；
///       不注册的话所有类型都会返回 ESP_AUDIO_ERR_NOT_SUPPORT（0x106），
///       表现就是 "解码器组件配置该类型的解码： MP3" 后直接失败
void EnsureCodecsRegistered()
{
    static const bool registered = [] {
        const esp_audio_err_t dec_ret    = esp_audio_dec_register_default();
        const esp_audio_err_t simple_ret = esp_audio_simple_dec_register_default();
        if (dec_ret != ESP_AUDIO_ERR_OK || simple_ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGW(TAG, "解码器注册异常: dec=0x%X simple=0x%X",
                     static_cast<unsigned>(dec_ret), static_cast<unsigned>(simple_ret));
        }
        return true;
    }();
    (void)registered;
}

/// @brief 将流类型转换为底层 esp_audio_simple_dec 的类型。
esp_audio_simple_dec_type_t ToSimpleType(StreamType t)
{
    switch (t) {
        case StreamType::kMp3:   return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        case StreamType::kAac:   return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
        case StreamType::kWav:   return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
        case StreamType::kFlac:  return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
        case StreamType::kOgg:   return ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
        case StreamType::kM4a:   return ESP_AUDIO_SIMPLE_DEC_TYPE_M4A;
        case StreamType::kTs:    return ESP_AUDIO_SIMPLE_DEC_TYPE_TS;
        case StreamType::kAmrNb: return ESP_AUDIO_SIMPLE_DEC_TYPE_AMRNB;
        case StreamType::kAmrWb: return ESP_AUDIO_SIMPLE_DEC_TYPE_AMRWB;
        case StreamType::kG711A: return ESP_AUDIO_SIMPLE_DEC_TYPE_G711A;
        case StreamType::kG711U: return ESP_AUDIO_SIMPLE_DEC_TYPE_G711U;
        case StreamType::kPcm:   return ESP_AUDIO_SIMPLE_DEC_TYPE_PCM;
        case StreamType::kAdpcm: return ESP_AUDIO_SIMPLE_DEC_TYPE_ADPCM;
        default:                 return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
    }
}

/// @brief SimpleDecoder 解码器具体实现
/// @note 底层使用 ESP-IDF 的 esp_audio_simple_dec 组件
class SimpleDecoder : public AudioDecoder {
public:
    SimpleDecoder() = default;
    ~SimpleDecoder() override { Close(); }

    /// @brief 根据流类型打开相应的解码器
    esp_err_t Open(StreamType type) override
    {
        Close();

        EnsureCodecsRegistered();

        auto decode_type = ToSimpleType(type);
        
        // 解码是否支持对该类型流的解码
        if (decode_type == ESP_AUDIO_SIMPLE_DEC_TYPE_NONE) {
            ESP_LOGE(TAG, "不支持的流类型: %s", StreamTypeName(type));
            return ESP_ERR_NOT_SUPPORTED;
        }

        // 解码器配置检查
        if (esp_audio_simple_check_audio_type(decode_type) != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "解码器组件配置该类型的解码： %s", StreamTypeName(type));
            return ESP_ERR_NOT_SUPPORTED;
        }

        esp_audio_simple_dec_cfg_t cfg = {};
        cfg.dec_type      = decode_type;// 具体解码器
        cfg.dec_cfg       = nullptr;    // 特定格式额外配置（ALAC、裸 LC3 流）
        cfg.cfg_size      = 0;          
        cfg.use_frame_dec = false;      // 解析器负责切帧

        auto ret = esp_audio_simple_dec_open(&cfg, &handle_);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "打开 %s 解码器失败: %d", StreamTypeName(type), static_cast<int>(ret));
            handle_ = nullptr;
            return ESP_ERR_INVALID_STATE;
        }

        type_ = type;
        return ESP_OK;
    }

    /// @brief 复位解析器与解码器状态，保留已分配的内存，供下一段同格式码流复用
    esp_err_t Reset() override
    {
        if (!handle_) return ESP_ERR_INVALID_STATE;
        auto ret = esp_audio_simple_dec_reset(handle_);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGW(TAG, "复位 %s 解码器失败: %d", StreamTypeName(type_), static_cast<int>(ret));
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    /// @brief 解码，对数据进行处理
    /// @param in 输入数据
    /// @param in_len 输入数据长度
    /// @param eos 流是否结束
    /// @param consumed 本次消费的输入数据长度
    /// @param out 输出缓冲
    /// @param out_cap 输出容量
    /// @param out_len 实际输出大小
    /// @param needed 缓冲区不足，实际期望大小
    DecodeResult Process(const uint8_t* in, size_t in_len, bool eos, size_t& consumed,
                         uint8_t* out, size_t out_cap, size_t& out_len, size_t& needed) override
    {
        consumed = 0;
        out_len  = 0;
        needed   = 0;
        if (!handle_) return DecodeResult::kError;

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = const_cast<uint8_t*>(in);
        raw.len    = static_cast<uint32_t>(in_len);
        raw.eos    = eos;

        esp_audio_simple_dec_out_t frame = {};
        frame.buffer = out;
        frame.len    = static_cast<uint32_t>(out_cap);

        esp_audio_err_t ret = esp_audio_simple_dec_process(handle_, &raw, &frame);
        consumed = raw.consumed;  

        switch (ret) {
            case ESP_AUDIO_ERR_OK:
                out_len = frame.decoded_size;
                return frame.decoded_size ? DecodeResult::kFrame : DecodeResult::kNeedInput;
            case ESP_AUDIO_ERR_CONTINUE:
            case ESP_AUDIO_ERR_DATA_LACK:
                return DecodeResult::kNeedInput;
            case ESP_AUDIO_ERR_BUFF_NOT_ENOUGH:
                needed = frame.needed_size;
                return DecodeResult::kOutputTooSmall;
            case ESP_AUDIO_ERR_MEM_LACK:
                ESP_LOGE(TAG, "解码器内存不足（%s）", StreamTypeName(type_));
                return DecodeResult::kError;
            default:
                ESP_LOGW(TAG, "解码失败: %d（%s）", static_cast<int>(ret), StreamTypeName(type_));
                return DecodeResult::kError;
        }
    }

    /// @brief 获取当前流的信息
    /// @param fmt 当前流的 PCM 格式
    esp_err_t GetInfo(PcmFormat& fmt) override
    {
        if (!handle_) return ESP_ERR_INVALID_STATE;

        esp_audio_simple_dec_info_t info = {};
        if (esp_audio_simple_dec_get_info(handle_, &info) != ESP_AUDIO_ERR_OK) {
            return ESP_ERR_NOT_FOUND;  // 首帧还没解出来
        }
        fmt = {
            .sample_rate     = info.sample_rate,
            .bits_per_sample = info.bits_per_sample,
            .channels        = info.channel,
        };
        return ESP_OK;
    }

    /// @brief 获取流类型
    const char* Name() const override { return StreamTypeName(type_); }

    /// @brief 关闭解码器
    void Close() override
    {
        if (handle_) {
            esp_audio_simple_dec_close(handle_);
            handle_ = nullptr;
        }
    }

private:
    esp_audio_simple_dec_handle_t handle_{nullptr};
    StreamType                    type_{StreamType::kInvalid};
};

}  // namespace

/// @brief 该流类型在当前固件里是否可用
/// @note 纯查询：类型非法或对应解码器没被 menuconfig 编入都返回 false
bool IsStreamTypeSupported(StreamType type)
{
    EnsureCodecsRegistered();

    const esp_audio_simple_dec_type_t dec_type = ToSimpleType(type);
    if (dec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_NONE) return false;
    return esp_audio_simple_check_audio_type(dec_type) == ESP_AUDIO_ERR_OK;
}

/// @brief 获取一个音频解码器
AudioDecoder* CreateAudioDecoder()
{
    return new (std::nothrow) SimpleDecoder();
}
