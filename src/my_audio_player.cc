// 播放器主体：输入环形缓冲 + 解码 + 反压。
//
// 线程模型：组件不建任务，Feed() 与 Pump() 必须由同一个线程调用。
//   调用方线程：Feed() 写环形缓冲 → Pump() 读缓冲 → 解码 → 写 I2S
//
// 反压链路：I2S DMA 按采样率消费 → sink->Write 阻塞 → Pump 变慢
//          → 环形缓冲变满 → Feed 返回部分写入 → 上游（HTTP/SD）自然降速。
// 这条链任何一环断开都会导致 OOM，所以 Write 一定要真的阻塞。
#include "my_audio_player.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "my_audio_internal.h"
#include "my_audio_resample.h"
#include "my_audio_ring.h"
#include "sdkconfig.h"

// 允许在没有 menuconfig 值（比如单元测试/裸编译）时退化到默认值
// 注意：Kconfig 里的缓冲都以 KB 为单位，这里也是 KB。
#ifndef CONFIG_MY_AUDIO_INPUT_RING_KB
#define CONFIG_MY_AUDIO_INPUT_RING_KB 12
#endif
#ifndef CONFIG_MY_AUDIO_PCM_BUFFER_KB
#define CONFIG_MY_AUDIO_PCM_BUFFER_KB 8
#endif
// 位深模板开关：bool 型 Kconfig 为 n 时不定义，这里兜底成 0 供 #if 使用
#ifndef CONFIG_MY_AUDIO_RS_BITS_8
#define CONFIG_MY_AUDIO_RS_BITS_8 0
#endif
#ifndef CONFIG_MY_AUDIO_RS_BITS_24
#define CONFIG_MY_AUDIO_RS_BITS_24 0
#endif
#ifndef CONFIG_MY_AUDIO_RS_BITS_32
#define CONFIG_MY_AUDIO_RS_BITS_32 0
#endif

namespace {

constexpr const char* TAG = "MyAudio";

constexpr uint32_t kBytesPerKb = 1024;           // Config / Kconfig 里的 KB → 字节
constexpr size_t   kMaxPcmBytes = 64 * 1024;     // 单帧 PCM 自动扩容的上限
constexpr size_t   kSniffBytes  = 16;            // 自动识别格式所需的最少字节
constexpr size_t   kInfoEveryN  = 32;            // 每 N 帧刷新一次格式信息

/// @brief PCM 软件音量调控（按位深换算到该位深的满量程）
/// @param bits 位深，与目标格式一致
/// @note 8/24/32 bit 分支只在对应 Kconfig 打开时才编译；没编进来就等于该位深下音量不生效
///       （数据本身不做缩放，仍是原样输出）。
void ApplyVolume(void* data, size_t bytes, uint8_t bits, uint8_t percent)
{
    if (percent >= 100 || bytes == 0) return;
    const int32_t g = percent;

    // 只有 8/24 bit 分支按字节寻址；这两个位深都没编进来时，声明 p 会变成
    // 「未使用的变量」，所以用 Kconfig 把它一起裁掉。
#if CONFIG_MY_AUDIO_RS_BITS_8 || CONFIG_MY_AUDIO_RS_BITS_24
    uint8_t* const p = static_cast<uint8_t*>(data);
#endif

    switch (bits) {
        case 8: {
#if CONFIG_MY_AUDIO_RS_BITS_8
            for (size_t i = 0; i < bytes; ++i) {
                const int32_t s = (static_cast<int32_t>(p[i]) - 128) * g / 100;
                p[i] = static_cast<uint8_t>(s + 128);
            }
#endif
            return;
        }
        case 24: {
#if CONFIG_MY_AUDIO_RS_BITS_24
            for (size_t i = 0; i + 2 < bytes; i += 3) {
                int32_t s = static_cast<int32_t>(p[i]) |
                            (static_cast<int32_t>(p[i + 1]) << 8) |
                            (static_cast<int32_t>(static_cast<int8_t>(p[i + 2])) << 16);
                s = s * g / 100;
                p[i]     = static_cast<uint8_t>(s);
                p[i + 1] = static_cast<uint8_t>(s >> 8);
                p[i + 2] = static_cast<uint8_t>(s >> 16);
            }
#endif
            return;
        }
        case 32: {
#if CONFIG_MY_AUDIO_RS_BITS_32
            int32_t* const q = static_cast<int32_t*>(data);
            for (size_t i = 0; i < bytes / 4; ++i) {
                q[i] = static_cast<int32_t>((static_cast<int64_t>(q[i]) * g) / 100);
            }
#endif
            return;
        }
        default:
            break;
    }

    // 16 bit：最常见，也是唯一保证编进来的路径
    int16_t* const q = static_cast<int16_t*>(data);
    for (size_t i = 0; i < bytes / 2; ++i) {
        q[i] = static_cast<int16_t>((static_cast<int32_t>(q[i]) * g) / 100);
    }
}

/// @brief PCM 每秒字节数按 1ms 折算（用于把单次写入切片）
/// @note 格式未知时按 44.1kHz/16bit/立体声估算
size_t BytesPerMs(const PcmFormat& f)
{
    const size_t bps    = f.bits_per_sample ? (f.bits_per_sample / 8) : 2;
    const size_t ch     = f.channels ? f.channels : 2;
    const size_t hz     = f.sample_rate ? f.sample_rate : 44100;
    const size_t per_s  = hz * ch * bps;
    return per_s ? (per_s + 999) / 1000 : 176;
}

}  // namespace

