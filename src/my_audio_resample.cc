#include "my_audio_resample.h"

#include <cstring>

#include "sdkconfig.h"

// 位深模板裁剪：16 bit 恒支持，8/24/32 由 menuconfig 决定。
// bool 配置项为 n 时 sdkconfig.h 不会定义它，这里统一兜底成 0。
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

// ---------------------------------------------------------------- 读模板
//
// 把任意位深折算成 int16 量级（保留符号与满量程），所有插值都在这个域里做。
// 做成类型而不是运行时 switch，是为了让内层循环里的读取在编译期定型；
// 否则每次取样都要走一次函数调用，单样本就能吃掉 60 个周期。

#if CONFIG_MY_AUDIO_RS_BITS_8
struct Read8 {
    static int32_t Load(const uint8_t* p)
    {
        // WAV 的 8 bit 是无符号偏移量，按这个约定折算
        return (static_cast<int32_t>(p[0]) - 128) << 8;
    }
};
#endif

struct Read16 {
    static int32_t Load(const uint8_t* p)
    {
        int16_t v = 0;
        memcpy(&v, p, sizeof(v));
        return v;
    }
};

#if CONFIG_MY_AUDIO_RS_BITS_24
struct Read24 {
    static int32_t Load(const uint8_t* p)
    {
        const int32_t v = static_cast<int32_t>(p[0]) |
                          (static_cast<int32_t>(p[1]) << 8) |
                          (static_cast<int32_t>(static_cast<int8_t>(p[2])) << 16);
        return v >> 8;
    }
};
#endif

#if CONFIG_MY_AUDIO_RS_BITS_32
struct Read32 {
    static int32_t Load(const uint8_t* p)
    {
        int32_t v = 0;
        memcpy(&v, p, sizeof(v));
        return v >> 16;
    }
};
#endif

// ---------------------------------------------------------------- 写模板
//
// 把 int16 中间域写回目标位深。kBytes 让外层算出输出帧长，不额外查表。

struct Write16 {
    static constexpr size_t kBytes = 2;
    static void Store(uint8_t* p, int32_t v)
    {
        const int16_t s = static_cast<int16_t>(v);
        memcpy(p, &s, sizeof(s));
    }
};

#if CONFIG_MY_AUDIO_RS_BITS_8
struct Write8 {
    static constexpr size_t kBytes = 1;
    static void Store(uint8_t* p, int32_t v)
    {
        // int16 域 → 无符号 8 bit（128 为静音基准）
        int32_t u = (v >> 8) + 128;
        if (u < 0) u = 0;
        else if (u > 255) u = 255;
        p[0] = static_cast<uint8_t>(u);
    }
};
#endif

#if CONFIG_MY_AUDIO_RS_BITS_24
struct Write24 {
    static constexpr size_t kBytes = 3;
    static void Store(uint8_t* p, int32_t v)
    {
        const int32_t x = v << 8;  // 左移 8 位得到 24 bit 量级，低 3 字节即小端样本
        p[0] = static_cast<uint8_t>(x);
        p[1] = static_cast<uint8_t>(x >> 8);
        p[2] = static_cast<uint8_t>(x >> 16);
    }
};
#endif

#if CONFIG_MY_AUDIO_RS_BITS_32
struct Write32 {
    static constexpr size_t kBytes = 4;
    static void Store(uint8_t* p, int32_t v)
    {
        const int32_t x = v << 16;
        memcpy(p, &x, sizeof(x));
    }
};
#endif

/// @brief 一次转换调用的全部参数（结构体传参，避免模板实例化时参数表太长）
struct BlockCtx {
    const uint8_t* in;      // 输入数据
    size_t         n;       // 输入整帧数
    size_t         sbytes;  // 源单样本字节数
    uint8_t        sch;     // 源声道数
    uint8_t        dch;     // 目标声道数
    uint8_t        dbits;   // 目标位深
    int64_t        step;    // Q32 步长
    int64_t*       pos;     // 跨块读位置
    const int16_t* prev;    // 上一块最后一帧
    uint8_t*       out;     // 输出缓冲
    size_t         cap;     // 输出缓冲容量
};

