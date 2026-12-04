# my-audio

流式音频播放组件。**输入靠 Feed 推、输出靠 AudioSink 拔插**，组件不建任务，由调用方循环驱动。

```
  你的代码（HTTP / SD / Flash / socket）
        │  Feed(buf, len)          ← 缓冲满时返回部分写入，天然反压
        ▼
  ┌─────────────────────────────────────────────┐
  │ 输入环形缓冲 12KB（解码器直接读，零拷贝）    │
  │      ↓                                       │
  │ Pump()：esp_audio_simple_dec                 │
  │      容器 → 帧 → PCM                         │
  │      ↓                                       │
  │ AudioSink::Write()  ← 阻塞在这里，就是节拍器  │
  └─────────────────────────────────────────────┘
        │
        ▼
   I2S（MAX98357A / PCM5102 / NS4168 …）
```

## 为什么是这个形状

| 设计 | 原因 |
|---|---|
| 输入是「推」不是「拉」 | 你已经有 HTTP 客户端 / 文件系统，组件不该再养一套 socket 和重连逻辑 |
| 输出是接口 | I2S 直推只覆盖一部分硬件；换 ES8311 这类 I2C codec 时只加一个 `AudioSink` 子类 |
| 组件不建任务 | 栈、优先级、绑核该由知道全局的人决定；解码同步跑，C3 上 MP3 约 8% CPU，足够 |
| 解码直接读 ring | 不再往下拷一层暂存区，省 4KB 堆和一次全量 memcpy；`esp_es_parse` 内部本就有帧缓存，允许任意长度输入 |
| `Write()` 必须真阻塞 | 解码器能跑 12 倍实时，不阻塞就等于每 5 秒吃掉 1MB 内存；阻塞就是节拍，所以不设超时 |

## 快速上手

```cpp
#include "my_audio.h"

static I2sSink      s_sink({.pin_bclk = 4, .pin_ws = 5, .pin_dout = 6});
static StreamPlayer s_player;

void audio_start()
{
    s_player.Init({.sink = &s_sink});
    s_player.SetVolume(70);                       // 功放没有音量控制时用软件音量
    s_player.OnFormat([](const PcmFormat& f, StreamType t) {
        ESP_LOGI("app", "%s → %u Hz / %u ch", StreamTypeName(t), f.sample_rate, f.channels);
    });
    s_player.OnError([](esp_err_t e, const char* msg) {
        ESP_LOGE("app", "%s (0x%X)", msg, e);
    });
    s_player.Start();                             // 默认 kAuto：首包自动识别格式
}

// 在你自己的任务/循环里：先尽量喂，再推进一片。
// Feed / Pump 都跑在同一个线程，都不阻塞：写不完、没数据就下一轮再来。
void audio_loop_once(const uint8_t* data, size_t len)
{
    size_t off = 0;
    while (off < len) {                              // 喂到 ring 满为止
        size_t n = s_player.Feed(data + off, len - off);
        if (n == 0) break;                           // ring 满，留到下次
        off += n;
    }
    s_player.Pump();                                 // 推进一片（约 20ms 音频）
}

void audio_end()
{
    s_player.Finish();                                                  // 本段不会再有数据了
    while (s_player.state() == StreamPlayer::State::kRunning) {         // 排空余量
        s_player.Pump();
    }
    s_player.Stop();    // 真的不播了才关设备；要接着播下一个文件就跳过这一句
}
```

## 接 HTTP 流（最常见的用法）

组件不碰网络，所以这段代码完全跑在你自己已有的 HTTP 客户端上。
**关键：读操作必须设短超时**，否则 `esp_http_client_read` 阻塞等 socket 期间没法 `Pump()`，
音频就会断。