// ---------------------------------------------------------------- Impl

/// @brief SteamPlayer 内部实现
struct StreamPlayer::Impl {
    /// @brief 单步处理的结果
    enum class Step : uint8_t {
        kMore,      // 有进展（可能还能立刻再来一步）
        kStalled,   // 没有可解的输入，本步空转
        kFinished,  // 本段流已播完（设备保持打开，可直接 Start 下一段）
        kFailed,    // 出错，已通过 Fail() 上报
    };

    Config     cfg{};               // 播放器配置
    RingBuffer ring;                // 环形缓冲区
    AudioSink* sink{nullptr};       // 音频输出接口
    bool       ready{false};        // 是否就绪（初始化成功）

    std::atomic<bool>       running{false};         // 是否处于播放中（Start 之后、Stop/播完之前）
    std::atomic<bool>       finish_req{false};      // 是否需要播完（流结束）
    std::atomic<bool>       pause_req{false};       // 是否请求暂停
    std::atomic<State>      state{State::kIdle};    // 当前状态
    std::atomic<uint8_t>    volume{100};            // 软件音量百分比
    std::atomic<StreamType> stream_type_actual{StreamType::kAuto};  // 实际播放的流类型

    // ---- 工作区：同一时刻只由「驱动者」访问 ----
    // 驱动者 = 调用 Feed()/Pump() 的那个线程，全程单线程，无需加锁。
    bool                 rs_active{false};             // 本流是否走重采样
    AudioDecoder*        dec{nullptr};
    StreamType           dec_type{StreamType::kInvalid};  // dec 对应的流类型（同类型可复位复用）
    StreamType           requested{StreamType::kAuto}; // 请求播放的流类型
    PcmFormat            fmt{};                        // 当前 sink 格式（固定输出时恒等于 fixed）
    PcmFormat            src_fmt{};                    // 当前解码器原生格式
    PcmFormat            fixed{};                      // 输出格式（rate=0 表示还没锁定）
    AudioResampler       rs;                           // 固定输出的重采样器
    std::vector<uint8_t> rs_buf;                       // 重采样输出缓冲
    bool                 sink_open{false};             // 输出是否打开
    bool                 sink_failed{false};           // 本次写 sink 被拒（配置错误）
    bool                 fmt_checked{false};           // 本流是否已按真实格式配置过 sink
    bool                 dec_pending{true};            // 本流还未就绪解码器（Start 置位）
    std::vector<uint8_t> pcm;                          // 单个 PCM 帧（解码器原生格式）
    const uint8_t*       wr_ptr{nullptr};              // 本帧待写数据起点（pcm 或 rs_buf）
    size_t               frames_since_info{0};         // 距上次检查格式解了几帧
    size_t               stall_count{0};               // 连续无进展计数
    size_t               wr_len{0};                    // 本帧待写总字节
    size_t               wr_off{0};                    // 本帧已写字节（跨 Pump 续写）
    size_t               written_bytes{0};             // 本轮累计送给 sink 的 PCM 字节

    std::mutex cb_mtx;
    std::function<void(State)>                          on_state;   // 状态变化回调
    std::function<void(const PcmFormat&, StreamType)>   on_format;  // 音频格式变化回调
    std::function<void(esp_err_t, const char*)>         on_error;   // 错误回调

    // ---- 回调（复制出来再调用，避免持锁回调）----
    
    /// @brief 更新状态，触发回调
    void SetState(State s)
    {
        if (state.exchange(s) == s) return;
        std::function<void(State)> cb;
        {
            std::lock_guard<std::mutex> lock(cb_mtx);
            cb = on_state;
        }
        if (cb) cb(s);
    }

