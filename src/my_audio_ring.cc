#include "my_audio_ring.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

/// @brief 初始化缓冲区
bool RingBuffer::Init(size_t cap)
{
    if (cap == 0) return false;
    if (buf_) free(buf_);

    buf_ = static_cast<uint8_t*>(malloc(cap));
    if (!buf_) return false;
    cap_  = cap;
    size_ = rd_ = wr_ = 0;
    peek_active_ = false;
    return true;
}

/// @brief 反初始化缓冲区
void RingBuffer::Deinit()
{
    if (buf_) { free(buf_); buf_ = nullptr; }
    cap_ = size_ = rd_ = wr_ = 0;
    peek_active_ = false;
}

/// @brief 清除缓冲区所有数据
void RingBuffer::Clear()
{
    size_ = rd_ = wr_ = 0;
    peek_active_ = false;
}

/// @brief 获取缓冲区数据大小
size_t RingBuffer::Size()
{
    return size_;
}

/// @brief 获取缓冲区空闲大小
size_t RingBuffer::Free()
{
    return cap_ - size_;
}

/// @brief 向缓冲区写入数据（不阻塞，单次拷贝）
/// @param src 数据源
/// @param len 数据大小
/// @return 实际写入大小；缓冲满时可能小于 len 甚至为 0
size_t RingBuffer::Write(const void* src, size_t len)
{
    peek_active_ = false;    // 追加数据会让游标语义变模糊，直接作废
    if (!buf_ || !src) return 0;

    size_t left = cap_ - size_;
    if (!left) return 0;

    const auto* p     = static_cast<const uint8_t*>(src);
    size_t      n     = std::min(left, len);
    size_t      tail  = cap_ - wr_;
    size_t      first = std::min(n, tail);
    memcpy(buf_ + wr_, p, first);
    if (n > first) memcpy(buf_, p + first, n - first);
    wr_ = (wr_ + n) % cap_;
    size_ += n;
    return n;
}

/// @brief 零拷贝读：逐段取出一段连续内存
/// @param ptr 输出：这一段的首地址；缓冲区为空时置 nullptr
/// @param len 输出：这一段的字节数；缓冲区为空时为 0
/// @return true = 还有下一段（数据被回绕点切开），调用方应再调一次取走它
bool RingBuffer::Peek(const uint8_t*& ptr, size_t& len)
{
    ptr = nullptr;
    len = 0;
    if (!buf_ || !size_) {
        peek_active_ = false;
        return false;
    }

    // 第一段从 rd_ 开始，长度到物理尾部；第二段紧接着从 buf_ 开头开始
    const size_t start  = peek_active_ ? peek_pos_ : rd_;
    const size_t given  = peek_active_ ? (cap_ - rd_) : 0;   // 第一段已经给出的字节数
    const size_t left   = size_ - given;                     // 还没给出的字节数
    const size_t room   = cap_ - start;                      // 到物理尾部的可读长度
    const size_t n      = std::min(left, room);

    ptr = buf_ + start;
    len = n;

    if (n < left) {          // 后面还有一段（跨回绕点的开头部分）
        peek_pos_    = 0;
        peek_active_ = true;
        return true;
    }
    peek_active_ = false;    // 这一段就是全部数据
    return false;
}

/// @brief 丢弃已消费的数据
/// @param len 期望跳过的字节数
/// @return 实际跳过的字节数
size_t RingBuffer::Drop(size_t len)
{
    peek_active_ = false;    // 数据位置变了，Peek 游标作废
    if (!buf_ || !size_) return 0;

    const size_t n = std::min(size_, len);
    rd_ = (rd_ + n) % cap_;
    size_ -= n;
    return n;
}