/// @brief 转换一块 PCM。n 为整帧数，pos 为跨块保留的读位置（Q32）
/// @return 写出的字节数
template <typename R, typename W>
size_t ResampleBlock(const BlockCtx& c)
{
    const size_t sframe = c.sbytes * c.sch;
    const size_t dframe = W::kBytes * c.dch;

    // 取第 idx 帧（idx == -1 时取上一块的最后一帧）
    auto frame_at = [&](int32_t idx, int32_t& c0, int32_t& c1) {
        if (idx < 0) {
            c0 = c.prev[0];
            c1 = c.prev[1];
            return;
        }
        const uint8_t* p = c.in + static_cast<size_t>(idx) * sframe;
        c0 = R::Load(p);
        c1 = (c.sch > 1) ? R::Load(p + c.sbytes) : c0;
    };

    const int32_t last = static_cast<int32_t>(c.n) - 1;  // 可作为插值左端点的最大下标
    int64_t       p    = *c.pos;
    size_t        off  = 0;

    while (true) {
        const int32_t i = static_cast<int32_t>(p >> 32);  // 算术右移，负数向 -inf 取整
        if (i > last) break;                              // 左端点都超界了
        if (off + dframe > c.cap) break;

        const uint32_t f = static_cast<uint32_t>(p & 0xFFFFFFFF);  // Q32 小数部分

        int32_t a0, a1;
        frame_at(i, a0, a1);

        int32_t v0, v1;
        if (f == 0) {
            // 采样点正好落在某一帧上，不需要右端点。
            // 1:1 转换（同采样率、只换位深/声道）整块都走这条，
            // 否则末帧永远等不到「下一块的右端点」，尾部会白丢一帧。
            v0 = a0;
            v1 = a1;
        } else if (i < last) {
            int32_t b0, b1;
            frame_at(i + 1, b0, b1);
            v0 = a0 + static_cast<int32_t>((static_cast<int64_t>(b0 - a0) * f) >> 32);
            v1 = a1 + static_cast<int32_t>((static_cast<int64_t>(b1 - a1) * f) >> 32);
        } else {
            break;  // 末帧带小数相位：右端点在下块，留给下一块
        }

        uint8_t* o = c.out + off;
        if (c.dch == 2) {
            W::Store(o, v0);
            W::Store(o + W::kBytes, (c.sch > 1) ? v1 : v0);
        } else {
            W::Store(o, (c.sch > 1) ? ((v0 + v1) >> 1) : v0);
        }

        off += dframe;
        p += c.step;
    }

    const int64_t limit = static_cast<int64_t>(c.n) << 32;   // 本块覆盖的位置跨度
    *c.pos = p - limit;
    if (*c.pos >= limit) *c.pos = 0;   // 只在 out_cap 给小时发生；与其卡死不如丢一次相位

    return off;
}

/// @brief 按目标位深选写模板（16 为兜底）
template <typename R>
size_t ResampleAnyOut(const BlockCtx& c)
{
    switch (c.dbits) {
#if CONFIG_MY_AUDIO_RS_BITS_8
        case 8:  return ResampleBlock<R, Write8>(c);
#endif
#if CONFIG_MY_AUDIO_RS_BITS_24
        case 24: return ResampleBlock<R, Write24>(c);
#endif
#if CONFIG_MY_AUDIO_RS_BITS_32
        case 32: return ResampleBlock<R, Write32>(c);
#endif
        default: break;
    }
    return ResampleBlock<R, Write16>(c);
}

/// @brief 通用读取（每块只调一次，不必内联）
int32_t LoadSample(const uint8_t* p, uint8_t bits)
{
    switch (bits) {
#if CONFIG_MY_AUDIO_RS_BITS_8
        case 8:  return Read8::Load(p);
#endif
#if CONFIG_MY_AUDIO_RS_BITS_24
        case 24: return Read24::Load(p);
#endif
#if CONFIG_MY_AUDIO_RS_BITS_32
        case 32: return Read32::Load(p);
#endif
        default: return Read16::Load(p);
    }
}

}  // namespace

bool AudioResampler::BitsSupported(uint8_t bits)
{
    switch (bits) {
        case 16: return true;
#if CONFIG_MY_AUDIO_RS_BITS_8
        case 8:  return true;
#endif
#if CONFIG_MY_AUDIO_RS_BITS_24
        case 24: return true;
#endif
#if CONFIG_MY_AUDIO_RS_BITS_32
        case 32: return true;
#endif
        default: return false;
    }
}