    /// @brief 更新音频格式，触发回调
    /// @note 上报的是**源格式**：直通时与 sink 格式相同，重采样时则是解码器原生格式
    void EmitFormat()
    {
        std::function<void(const PcmFormat&, StreamType)> cb;
        {
            std::lock_guard<std::mutex> lock(cb_mtx);
            cb = on_format;
        }
        if (cb) cb(src_fmt.sample_rate ? src_fmt : fmt, stream_type_actual.load());
    }

    /// @brief 统一错误路径
    void Fail(esp_err_t err, const char* what)
    {
        ESP_LOGE(TAG, "%s (err=0x%X)", what, static_cast<unsigned>(err));

        std::function<void(esp_err_t, const char*)> cb;
        {
            std::lock_guard<std::mutex> lock(cb_mtx);
            cb = on_error;
        }
        if (cb) cb(err, what);
        SetState(State::kError);
    }

    /// @brief 分配工作区（pcm）并重置每轮状态
    void PrepareWork()
    {
        // 扩容输出缓冲区
        auto need = cfg.pcm_buf_kb * kBytesPerKb;
        if (pcm.size() < need) pcm.resize(need);

        frames_since_info = 0;
        stall_count       = 0;
        wr_len            = 0;
        wr_off            = 0;
        written_bytes     = 0;
        sink_failed       = false;
        fmt_checked       = false;   // 新流要重新核对该流的真实格式
        dec_pending       = true;    // 新流的解码器要到首帧（kAuto 需先嗅探）才定
        rs_active         = false;   // 新流重新判定是否需要重采样
        rs.Reset();                  // 相位不能从上一段带过来
    }

    /// @brief 结束当前流：只清流级状态。
    /// @note 不碰 sink、不等待、不释放解码器 —— 这三件事都属于「设备」生命周期。
    ///     流边界上唯一该发生的就是：把窗格对齐，等下一次 Start()。
    void EndStream()
    {
        wr_len            = 0;
        wr_off            = 0;
        stall_count       = 0;
        frames_since_info = 0;
    }

    /// @brief 关闭输出设备。这是唯一会关闭 sink 的地方（连同析构）。
    /// @param drain 是否先把 DMA 里残留的尾音放完
    void CloseDevice(bool drain)
    {
        if (!sink_open) return;
        if (drain) sink->Drain();
        sink->Close();
        sink_open = false;
        fmt       = PcmFormat{};
    }

    /// @brief 按新格式重开输出。
    /// @note 正常情况下格式是固定的，正常情况下整个生命周期只有第一次 Open。
    ///       当前流流的源格式没法转换到固定格式（退化），此时不做无缝切换：
    ///       排空尾音 → 关 → 开，宁可丢一小段，也不带着半配置状态继续跑。
    esp_err_t ReopenSink(const PcmFormat& target)
    {
        CloseDevice(true);
        const esp_err_t err = sink->Open(target);
        if (err == ESP_OK) {
            fmt       = target;
            sink_open = true;
        }
        return err;
    }

    /// @brief 释放解码器（只在 Stop / 析构 / 解码器出错时调用）
    void ReleaseDecoder()
    {
        if (!dec) return;
        // 由 AudioDecoder 的析构负责释放底层资源
        delete dec;
        dec         = nullptr;
        dec_type    = StreamType::kInvalid;
        dec_pending = true;
    }

    /// @brief 为新流准备一个合适的解码器
    esp_err_t AcquireDecoder(StreamType type)
    {
        if (dec && dec_type == type) {

            // 1. 同类型清理复用
            if (dec->Reset() == ESP_OK) {
                ESP_LOGD(TAG, "复用 %s 解码器（已复位）", dec->Name());
                return ESP_OK;
            }

            // 2. 清理利用失败重新打开（ Close -> Open ）
            ESP_LOGW(TAG, "复位 %s 解码器失败，尝试原地重开", dec->Name());
            if (dec->Open(type) == ESP_OK) return ESP_OK;
            ESP_LOGW(TAG, "原地重开失败，改为重建解码器");
        }

        // 3. 不同类型更换解码器
        ReleaseDecoder();
        dec = CreateAudioDecoder();
        if (!dec) return ESP_ERR_NO_MEM;

        esp_err_t err = dec->Open(type);
        if (err != ESP_OK) {
            ReleaseDecoder();
            return err;
        }
        dec_type = type;
        stream_type_actual.store(type);
        ESP_LOGI(TAG, "流类型: %s", dec->Name());
        return ESP_OK;
    }

    /// @brief EnsureDecoder() 的结果
    enum class AcquireResult : uint8_t {
        kReady,  // 解码器已就绪，可以解码
        kWait,   // 数据还不够嗅探，等调用方继续 Feed
        kError,  // 失败，已通过 Fail() 上报
    };