```cpp
esp_http_client_config_t cfg = { .url = "http://example.com/a.mp3" };
esp_http_client_handle_t http = esp_http_client_init(&cfg);
esp_http_client_open(http, 0);
esp_http_client_fetch_headers(http);
esp_http_client_set_timeout_ms(http, 20);   // 读最多阻塞 20ms，保证 Pump 节奏

player.Start();                              // Start 会清 ring，必须在它之后 Feed
uint8_t buf[1024];
while (player.state() == StreamPlayer::State::kRunning) {
    size_t room = player.Writable();
    if (room) {
        int n = esp_http_client_read(http, (char*)buf, std::min(room, sizeof(buf)));
        if (n > 0) {
            player.Feed(buf, n);                     // 写多少算多少，剩的下一轮再说
        } else if (n == -ESP_ERR_HTTP_EAGAIN) {
            // 20ms 内没数据：正常，继续 Pump 就行，别当断流
        } else {
            break;                                   // n == 0 流结束 / 其它真错误（产品里在这里重连）
        }
    }
    player.Pump();                                   // 每轮都推进；空闲节奏来自上面读的 20ms 超时
}
player.Finish();
esp_http_client_close(http);
```

> ⚠️ 超时返回的是 `-ESP_ERR_HTTP_EAGAIN`（-0x7007），不是 0；**不要用 `n < 0` 判断流**，
> 否则网络稍慢一点就会提前退出。真正的 0 才代表对端已完成/关闭。

如果收流端没法做成短超时（比如用的是阻塞 socket 封装），就把收流单独放一个任务，
那个任务只做 `Feed` + `Pump` —— 组件不替你做这个决定。

断流重连时注意：`Finish()` 之后直接再 `Start()` 即可，`Start()` 会清 ring；
`sink` 和解码器都不会因此重建。

## 连续播放多个文件

设备（`sink`）和流是两套生命周期，段落之间不应该关设备：

| 资源 | 什么时候分配 | 什么时候释放 |
|---|---|---|
| 输入 ring / PCM 缓冲 | `Init()` | 析构 |
| 输出设备（I2S 通道） | 首段首帧 `Open()` | `Stop()` / 析构 / 解码出错 |
| 解码器 | 首段首帧创建 | `Stop()` / 析构 / 换流类型 |

所以播放列表的写法是「`Start` → 喂 → `Finish` → 排空 → 立刻 `Start` 下一段」，
最后才 `Stop()`：

```cpp
s_player.Init({.sink = &s_sink});
for (const auto& file : playlist) {
    s_player.Start();                                  // 从 kEos 直接进下一段
    while (!eof(file)) {
        if (size_t room = s_player.Writable()) s_player.Feed(p, room);
        s_player.Pump();
    }
    s_player.Finish();
    while (s_player.state() == StreamPlayer::State::kRunning) s_player.Pump();
}
s_player.Stop();                                       // 真的不播了，才关 I2S
```

为什么这样就无缝：`kEos` 判定成立时所有数据都已经进了 DMA，而 DMA 里还剩最多一个
缓冲区没播完（默认 6×240 帧，44.1 kHz 下约 32 ms）。这段时间正好够下一段解出首帧，
新数据接上时 DMA 还没排空，所以听不到空隙。

前提是**下一段的数据能在 32 ms 内送到**。本地文件和已缓冲的流没问题；如果下一首要
现开文件、等网络首包，那点时间 DMA 盖不住，该在应用层预取（提前 `open()` 下一首，
或者多留一个文件的缓冲）。

三处细节：

- **同类型文件只复位解码器，不重建**（`esp_audio_simple_dec_reset`），省掉每次重新分配
  解码器内存（MP3 约 28 KB），也保证解析器不会把上一首的残留状态带进新文件。
  复位失败时先尝试在同一对象上原地 `Open`（等价重建但保住已分配内存），再失败才销毁重建；
  换类型则必须重建——解码器实例是类型绑定的。
- **输出格式全程固定**：sink 只在第一次 `Open`，之后不再换时钟，所以段落边界没有
  任何 I2S 间断——这也是组件干脆不提供 `Reconfig()` 的原因。唯一的例外是退化：
  源格式连重采样都转不过来时，组件会 `Close` + `Open` 换一次格式，并打一条警告。
- **`Stop()` 会排空再关**，所以结尾不会被削。段落之间调 `Stop()` 才是真正的坑：
  既重开 I2S，又让下一段的首帧落在静音里。

> 设备常开意味着空闲时 BCLK 不停、功放不静音，功耗比逐段关闭高。播放列表结束、
> 或者要长时间待机时记得 `Stop()`。

## 输出格式固定（重采样）

播放列表里混着 44.1 kHz 和 48 kHz 的文件时，「换采样率就得停时钟」就是最后一处听得见的
接缝。组件的做法是反过来：**把输出格式钉死，让数据迁就设备**，源格式不同就在内部重采样。

