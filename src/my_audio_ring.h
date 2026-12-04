// 通用单生产者-单消费者字节环形队列。与音频/播放器无关，可独立测试。
#ifndef MY_AUDIO_RING_H
#define MY_AUDIO_RING_H

#include <cstddef>
#include <cstdint>


/// @brief 环形缓冲区
/// @note **非线程安全**：调用方保证读写都在同一个线程。
class RingBuffer {
public:
    RingBuffer() = default;
    ~RingBuffer() { Deinit(); }

    RingBuffer(const RingBuffer&)            = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    bool   Init(size_t cap);
    void   Deinit();
    void   Clear();
    size_t Size();
    size_t Free();

    size_t Write(const void* src, size_t len);

    /// 零拷贝读：取出一段连续内存。缓冲区为空时 len 置 0 并返回 false。
    ///
    /// 数据横跨回绕点时会分成两段，本函数一次给一段：
    /// 返回 **true** 表示「还有下一段」，调用方应紧接着再调一次取第二段
    /// （第二次调用返回 false，并自动复位游标）。数据连续时直接返回 false。
    ///
    /// @param ptr 输出：这一段的首地址
    /// @param len 输出：这一段的字节数
    /// @warning ptr 只对本轮有效：下一次 Write / Drop / Clear 都可能让它失效。
    ///          消费掉的数据必须用 Drop(n) 丢弃，否则仍占容量。
    ///          取到 true 后要先取完第二段（或 Drop/Write）再进入下一轮，否则游标会残留。
    bool Peek(const uint8_t*& ptr, size_t& len);

    /// 丢弃已消费的数据（配合 Peek 用）。返回实际跳过字节数，并复位 Peek 游标。
    size_t Drop(size_t len);

private:
    uint8_t*           buf_{nullptr};   // 缓冲区
    size_t             cap_{0};         // 容量（字节）
    size_t             size_{0};        // 当前数据大小（字节）
    size_t             rd_{0};          // 读指针
    size_t             wr_{0};          // 写指针
    size_t             peek_pos_{0};    // Peek 游标：下一段的起点（仅在 peek_active_ 时有效）
    bool               peek_active_{false};  // 是否已给出第一段、还欠第二段
};

#endif  // MY_AUDIO_RING_H