    /// @brief 为新流选定解码器（requested == kAuto 时先嗅探首包）
    /// @param p1,n1 环形缓冲第一段连续数据
    /// @param p2,n2 绕回后的第二段（无绕回时 n2 == 0）
    /// @note 这里是「什么时候需要新解码器」的完整状态机，从 ProcessOnce 里抽出来
    ///       单独可测：不需要构造 sink 和 ring。
    AcquireResult EnsureDecoder(const uint8_t* p1, size_t n1, const uint8_t* p2, size_t n2)
    {
        StreamType type = requested;

        if (type == StreamType::kAuto) {
            uint8_t        head[kSniffBytes];
            const uint8_t* detect     = nullptr;
            size_t         detect_len = 0;

            if (n1 >= kSniffBytes) {
                detect     = p1;
                detect_len = kSniffBytes;
            } else if (n1 + n2 >= kSniffBytes) {
                // 首包跨了环形缓冲的绕回点，拼一段连续的出来
                memcpy(head, p1, n1);
                memcpy(head + n1, p2, kSniffBytes - n1);
                detect     = head;
                detect_len = kSniffBytes;
            }

            if (!detect) {
                if (finish_req.load()) {
                    Fail(ESP_ERR_INVALID_STATE, "流太短，无法识别类型");
                    return AcquireResult::kError;
                }
                return AcquireResult::kWait;
            }

            type = DetectStreamType(detect, detect_len);
            if (type == StreamType::kInvalid) {
                Fail(ESP_ERR_NOT_SUPPORTED, "无法识别流类型（首包特征不匹配任何已知格式）");
                return AcquireResult::kError;
            }
        }

        const esp_err_t err = AcquireDecoder(type);
        if (err != ESP_OK) {
            Fail(err, "解码器打开失败");
            return AcquireResult::kError;
        }

        dec_pending = false;
        return AcquireResult::kReady;
    }

    /// @brief 按切片将当前帧写入 sink
    /// @note  slice_ms 0 = 写完整帧；>0 = 最多写这么多毫秒的音频（分步写用）
    /// @return 本帧是否已写完 
    bool FlushSlice(uint32_t slice_ms)
    {
        // 当前帧完全发送判断
        if (wr_off >= wr_len) return true;

        // Stop() 之后放弃本帧剩余
        if (!running.load()) {
            wr_off = wr_len;
            return true;
        }

        size_t to_write = wr_len - wr_off;
        if (slice_ms) {
            const size_t per_ms = BytesPerMs(fmt);
            if (per_ms) to_write = std::min(to_write, per_ms * static_cast<size_t>(slice_ms));
        }

        const size_t written = sink->Write(wr_ptr + wr_off, to_write);
        if (written) {
            wr_off += written;
            written_bytes += written;
        } else {
            // 无法定稿（ sink未打开？ ），直接认为写入失败。
            sink_failed = true;
            wr_off = wr_len;
        }
        return wr_off >= wr_len;
    }
    
    /// @brief 依据解码器原生格式决定 sink 目标格式，决定是否要重采样
    /// @return 目标格式
    /// @note Init时未指定输出格式时，锁定第一段流的原生格式，之后不再变
    PcmFormat PickTarget(const PcmFormat& native)
    {
        rs_active = false;

        // 没配固定输出的情况下，第一段流的格式就是往后的固定格式
        if (fixed.sample_rate == 0) {
            fixed = native;
            ESP_LOGI(TAG, "未指定输出格式，锁定为 %u Hz / %u bit / %u ch",
                     static_cast<unsigned>(fixed.sample_rate),
                     static_cast<unsigned>(fixed.bits_per_sample),
                     static_cast<unsigned>(fixed.channels));
        }

        const PcmFormat& target = fixed;
        if (target == native) return target;   // 直通检查

        // 位深检测，位深没编进固件就退化为源格式
        if (!AudioResampler::BitsSupported(target.bits_per_sample)) {
            ESP_LOGW(TAG, "目标位深 %u bit 未编入固件（menuconfig → MyAudio），本流退化为源格式",
                     static_cast<unsigned>(target.bits_per_sample));
            return native;
        }

        const esp_err_t err = rs.Configure(native, target);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "该格式不支持重采样(0x%X)，本流退化为源格式", static_cast<unsigned>(err));
            return native;
        }

        rs_active = true;
        ESP_LOGI(TAG, "重采样 %u Hz/%u ch/%u bit → %u Hz/%u ch/%u bit",
                 static_cast<unsigned>(native.sample_rate),
                 static_cast<unsigned>(native.channels),
                 static_cast<unsigned>(native.bits_per_sample),
                 static_cast<unsigned>(target.sample_rate),
                 static_cast<unsigned>(target.channels),
                 static_cast<unsigned>(target.bits_per_sample));
        return target;
    }

    /// @brief 处理一步：读输入 → 解码 → 写 sink。由 Pump() 反复调用。
    /// @param slice_ms 单步最多写多少毫秒音频（0 = 写完整帧）
    Step ProcessOnce(uint32_t slice_ms);
};

