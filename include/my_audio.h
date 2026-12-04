/*
 * my-audio —— 流式音频播放组件
 *
 *      Feed() ──► 输入环形缓冲 ──► 解码器（容器 → 帧 → PCM）──► AudioSink（默认 I2S）
 *                    ▲                                              │
 *                    └────────── 反压：缓冲满时 Feed 只写入一部分 ◄────┘ I2S 按采样率消费
 *
 * 三个设计约束（决定了 API 长这样）：
 *
 *  1. 输入是「推」模式。谁有数据谁调用 Feed（HTTP、SD、Flash、socket 都行），
 *     组件不碰网络、不建 socket，因此不和你现有的 asynctcp / http 客户端冲突。
 *  2. 输出是接口。AudioSink 抽象出来，默认给 I2S 直推（MAX98357A / PCM5102 / NS4168），
 *     要换 ES8311 这类 I2C codec 只需再实现一个 AudioSink，播放器本身不动。
 *  3. 节拍由 I2S DMA 决定。解码线程阻塞在 sink->Write() 上，
 *     所以「解码多快就吐多快」不会把内存吃光（MP3 在 C3 上能跑到 12 倍实时）。
 *
 * 公共入口：对外只需 #include "my_audio.h"。
 * 组件内部按职责拆成 types/sink/player 三个头，详见各头文件注释。
 */

#ifndef MY_AUDIO_H
#define MY_AUDIO_H

#include "my_audio_types.h"
#include "my_audio_sink.h"
#include "my_audio_player.h"

#endif  // MY_AUDIO_H
