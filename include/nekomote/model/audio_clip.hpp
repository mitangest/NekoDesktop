#pragma once

#include <cstdint>
#include <vector>

namespace nekomote::model
{
// Immutable decoded PCM, interleaved channels, normalized -1..1. No device state.
struct AudioClip
{
    std::uint32_t sample_rate{0};
    std::uint32_t channels{0};
    std::vector<float> samples;
    // Mono RMS for each 512-frame window, prepared at load time for lip snapshots.
    std::vector<float> rms;
    // 可选压缩源字节流与总帧数：桌面壁纸常驻时可释放巨量未压缩浮点 PCM，仅在播放单条语音时按需内存解码。
    std::uint64_t total_frames{0};
    std::vector<std::uint8_t> encoded_flac;
};
// Complete banks are published as shared_ptr<const AudioBank>. The host keeps
// one owner for device recreation; each device worker retains that same PCM.
using AudioBank = std::vector<AudioClip>;
inline constexpr std::uint32_t kAudioRmsFrames = 512;
} // namespace nekomote::model