/// @brief 处理一步：读输入 → 解码 → 写 sink。由 Pump() 反复调用。
/// @param slice_ms 单步最多写多少毫秒音频（0 = 写完整帧）
StreamPlayer::Impl::Step StreamPlayer::Impl::ProcessOnce(uint32_t slice_ms)
{

    // 1. 继续未完成的前一帧
    if (wr_off < wr_len) {
        FlushSlice(slice_ms);
        if (sink_failed) {
            Fail(ESP_ERR_INVALID_STATE, "sink 未接收数据（未打开或未使能）");
            return Step::kFailed;
        }
        return Step::kMore;
    }

    // 2. 从环形缓冲区中取 1 段（ or 2 段）连续内存交给解码器。
    const uint8_t* in_ptr  = nullptr;
    size_t         avail   = 0;
    const bool     wrapped = ring.Peek(in_ptr, avail);
    if (avail == 0) {
        if (finish_req.load()) {
            return Step::kFinished;  // 流结束且已解完
        }
        return Step::kStalled;  // 无数据输入，调用方下一轮再 Feed
    }

    // 2. 绕回数据再输入
    const uint8_t* in_ptr2 = nullptr;
    size_t         avail2  = 0;
    if (wrapped) ring.Peek(in_ptr2, avail2);  // 第二段（取完游标已复位）

    // 3. 为新流准备解码器（kAuto 自动探测）
    if (dec_pending) {
        switch (EnsureDecoder(in_ptr, avail, in_ptr2, avail2)) {
            case AcquireResult::kWait:  return Step::kMore;
            case AcquireResult::kError: return Step::kFailed;
            case AcquireResult::kReady: break;
        }
    }

    // 4. 解码一步
    size_t       consumed = 0;  // 解码器吃掉的输入数据长度
    size_t       out_len  = 0;  // 输出数据长度
    size_t       needed   = 0;  // 缓冲区过小时所需的缓冲区实际大小

    // 4.1 对数据进行一次处理
    DecodeResult result = dec->Process(in_ptr, avail, finish_req.load() && !wrapped,
                                   consumed, pcm.data(), pcm.size(), out_len, needed);

    // 4.2 丢弃解码器吃掉的数据
    if (consumed) ring.Drop(consumed);

    // 4.3 处理帧存在绕回的情况：继续 Feed 剩余绕回部分
    if (result == DecodeResult::kNeedInput && out_len == 0 && avail2 && consumed == avail) {
        consumed = 0;
        result = dec->Process(in_ptr2, avail2, finish_req.load(),
                          consumed, pcm.data(), pcm.size(), out_len, needed);
        if (consumed) ring.Drop(consumed);
    }

    // 5. PCM 输出缓冲区过小扩容
    if (result == DecodeResult::kOutputTooSmall) {
        if (needed > pcm.size() && needed <= kMaxPcmBytes) {
            ESP_LOGD(TAG, "PCM 缓冲扩容 %u → %u", static_cast<unsigned>(pcm.size()),
                     static_cast<unsigned>(needed));
            pcm.resize(needed);
            return Step::kMore;  // 同一段数据重来一次
        }
        Fail(ESP_ERR_NO_MEM, "PCM 缓冲不足且超出上限");
        return Step::kFailed;
    }
    if (result == DecodeResult::kError) {
        Fail(ESP_FAIL, "解码失败");
        return Step::kFailed;
    }
    if (out_len == 0) {
        if (finish_req.load() && ring.Size() == 0) {
            // 输入已经全部喂完，解析器里也没缓存了
            return Step::kFinished;
        }
        // 防呆：解析器既不消费也不产出时不能空转（例如码流被截断后卡在找同步字）
        if (consumed == 0 && ++stall_count > 400) {
            Fail(ESP_ERR_INVALID_STATE, "解码器长时间无进展，码流可能已损坏");
            return Step::kFailed;
        }
        return Step::kMore;
    }
    stall_count = 0;

    // 6. 每流首帧对齐输出格式：源不同就重采样到已锁定的格式，sink 只在首次 Open
    if (!fmt_checked) {
        PcmFormat native{};

        if (dec->GetInfo(native) != ESP_OK) {
            native = PcmFormat{44100, 16, 2};   // 失败：显式回退（防御契约不明）
        }
        // 成功但字段缺失的兜底
        if (native.sample_rate     == 0) native.sample_rate     = 44100;
        if (native.bits_per_sample == 0) native.bits_per_sample = 16;
        if (native.channels        == 0) native.channels        = 2;

        const bool src_changed = (src_fmt != native);
        src_fmt = native;

        // 先判定「源本身是否已经是目标 PCM 格式」，再决定要不要重采样：
        // 格式三项全同就直接透传，连重采样器都不配置
        const PcmFormat target = PickTarget(native);

        const bool was_open = sink_open;
        const bool changed  = !was_open || target != fmt;

        esp_err_t err = ESP_OK;
        if (!was_open) {
            err = sink->Open(target);
            if (err == ESP_OK) {
                fmt       = target;
                sink_open = true;
            }
        } else if (changed) {
            // 设备常开、格式固定，正常情况下这里不会命中；
            // 只有退化（源格式转不过去）才换一次格式
            err = ReopenSink(target);
        }
        if (err != ESP_OK) {
            sink_open = false;
            Fail(err, "sink 打开失败");
            return Step::kFailed;
        }

        fmt_checked = true;
        // 只有真的开/换过 sink 才打这条，否则每段都刷一遍同样的格式
        if (changed) {
            ESP_LOGI(TAG, "输出 %u Hz / %u bit / %u ch", static_cast<unsigned>(fmt.sample_rate),
                     static_cast<unsigned>(fmt.bits_per_sample),
                     static_cast<unsigned>(fmt.channels));
        }
        if (changed || src_changed) EmitFormat();
    }

    // 7. 固定输出时先把这一帧转成 sink 的格式
    uint8_t* out_ptr   = pcm.data();
    size_t   out_bytes = out_len;

    if (rs_active) {
        const size_t need = rs.MaxOutBytes(out_len);
        if (need > rs_buf.size()) {
            if (need > kMaxPcmBytes) {
                Fail(ESP_ERR_NO_MEM, "重采样缓冲超出上限");
                return Step::kFailed;
            }
            rs_buf.resize(need);
        }
        out_bytes = rs.Process(pcm.data(), out_len, rs_buf.data(), rs_buf.size());
        out_ptr   = rs_buf.data();
        if (out_bytes == 0) {
            // 本块还不够插值（相位落到下一块），状态已保存，接着喂数据即可
            return Step::kMore;
        }
    }

    // 8. 软件音量 + 按切片长度写入 sink
    ApplyVolume(out_ptr, out_bytes, fmt.bits_per_sample, volume.load());

    wr_ptr = out_ptr;
    wr_off = 0;
    wr_len = out_bytes;
    FlushSlice(slice_ms);
    if (sink_failed) {
        Fail(ESP_ERR_INVALID_STATE, "sink 未接收数据（未打开或未使能）");
        return Step::kFailed;
    }
    SetState(State::kRunning);

    // 9. 定期核对解码器格式：变了就重新走一遍判定（可能从重采样切回直通，反之亦然）
    if (++frames_since_info >= kInfoEveryN) {
        frames_since_info = 0;
        PcmFormat f2{};
        if (dec->GetInfo(f2) == ESP_OK && f2.sample_rate != 0 && f2 != src_fmt) {
            src_fmt = f2;

            // 同一套判定：源是否已是目标 PCM、目标位深是否编入、比例是否可行
            const PcmFormat target = PickTarget(f2);

            // 固定输出时 target 恒为 fixed，只有退化（或源追上 fixed）才需要动 sink
            if (target != fmt) {
                if (ReopenSink(target) == ESP_OK) {
                    ESP_LOGW(TAG, "源格式变化 → 输出 %u Hz / %u bit / %u ch",
                             static_cast<unsigned>(fmt.sample_rate),
                             static_cast<unsigned>(fmt.bits_per_sample),
                             static_cast<unsigned>(fmt.channels));
                } else {
                    ESP_LOGE(TAG, "sink 重开失败，本段可能出现变调");
                }
            }
            EmitFormat();
        }
    }

    return Step::kMore;
}