```cpp
s_player.Init({
    .sink          = &s_sink,
    .output_format = {48000, 16, 2},   // sink 只按这一种格式打开，之后不再动
});
```

`output_format.sample_rate` 为 0（默认）时不是「逐段跟随」，而是**首段锁定**：用第一段流的
格式作为固定格式，后面所有段向它重采样；`Stop()` 会解除锁定，下次 `Start()` 按新流重新锁。
两种方式下 sink 的格式都不再变：

| 情况 | 组件做什么 | 额外开销 |
|---|---|---|
| 源格式 == 固定格式 | 直通（重采样器连配都不配） | 0 |
| 只有采样率不同（44.1k ↔ 48k） | 定点线性插值重采样 | 约 1.5% CPU |
| 只有声道不同（单声道文件 → 立体声输出） | 单→双复制 / 双→单取均值 | 几乎为 0 |
| 只有位深不同（24 bit 源 → 16 bit 输出） | 折算到 int16 中间域再写回目标位深 | 0 |

几个设计取舍：

- **Q32 定点，无浮点、无除法**。位置用 64 位累加，相位跨解码帧保留——否则每个解码帧
  （MP3 约 26 ms）边界上都会有一次台阶，听感是周期性咔哒。
- **采样点精确落在某帧上时不做插值**（1:1 转换整块都走这条），否则块尾那帧永远等不到
  「下一块的右端点」，流末尾会白丢一帧。
- **线性插值**，不是窗 sinc。48k→44.1k 在 440 Hz 处实测误差约 0.04%（−68 dB），
  代价是 1.5% CPU；换成多相 FIR 能到 −90 dB 以上，但要 2~4 KB 系数表 + 约 8% CPU。
  功放和喇叭本身的失真远大于这个量级，不值得。
- **比例限制在 1/8 ~ 8**（8 kHz ~ 192 kHz 任意搭配）。超出范围线性插值已经不能用，
  此时会打一条警告，本流临时按源格式换一次 sink（下一段再回到固定格式），
  宁可丢一次尾音，也不要拿错时钟播成变调。
- **位深模板由 menuconfig 裁剪**（16 bit 恒支持）。设成没勾选的位深时 `Init()` 会告警并
  退回「首段锁定」；源位深没勾选时同样只做退化处理，不做任何采样率/声道转换。
- 换采样率时那 32 ms 的间断没有了，但**换格式首帧仍要重新 `Open` 一次解码器**——
  这是解码器自己的事，跟 I2S 时钟无关。

### 位深模板（menuconfig）

| 配置项 | 默认 | 说明 |
|---|---|---|
| 重采样支持 8 bit | n | 读 8 bit 源（WAV 无符号）或把 sink 固定成 8 bit |
| 重采样支持 24 bit | n | 24 bit WAV/FLAC 源，或 24 bit 输出 |
| 重采样支持 32 bit | n | 32 bit 整数 PCM |

16 bit 恒被编入，不需要开关。每种位深约 0.6 KB 代码，C3 上建议只开实际用得上的：
`output_format = {48000, 24, 2}` 配了 24 bit 却没勾开关，会在 `Init()` 里退回首段锁定，
不会跑到一半才失败。

软件音量（`SetVolume`）也按目标位深处理，但 8/24/32 的处理代码同样只在对应开关打开时
才编译；没编进来时该位深下音量不生效（数据原样输出，不报错）。

## 驱动循环

组件不建任务，播放完全由调用方循环推进：

```cpp
s_player.Init({.sink = &s_sink, .pump_slice_ms = 20});   // 每次 Pump 最多写 20ms 音频
s_player.Start();

while (playing) {
    // Feed 不阻塞：ring 满了它不会等，返回 0 就下一轮再来
    size_t room = s_player.Writable();
    if (room) {
        int n = http_read(buf, std::min(room, sizeof(buf)));
        if (n > 0) s_player.Feed(buf, n);
    }
    s_player.Pump();              // 推进一片：读输入 → 解码 → 写 I2S（不阻塞）
}

s_player.Finish();
while (s_player.state() == StreamPlayer::State::kRunning) {
    s_player.Pump();              // 把 ring 和解码器里的余量排空
}
s_player.Stop();
```

