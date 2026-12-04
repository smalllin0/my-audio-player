#ifndef MY_AUDIO_PLAYER_H
#define MY_AUDIO_PLAYER_H

#include <cstddef>
#include <cstdint>
#include <functional>

#include "esp_err.h"
#include "my_audio_sink.h"
#include "my_audio_types.h"

/// @brief 流式音频播放器（输入环形缓冲 + 解码 + 反压）
///
/// 组件不建任务：由调用方在自己的循环里 Feed() + Pump()。
///
///     app 任务：Feed() 写环形缓冲                  ─┐
///                                                   ├─ 交接点只有 RingBuffer，同线程不设锁
///     同一个任务：Pump() 读缓冲 → 解码 → 写 sink   ─┘
///
/// 为什么不让组件自己建任务：栈大小、优先级、绑核都该由知道全局的人决定。
/// 组件只提供两个纯同步接口，组装方式（独立任务 / 现有循环 / 非阻塞收流）
/// 留给上层；顺带组件本身也就成了可脱离 RTOS 测试的同步代码。
///
/// 设备与流是两套独立的生命周期：
///   - 流：Start() 开始，kEos 结束。解码器按类型复用，流边界只做一次复位，
///         不重新分配解码器内存。
///   - 设备（sink）：Init() 之后一直开着，只有 Stop() / 析构 / 解码出错才关闭
///         （源格式连重采样都转不过去时也会关一次再换格式，见下）。
/// 因此连续播放多个文件时不会重开 I2S；kEos 那一刻 DMA 里还剩最多一个缓冲区
/// （I2S 默认约 32 ms）的尾音，正好覆盖下一段首帧的解码时间，听感上无缝。
///
/// 输出格式在整个生命周期内是固定的：sink 只在第一次 Open，之后不再换时钟，
/// 所以连续播放多个文件时段落之间没有任何 I2S 抖动。格式的确定方式有两种：
///   - 配了 Config::output_format：就用它，后面的流全部向它重采样；
///   - 没配（默认）：用第一段流的格式锁定，后续流的格式差异由重采样抹平。
/// 想换输出格式只有 Stop() 之后再 Init()/Start()（Stop 会解除「首段锁定」）。
///
/// 典型用法：
///     I2sSink sink({.pin_bclk = 4, .pin_ws = 5, .pin_dout = 6});
///     StreamPlayer player;
///     player.Init({.sink = &sink});
///     for (每个文件) {
///         player.Start();                          // 从 kEos 直接进下一段
///         while (还在喂) { player.Feed(buf, n); player.Pump(); }
///         player.Finish();
///         while (player.state() == StreamPlayer::State::kRunning) player.Pump();  // 排空
///     }
///     player.Stop();                               // 真正不播了才关设备

/// @brief 流式音频播放器
class StreamPlayer {
public:

    /// @brief 播放器状态机
    enum class State : uint8_t {
        kIdle,     //  未启动 / 已停止（设备关闭）
        kRunning,  //  正在解码输出
        kPaused,   //  已暂停（I2S 关闭，不消耗数据）
        kEos,      //  本段流已播完，**设备仍然开着**；可直接 Start() 播下一段
        kError,    //  出错，原因由 OnError 回调给出（设备已关闭）
    };

    /// @brief 播放器配置参数
    struct Config {
        AudioSink* sink          = nullptr;   // 音频输出接口
        uint32_t   input_ring_kb = 0;         // 输入环形缓冲大小（KB）
        uint32_t   pcm_buf_kb    = 0;         // 单帧 PCM 缓冲初始大小（KB，不足会自动扩容）
        uint32_t   pump_slice_ms = 20;        // 单次 Pump 最多写多少毫秒音频

        /// 输出格式。**组件只有这一种输出格式**，整个生命周期不变：
        ///   - sample_rate 非 0：sink 按这一种格式打开，所有流向它重采样；
        ///   - sample_rate 为 0（默认）：用第一段流的格式锁定，之后不再变
        ///     （Stop() 会解除锁定，下次 Start 按新流重新锁）。
        /// 因为格式不变，播放列表里混着 44.1k/48k、16/24 bit 也不会停时钟，
        /// 段落之间连 30 ms 的换采样率抖动都没有；代价是每帧多一次转换，
        /// 44.1k↔48k 量级约 1% CPU。
        /// bits_per_sample 支持 16（默认），8/24/32 需在 menuconfig 里勾上
        /// 「重采样支持 X bit」；未勾选的位深会被当作非法配置退回首段锁定。
        /// channels 支持 1/2。
        PcmFormat  output_format{};     // 固定输出格式
    };

    StreamPlayer();
    ~StreamPlayer();

    StreamPlayer(const StreamPlayer&)            = delete;
    StreamPlayer& operator=(const StreamPlayer&) = delete;

    esp_err_t Init(const Config& cfg);

    /// @brief 开始一段新的流
    /// @note 可以从 kEos 直接调用
    esp_err_t Start(StreamType type = StreamType::kAuto);

    /// @brief 播放结束，关闭输出设备
    /// @note 默认会等DMA中数据排空
    esp_err_t Stop();

    /// @brief 暂停播放
    esp_err_t Pause();

    /// @brief 恢复播放
    esp_err_t Resume();

    /// @brief 喂压缩数据，**不阻塞**，返回实际写入字节数。
    size_t Feed(const void* data, size_t len);

    /// @brief 推进一小步（读输入 → 解码 → 写 sink），由调用方循环驱动。**不阻塞**。
    size_t Pump();

    /// @brief 声明流结束，剩余数据播放完成后进入 kEos
    /// @note 设备不会关闭、解码器不会释放，调用Start直接播放下一段
    esp_err_t Finish();

    /// @brief 获取缓冲区剩余大小
    size_t Writable();

    /// @brief 获取缓冲区已缓冲大小
    size_t Buffered();

    /// @brief 软件音量 0~100（功放本身无音量时使用）
    /// @note 按当前输出位深换算；非 16 bit 的处理代码需配置 Kconfig ，
    ///       未配置时该位深下音量不生效（数据原样输出）。
    void    SetVolume(uint8_t percent);
    uint8_t Volume() const;

    State      state() const;
    StreamType stream_type() const;   

    /// @brief 播放器状态切换时回调
    void OnState(std::function<void(State)> cb);

    /// @brief 首帧或源格式变化时回调
    void OnFormat(std::function<void(const PcmFormat&, StreamType)> cb);

    /// @brief 播放错误时回调
    void OnError(std::function<void(esp_err_t, const char*)> cb);

private:
    struct Impl;
    Impl* impl_;
};

#endif  // MY_AUDIO_PLAYER_H