// ---------------------------------------------------------------- StreamPlayer

StreamPlayer::StreamPlayer() : impl_(new (std::nothrow) Impl()) {}

StreamPlayer::~StreamPlayer()
{
    if (!impl_) return;

    Stop();

    impl_->ring.Deinit();
    delete impl_;
    impl_ = nullptr;
}

/// @brief 初始化
/// @note 1. 分配输入 ring 缓冲区
///       2. 保存配置，设置播放阶段、播放器进行 ready 状态
///       3. 初始化输出格式和 sink
esp_err_t StreamPlayer::Init(const Config& cfg)
{
    if (!impl_) return ESP_ERR_NO_MEM;
    if (!cfg.sink) return ESP_ERR_INVALID_ARG;
    if (impl_->running.load()) return ESP_ERR_INVALID_STATE;

    
    impl_->cfg = cfg;
    if (impl_->cfg.input_ring_kb == 0)     impl_->cfg.input_ring_kb     = CONFIG_MY_AUDIO_INPUT_RING_KB;
    if (impl_->cfg.pcm_buf_kb == 0)        impl_->cfg.pcm_buf_kb        = CONFIG_MY_AUDIO_PCM_BUFFER_KB;
    if (impl_->cfg.pump_slice_ms == 0)     impl_->cfg.pump_slice_ms     = 20;

    if (!impl_->ring.Init(static_cast<size_t>(impl_->cfg.input_ring_kb) * kBytesPerKb)) {
        ESP_LOGE(TAG, "输入缓冲分配失败: %u KB", static_cast<unsigned>(impl_->cfg.input_ring_kb));
        return ESP_ERR_NO_MEM;
    }

    // 输出格式：sample_rate 为 0 表示「用第一段流的格式锁定」，其余字段填默认值。
    impl_->fixed = cfg.output_format;
    if (impl_->fixed.sample_rate) {
        if (impl_->fixed.bits_per_sample == 0) impl_->fixed.bits_per_sample = 16;
        if (impl_->fixed.channels == 0)        impl_->fixed.channels        = 2;

        const bool ok = impl_->fixed.sample_rate >= 8000 &&
                        impl_->fixed.sample_rate <= 192000 &&
                        impl_->fixed.channels <= 2 &&
                        AudioResampler::BitsSupported(impl_->fixed.bits_per_sample);
        if (!ok) {
            ESP_LOGW(TAG, "输出格式 %u Hz / %u bit / %u ch 不可用（位深需在 menuconfig 打开），改为首段锁定",
                     static_cast<unsigned>(impl_->fixed.sample_rate),
                     static_cast<unsigned>(impl_->fixed.bits_per_sample),
                     static_cast<unsigned>(impl_->fixed.channels));
            impl_->fixed = PcmFormat{};
        } else {
            ESP_LOGI(TAG, "输出格式固定为 %u Hz / %u bit / %u ch",
                     static_cast<unsigned>(impl_->fixed.sample_rate),
                     static_cast<unsigned>(impl_->fixed.bits_per_sample),
                     static_cast<unsigned>(impl_->fixed.channels));
        }
    }

    impl_->sink  = cfg.sink;
    impl_->ready = true;
    impl_->SetState(State::kIdle);
    return ESP_OK;
}