`Pump()` 是同步且**不阻塞**的，返回值就是本次送进 sink 的 PCM 字节数（0 = 这一片没产出）。
只要有数据，它的耗时约等于写进去的音频时长（`sink->Write` 等 DMA）—— **节拍器是 sink 的写
阻塞，不是 Pump 里的等待**。没有数据时它立刻返回 0，所以循环的限速必须由调用方负责：
靠「读上游」那一步的阻塞（socket / 文件 / 队列），或者自己 `vTaskDelay`。

三条约束：

1. **调用周期要 ≤ `pump_slice_ms`**。I2S DMA 只有 6×240 帧（44.1kHz 下约 32ms）的缓冲，
   你每 20ms 推进 20ms 音频才能供得上；如果你 50ms 才调一次，每次只写 20ms，就会缺口。
2. **`Feed()` / `Pump()` 都不阻塞，背压靠返回值**。`Feed` 写不下就返回部分写入（含 0），
   `Pump` 没数据就返回 0；两者都不提供 timeout，因为同线程里"等对方"等的是自己。
   `AudioSink::Write()` 同样没有 timeout：它阻塞到 DMA 收下这批数据，这个等待就是播放节拍，
   不存在"超时算失败"的情形。
3. **回调在调用 `Pump()` 的线程里执行**，不要在里面做耗时操作，也不要再调 `Stop()` / `Init()`。

## 线程模型：单线程，没有任何锁

`Feed` / `Pump` / `Writable` / `Buffered` / `Stop` 全部必须在**同一个线程**里调用。既然只有一个
线程碰这些状态，组件内部就不加锁：

- 输入环形缓冲是纯 `memcpy` + 指针运算，没有互斥量、没有事件组，也不依赖 FreeRTOS
  （可以脱离 RTOS 在 host 上跑单测）
- 解码器、PCM 缓冲都是「驱动者独占」的工作区
- 对外可见的只有原子量（`state` / `finish_req` / `volume` 等），所以别的任务可以放心**读**
  状态，但不能 `Feed` / `Pump`

如果确实需要「一个任务收流、另一个任务播放」，别在组件里加锁：让收流任务把数据丢进你自己的
队列，播放任务取出来再 `Feed` —— 背压照样由 `Feed` 的返回值和 `Writable()` 传递。

## 自动识别格式（`StreamType::kAuto`）

底层 `esp_audio_simple_dec` **没有**「自动」类型，必须显式指定，所以组件自己按首包魔数判断（凑够 16 字节后判定）：

| 魔数 | 判定 |
|---|---|
| `RIFF....WAVE` | WAV（内部可为 PCM / IMA-ADPCM / G711） |
| `fLaC` | FLAC |
| `OggS` | OGG（内层 Vorbis / Opus / FLAC） |
| `ID3` 或 `0xFFE` 同步字 | MP3 |
| `0xFFF?`（layer=00） | AAC-ADTS |
| 偏移 4 处 `ftyp` | M4A / MP4 |
| `#!AMR\n` / `#!AMR-WB` | AMR-NB / AMR-WB |
| 每 188 字节一个 `0x47` | TS |
| 都不匹配 | 判为 `kInvalid`，`Pump()` 上报「无法识别流类型」 |

判定不出来就直接指定，省一次误判：`player.Start(StreamType::kWav);`

## 内存使用（`ESP32-C3`，无 PSRAM）

缓冲与栈的配置项（menuconfig 和 `Config` 结构体）**统一以 KB 为单位**，组件内部按 ×1024 换算成字节：

```cpp
s_player.Init({.sink = &s_sink});                                       // 全用 Kconfig 默认值
s_player.Init({.sink = &s_sink, .input_ring_kb = 16, .pcm_buf_kb = 8});  // 16KB / 8KB```

| 项 | 默认 | 说明 |
|---|---|---|
| 输入环形缓冲 | 12 KB | 抗抖动深度（MP3 128kbps ≈ 0.75 秒），也是解码输入窗口 |
| PCM 缓冲 | 8 KB | 不足时按解码器要求自动扩容（上限 64 KB） |
| 解码器内部 | 20~90 KB | MP3 ~28 KB、AAC ~51 KB、FLAC ~89 KB |
| **合计** | **约 48 KB**（MP3） | 同时开 WiFi + HTTPS 时留意堆余量 |