esp_err_t AudioResampler::Configure(const PcmFormat& src, const PcmFormat& dst)
{
    ready_ = false;

    if (src.sample_rate == 0 || dst.sample_rate == 0) return ESP_ERR_INVALID_ARG;
    if (src == dst) return ESP_ERR_INVALID_ARG;
    if (src.channels == 0 || src.channels > 2) return ESP_ERR_NOT_SUPPORTED;
    if (dst.channels == 0 || dst.channels > 2) return ESP_ERR_NOT_SUPPORTED;

    // 位深必须真的被编进固件，否则模板实例根本不存在
    if (!BitsSupported(src.bits_per_sample)) return ESP_ERR_NOT_SUPPORTED;
    if (!BitsSupported(dst.bits_per_sample)) return ESP_ERR_NOT_SUPPORTED;

    // 比例限制在 1/8 ~ 8 之间，超出这个范围线性插值的失真已经不能用
    if (static_cast<uint64_t>(dst.sample_rate) * 8 < src.sample_rate) return ESP_ERR_NOT_SUPPORTED;
    if (static_cast<uint64_t>(src.sample_rate) * 8 < dst.sample_rate) return ESP_ERR_NOT_SUPPORTED;

    // Q32 步长：Q16 的截断误差是 10 ppm 量级，一秒钟就能累积出半个样本的相位漂移
    const int64_t step = static_cast<int64_t>((static_cast<uint64_t>(src.sample_rate) << 32) /
                                              dst.sample_rate);
    if (step <= 0) return ESP_ERR_NOT_SUPPORTED;

    src_   = src;
    dst_   = dst;
    step_  = step;
    ready_ = true;
    Reset();
    return ESP_OK;
}

void AudioResampler::Reset()
{
    pos_      = 0;
    prev_[0]  = 0;
    prev_[1]  = 0;
    has_prev_ = false;
}

size_t AudioResampler::MaxOutBytes(size_t in_len) const
{
    if (!ready_) return 0;

    const size_t sframe = static_cast<size_t>(src_.bits_per_sample / 8) * src_.channels;
    if (sframe == 0) return 0;

    const size_t n = in_len / sframe;
    // 输出帧数 ≈ n * src/dst，向上留 3 帧余量吸收跨块相位
    const int64_t out = static_cast<int64_t>((static_cast<uint64_t>(n) << 32) / step_) + 3;
    return static_cast<size_t>(out) * (dst_.bits_per_sample / 8) * dst_.channels;
}

size_t AudioResampler::Process(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_cap)
{
    if (!ready_ || !in || !out) return 0;

    const size_t sbytes = src_.bits_per_sample / 8;
    const size_t sframe = sbytes * src_.channels;
    const size_t n      = in_len / sframe;
    if (n == 0) return 0;

    // 首块用第 0 帧占位，保证 i == -1 的分支总有值可读
    if (!has_prev_) {
        prev_[0] = static_cast<int16_t>(LoadSample(in, src_.bits_per_sample));
        prev_[1] = (src_.channels > 1)
                       ? static_cast<int16_t>(LoadSample(in + sbytes, src_.bits_per_sample))
                       : prev_[0];
        has_prev_ = true;
    }

    BlockCtx c{in,     n,     sbytes,           src_.channels,      dst_.channels,
               dst_.bits_per_sample, step_, &pos_, prev_, out, out_cap};

    size_t written = 0;
    switch (src_.bits_per_sample) {
#if CONFIG_MY_AUDIO_RS_BITS_8
        case 8:  written = ResampleAnyOut<Read8>(c); break;
#endif
#if CONFIG_MY_AUDIO_RS_BITS_24
        case 24: written = ResampleAnyOut<Read24>(c); break;
#endif
#if CONFIG_MY_AUDIO_RS_BITS_32
        case 32: written = ResampleAnyOut<Read32>(c); break;
#endif
        default: written = ResampleAnyOut<Read16>(c); break;
    }

    // 记住本块最后一帧，供下一块 i == -1 时插值
    const uint8_t* lastf = in + (n - 1) * sframe;
    prev_[0] = static_cast<int16_t>(LoadSample(lastf, src_.bits_per_sample));
    prev_[1] = (src_.channels > 1)
                   ? static_cast<int16_t>(LoadSample(lastf + sbytes, src_.bits_per_sample))
                   : prev_[0];

    return written;
}