/// @brief 启动一段新的流
/// @param type 流类型
/// @note 设备（sink）不在这里重建：上一段结束后它一直是开着的。
///       从 kEos 直接调本函数即为无缝续播。
esp_err_t StreamPlayer::Start(StreamType type)
{
    if (!impl_ || !impl_->ready) return ESP_ERR_INVALID_STATE;
    if (impl_->running.load()) return ESP_ERR_INVALID_STATE;

    // 类型合法性前置校验：不合法就同步返回，别让错误拖到 Pump 解出首帧才暴露。
    // kAuto 要靠首包嗅探，这里放过，由 ProcessOnce() 在拿到数据后判定。
    if (type != StreamType::kAuto && !IsStreamTypeSupported(type)) {
        ESP_LOGE(TAG, "流类型 %s 不可用（检查 menuconfig 里是否编入该解码器）",
                 StreamTypeName(type));
        return ESP_ERR_NOT_SUPPORTED;
    }

    // 上一段是在暂停状态被换掉的：sink 还停着，得先恢复，否则首帧写不进去
    const bool was_paused = impl_->pause_req.exchange(false);

    impl_->requested = type;
    impl_->stream_type_actual.store(type);
    impl_->finish_req.store(false);
    impl_->ring.Clear();          // kEos 时 ring 本来就是空的，这里只防中途重启

    impl_->PrepareWork();
    if (was_paused && impl_->sink_open) impl_->sink->Resume();

    impl_->running.store(true);
    impl_->SetState(State::kRunning);
    return ESP_OK;
}