C3 上建议：MP3 最省，FLAC 要慎用（单解码器就吃 89 KB）。
组件不建任务，所以这 48 KB 之外没有额外的播放栈；但解码跑在**调用方线程的栈**上，
记得给那个任务留够栈（MP3 建议 ≥ 6 KB，FLAC 再放宽）。

## 换输出硬件

```cpp
class MyEs8311Sink : public AudioSink {
    esp_err_t Open(const PcmFormat& f) override { /* 配 I2C + codec_dev */ }
    esp_err_t Pause() override;
    esp_err_t Resume() override;
    size_t    Write(const void* d, size_t n) override;
    esp_err_t Close() override;
};
```

`Write()` 返回已消费字节数，允许部分写，播放器会自动重试剩余部分。
接口只有 `Open` / `Pause` / `Resume` / `Write` / `Close`（`Drain` 可选，用来在 `Stop()`
时把尾音放完）：播放器保证同一份配置下格式固定，所以不需要「中途重配」这样的方法。

## 常见坑

1. **`Content-Length` 之类的坑不在这里**，但音频有对应的：M4A 必须 `moov` 在 `mdat` 之前（`ffmpeg -movflags +faststart`），否则要下完整个文件才能出声。
2. **OGG 只是容器**，内层可能是 Vorbis / Opus / FLAC，解析失败先确认文件里到底是什么。
3. **menuconfig 里没勾的解码器会在 `Start()` 时直接报 `ESP_ERR_NOT_SUPPORTED`**（组件提前校验了，不会拖到解码中途才失败）。
4. **单声道输出只发左槽**。MAX98357A 的 (L+R)/2 模式与 SD 脚选槽都能正常出声；如果你的板子固定只取右声道，把 `ToSlotMode` 里的 mask 改成右槽。
5. **`Finish()` 之后再 `Feed()` 返回 0**。要继续播下一段，直接再 `Start()` 就行（上一轮状态已收尾，设备不用重开）；如果处于 `kRunning` 状态没结束，则需要先 `Stop()`。
6. **`kEos` 不是终态，设备也没关**。想循环播放就在收到 `kEos` 后直接 `Start()`；反过来，如果只是播完一首都忘了 `Stop()`，I2S 会一直输出静音帧、功放一直供电。

## API 速查

| 方法 | 说明 |
|---|---|
| `Init(Config)` | 绑定 sink，分配缓冲。`sink` 必填，其余填 0 用 Kconfig 默认值 |
| `Config::output_format` | 输出格式，全生命周期固定（如 `{48000,16,2}`），与源不同则内部重采样；位深 8/16/24/32，非 16 需在 menuconfig 打开对应模板；全 0 = 首段锁定 |
| `Start(StreamType)` | 进入播放状态，默认 `kAuto`；不建任务；类型不支持时同步返回 `ESP_ERR_NOT_SUPPORTED` |
| `Pump()` | **推进一片**：读输入 → 解码 → 输出（不阻塞），返回写出的 PCM 字节数 |
| `Feed(data, len)` | 推数据（不阻塞），返回写入字节数；满了返回部分（含 0），由调用方决定重试 |
| `Finish()` | 声明**本段**流结束；播完后进 `kEos`，设备保持打开 |
| `Pause()` / `Resume()` | 暂停前先排空 DMA 再停时钟，恢复后不会少一截 |
| `Stop()` | 排空尾音、关闭设备、释放解码器。**连续播放时不要在段落之间调用** |
| `SetVolume(0~100)` | 软件音量，按输出位深换算；非 16 bit 需在 menuconfig 打开对应模板 |
| `state()` / `stream_type()` | 当前状态、实际使用的流类型 |
| `OnState/OnFormat/OnError` | 回调在调用 `Pump()` 的线程里执行，**不要在里面调 `Stop()`/`Init()`** |

## 依赖

```yaml
dependencies:
  espressif/esp_audio_codec: "^2.6"   # 解码器，按 menuconfig 裁剪
```

`esp_driver_i2s` 是 IDF 自带组件，已在 `CMakeLists.txt` 的 `REQUIRES` 里。
