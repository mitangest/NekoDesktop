#include <nekomote/asset_io/audio.hpp>

#include <FLAC/stream_decoder.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

namespace nekomote::asset_io
{
namespace
{
constexpr std::uintmax_t kMaxSourceBytes = 64 * 1024 * 1024;
constexpr std::uint64_t kMaxPcmSamples = 256 * 1024 * 1024 / sizeof(float);

struct MemoryStreamState
{
    const std::uint8_t* data{nullptr};
    std::size_t size{0};
    std::size_t offset{0};
    model::AudioClip clip;
    std::uint64_t frames{0};
    std::uint64_t written{0};
    std::uint32_t bits{0};
    const char* error{nullptr};
};

FLAC__StreamDecoderReadStatus read_memory(const FLAC__StreamDecoder*, FLAC__byte buffer[],
                                          std::size_t* bytes, void* context)
{
    auto& state = *static_cast<MemoryStreamState*>(context);
    if (!bytes || *bytes == 0)
        return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    const std::size_t remaining = state.size - state.offset;
    if (remaining == 0)
    {
        *bytes = 0;
        return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
    }
    const std::size_t to_copy = std::min(*bytes, remaining);
    std::memcpy(buffer, state.data + state.offset, to_copy);
    state.offset += to_copy;
    *bytes = to_copy;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

FLAC__StreamDecoderSeekStatus seek_memory(const FLAC__StreamDecoder*,
                                          FLAC__uint64 absolute_byte_offset, void* context)
{
    auto& state = *static_cast<MemoryStreamState*>(context);
    if (absolute_byte_offset > state.size)
        return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
    state.offset = static_cast<std::size_t>(absolute_byte_offset);
    return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

FLAC__StreamDecoderTellStatus tell_memory(const FLAC__StreamDecoder*,
                                          FLAC__uint64* absolute_byte_offset, void* context)
{
    const auto& state = *static_cast<const MemoryStreamState*>(context);
    *absolute_byte_offset = state.offset;
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

FLAC__StreamDecoderLengthStatus length_memory(const FLAC__StreamDecoder*,
                                              FLAC__uint64* stream_length, void* context)
{
    const auto& state = *static_cast<const MemoryStreamState*>(context);
    *stream_length = state.size;
    return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

FLAC__bool eof_memory(const FLAC__StreamDecoder*, void* context)
{
    const auto& state = *static_cast<const MemoryStreamState*>(context);
    return state.offset >= state.size ? true : false;
}

void metadata(const FLAC__StreamDecoder*, const FLAC__StreamMetadata* meta, void* context)
{
    auto& state = *static_cast<MemoryStreamState*>(context);
    if (meta->type != FLAC__METADATA_TYPE_STREAMINFO)
        return;
    const auto& info = meta->data.stream_info;
    if (state.frames != 0 || info.channels < 1 || info.channels > 2 || info.sample_rate < 8000 ||
        info.sample_rate > 192000 ||
        (info.bits_per_sample != 8 && info.bits_per_sample != 16 && info.bits_per_sample != 24 &&
         info.bits_per_sample != 32) ||
        info.total_samples == 0 || info.total_samples > kMaxPcmSamples / info.channels)
    {
        state.error = "unsupported FLAC metadata or decoded PCM exceeds 256 MiB";
        return;
    }
    try
    {
        state.frames = info.total_samples;
        state.bits = info.bits_per_sample;
        state.clip.channels = info.channels;
        state.clip.sample_rate = info.sample_rate;
        state.clip.total_frames = info.total_samples;
        state.clip.samples.resize(static_cast<std::size_t>(state.frames * info.channels));
    }
    catch (...)
    {
        state.error = "cannot allocate decoded FLAC PCM";
    }
}

FLAC__StreamDecoderWriteStatus write_frame(const FLAC__StreamDecoder*, const FLAC__Frame* frame,
                                           const FLAC__int32* const channels[], void* context)
{
    auto& state = *static_cast<MemoryStreamState*>(context);
    if (state.error)
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    if (state.frames == 0 || frame->header.channels != state.clip.channels ||
        frame->header.sample_rate != state.clip.sample_rate ||
        frame->header.bits_per_sample != state.bits ||
        frame->header.blocksize > state.frames - state.written)
    {
        state.error = "FLAC frame disagrees with stream metadata";
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    const float scale = static_cast<float>(std::ldexp(1.0, -static_cast<int>(state.bits - 1)));
    float* dst =
        state.clip.samples.data() + static_cast<std::size_t>(state.written * state.clip.channels);
    if (state.clip.channels == 2)
    {
        const FLAC__int32* ch0 = channels[0];
        const FLAC__int32* ch1 = channels[1];
        for (std::uint32_t f = 0; f < frame->header.blocksize; ++f)
        {
            dst[f * 2 + 0] = static_cast<float>(ch0[f]) * scale;
            dst[f * 2 + 1] = static_cast<float>(ch1[f]) * scale;
        }
    }
    else
    {
        const FLAC__int32* ch0 = channels[0];
        for (std::uint32_t f = 0; f < frame->header.blocksize; ++f)
            dst[f] = static_cast<float>(ch0[f]) * scale;
    }
    state.written += frame->header.blocksize;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

void decode_error(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void* context)
{
    static_cast<MemoryStreamState*>(context)->error = "corrupt FLAC frame";
}

void prepare_rms(model::AudioClip& clip)
{
    const auto frames = clip.samples.size() / clip.channels;
    clip.rms.resize((frames + model::kAudioRmsFrames - 1) / model::kAudioRmsFrames);
    for (std::size_t window = 0; window < clip.rms.size(); ++window)
    {
        const auto begin = window * model::kAudioRmsFrames;
        const auto end = std::min(frames, begin + model::kAudioRmsFrames);
        double squared = 0;
        for (std::size_t f = begin; f < end; ++f)
        {
            double mono = 0;
            for (std::uint32_t c = 0; c < clip.channels; ++c)
                mono += static_cast<double>(clip.samples[f * clip.channels + c]);
            mono /= clip.channels;
            squared += mono * mono;
        }
        clip.rms[window] =
            static_cast<float>(std::sqrt(squared / static_cast<double>(end - begin)));
    }
}
} // namespace

AudioLoadResult decode_flac_memory(std::span<const std::uint8_t> bytes, bool verify_md5)
{
    AudioLoadResult result;
    try
    {
        if (bytes.size() < 42 || bytes.size() > kMaxSourceBytes)
            throw std::runtime_error("FLAC size outside 42 bytes..64 MiB");
        std::unique_ptr<FLAC__StreamDecoder, decltype(&FLAC__stream_decoder_delete)> decoder(
            FLAC__stream_decoder_new(), FLAC__stream_decoder_delete);
        if (!decoder)
            throw std::runtime_error("cannot allocate FLAC decoder");
        if (!FLAC__stream_decoder_set_md5_checking(decoder.get(), verify_md5))
            throw std::runtime_error("cannot configure FLAC checksum verification");
        MemoryStreamState state;
        state.data = bytes.data();
        state.size = bytes.size();
        const auto initialized = FLAC__stream_decoder_init_stream(
            decoder.get(), read_memory, seek_memory, tell_memory, length_memory, eof_memory,
            write_frame, metadata, decode_error, &state);
        if (initialized != FLAC__STREAM_DECODER_INIT_STATUS_OK)
            throw std::runtime_error(FLAC__StreamDecoderInitStatusString[initialized]);
        bool processed = FLAC__stream_decoder_process_until_end_of_metadata(decoder.get());
        if (processed && !state.error && state.frames != 0)
            processed = FLAC__stream_decoder_process_until_end_of_stream(decoder.get());
        const bool verified = FLAC__stream_decoder_finish(decoder.get());
        if (state.error)
            throw std::runtime_error(state.error);
        if (!processed || (verify_md5 && !verified) || state.frames == 0 ||
            state.written != state.frames)
            throw std::runtime_error("truncated FLAC stream or PCM checksum mismatch");
        result.clip = std::move(state.clip);
        result.ok = true;
    }
    catch (const std::exception& error)
    {
        result.clip = {};
        result.error = error.what();
    }
    return result;
}

AudioLoadResult load_flac(const std::filesystem::path& path)
{
    AudioLoadResult result;
    try
    {
        const auto size = std::filesystem::file_size(path);
        if (size < 42 || size > kMaxSourceBytes)
            throw std::runtime_error("FLAC size outside 42 bytes..64 MiB");
#ifdef _WIN32
        std::FILE* raw_file = ::_wfopen(path.c_str(), L"rb");
#else
        std::FILE* raw_file = std::fopen(path.c_str(), "rb");
#endif
        if (!raw_file)
            throw std::runtime_error("cannot open FLAC file");
        std::vector<std::uint8_t> encoded(static_cast<std::size_t>(size));
        const std::size_t read_bytes = std::fread(encoded.data(), 1, encoded.size(), raw_file);
        std::fclose(raw_file);
        if (read_bytes != encoded.size())
            throw std::runtime_error("cannot read complete FLAC file");

        result = decode_flac_memory(encoded, true);
        if (!result.ok)
            throw std::runtime_error(result.error);
        prepare_rms(result.clip);
        result.clip.encoded_flac = std::move(encoded);
        result.ok = true;
    }
    catch (const std::exception& error)
    {
        result.clip = {};
        result.error = path.string() + ": " + error.what();
        result.ok = false;
    }
    return result;
}
} // namespace nekomote::asset_io