/// @brief 停止播放并关闭输出设备
/// @note 这是唯一会关闭 sink 的地方（析构与出错除外）。
///       连续播放多段音频时不要在段落之间调用本函数。
esp_err_t StreamPlayer::Stop()
{
    if (!impl_ || !impl_->ready) return ESP_OK;

    impl_->running.store(false);
    impl_->pause_req.store(false);
    impl_->finish_req.store(false);
    impl_->EndStream();
    impl_->CloseDevice(true);   // 先把 DMA 里的尾音放完，再关
    impl_->ReleaseDecoder();

    // 没在 Init 里指定输出格式时，Stop 一并解除「首段锁定」：
    // 下次 Start 会按新流重新锁定，否则换了内容类型还按旧格式播。
    if (impl_->cfg.output_format.sample_rate == 0) impl_->fixed = PcmFormat{};

    impl_->SetState(State::kIdle);
    return ESP_OK;
}

/// @brief 暂停播放器
esp_err_t StreamPlayer::Pause()
{
    if (!impl_ || !impl_->running.load()) return ESP_ERR_INVALID_STATE;
    impl_->pause_req.store(true);
    if (impl_->sink_open) impl_->sink->Pause();
    impl_->SetState(State::kPaused);
    return ESP_OK;
}

/// @brief 恢复播放器
esp_err_t StreamPlayer::Resume()
{
    if (!impl_ || !impl_->running.load()) return ESP_ERR_INVALID_STATE;
    impl_->pause_req.store(false);
    if (impl_->sink_open) impl_->sink->Resume();
    impl_->SetState(State::kRunning);
    return ESP_OK;
}

/// @brief 播放 Ring 缓冲区中的音频数据
size_t StreamPlayer::Pump()
{
    if (!impl_ || !impl_->ready) return 0;
    if (!impl_->running.load() || impl_->pause_req.load()) return 0;

    const size_t before = impl_->written_bytes;

    const Impl::Step step = impl_->ProcessOnce(impl_->cfg.pump_slice_ms);

    if (step == Impl::Step::kFinished) {
        // 流结束（ DMA中可能还有数据！！）
        impl_->running.store(false);
        impl_->EndStream();
        impl_->SetState(State::kEos);
    } else if (step == Impl::Step::kFailed) {
        impl_->running.store(false);
        impl_->EndStream();
        impl_->CloseDevice(false);   // 出错时不等尾音，尽快放开硬件
        impl_->ReleaseDecoder();
        // state 已由 Fail() 置为 kError
    }

    return impl_->written_bytes - before;
}

/// @brief 给音频播放器喂数据（非阻塞）
/// @return 实际写入缓冲区的字节数；
/// @note 返回值小于 len 表示缓冲满了，由调用方决定重试时机
size_t StreamPlayer::Feed(const void* data, size_t len)
{
    if (!impl_ || !impl_->ready || !data || len == 0) return 0;
    if (impl_->finish_req.load()) return 0;  // 已声明 EOS，需 Stop/Start 后才能再喂

    return impl_->ring.Write(data, len);
}

/// @brief 声明流结束了
esp_err_t StreamPlayer::Finish()
{
    if (!impl_ || !impl_->ready) return ESP_ERR_INVALID_STATE;
    impl_->finish_req.store(true);
    return ESP_OK;
}

/// @brief 获取输入缓冲区剩余空间
size_t StreamPlayer::Writable()
{
    if (!impl_ || !impl_->ready) return 0;
    return impl_->ring.Free();
}

/// @brief 获取输出缓冲区数据量
size_t StreamPlayer::Buffered()
{
    if (!impl_ || !impl_->ready) return 0;
    return impl_->ring.Size();
}

/// @brief 设置软件音量（百分比）
void StreamPlayer::SetVolume(uint8_t percent)
{
    if (!impl_) return;
    impl_->volume.store(percent > 100 ? 100 : percent);
}

/// @brief 获取软件音量（百分比）
/// @note 0-100
uint8_t StreamPlayer::Volume() const
{
    return impl_ ? impl_->volume.load() : 0;
}

StreamPlayer::State StreamPlayer::state() const
{
    return impl_ ? impl_->state.load() : State::kIdle;
}

StreamType StreamPlayer::stream_type() const
{
    return impl_ ? impl_->stream_type_actual.load() : StreamType::kInvalid;
}

void StreamPlayer::OnState(std::function<void(State)> cb)
{
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->cb_mtx);
    impl_->on_state = std::move(cb);
}

void StreamPlayer::OnFormat(std::function<void(const PcmFormat&, StreamType)> cb)
{
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->cb_mtx);
    impl_->on_format = std::move(cb);
}

void StreamPlayer::OnError(std::function<void(esp_err_t, const char*)> cb)
{
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->cb_mtx);
    impl_->on_error = std::move(cb);
}
